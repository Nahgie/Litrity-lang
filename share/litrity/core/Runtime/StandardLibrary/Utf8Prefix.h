#pragma once

#include "Runtime/StandardLibrary/Text.h"

#include <expected>

namespace litrity::runtime::stdlib
{
enum class Utf8Status : std::uint32_t
{
    Complete,
    Incomplete,
    Invalid
};

struct Utf8PrefixPlan
{
    Utf8Status status = Utf8Status::Invalid;
    std::size_t consumed = 0;
};

// The reader addresses the original array. No suffix is retained, and consumed
// is relative to fromByte. Validate the entire candidate before preparing either
// output, including the restricted second byte of an incomplete scalar.
template <class Read, class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<Utf8PrefixPlan, ParseError>
planUtf8Prefix(std::size_t count, std::uint64_t fromByte, bool final, Read read, Checkpoint checkpoint = {})
{
    if (fromByte > count)
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    const auto start = static_cast<std::size_t>(fromByte);
    std::size_t position = start;
    std::size_t charged = start;
    while (position < count)
    {
        if (position >= charged)
        {
            const auto amount = std::min(text_detail::kWorkChunk, count - charged);
            checkpoint(static_cast<std::uint64_t>(amount));
            charged += amount;
        }
        const auto first = static_cast<std::uint8_t>(read(position));
        if (first <= 0x7FU)
        {
            ++position;
            continue;
        }
        if (first < 0xC2U || first > 0xF4U)
        {
            return Utf8PrefixPlan{};
        }
        const std::size_t width = first < 0xE0U ? 2 : first < 0xF0U ? 3 : 4;
        const auto available = std::min(width, count - position);
        if (available > 1)
        {
            const auto second = static_cast<std::uint8_t>(read(position + 1));
            // The second byte determines the shortest encoding, surrogate and Unicode upper bounds.
            if ((second & 0xC0U) != 0x80U || (first == 0xE0U && second < 0xA0U) ||
                (first == 0xEDU && second >= 0xA0U) || (first == 0xF0U && second < 0x90U) ||
                (first == 0xF4U && second >= 0x90U))
            {
                return Utf8PrefixPlan{};
            }
        }
        for (std::size_t index = 2; index < available; ++index)
        {
            if ((static_cast<std::uint8_t>(read(position + index)) & 0xC0U) != 0x80U)
            {
                return Utf8PrefixPlan{};
            }
        }
        if (available != width)
        {
            return final ? Utf8PrefixPlan{} : Utf8PrefixPlan{Utf8Status::Incomplete, position - start};
        }
        position += width;
    }
    return Utf8PrefixPlan{Utf8Status::Complete, position - start};
}

template <class Read, class Checkpoint = UnmeteredWork>
void utf8PrefixTo(std::span<char> destination, std::size_t fromByte, Read read, Checkpoint checkpoint = {})
{
    decodeUtf8BytesTo(
        destination,
        [&](std::size_t index)
        {
            return read(fromByte + index);
        },
        checkpoint);
}
} // namespace litrity::runtime::stdlib
