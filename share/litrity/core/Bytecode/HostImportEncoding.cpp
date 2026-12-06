#include "Runtime/PhysicalSize.h"
#include "Runtime/OperationFailure.h"
#include "Bytecode/HostImportEncoding.h"
#include "Bytecode/ValueTypeEncoding.h"
#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <stdexcept>
#include <cstdint>
#include <limits>

namespace litrity
{
namespace
{
using Error = HostImportEncodingError;
constexpr std::size_t kHeaderBytes = 16;
constexpr std::size_t kRecordBytes = 56;
constexpr std::size_t kTypeBytes = 24;

bool effectsValid(const IrHostBinding& binding) noexcept
{
    return (binding.effects & ~(interop::kHostMayAllocate | interop::kHostMayBlock)) == 0 &&
           binding.executor <= interop::HostExecutor::Blocking;
}

bool textValid(std::string_view value) noexcept
{
    return !value.empty() && value.find('\0') == std::string_view::npos && unicode::isValidUtf8(value);
}

void integer(runtime::ResourceVector<std::byte>& bytes, std::uint32_t value)
{
    for (std::uint32_t index = 0; index < 4; ++index)
    {
        bytes.push_back(static_cast<std::byte>((value >> (8 * index)) & 255));
    }
}

void text(runtime::ResourceVector<std::byte>& bytes, std::string_view value)
{
    for (std::uint8_t character : value)
    {
        bytes.push_back(static_cast<std::byte>(character));
    }
}

void type(runtime::ResourceVector<std::byte>& bytes, const IrTypeMetadata& value)
{
    integer(bytes, encodeBytecodeValueType(value.type));
    integer(bytes, value.enumType);
    integer(bytes, value.structType);
    integer(bytes, value.arrayType);
    integer(bytes, value.containerType);
    integer(bytes, value.referenceType);
}

struct Reader
{
    std::span<const std::byte> bytes;
    std::size_t offset = 0;

    std::size_t remaining() const noexcept
    {
        return bytes.size() - offset;
    }

    bool integer(std::uint32_t& value) noexcept
    {
        if (remaining() < 4)
        {
            return false;
        }
        value = 0;
        for (std::uint32_t index = 0; index < 4; ++index)
        {
            value |= std::uint32_t{std::to_integer<std::uint8_t>(bytes[offset++])} << (8 * index);
        }
        return true;
    }

    bool take(std::uint32_t count, std::span<const std::byte>& result) noexcept
    {
        if (count > remaining())
        {
            return false;
        }
        const auto physicalCount = static_cast<std::size_t>(count);
        result = bytes.subspan(offset, physicalCount);
        offset += physicalCount;
        return true;
    }

