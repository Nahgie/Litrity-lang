#pragma once

#include "Runtime/UnicodeCore.h"

namespace litrity::runtime
{
struct CodepointStep
{
    std::uint64_t next = 0;
    std::uint32_t scalar = 0;
    // Private cursor protocol: -1 invalid cursor/input, 0 end, 1 scalar.
    std::int32_t status = -1;
};

// A byte cursor avoids rescanning an immutable view from its beginning.
// Each successful step examines at most four bytes and allocates nothing.
[[nodiscard]] inline CodepointStep advanceCodepoint(std::string_view text, std::uint64_t cursor) noexcept
{
    if (cursor > text.size())
    {
        return {.next = cursor};
    }
    if (cursor == text.size())
    {
        return {.next = cursor, .status = 0};
    }
    const auto decoded = unicode::decodeUtf8(text, static_cast<std::size_t>(cursor));
    if (!decoded)
    {
        return {.next = cursor};
    }
    // decodeUtf8 has already bounded width against size - cursor.
    return {.next = cursor + decoded->width, .scalar = decoded->scalar, .status = 1};
}
}
