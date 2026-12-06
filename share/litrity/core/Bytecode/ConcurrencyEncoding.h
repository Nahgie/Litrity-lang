#pragma once

#include "Bytecode/Bytecode.h"

#include <expected>
#include <array>
#include <span>
#include <cstdint>

namespace litrity::detail
{
struct ConcurrencyEncodingLimits
{
    std::uint64_t maximumBytes = 256ULL * 1024 * 1024;
    std::uint64_t maximumDecodedBytes = 256ULL * 1024 * 1024;
    std::uint32_t maximumEntries = std::uint32_t{16} * 1024 * 1024;
    std::pmr::memory_resource* resource = std::pmr::get_default_resource();
};
enum class ConcurrencyEncodingError : std::uint8_t
{
    Malformed,
    Unsupported,
    ResourceLimit,
    OutOfMemory,
    InternalFailure
};

struct ConcurrencyEncodingFootprint
{
    std::uint64_t encodedBytes = 0;
    std::uint64_t decodedBytes = 0;
    std::array<std::uint64_t, 5> entries{};
};

// Allocation-free preflight, also used to charge combined link units before
// copying their immutable descriptors. Zero encoded bytes means no section.
[[nodiscard]] std::expected<ConcurrencyEncodingFootprint, ConcurrencyEncodingError>
concurrencyEncodingFootprint(std::span<const BytecodeFunction> functions,
                             ConcurrencyEncodingLimits limits = {}) noexcept;

// Structural transport only. Instructions, types, liveness, borrowing and
// ownership must still be verified after attaching the decoded metadata.
// No metadata means no section; an encoded empty section is noncanonical.
[[nodiscard]] std::expected<std::size_t, ConcurrencyEncodingError>
concurrencyEncodedSize(std::span<const BytecodeFunction> functions, ConcurrencyEncodingLimits limits = {}) noexcept;
[[nodiscard]] std::expected<runtime::ResourceVector<std::byte>, ConcurrencyEncodingError>
encodeConcurrency(std::span<const BytecodeFunction> functions, ConcurrencyEncodingLimits limits = {}) noexcept;
// A failed decode leaves every supplied function unchanged. Successful records
// publish immutable descriptors only after the entire section is consumed.
[[nodiscard]] std::expected<void, ConcurrencyEncodingError>
decodeConcurrency(std::span<const std::byte> bytes,
                  std::span<BytecodeFunction> functions,
                  ConcurrencyEncodingLimits limits = {}) noexcept;
}
