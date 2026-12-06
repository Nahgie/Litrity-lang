#include "Interop/HostBindingDescriptor.h"
#include "Runtime/UnicodeCore.h"

#include "Runtime/OperationFailure.h"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <tuple>
#include <cstdint>

namespace litrity::interop
{
namespace
{
constexpr std::size_t kHeaderBytes = 32;
constexpr std::size_t kRecordBytes = 16;
constexpr std::array<std::byte, 4> kMagic{std::byte{'L'}, std::byte{'H'}, std::byte{'B'}, std::byte{'D'}};

struct Failure
{
    HostDescriptorError kind;
};

void require(bool condition, HostDescriptorError error = HostDescriptorError::Malformed)
{
    if (!condition)
    {
        throw Failure{error};
    }
}

bool providerValid(std::string_view name) noexcept
{
    const auto alnum = [](std::uint8_t value)
    {
        return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9');
    };
    if (name.empty() || !alnum(static_cast<std::uint8_t>(name.front())))
    {
        return false;
    }
    return std::all_of(name.begin(),
                       name.end(),
                       [&](std::uint8_t value)
                       {
                           return alnum(value) || value == '_' || value == '-';
                       });
}

bool effectsValid(std::uint32_t effects, HostExecutor executor) noexcept
{
    return (effects & ~(kHostMayAllocate | kHostMayBlock)) == 0 && executor <= HostExecutor::Blocking;
}

HostDescriptorError translate(HostSignatureError error) noexcept
{
    switch (error)
    {
    case HostSignatureError::InvalidSignature:
        return HostDescriptorError::InvalidSignature;
    case HostSignatureError::ResourceLimit:
        return HostDescriptorError::ResourceLimit;
    case HostSignatureError::OutOfMemory:
        return HostDescriptorError::OutOfMemory;
    case HostSignatureError::InternalFailure:
        return HostDescriptorError::InternalFailure;
    }
    return HostDescriptorError::InternalFailure;
}

void checkOrder(std::string_view previous, std::string_view current)
{
    if (previous.empty())
    {
        return;
    }
    require(hostCallKey(previous) != hostCallKey(current), HostDescriptorError::DuplicateBinding);
    require(previous < current, HostDescriptorError::NonCanonicalOrder);
}

bool validModule(std::string_view name) noexcept
{
    for (;;)
    {
        const auto dot = name.find('.');
        if (!isCanonicalHostIdentifier(name.substr(0, dot)))
        {
            return false;
        }
        if (dot == std::string_view::npos)
        {
            return true;
        }
        name.remove_prefix(dot + 1);
    }
}

auto objectKey(const HostObjectTypeDescriptor& type) noexcept
{
    return std::tuple{std::string_view(type.module), std::string_view(type.name)};
}

void checkObjectOrder(const HostObjectTypeDescriptor& previous, const HostObjectTypeDescriptor& current)
{
    require(objectKey(previous) != objectKey(current), HostDescriptorError::DuplicateBinding);
    require(objectKey(previous) < objectKey(current), HostDescriptorError::NonCanonicalOrder);
}

void checkObjectType(const HostObjectTypeDescriptor& type)
{
    require(validModule(type.module) && isCanonicalHostIdentifier(type.name), HostDescriptorError::InvalidType);
    require(type.executor <= HostExecutor::Blocking, HostDescriptorError::InvalidEffect);
}

struct Reader
{
    std::span<const std::byte> bytes;
    std::size_t offset = 0;

    std::span<const std::byte> take(std::size_t count)
    {
        require(count <= bytes.size() - offset);
        const auto result = bytes.subspan(offset, count);
        offset += count;
        return result;
    }

    std::uint64_t integer(std::uint32_t width)
    {
        const auto encoded = take(width);
        std::uint64_t result = 0;
        for (std::uint32_t index = 0; index < width; ++index)
        {
            result |= std::uint64_t{std::to_integer<std::uint8_t>(encoded[index])} << (index * 8);
        }
        return result;
    }

