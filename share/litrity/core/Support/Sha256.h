#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace litrity
{
// Incremental byte hashing with fixed storage. finish() preserves the state so
// callers may inspect a prefix and continue appending without copying payloads.
class Sha256
{
public:
    void append(std::span<const std::byte> bytes) noexcept;
    [[nodiscard]] std::array<char, 64> finish() const noexcept;

private:
    void appendBulkBlocks(std::span<const std::byte> bytes) noexcept;

    std::array<std::uint32_t, 8> state_ = {
        0x6A09E667U, 0xBB67AE85U, 0x3C6EF372U, 0xA54FF53AU, 0x510E527FU, 0x9B05688CU, 0x1F83D9ABU, 0x5BE0CD19U};
    std::array<std::byte, 64> pending_{};
    std::uint64_t bytes_ = 0;
    std::size_t pendingBytes_ = 0;
};

[[nodiscard]] std::string sha256Hex(std::span<const std::byte> bytes);
}
