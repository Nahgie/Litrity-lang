#include "Runtime/OperationFailure.h"
#include "Bytecode/ConcurrencyEncoding.h"

#include <array>
#include <limits>
#include <stdexcept>
#include <cstddef>
#include <cstdint>

namespace litrity::detail
{
namespace
{
using Error = ConcurrencyEncodingError;
constexpr std::uint32_t magic = 0x324e4f43; // CON2, little endian.
constexpr std::uint64_t headerBytes = 16;
constexpr std::uint64_t recordBytes = 32;
constexpr std::uint64_t suspensionBytes = 24;

struct Counts
{
    std::uint32_t operations = 0;
    std::uint32_t arguments = 0;
    std::uint32_t suspensions = 0;
    std::uint32_t live = 0;
    std::uint32_t cleanup = 0;

    [[nodiscard]] std::array<std::uint32_t, 5> array() const noexcept
    {
        return {operations, arguments, suspensions, live, cleanup};
    }

    [[nodiscard]] std::uint64_t bytes() const noexcept
    {
        return 4ULL * (static_cast<std::uint64_t>(operations) + arguments + live + cleanup) +
               suspensionBytes * suspensions;
    }

    [[nodiscard]] std::uint64_t decodedBytes() const noexcept
    {
        return 4ULL * (static_cast<std::uint64_t>(operations) + arguments + live + cleanup) +
               sizeof(BytecodeSuspension) * static_cast<std::uint64_t>(suspensions);
    }
};

struct Pending
{
    IrFunctionId owner;
    std::shared_ptr<const BytecodeConcurrency> value;
};

struct Budget
{
    ConcurrencyEncodingLimits limits;
    std::uint64_t encoded = headerBytes;
    std::uint64_t decoded = 0;
    std::array<std::uint64_t, 5> totals{};

    bool add(const Counts& counts) noexcept
    {
        const auto values = counts.array();
        for (std::size_t index = 0; index < values.size(); ++index)
        {
            totals[index] += values[index];
            if (totals[index] > limits.maximumEntries)
            {
                return false;
            }
        }
        const auto nextBytes = recordBytes + counts.bytes();
        const auto nextDecoded = sizeof(Pending) + sizeof(BytecodeConcurrency) + counts.decodedBytes();
        if (encoded > limits.maximumBytes || nextBytes > limits.maximumBytes - encoded ||
            decoded > limits.maximumDecodedBytes || nextDecoded > limits.maximumDecodedBytes - decoded)
        {
            return false;
        }
        encoded += nextBytes;
        decoded += nextDecoded;
        return encoded <= std::numeric_limits<std::size_t>::max() && decoded <= std::numeric_limits<std::size_t>::max();
    }
};

void integer(runtime::ResourceVector<std::byte>& bytes, std::uint32_t value)
{
    for (std::uint32_t shift = 0; shift < 32; shift += 8)
    {
        bytes.push_back(static_cast<std::byte>((value >> shift) & 255));
    }
}

struct Reader
{
    std::span<const std::byte> bytes;
    std::size_t offset = 0;

    [[nodiscard]] std::size_t remaining() const noexcept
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
        for (std::uint32_t shift = 0; shift < 32; shift += 8)
        {
            value |= std::uint32_t{std::to_integer<std::uint8_t>(bytes[offset++])} << shift;
        }
        return true;
    }

    bool skip(std::uint64_t count) noexcept
    {
        if (count > remaining())
        {
            return false;
        }
        offset += static_cast<std::size_t>(count);
        return true;
    }
};

bool readCounts(Reader& reader, Counts& counts) noexcept
{
    return reader.integer(counts.operations) && reader.integer(counts.arguments) &&
           reader.integer(counts.suspensions) && reader.integer(counts.live) && reader.integer(counts.cleanup);
}

bool readHeader(Reader& reader, IrFunctionId& owner, FunctionKind& kind, Counts& counts) noexcept
{
    std::uint32_t encodedKind = 0;
    std::uint32_t reserved = 0;
    if (!reader.integer(owner) || !reader.integer(encodedKind) || !readCounts(reader, counts) ||
        !reader.integer(reserved) || reserved != 0 || encodedKind > 2)
    {
        return false;
    }
    kind = static_cast<FunctionKind>(encodedKind);
    return true;
}
}