    bool type(IrTypeMetadata& value) noexcept
    {
        std::uint32_t tag = 0;
        return integer(tag) && decodeBytecodeValueType(tag, value.type) && integer(value.enumType) &&
               integer(value.structType) && integer(value.arrayType) && integer(value.containerType) &&
               integer(value.referenceType);
    }
};
}

std::expected<std::size_t, HostImportEncodingError> hostImportsEncodedSize(std::span<const IrHostBinding> bindings,
                                                                           HostImportEncodingLimits limits) noexcept
{
    if (bindings.empty())
    {
        return 0;
    }
    limits.maximumBytes = std::min(limits.maximumBytes, runtime::physicalSizeLimit(std::uint64_t{16} * 1024U * 1024U));
    if (bindings.size() > std::min<std::uint32_t>(limits.maximumBindings, 65536) || limits.maximumBytes < kHeaderBytes)
    {
        return std::unexpected(Error::ResourceLimit);
    }
    std::size_t size = kHeaderBytes;
    std::size_t stringBytes = 0;
    const auto add = [&](std::size_t count)
    {
        if (count > limits.maximumBytes - size)
        {
            return false;
        }
        size += count;
        return true;
    };
    for (const auto& binding : bindings)
    {
        if (binding.parameters.size() > std::min<std::uint32_t>(limits.maximumParameters, 1024) ||
            binding.provider.size() > std::uint64_t{1024} * 1024U ||
            binding.signature.size() > std::uint64_t{1024} * 1024U)
        {
            return std::unexpected(Error::ResourceLimit);
        }
        if (!effectsValid(binding) || !textValid(binding.provider) || !textValid(binding.signature) ||
            encodeBytecodeValueType(binding.result.type) == std::numeric_limits<std::uint32_t>::max())
        {
            return std::unexpected(Error::Malformed);
        }
        for (const auto& parameter : binding.parameters)
        {
            if (encodeBytecodeValueType(parameter.type) == std::numeric_limits<std::uint32_t>::max())
            {
                return std::unexpected(Error::Malformed);
            }
        }
        const auto recordStrings = static_cast<std::uint64_t>(binding.provider.size()) + binding.signature.size();
        if (recordStrings > limits.maximumStringBytes - stringBytes)
        {
            return std::unexpected(Error::ResourceLimit);
        }
        stringBytes += static_cast<std::size_t>(recordStrings);
        if (!add(kRecordBytes) || !add(kTypeBytes * binding.parameters.size()) ||
            !add(static_cast<std::size_t>(recordStrings)))
        {
            return std::unexpected(Error::ResourceLimit);
        }
    }
    return size;
}

std::expected<runtime::ResourceVector<std::byte>, HostImportEncodingError>
encodeHostImports(std::span<const IrHostBinding> bindings, HostImportEncodingLimits limits) noexcept
{
    if (!limits.resource)
    {
        return std::unexpected(Error::Malformed);
    }
    auto size = hostImportsEncodedSize(bindings, limits);
    if (!size)
    {
        return std::unexpected(size.error());
    }
    try
    {
        runtime::ResourceVector<std::byte> bytes{runtime::ResourceAllocator<std::byte>(limits.resource)};
        if (*size == 0)
        {
            return bytes;
        }
        bytes.reserve(*size);
        text(bytes, "HBI1");
        integer(bytes, static_cast<std::uint32_t>(bindings.size()));
        integer(bytes, 0);
        integer(bytes, 0);
        for (const auto& binding : bindings)
        {
            integer(bytes,
                    static_cast<std::uint32_t>(kRecordBytes + kTypeBytes * binding.parameters.size() +
                                               binding.provider.size() + binding.signature.size()));
            integer(bytes, static_cast<std::uint32_t>(binding.provider.size()));
            integer(bytes, static_cast<std::uint32_t>(binding.signature.size()));
            integer(bytes, static_cast<std::uint32_t>(binding.parameters.size()));
            integer(bytes, binding.effects);
            integer(bytes, static_cast<std::uint32_t>(binding.executor));
            integer(bytes, 0);
            integer(bytes, 0);
            type(bytes, binding.result);
            for (const auto& parameter : binding.parameters)
            {
                type(bytes, parameter);
            }
            text(bytes, binding.provider);
            text(bytes, binding.signature);
        }
        return bytes;
    }
    catch (const runtime::OperationFailure& cause)
    {
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(Error::OutOfMemory);
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(Error::ResourceLimit);
        default:
            return std::unexpected(Error::InternalFailure);
        }
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(Error::OutOfMemory);
    }
    catch (const std::length_error&)
    {
        return std::unexpected(Error::ResourceLimit);
    }
    catch (...)
    {
        return std::unexpected(Error::InternalFailure);
    }
}

