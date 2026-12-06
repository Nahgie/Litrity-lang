#pragma once

#include "Runtime/UnicodeWhitespace.generated.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace litrity::unicode
{

static_assert(generated::kWhiteSpaceRanges.size() == 11);
static_assert(generated::kWhiteSpaceCodePointCount == 25);

struct DecodedUtf8
{
    std::uint32_t scalar = 0;
    std::size_t width = 0;
};

[[nodiscard]] inline constexpr bool isScalar(std::uint64_t value) noexcept
{
    return value <= 0x10FFFFU && (value < 0xD800U || value > 0xDFFFU);
}

[[nodiscard]] inline std::optional<DecodedUtf8> decodeUtf8(std::string_view text, std::size_t offset) noexcept
{
    if (offset >= text.size())
    {
        return std::nullopt;
    }

    const auto first = static_cast<std::uint8_t>(text[offset]);
    if (first <= 0x7FU)
    {
        return DecodedUtf8{first, 1};
    }

    std::size_t width = 0;
    std::uint32_t scalar = 0;
    std::uint32_t minimum = 0;
    if ((first & 0xE0U) == 0xC0U)
    {
        width = 2;
        scalar = first & 0x1FU;
        minimum = 0x80U;
    }
    else if ((first & 0xF0U) == 0xE0U)
    {
        width = 3;
        scalar = first & 0x0FU;
        minimum = 0x800U;
    }
    else if ((first & 0xF8U) == 0xF0U)
    {
        width = 4;
        scalar = first & 0x07U;
        minimum = 0x10000U;
    }
    else
    {
        return std::nullopt;
    }

    if (width > text.size() - offset)
    {
        return std::nullopt;
    }
    for (std::size_t index = 1; index < width; ++index)
    {
        const auto continuation = static_cast<std::uint8_t>(text[offset + index]);
        if ((continuation & 0xC0U) != 0x80U)
        {
            return std::nullopt;
        }
        scalar = (scalar << 6U) | (continuation & 0x3FU);
    }

    if (scalar < minimum || !isScalar(scalar))
    {
        return std::nullopt;
    }
    return DecodedUtf8{scalar, width};
}

// In validated UTF-8 only continuation bytes (80..BF, signed -128..-65)
// do not start a scalar. Each partial count fits in one byte. Two 192-byte
// reductions cover the same extent as three 128-byte reductions and leave the
// same scalar tail. Shorter inputs keep the original 128-byte reduction.
[[nodiscard]] inline std::uint64_t countUtf8Scalars(std::string_view text) noexcept
{
    std::uint64_t count = 0;
    const auto takeBlock = [&]<std::size_t Bytes>()
    {
        static_assert(Bytes <= 255);
        std::uint8_t block = 0;
        for (char byte : text.substr(0, Bytes))
        {
            block += static_cast<std::int8_t>(byte) >= -64;
        }
        count += block;
        text.remove_prefix(Bytes);
    };
    while (text.size() >= 384)
    {
        takeBlock.template operator()<192>();
        takeBlock.template operator()<192>();
    }
    while (text.size() >= 128)
    {
        takeBlock.template operator()<128>();
    }
    for (char byte : text)
    {
        count += static_cast<std::int8_t>(byte) >= -64;
    }
    return count;
}

// Each byte has the same mask, so byte order and alignment do not affect the result.
[[nodiscard]] inline std::size_t asciiPrefixLength(std::string_view text) noexcept
{
    constexpr std::uint64_t kHighBits = 0x8080808080808080ULL;
    std::size_t offset = 0;
    while (text.size() - offset >= sizeof(std::uint64_t))
    {
        std::uint64_t bytes;
        std::memcpy(&bytes, text.data() + offset, sizeof(bytes));
        if ((bytes & kHighBits) != 0)
        {
            break;
        }
        offset += sizeof(bytes);
    }
    while (offset < text.size() && static_cast<std::uint8_t>(text[offset]) < 0x80U)
    {
        ++offset;
    }
    return offset;
}

namespace detail
{
// Four bytes are available. Pack them in input order so F0 90 and F4 8F bound the first two bytes.
[[nodiscard]] inline bool isValidFourByteUtf8(const char* bytes) noexcept
{
    const auto byteAt = [bytes](std::size_t index)
    {
        return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index]));
    };
    const auto encoded = (byteAt(0) << 24U) | (byteAt(1) << 16U) | (byteAt(2) << 8U) | byteAt(3);
    return (encoded & 0x00C0C0C0U) == 0x00808080U && encoded >= 0xF0900000U && encoded < 0xF4900000U;
}

// The caller has checked for a three-byte lead and two available bytes after it.
[[nodiscard]] inline bool hasValidThreeByteTail(const char* data) noexcept
{
    const auto lead = static_cast<std::uint8_t>(data[0]);
    const auto second = static_cast<std::uint8_t>(data[1]);
    // Both continuation bytes use the same mask on either byte order.
    std::uint16_t tail;
    std::memcpy(&tail, data + 1, sizeof(tail));
    return (tail & 0xC0C0U) == 0x8080U && (lead != 0xE0U || second >= 0xA0U) && (lead != 0xEDU || second < 0xA0U);
}