    std::string_view text(std::size_t length)
    {
        const auto encoded = take(length);
        const auto result = std::string_view(reinterpret_cast<const char*>(encoded.data()), encoded.size());
        require(result.find('\0') == std::string_view::npos && unicode::isValidUtf8(result));
        return result;
    }
};

void appendInteger(runtime::ResourceVector<std::byte>& output, std::uint64_t value, std::uint32_t width)
{
    for (std::uint32_t index = 0; index < width; ++index)
    {
        output.push_back(static_cast<std::byte>((value >> (8 * index)) & 255));
    }
}

void appendText(runtime::ResourceVector<std::byte>& output, std::string_view text)
{
    for (std::uint8_t value : text)
    {
        output.push_back(static_cast<std::byte>(value));
    }
}

[[nodiscard]] bool addSize(std::size_t& size, std::size_t extra, std::size_t maximum) noexcept
{
    if (size > maximum || extra > maximum - size)
    {
        return false;
    }
    size += extra;
    return true;
}
}

std::expected<HostBindingDescriptor, HostDescriptorError> readHostDescriptor(std::span<const std::byte> bytes,
                                                                             HostDescriptorLimits limits) noexcept
{
    if (!limits.signature.memoryResource)
    {
        return std::unexpected(HostDescriptorError::Malformed);
    }
    if (bytes.size() > limits.maximumBytes)
    {
        return std::unexpected(HostDescriptorError::ResourceLimit);
    }
    try
    {
        Reader reader{bytes};
        const auto magic = reader.take(4);
        require(std::equal(magic.begin(), magic.end(), kMagic.begin()));
        require(reader.integer(2) == 2 && reader.integer(2) == 0, HostDescriptorError::UnsupportedVersion);
        require(reader.integer(8) == bytes.size());
        const auto providerLength = reader.integer(4);
        const auto count = reader.integer(4);
        const auto objectCount = reader.integer(4);
        require(reader.integer(4) == 0);
        require(providerLength <= limits.signature.maximumBytes && count <= limits.maximumFunctions,
                HostDescriptorError::ResourceLimit);
        require(objectCount <= limits.maximumObjectTypes && objectCount <= limits.maximumTotalTypes,
                HostDescriptorError::ResourceLimit);
        const auto provider = reader.text(static_cast<std::size_t>(providerLength));
        require(providerValid(provider), HostDescriptorError::InvalidProvider);
        // Even empty signatures need one complete prefix; reject inflated counts
        // before reserve/allocation. Actual signature validation follows.
        require(count + objectCount <= (bytes.size() - reader.offset) / kRecordBytes);
        HostBindingDescriptor result(limits.signature.memoryResource);
        result.provider.assign(provider);
        result.objectTypes.reserve(static_cast<std::size_t>(objectCount));
        for (std::size_t index = 0; index < objectCount; ++index)
        {
            const auto recordSize = reader.integer(4);
            const auto moduleSize = reader.integer(4);
            const auto nameSize = reader.integer(4);
            const auto immutable = reader.integer(1);
            const auto executor = reader.integer(1);
            require(reader.integer(2) == 0 && recordSize == kRecordBytes + moduleSize + nameSize);
            require(immutable <= 1, HostDescriptorError::InvalidType);
            require(moduleSize <= limits.signature.maximumBytes && nameSize <= limits.signature.maximumBytes &&
                        moduleSize + nameSize <= limits.signature.maximumBytes,
                    HostDescriptorError::ResourceLimit);
            auto& type = result.objectTypes.emplace_back(limits.signature.memoryResource);
            type.module.assign(reader.text(static_cast<std::size_t>(moduleSize)));
            type.name.assign(reader.text(static_cast<std::size_t>(nameSize)));
            type.immutable = immutable != 0;
            type.executor = static_cast<HostExecutor>(executor);
            checkObjectType(type);
            if (index != 0)
            {
                checkObjectOrder(result.objectTypes[index - 1], type);
            }
        }
        result.functions.reserve(static_cast<std::size_t>(count));
        std::uint32_t totalTypes = static_cast<std::uint32_t>(objectCount);
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto recordSize = reader.integer(4);
            const auto signatureSize = reader.integer(4);
            const auto effects = static_cast<std::uint32_t>(reader.integer(4));
            const auto executor = static_cast<HostExecutor>(reader.integer(1));
            require(reader.integer(3) == 0);
            require(recordSize >= kRecordBytes && signatureSize == recordSize - kRecordBytes);
            require(effectsValid(effects, executor), HostDescriptorError::InvalidEffect);
            require(signatureSize <= limits.signature.maximumBytes, HostDescriptorError::ResourceLimit);
            const auto text = reader.text(static_cast<std::size_t>(signatureSize));
            auto signatureLimits = limits.signature;
            signatureLimits.maximumTypes =
                std::min<std::uint32_t>(signatureLimits.maximumTypes, limits.maximumTotalTypes - totalTypes);
            auto parsed = parseHostSignature(text, signatureLimits);
            if (!parsed)
            {
                throw Failure{translate(parsed.error())};
            }
            if (!result.functions.empty())
            {
                checkOrder(result.functions.back().signature.text, text);
            }
            totalTypes += static_cast<std::uint32_t>(parsed->types.size());
            result.functions.emplace_back(std::move(*parsed), effects, executor);
        }
        require(reader.offset == bytes.size());
        return result;
    }
    catch (const Failure& error)
    {
        return std::unexpected(error.kind);
    }
    catch (const runtime::OperationFailure& cause)
    {
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(HostDescriptorError::OutOfMemory);
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(HostDescriptorError::ResourceLimit);
        default:
            return std::unexpected(HostDescriptorError::InternalFailure);
        }
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(HostDescriptorError::OutOfMemory);
    }
    catch (const std::length_error&)
    {
        return std::unexpected(HostDescriptorError::ResourceLimit);
    }
    catch (...)
    {
        return std::unexpected(HostDescriptorError::InternalFailure);
    }
}