std::expected<ConcurrencyEncodingFootprint, Error>
concurrencyEncodingFootprint(std::span<const BytecodeFunction> functions, ConcurrencyEncodingLimits limits) noexcept
{
    if (functions.size() > limits.maximumEntries || functions.size() >= kInvalidIrFunctionId)
    {
        return std::unexpected(Error::ResourceLimit);
    }
    Budget budget{limits};
    bool any = false;
    for (const auto& function : functions)
    {
        if (!function.concurrency)
        {
            continue;
        }
        any = true;
        const auto& metadata = *function.concurrency;
        if (metadata.kind > FunctionKind::Generator)
        {
            return std::unexpected(Error::Malformed);
        }
        for (const auto count : {metadata.callees.size(),
                                 metadata.arguments.size(),
                                 metadata.suspensions.size(),
                                 metadata.liveRegisters.size(),
                                 metadata.cleanup.size()})
        {
            if (count > std::numeric_limits<std::uint32_t>::max())
            {
                return std::unexpected(Error::ResourceLimit);
            }
        }
        const Counts counts{static_cast<std::uint32_t>(metadata.callees.size()),
                            static_cast<std::uint32_t>(metadata.arguments.size()),
                            static_cast<std::uint32_t>(metadata.suspensions.size()),
                            static_cast<std::uint32_t>(metadata.liveRegisters.size()),
                            static_cast<std::uint32_t>(metadata.cleanup.size())};
        if (!budget.add(counts))
        {
            return std::unexpected(Error::ResourceLimit);
        }
        for (const auto& point : metadata.suspensions)
        {
            if (point.instruction >= std::numeric_limits<std::uint32_t>::max() ||
                point.resume >= std::numeric_limits<std::uint32_t>::max())
            {
                return std::unexpected(Error::Malformed);
            }
        }
    }
    return ConcurrencyEncodingFootprint{any ? budget.encoded : 0, budget.decoded, budget.totals};
}

std::expected<std::size_t, Error> concurrencyEncodedSize(std::span<const BytecodeFunction> functions,
                                                         ConcurrencyEncodingLimits limits) noexcept
{
    const auto measured = concurrencyEncodingFootprint(functions, limits);
    if (!measured)
    {
        return std::unexpected(measured.error());
    }
    return static_cast<std::size_t>(measured->encodedBytes);
}