std::expected<runtime::ResourceVector<IrHostBinding>, HostImportEncodingError>
decodeHostImports(std::span<const std::byte> bytes, HostImportEncodingLimits limits) noexcept
{
    if (!limits.resource)
    {
        return std::unexpected(Error::Malformed);
    }
    if (bytes.size() > std::min(limits.maximumBytes, runtime::physicalSizeLimit(std::uint64_t{16} * 1024U * 1024U)))
    {
        return std::unexpected(Error::ResourceLimit);
    }
    try
    {
        Reader reader{bytes};
        std::uint32_t magic = 0;
        std::uint32_t count = 0;
        std::uint32_t flags = 0;
        std::uint32_t reserved = 0;
        if (!reader.integer(magic) || !reader.integer(count) || !reader.integer(flags) || !reader.integer(reserved))
        {
            return std::unexpected(Error::Malformed);
        }
        if (magic != 0x31494248)
        {
            return std::unexpected(Error::Unsupported);
        }
        if (flags || reserved || !count || count > reader.remaining() / kRecordBytes)
        {
            return std::unexpected(Error::Malformed);
        }
        if (count > std::min<std::uint32_t>(limits.maximumBindings, 65536))
        {
            return std::unexpected(Error::ResourceLimit);
        }
        runtime::ResourceVector<IrHostBinding> bindings{runtime::ResourceAllocator<IrHostBinding>(limits.resource)};
        bindings.reserve(count);
        std::size_t stringBytes = 0;
        for (std::uint32_t index = 0; index < count; ++index)
        {
            std::uint32_t recordBytes = 0;
            std::span<const std::byte> record;
            if (!reader.integer(recordBytes) || recordBytes < kRecordBytes || !reader.take(recordBytes - 4, record))
            {
                return std::unexpected(Error::Malformed);
            }
            Reader fields{record};
            std::uint32_t providerBytes = 0;
            std::uint32_t signatureBytes = 0;
            std::uint32_t parameters = 0;
            std::uint32_t executor = 0;
            std::uint32_t reserved2 = 0;
            IrHostBinding binding(limits.resource);
            if (!fields.integer(providerBytes) || !fields.integer(signatureBytes) || !fields.integer(parameters) ||
                !fields.integer(binding.effects) || !fields.integer(executor) || !fields.integer(reserved) ||
                !fields.integer(reserved2) || reserved || reserved2 || executor > 3 || !fields.type(binding.result))
            {
                return std::unexpected(Error::Malformed);
            }
            binding.executor = static_cast<interop::HostExecutor>(executor);
            if (!effectsValid(binding))
            {
                return std::unexpected(Error::Malformed);
            }
            if (parameters > std::min<std::uint32_t>(limits.maximumParameters, 1024) ||
                providerBytes > std::uint64_t{1024} * 1024U || signatureBytes > std::uint64_t{1024} * 1024U)
            {
                return std::unexpected(Error::ResourceLimit);
            }
            const auto strings = static_cast<std::uint64_t>(providerBytes) + signatureBytes;
            if (strings > limits.maximumStringBytes - stringBytes)
            {
                return std::unexpected(Error::ResourceLimit);
            }
            stringBytes += static_cast<std::size_t>(strings);
            if (kTypeBytes * parameters + strings != fields.remaining())
            {
                return std::unexpected(Error::Malformed);
            }
            binding.parameters.resize(parameters);
            for (auto& parameter : binding.parameters)
            {
                if (!fields.type(parameter))
                {
                    return std::unexpected(Error::Malformed);
                }
            }
            std::span<const std::byte> provider;
            std::span<const std::byte> signature;
            if (!fields.take(providerBytes, provider) || !fields.take(signatureBytes, signature))
            {
                return std::unexpected(Error::Malformed);
            }
            const auto providerText = std::string_view(reinterpret_cast<const char*>(provider.data()), provider.size());
            const auto signatureText =
                std::string_view(reinterpret_cast<const char*>(signature.data()), signature.size());
            if (!textValid(providerText) || !textValid(signatureText))
            {
                return std::unexpected(Error::Malformed);
            }
            binding.provider.assign(providerText);
            binding.signature.assign(signatureText);
            bindings.push_back(std::move(binding));
        }
        if (reader.remaining() != 0)
        {
            return std::unexpected(Error::Malformed);
        }
        return bindings;
    }
    catch (const runtime::OperationFailure& cause)
    {
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(Error::OutOfMemory);
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(Error::ResourceLimit);
        default:
            return std::unexpected(Error::InternalFailure);
        }
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(Error::OutOfMemory);
    }
    catch (const std::length_error&)
    {
        return std::unexpected(Error::ResourceLimit);
    }
    catch (...)
    {
        return std::unexpected(Error::InternalFailure);
    }
}
}
