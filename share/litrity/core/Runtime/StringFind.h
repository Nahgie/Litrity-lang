#pragma once

#include "Runtime/StringSearch.h"

#include <cstdint>
#include <optional>

namespace litrity::runtime
{
// Valid UTF-8 exact matches begin/end at scalar boundaries. Counting leading
// bytes in the matched prefix converts the offset without Unicode tables or
// an index cache. A second bounded linear pass preserves the O(n+m) contract.
[[nodiscard]] inline std::optional<std::uint64_t>
findString(std::string_view text,
           std::string_view pattern,
           bool codepoints,
           bool last,
           std::pmr::memory_resource* resource = std::pmr::get_default_resource())
{
    const auto offset = BytePattern::findOnce(text, pattern, last, resource);
    if (offset == std::string_view::npos)
    {
        return std::nullopt;
    }
    if (!codepoints)
    {
        return static_cast<std::uint64_t>(offset);
    }
    std::uint64_t scalars = 0;
    for (std::size_t index = 0; index < offset; ++index)
    {
        scalars += (static_cast<std::uint8_t>(text[index]) & 0xc0U) != 0x80U;
    }
    return scalars;
}
}
