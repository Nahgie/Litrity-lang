#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>

namespace litrity::runtime::detail
{

// Private runtime infrastructure. Bucket layout, load factor, and hash values
// are deliberately not part of the Litrity language, bytecode, or foreign-call
// ABI contracts.
enum class MapIndexErrorKind : std::uint8_t
{
    ResourceLimitExceeded = 1,
    OutOfMemory = 2,
    InternalFailure = 3,
};

struct MapIndexError
{
    MapIndexErrorKind kind = MapIndexErrorKind::InternalFailure;
};

inline constexpr std::size_t kInvalidMapEntryIndex = std::numeric_limits<std::size_t>::max();

// Shared, byte-defined map hash primitives. Callers own key canonicalization;
// these helpers merely keep VM and Native hashing independent of host byte
// order, addresses, and standard-library hash implementations.
inline constexpr std::uint64_t kMapHashOffset = 14695981039346656037ULL;
inline constexpr std::uint64_t kMapHashPrime = 1099511628211ULL;

[[nodiscard]] inline constexpr std::uint64_t appendMapHashByte(std::uint64_t hash, std::uint8_t value) noexcept
{
    return (hash ^ value) * kMapHashPrime;
}

template <std::uint32_t ByteCount>
[[nodiscard]] inline constexpr std::uint64_t appendMapHashLittleEndian(std::uint64_t hash, std::uint64_t value) noexcept
{
    static_assert(ByteCount <= sizeof(value));
    for (std::uint32_t byte = 0; byte < ByteCount; ++byte)
    {
        hash = appendMapHashByte(hash, static_cast<std::uint8_t>(value >> (byte * 8U)));
    }
    return hash;
}

[[nodiscard]] inline constexpr std::uint64_t finalizeMapHash(std::uint64_t hash) noexcept
{
    // Fixed SplitMix64 finalization prevents weak low bits from becoming
    // systematic power-of-two bucket clustering.
    hash ^= hash >> 30U;
    hash *= 0xBF58476D1CE4E5B9ULL;
    hash ^= hash >> 27U;
    hash *= 0x94D049BB133111EBULL;
    return hash ^ (hash >> 31U);
}

struct MapIndexLimits
{
    std::size_t maximumEntryCount = kInvalidMapEntryIndex;
    std::size_t maximumBucketCount = std::numeric_limits<std::size_t>::max();
};

struct MapIndexFindResult
{
    std::size_t entryIndex = kInvalidMapEntryIndex;
    bool found = false;
};

struct MapIndexInsertResult
{
    std::size_t entryIndex = kInvalidMapEntryIndex;
    bool inserted = false;
};

struct MapIndexEraseResult
{
    std::size_t removedEntryIndex = kInvalidMapEntryIndex;
    std::size_t movedEntryFromIndex = kInvalidMapEntryIndex;
};

template <typename Result> using MapIndexResult = std::expected<Result, MapIndexError>;

} // namespace litrity::runtime::detail
