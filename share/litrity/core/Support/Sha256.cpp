#include "Support/Sha256.h"

#include <cstdint>
#include <algorithm>
#include <bit>
#include <cstring>

namespace litrity
{
namespace
{
constexpr std::size_t kBulkBlocks = 4;
constexpr std::size_t kBulkBytes = kBulkBlocks * 64;
constexpr std::size_t kLargeBulkBlocks = 16;
constexpr std::size_t kLargeBulkBytes = kLargeBulkBlocks * 64;

constexpr std::array<std::uint32_t, 64> kSha256RoundConstants = {
    0x428A2F98U,
    0x71374491U,
    0xB5C0FBCFU,
    0xE9B5DBA5U,
    0x3956C25BU,
    0x59F111F1U,
    0x923F82A4U,
    0xAB1C5ED5U,
    0xD807AA98U,
    0x12835B01U,
    0x243185BEU,
    0x550C7DC3U,
    0x72BE5D74U,
    0x80DEB1FEU,
    0x9BDC06A7U,
    0xC19BF174U,
    0xE49B69C1U,
    0xEFBE4786U,
    0x0FC19DC6U,
    0x240CA1CCU,
    0x2DE92C6FU,
    0x4A7484AAU,
    0x5CB0A9DCU,
    0x76F988DAU,
    0x983E5152U,
    0xA831C66DU,
    0xB00327C8U,
    0xBF597FC7U,
    0xC6E00BF3U,
    0xD5A79147U,
    0x06CA6351U,
    0x14292967U,
    0x27B70A85U,
    0x2E1B2138U,
    0x4D2C6DFCU,
    0x53380D13U,
    0x650A7354U,
    0x766A0ABBU,
    0x81C2C92EU,
    0x92722C85U,
    0xA2BFE8A1U,
    0xA81A664BU,
    0xC24B8B70U,
    0xC76C51A3U,
    0xD192E819U,
    0xD6990624U,
    0xF40E3585U,
    0x106AA070U,
    0x19A4C116U,
    0x1E376C08U,
    0x2748774CU,
    0x34B0BCB5U,
    0x391C0CB3U,
    0x4ED8AA4AU,
    0x5B9CCA4FU,
    0x682E6FF3U,
    0x748F82EEU,
    0x78A5636FU,
    0x84C87814U,
    0x8CC70208U,
    0x90BEFFFAU,
    0xA4506CEBU,
    0xBEF9A3F7U,
    0xC67178F2U,
};

constexpr void sha256Round(std::uint32_t a,
                           std::uint32_t b,
                           std::uint32_t c,
                           std::uint32_t& d,
                           std::uint32_t e,
                           std::uint32_t f,
                           std::uint32_t g,
                           std::uint32_t& h,
                           std::uint32_t word,
                           std::uint32_t constant) noexcept
{
    const std::uint32_t sum1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
    const std::uint32_t choice = (e & f) ^ ((~e) & g);
    // A uint32_t may promote to a wider signed int. Start each modular sum
    // unsigned so its low 32 bits remain defined on those targets as well.
    const std::uint32_t temporary1 = 0U + h + sum1 + choice + constant + word;
    const std::uint32_t sum0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
    const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
    d += 0U + temporary1;
    h = 0U + temporary1 + sum0 + majority;
}

template <std::size_t blockCount>
void compressSchedule(std::array<std::uint32_t, 8>& state,
                      const std::array<std::array<std::uint32_t, blockCount>, 64>& words,
                      std::size_t lane) noexcept
{
    std::uint32_t a = state[0];
    std::uint32_t b = state[1];
    std::uint32_t c = state[2];
    std::uint32_t d = state[3];
    std::uint32_t e = state[4];
    std::uint32_t f = state[5];
    std::uint32_t g = state[6];
    std::uint32_t h = state[7];

    // Eight rotations restore the register names; pass the permutation instead
    // of moving all eight words on each round. Keep code growth bounded.
    for (std::size_t index = 0; index < words.size(); index += 8)
    {
        sha256Round(a, b, c, d, e, f, g, h, words[index][lane], kSha256RoundConstants[index]);
        sha256Round(h, a, b, c, d, e, f, g, words[index + 1][lane], kSha256RoundConstants[index + 1]);
        sha256Round(g, h, a, b, c, d, e, f, words[index + 2][lane], kSha256RoundConstants[index + 2]);
        sha256Round(f, g, h, a, b, c, d, e, words[index + 3][lane], kSha256RoundConstants[index + 3]);
        sha256Round(e, f, g, h, a, b, c, d, words[index + 4][lane], kSha256RoundConstants[index + 4]);
        sha256Round(d, e, f, g, h, a, b, c, words[index + 5][lane], kSha256RoundConstants[index + 5]);
        sha256Round(c, d, e, f, g, h, a, b, words[index + 6][lane], kSha256RoundConstants[index + 6]);
        sha256Round(b, c, d, e, f, g, h, a, words[index + 7][lane], kSha256RoundConstants[index + 7]);
    }

    state[0] += 0U + a;
    state[1] += 0U + b;
    state[2] += 0U + c;
    state[3] += 0U + d;
    state[4] += 0U + e;
    state[5] += 0U + f;
    state[6] += 0U + g;
    state[7] += 0U + h;
}

template <std::size_t blockCount>
void processBlocks(std::array<std::uint32_t, 8>& state, std::span<const std::byte, blockCount * 64> bytes) noexcept
{
    // Message schedules depend only on input bytes. Keep the same word of adjacent blocks
    // contiguous for independent expansion, then update the chaining state in block order.
    std::array<std::array<std::uint32_t, blockCount>, 64> words;
    for (std::size_t index = 0; index < 16; ++index)
    {
        for (std::size_t lane = 0; lane < blockCount; ++lane)
        {
            const std::size_t offset = lane * 64U + index * 4U;
            if constexpr (std::endian::native == std::endian::little || std::endian::native == std::endian::big)
            {
                // memcpy accepts unaligned byte input without aliasing typed storage.
                std::memcpy(&words[index][lane], bytes.data() + offset, sizeof(words[index][lane]));
                if constexpr (std::endian::native == std::endian::little)
                {
                    words[index][lane] = std::byteswap(words[index][lane]);
                }
            }
            else
            {
                words[index][lane] = (std::to_integer<std::uint32_t>(bytes[offset]) << 24U) |
                                     (std::to_integer<std::uint32_t>(bytes[offset + 1U]) << 16U) |
                                     (std::to_integer<std::uint32_t>(bytes[offset + 2U]) << 8U) |
                                     std::to_integer<std::uint32_t>(bytes[offset + 3U]);
            }
        }
    }

    for (std::size_t index = 16; index < words.size(); ++index)
    {
        for (std::size_t lane = 0; lane < blockCount; ++lane)
        {
            const std::uint32_t before15 = words[index - 15U][lane];
            const std::uint32_t before2 = words[index - 2U][lane];
            const std::uint32_t sigma0 = std::rotr(before15, 7) ^ std::rotr(before15, 18) ^ (before15 >> 3U);
            const std::uint32_t sigma1 = std::rotr(before2, 17) ^ std::rotr(before2, 19) ^ (before2 >> 10U);
            words[index][lane] = 0U + words[index - 16U][lane] + sigma0 + words[index - 7U][lane] + sigma1;
        }
    }

    for (std::size_t lane = 0; lane < blockCount; ++lane)
    {
        compressSchedule(state, words, lane);
    }
}
}

void Sha256::appendBulkBlocks(std::span<const std::byte> bytes) noexcept
{
    // Amortize message schedule expansion on long inputs. The four-block
    // loop also handles short appends and the remainder of a larger span.
    while (bytes.size() >= kLargeBulkBytes)
    {
        processBlocks<kLargeBulkBlocks>(state_, bytes.first<kLargeBulkBytes>());
        bytes = bytes.subspan(kLargeBulkBytes);
    }
    while (bytes.size() >= kBulkBytes)
    {
        processBlocks<kBulkBlocks>(state_, bytes.first<kBulkBytes>());
        bytes = bytes.subspan(kBulkBytes);
    }
}

void Sha256::append(std::span<const std::byte> bytes) noexcept
{
    bytes_ += 0U + static_cast<std::uint64_t>(bytes.size());

    if (bytes.size() == 1)
    {
        pending_[pendingBytes_++] = bytes.front();
        if (pendingBytes_ == pending_.size())
        {
            processBlocks<1>(state_, pending_);
            pendingBytes_ = 0;
        }
        return;
    }

    if (pendingBytes_ != 0)
    {
        const auto count = std::min<std::size_t>(bytes.size(), pending_.size() - pendingBytes_);
        if (count != 0)
        {
            std::copy_n(bytes.data(), count, pending_.data() + pendingBytes_);
        }
        pendingBytes_ += count;
        bytes = bytes.subspan(count);
        if (pendingBytes_ != pending_.size())
        {
            return;
        }
        processBlocks<1>(state_, pending_);
        pendingBytes_ = 0;
    }

    if (bytes.size() >= kBulkBytes)
    {
        const auto bulkBytes = bytes.size() - bytes.size() % kBulkBytes;
        appendBulkBlocks(bytes.first(bulkBytes));
        bytes = bytes.subspan(bulkBytes);
    }
    while (bytes.size() >= pending_.size())
    {
        processBlocks<1>(state_, bytes.first<64>());
        bytes = bytes.subspan(64);
    }

    if (!bytes.empty())
    {
        std::copy(bytes.begin(), bytes.end(), pending_.begin());
        pendingBytes_ = bytes.size();
    }
}

std::array<char, 64> Sha256::finish() const noexcept
{
    auto state = state_;
    std::array<std::byte, 128> tail{};
    std::copy_n(pending_.begin(), pendingBytes_, tail.begin());
    tail[pendingBytes_] = std::byte{0x80};
    const std::size_t blockCount = pendingBytes_ < 56 ? 1 : 2;
    const std::uint64_t bitLength = bytes_ * 8U;

    for (std::size_t index = 0; index < 8; ++index)
    {
        tail[blockCount * 64 - 1 - index] = static_cast<std::byte>(bitLength >> (index * 8U));
    }
    for (std::size_t index = 0; index < blockCount; ++index)
    {
        processBlocks<1>(state, std::span<const std::byte, 64>(tail.data() + index * 64, 64));
    }

    constexpr char kHexDigits[] = "0123456789abcdef";
    std::array<char, 64> result{};
    std::size_t output = 0;
    for (const std::uint32_t word : state)
    {
        for (std::int32_t shift = 28; shift >= 0; shift -= 4)
        {
            result[output++] = kHexDigits[(word >> shift) & 0x0FU];
        }
    }
    return result;
}

std::string sha256Hex(std::span<const std::byte> bytes)
{
    Sha256 hash;
    hash.append(bytes);
    const auto digest = hash.finish();
    return std::string(digest.data(), digest.size());
}
}
