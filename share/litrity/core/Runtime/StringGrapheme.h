#pragma once

#include "Runtime/StringSearch.h"
#include "Runtime/UnicodeCore.h"
#include "Runtime/UnicodeGrapheme.h"

#include <cstdint>
#include <expected>
#include <limits>
#include <optional>

namespace litrity::runtime
{
enum class GraphemeError : std::uint8_t
{
    InvalidUtf8,
    Overflow,
    Bounds
};

// Optional-component helpers. Never include this table-bearing header in the
// base VM/runtime. No persistent index or normalization is performed.
class GraphemeCursor
{
public:
    explicit GraphemeCursor(std::string_view text) noexcept
        : text_(text)
    {
    }

    [[nodiscard]] bool advance() noexcept
    {
        if (offset == text_.size())
        {
            return false;
        }
        const auto next = unicode::grapheme::nextExtendedGraphemeBoundary(text_, offset);
        if (!next || *next <= offset || *next > text_.size())
        {
            return false;
        }
        offset = *next;
        ++index;
        return true;
    }

    [[nodiscard]] bool at(std::size_t target) noexcept
    {
        while (offset < target && advance())
        {
        }
        return offset == target;
    }

    std::size_t offset = 0;
    std::uint64_t index = 0;

private:
    std::string_view text_;
};

// Only immutable strings whose producers already validated UTF-8 may select
// false. The default retains validation for foreign/untrusted callers.
template <bool ValidateUtf8 = true>
[[nodiscard]] inline std::expected<std::uint64_t, GraphemeError> graphemeLength(std::string_view text) noexcept
{
    if constexpr (ValidateUtf8)
    {
        if (!unicode::isValidUtf8(text))
        {
            return std::unexpected(GraphemeError::InvalidUtf8);
        }
    }
    GraphemeCursor cursor(text);
    while (cursor.advance())
    {
    }
    return cursor.index;
}

template <bool ValidateUtf8 = true>
[[nodiscard]] inline std::expected<std::string_view, GraphemeError>
graphemeRange(std::string_view text, std::uint64_t start, std::uint64_t count) noexcept
{
    if (count > std::numeric_limits<std::uint64_t>::max() - start)
    {
        return std::unexpected(GraphemeError::Overflow);
    }
    if constexpr (ValidateUtf8)
    {
        if (!unicode::isValidUtf8(text))
        {
            return std::unexpected(GraphemeError::InvalidUtf8);
        }
    }
    const auto end = start + count;
    if (end > text.size())
    {
        return std::unexpected(GraphemeError::Bounds);
    }
    GraphemeCursor cursor(text);
    while (cursor.index < start)
    {
        if (!cursor.advance())
        {
            return std::unexpected(GraphemeError::Bounds);
        }
    }
    const auto begin = cursor.offset;
    while (cursor.index < end)
    {
        if (!cursor.advance())
        {
            return std::unexpected(GraphemeError::Bounds);
        }
    }
    return text.substr(begin, cursor.offset - begin);
}

// Exact matches must begin AND end at receiver cluster boundaries. Two
// monotonic cursors filter the ordered KMP matches in O(n+m), without an O(n)
// boundary bitmap and without rescanning prefixes for each candidate.
template <bool ValidateUtf8 = true>
[[nodiscard]] inline std::expected<std::optional<std::uint64_t>, GraphemeError>
findGrapheme(std::string_view text, std::string_view pattern, bool last, std::pmr::memory_resource* resource)
{
    if constexpr (ValidateUtf8)
    {
        if (!unicode::isValidUtf8(text) || !unicode::isValidUtf8(pattern))
        {
            return std::unexpected(GraphemeError::InvalidUtf8);
        }
    }
    if (pattern.empty())
    {
        if (!last)
        {
            return std::optional<std::uint64_t>{0};
        }
        const auto length = graphemeLength<false>(text);
        if (!length)
        {
            return std::unexpected(length.error());
        }
        return std::optional<std::uint64_t>{*length};
    }
    std::optional<std::uint64_t> result;
    if (pattern.size() > text.size())
    {
        return result;
    }
    GraphemeCursor begin(text), end(text);
    BytePattern(pattern, resource)
        .forEachMatch(text,
                      [&](std::size_t offset)
                      {
                          if (begin.at(offset) && end.at(offset + pattern.size()))
                          {
                              result = begin.index;
                              if (!last)
                              {
                                  return false;
                              }
                          }
                          return true;
                      });
    return result;
}
}