std::expected<runtime::ResourceVector<std::byte>, Error> encodeConcurrency(std::span<const BytecodeFunction> functions,
                                                                           ConcurrencyEncodingLimits limits) noexcept
{
    if (!limits.resource)
    {
        return std::unexpected(Error::Malformed);
    }
    const auto size = concurrencyEncodedSize(functions, limits);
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
        std::uint32_t count = 0;
        for (const auto& function : functions)
        {
            count += function.concurrency != nullptr;
        }
        integer(bytes, magic);
        integer(bytes, count);
        integer(bytes, 0);
        integer(bytes, 0);
        for (IrFunctionId owner = 0; owner < functions.size(); ++owner)
        {
            if (!functions[owner].concurrency)
            {
                continue;
            }
            const auto& metadata = *functions[owner].concurrency;
            integer(bytes, owner);
            integer(bytes, static_cast<std::uint32_t>(metadata.kind));
            integer(bytes, static_cast<std::uint32_t>(metadata.callees.size()));
            integer(bytes, static_cast<std::uint32_t>(metadata.arguments.size()));
            integer(bytes, static_cast<std::uint32_t>(metadata.suspensions.size()));
            integer(bytes, static_cast<std::uint32_t>(metadata.liveRegisters.size()));
            integer(bytes, static_cast<std::uint32_t>(metadata.cleanup.size()));
            integer(bytes, 0);
            for (const auto callee : metadata.callees)
            {
                integer(bytes, callee);
            }
            for (const auto argument : metadata.arguments)
            {
                integer(bytes, argument);
            }
            for (const auto& point : metadata.suspensions)
            {
                integer(bytes, static_cast<std::uint32_t>(point.instruction));
                integer(bytes, static_cast<std::uint32_t>(point.resume));
                integer(bytes, point.liveOffset);
                integer(bytes, point.liveCount);
                integer(bytes, point.cleanupOffset);
                integer(bytes, point.cleanupCount);
            }
            for (const auto reg : metadata.liveRegisters)
            {
                integer(bytes, reg);
            }
            for (const auto operation : metadata.cleanup)
            {
                integer(bytes, operation);
            }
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

std::expected<void, Error> decodeConcurrency(std::span<const std::byte> bytes,
                                             std::span<BytecodeFunction> functions,
                                             ConcurrencyEncodingLimits limits) noexcept
{
    if (!limits.resource)
    {
        return std::unexpected(Error::Malformed);
    }
    if (bytes.size() > limits.maximumBytes || functions.size() > limits.maximumEntries ||
        functions.size() >= kInvalidIrFunctionId)
    {
        return std::unexpected(Error::ResourceLimit);
    }
    for (const auto& function : functions)
    {
        if (function.concurrency)
        {
            return std::unexpected(Error::Malformed);
        }
    }
    Reader reader{bytes};
    std::uint32_t tag = 0;
    std::uint32_t count = 0;
    std::uint32_t flags = 0;
    std::uint32_t reserved = 0;
    if (!reader.integer(tag) || !reader.integer(count) || !reader.integer(flags) || !reader.integer(reserved))
    {
        return std::unexpected(Error::Malformed);
    }
    if (tag != magic)
    {
        return std::unexpected(Error::Unsupported);
    }
    if (!count || count > functions.size() || flags || reserved || count > reader.remaining() / recordBytes)
    {
        return std::unexpected(Error::Malformed);
    }
    // Preflight every record before allocating descriptors. A truncated or
    // oversized late record cannot consume memory for earlier records first.
    Reader preflight = reader;
    Budget budget{limits};
    IrFunctionId previous = kInvalidIrFunctionId;
    for (std::uint32_t index = 0; index < count; ++index)
    {
        IrFunctionId owner = 0;
        FunctionKind kind{};
        Counts counts;
        if (!readHeader(preflight, owner, kind, counts) || owner >= functions.size() ||
            (index != 0 && owner <= previous))
        {
            return std::unexpected(Error::Malformed);
        }
        previous = owner;
        if (!budget.add(counts))
        {
            return std::unexpected(Error::ResourceLimit);
        }
        if (!preflight.skip(counts.bytes()))
        {
            return std::unexpected(Error::Malformed);
        }
    }
    if (preflight.remaining() != 0)
    {
        return std::unexpected(Error::Malformed);
    }
    try
    {
        runtime::ResourceVector<Pending> pending{runtime::ResourceAllocator<Pending>(limits.resource)};
        pending.reserve(count);
        for (std::uint32_t index = 0; index < count; ++index)
        {
            IrFunctionId owner = 0;
            FunctionKind kind{};
            Counts counts;
            if (!readHeader(reader, owner, kind, counts))
            {
                return std::unexpected(Error::Malformed);
            }
            auto metadata = std::allocate_shared<BytecodeConcurrency>(
                std::pmr::polymorphic_allocator<BytecodeConcurrency>(limits.resource), limits.resource);
            metadata->kind = kind;
            metadata->callees.resize(counts.operations);
            metadata->arguments.resize(counts.arguments);
            metadata->suspensions.resize(counts.suspensions);
            metadata->liveRegisters.resize(counts.live);
            metadata->cleanup.resize(counts.cleanup);
            for (auto& value : metadata->callees)
            {
                if (!reader.integer(value))
                {
                    return std::unexpected(Error::Malformed);
                }
            }
            for (auto& value : metadata->arguments)
            {
                if (!reader.integer(value))
                {
                    return std::unexpected(Error::Malformed);
                }
            }
            for (auto& point : metadata->suspensions)
            {
                std::uint32_t instruction = 0;
                std::uint32_t resume = 0;
                if (!reader.integer(instruction) || !reader.integer(resume) || !reader.integer(point.liveOffset) ||
                    !reader.integer(point.liveCount) || !reader.integer(point.cleanupOffset) ||
                    !reader.integer(point.cleanupCount) || instruction == std::numeric_limits<std::uint32_t>::max() ||
                    resume == std::numeric_limits<std::uint32_t>::max())
                {
                    return std::unexpected(Error::Malformed);
                }
                point.instruction = instruction;
                point.resume = resume;
            }
            for (auto& value : metadata->liveRegisters)
            {
                if (!reader.integer(value))
                {
                    return std::unexpected(Error::Malformed);
                }
            }
            for (auto& value : metadata->cleanup)
            {
                if (!reader.integer(value))
                {
                    return std::unexpected(Error::Malformed);
                }
            }
            pending.emplace_back(owner, std::move(metadata));
        }
        for (auto& record : pending)
        {
            functions[record.owner].concurrency = std::move(record.value);
        }
        return {};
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
