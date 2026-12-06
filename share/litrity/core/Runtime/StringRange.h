#pragma once

#include "Runtime/StringCursor.h"

#include <cstdint>
#include <expected>
#include <limits>
#include <initializer_list>

namespace litrity::runtime
{
enum class StringRangeError : std::uint8_t
{
    Overflow,
    Bounds,
    Boundary
};

// The immutable input is already validated UTF-8. Byte ranges need only two
// constant-time boundary checks; codepoint ranges scan forward once. The
// returned view borrows input storage, leaving allocation/publication to callers.
[[nodiscard]] inline std::expected<std::string_view, StringRangeError>
stringRange(std::string_view text, std::uint64_t start, std::uint64_t count, bool codepoints) noexcept
{
    if (count > std::numeric_limits<std::uint64_t>::max() - start)
    {
        return std::unexpected(StringRangeError::Overflow);
    }
    const auto end = start + count;
    if (!codepoints)
    {
        if (end > text.size())
        {
            return std::unexpected(StringRangeError::Bounds);
        }
        const auto boundary = [&](std::uint64_t position)
        {
            return position == text.size() ||
                   (static_cast<std::uint8_t>(text[static_cast<std::size_t>(position)]) & 0xc0U) != 0x80U;
        };
        if (!boundary(start) || !boundary(end))
        {
            return std::unexpected(StringRangeError::Boundary);
        }
        return text.substr(static_cast<std::size_t>(start), static_cast<std::size_t>(count));
    }
    // A scalar consumes at least one byte, allowing oversized ranges to fail
    // before scanning and ensuring the loop cannot wrap its counter.
    if (end > text.size())
    {
        return std::unexpected(StringRangeError::Bounds);
    }
    std::size_t cursor = 0;
    std::size_t begin = 0;
    // Advance to the start, then across the selected range. Each byte is traversed once.
    for (auto scalars : {start, count})
    {
        begin = cursor;
        while (scalars != 0)
        {
            if (scalars > text.size() - cursor)
            {
                return std::unexpected(StringRangeError::Bounds);
            }
            if (static_cast<std::uint8_t>(text[cursor]) < 0x80U)
            {
                // ASCII runs have identical byte and scalar lengths. Stop at the requested boundary.
                const auto run = unicode::asciiPrefixLength(text.substr(cursor, static_cast<std::size_t>(scalars)));
                cursor += run;
                scalars -= run;
                continue;
            }
            const auto lead = static_cast<std::uint8_t>(text[cursor]);
            const auto remaining = text.size() - cursor;
            const char* bytes = text.data() + cursor;
            if (lead < 0xE0U)
            {
                if (lead < 0xC2U || remaining < 2 || (static_cast<std::uint8_t>(bytes[1]) & 0xC0U) != 0x80U)
                {
                    return std::unexpected(StringRangeError::Bounds);
                }
                cursor += 2;
            }
            else if (lead < 0xF0U)
            {
                if (remaining < 3 || !unicode::detail::hasValidThreeByteTail(bytes))
                {
                    return std::unexpected(StringRangeError::Bounds);
                }
                cursor += 3;
            }
            else
            {
                if (remaining < 4 || !unicode::detail::isValidFourByteUtf8(bytes))
                {
                    return std::unexpected(StringRangeError::Bounds);
                }
                cursor += 4;
            }
            --scalars;
        }
    }
    return text.substr(begin, cursor - begin);
}
}