// Validate the byte ranges directly. Callers that need the scalar use decodeUtf8.
[[nodiscard]] inline bool isValidUtf8Suffix(std::string_view text) noexcept
{
    if (text.size() >= 3 && text.size() <= 4 && (static_cast<std::uint8_t>(text.front()) & 0xF0U) == 0xE0U)
    {
        return hasValidThreeByteTail(text.data()) && (text.size() == 3 || static_cast<std::uint8_t>(text[3]) < 0x80U);
    }
    std::size_t offset = 0;
    while (offset < text.size())
    {
        const auto first = static_cast<std::uint8_t>(text[offset]);
        if (first < 0x80U)
        {
            ++offset;
            continue;
        }
        const auto remaining = text.size() - offset;
        // E0 needs a shortest-form lower bound. ED must stop before the surrogate range.
        if (first >= 0xE0U && first < 0xF0U)
        {
            if (remaining < 3 || !hasValidThreeByteTail(text.data() + offset))
            {
                return false;
            }
            offset += 3;
            continue;
        }
        if (first >= 0xC2U && first < 0xE0U)
        {
            if (remaining < 2 || (static_cast<std::uint8_t>(text[offset + 1]) & 0xC0U) != 0x80U)
            {
                return false;
            }
            offset += 2;
            continue;
        }
        if (remaining < 4 || !isValidFourByteUtf8(text.data() + offset))
        {
            return false;
        }
        offset += 4;
    }
    return true;
}
} // namespace detail

[[nodiscard]] inline bool isValidUtf8(std::string_view text) noexcept
{
    // A non-ASCII first byte already identifies the start of the suffix.
    if (!text.empty() && static_cast<std::uint8_t>(text.front()) >= 0x80U)
    {
        if (static_cast<std::uint8_t>(text.front()) >= 0xF0U)
        {
            if (text.size() < 4 || !detail::isValidFourByteUtf8(text.data()))
            {
                return false;
            }
            return text.size() == 4 || detail::isValidUtf8Suffix(text.substr(4));
        }
        return detail::isValidUtf8Suffix(text);
    }
    const auto offset = asciiPrefixLength(text);
    return offset >= text.size() || detail::isValidUtf8Suffix(text.substr(offset));
}

template <class WriteByte>
[[nodiscard]] inline bool emitUtf8Scalar(std::uint64_t scalarValue, WriteByte writeByte)
    noexcept(noexcept(writeByte(char{})))
{
    if (!isScalar(scalarValue))
    {
        return false;
    }
    const auto scalar = static_cast<std::uint32_t>(scalarValue);
    if (scalar <= 0x7FU)
    {
        writeByte(static_cast<char>(scalar));
    }
    else if (scalar <= 0x7FFU)
    {
        writeByte(static_cast<char>(0xC0U | (scalar >> 6U)));
        writeByte(static_cast<char>(0x80U | (scalar & 0x3FU)));
    }
    else if (scalar <= 0xFFFFU)
    {
        writeByte(static_cast<char>(0xE0U | (scalar >> 12U)));
        writeByte(static_cast<char>(0x80U | ((scalar >> 6U) & 0x3FU)));
        writeByte(static_cast<char>(0x80U | (scalar & 0x3FU)));
    }
    else
    {
        writeByte(static_cast<char>(0xF0U | (scalar >> 18U)));
        writeByte(static_cast<char>(0x80U | ((scalar >> 12U) & 0x3FU)));
        writeByte(static_cast<char>(0x80U | ((scalar >> 6U) & 0x3FU)));
        writeByte(static_cast<char>(0x80U | (scalar & 0x3FU)));
    }
    return true;
}

template <class Allocator>
[[nodiscard]] inline bool appendUtf8Scalar(std::basic_string<char, std::char_traits<char>, Allocator>& output,
                                           std::uint64_t scalarValue)
{
    return emitUtf8Scalar(scalarValue, [&](char byte) { output.push_back(byte); });
}

[[nodiscard]] inline bool isWhiteSpace(std::uint64_t scalar) noexcept
{
    if (scalar <= 0x20U)
    {
        return (scalar >= 0x09U && scalar <= 0x0DU) || scalar == 0x20U;
    }
    if (!isScalar(scalar))
    {
        return false;
    }

    std::size_t first = 0;
    std::size_t last = generated::kWhiteSpaceRanges.size();
    while (first < last)
    {
        const std::size_t middle = first + (last - first) / 2;
        const generated::CodePointRange range = generated::kWhiteSpaceRanges[middle];
        if (scalar < range.first)
        {
            last = middle;
        }
        else if (scalar > range.last)
        {
            first = middle + 1;
        }
        else
        {
            return true;
        }
    }
    return false;
}

} // namespace litrity::unicode