std::expected<runtime::ResourceVector<std::byte>, HostDescriptorError>
writeHostDescriptor(const HostBindingDescriptor& descriptor, HostDescriptorLimits limits) noexcept
{
    if (!limits.signature.memoryResource)
    {
        return std::unexpected(HostDescriptorError::Malformed);
    }
    try
    {
        require(providerValid(descriptor.provider), HostDescriptorError::InvalidProvider);
        require(descriptor.provider.size() <= limits.signature.maximumBytes &&
                    descriptor.provider.size() <= std::numeric_limits<std::uint32_t>::max() &&
                    descriptor.functions.size() <= limits.maximumFunctions &&
                    descriptor.functions.size() <= std::numeric_limits<std::uint32_t>::max() &&
                    descriptor.objectTypes.size() <= limits.maximumObjectTypes &&
                    descriptor.objectTypes.size() <= limits.maximumTotalTypes,
                HostDescriptorError::ResourceLimit);
        // The wire extent is available from the source strings. Enforce it
        // before allocating sort indices or parsing a canonical signature.
        std::size_t size = kHeaderBytes;
        if (!addSize(size, descriptor.provider.size(), limits.maximumBytes))
        {
            return std::unexpected(HostDescriptorError::ResourceLimit);
        }
        for (const auto& type : descriptor.objectTypes)
        {
            std::size_t recordSize = kRecordBytes;
            if (!addSize(recordSize, type.module.size(), std::numeric_limits<std::uint32_t>::max()) ||
                !addSize(recordSize, type.name.size(), std::numeric_limits<std::uint32_t>::max()) ||
                recordSize - kRecordBytes > limits.signature.maximumBytes ||
                !addSize(size, recordSize, limits.maximumBytes))
            {
                return std::unexpected(HostDescriptorError::ResourceLimit);
            }
        }
        for (const auto& function : descriptor.functions)
        {
            const auto length = function.signature.text.size();
            if (length > std::numeric_limits<std::uint32_t>::max() - kRecordBytes ||
                length > limits.signature.maximumBytes || !addSize(size, kRecordBytes + length, limits.maximumBytes))
            {
                return std::unexpected(HostDescriptorError::ResourceLimit);
            }
        }
        runtime::ResourceVector<std::size_t> objectOrder{
            runtime::ResourceAllocator<std::size_t>(limits.signature.memoryResource)};
        objectOrder.reserve(descriptor.objectTypes.size());
        for (std::size_t index = 0; index < descriptor.objectTypes.size(); ++index)
        {
            checkObjectType(descriptor.objectTypes[index]);
            objectOrder.push_back(index);
        }
        std::sort(objectOrder.begin(),
                  objectOrder.end(),
                  [&](std::size_t a, std::size_t b)
                  {
                      return objectKey(descriptor.objectTypes[a]) < objectKey(descriptor.objectTypes[b]);
                  });
        for (std::size_t index = 1; index < objectOrder.size(); ++index)
        {
            checkObjectOrder(descriptor.objectTypes[objectOrder[index - 1]],
                             descriptor.objectTypes[objectOrder[index]]);
        }
        runtime::ResourceVector<std::size_t> order{
            runtime::ResourceAllocator<std::size_t>(limits.signature.memoryResource)};
        order.reserve(descriptor.functions.size());
        std::uint32_t totalTypes = static_cast<std::uint32_t>(objectOrder.size());
        for (std::size_t index = 0; index < descriptor.functions.size(); ++index)
        {
            const auto& function = descriptor.functions[index];
            require(effectsValid(function.effects, function.executor), HostDescriptorError::InvalidEffect);
            auto signatureLimits = limits.signature;
            signatureLimits.maximumTypes =
                std::min<std::uint32_t>(signatureLimits.maximumTypes, limits.maximumTotalTypes - totalTypes);
            // Text is authoritative; never serialize caller-mutated parsed IDs.
            auto parsed = parseHostSignature(function.signature.text, signatureLimits);
            if (!parsed)
            {
                throw Failure{translate(parsed.error())};
            }
            totalTypes += static_cast<std::uint32_t>(parsed->types.size());
            order.push_back(index);
        }
        std::sort(order.begin(),
                  order.end(),
                  [&](std::size_t a, std::size_t b)
                  {
                      return descriptor.functions[a].signature.text < descriptor.functions[b].signature.text;
                  });
        for (std::size_t index = 1; index < order.size(); ++index)
        {
            checkOrder(descriptor.functions[order[index - 1]].signature.text,
                       descriptor.functions[order[index]].signature.text);
        }
        runtime::ResourceVector<std::byte> output{
            runtime::ResourceAllocator<std::byte>(limits.signature.memoryResource)};
        output.reserve(size);
        output.insert(output.end(), kMagic.begin(), kMagic.end());
        appendInteger(output, 2, 2);
        appendInteger(output, 0, 2);
        appendInteger(output, size, 8);
        appendInteger(output, descriptor.provider.size(), 4);
        appendInteger(output, order.size(), 4);
        appendInteger(output, objectOrder.size(), 4);
        appendInteger(output, 0, 4);
        appendText(output, descriptor.provider);
        for (auto index : objectOrder)
        {
            const auto& type = descriptor.objectTypes[index];
            appendInteger(output, kRecordBytes + type.module.size() + type.name.size(), 4);
            appendInteger(output, type.module.size(), 4);
            appendInteger(output, type.name.size(), 4);
            appendInteger(output, type.immutable ? 1 : 0, 1);
            appendInteger(output, static_cast<std::uint8_t>(type.executor), 1);
            appendInteger(output, 0, 2);
            appendText(output, type.module);
            appendText(output, type.name);
        }
        for (auto index : order)
        {
            const auto& function = descriptor.functions[index];
            appendInteger(output, kRecordBytes + function.signature.text.size(), 4);
            appendInteger(output, function.signature.text.size(), 4);
            appendInteger(output, function.effects, 4);
            appendInteger(output, static_cast<std::uint8_t>(function.executor), 1);
            appendInteger(output, 0, 3);
            appendText(output, function.signature.text);
        }
        return output;
    }
    catch (const Failure& error)
    {
        return std::unexpected(error.kind);
    }
    catch (const runtime::OperationFailure& cause)
    {
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(HostDescriptorError::OutOfMemory);
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(HostDescriptorError::ResourceLimit);
        default:
            return std::unexpected(HostDescriptorError::InternalFailure);
        }
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(HostDescriptorError::OutOfMemory);
    }
    catch (const std::length_error&)
    {
        return std::unexpected(HostDescriptorError::ResourceLimit);
    }
    catch (...)
    {
        return std::unexpected(HostDescriptorError::InternalFailure);
    }
}
}
