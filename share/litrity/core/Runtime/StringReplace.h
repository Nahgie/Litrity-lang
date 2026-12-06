#pragma once

#include "Runtime/StringSearch.h"

#include <algorithm>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace litrity::runtime
{
enum class StringReplaceError : std::uint8_t
{
    EmptyPattern
};

// The caller supplies disjoint final storage for text.size() bytes and a known match.
inline void
copyReplacingByte(char* output, std::string_view text, std::size_t first, char from, char to, bool firstOnly) noexcept
{
    if (firstOnly)
    {
        std::copy_n(text.data(), text.size(), output);
        output[first] = to;
        return;
    }
    std::copy_n(text.data(), first, output);
    std::replace_copy(text.data() + first, text.data() + text.size(), output + first, from, to);
}

// A disengaged optional lets an immutable owner keep its original storage.
template <class Allocator = std::allocator<char>>
[[nodiscard]] std::expected<std::optional<std::basic_string<char, std::char_traits<char>, Allocator>>,
                            StringReplaceError>
replaceIfChanged(std::string_view text,
                 std::string_view pattern,
                 std::string_view replacement,
                 bool firstOnly,
                 Allocator allocator = {},
                 std::pmr::memory_resource* scratch = std::pmr::get_default_resource())
{
    using String = std::basic_string<char, std::char_traits<char>, Allocator>;
    if (pattern.empty())
    {
        return std::unexpected(StringReplaceError::EmptyPattern);
    }
    if (pattern.size() > text.size() || pattern == replacement)
    {
        return std::nullopt;
    }
    if (pattern.size() == 1 && replacement.size() == 1)
    {
        const auto from = pattern.front();
        const auto to = replacement.front();
        const auto first = text.find(from);
        if (first == std::string_view::npos)
        {
            return std::nullopt;
        }
        String result(0, char{}, allocator);
        result.resize_and_overwrite(text.size(),
                                    [=](char* output, std::size_t) noexcept
                                    {
                                        copyReplacingByte(output, text, first, from, to, firstOnly);
                                        return text.size();
                                    });
        return result;
    }
    const BytePattern prepared(pattern, scratch);
    const auto first = prepared.find(text);
    if (first == std::string_view::npos)
    {
        return std::nullopt;
    }
    // Even empty storage can need allocator-backed bookkeeping in checked STL builds.
    String result(0, char{}, allocator);
    std::size_t length = text.size();
    if (replacement.size() >= pattern.size() && length > result.max_size())
    {
        throw std::length_error("replacement exceeds string storage limit");
    }
    if (replacement.size() != pattern.size())
    {
        for (auto match = first; match != std::string_view::npos; match = prepared.find(text, match + pattern.size()))
        {
            if (replacement.size() > pattern.size())
            {
                const auto growth = replacement.size() - pattern.size();
                if (growth > result.max_size() - length)
                {
                    throw std::length_error("replacement exceeds string storage limit");
                }
                length += growth;
            }
            else
            {
                length -= pattern.size() - replacement.size();
            }
            if (firstOnly)
            {
                break;
            }
        }
    }
    result.reserve(length);
    std::size_t cursor = 0;
    for (auto match = first; match != std::string_view::npos; match = prepared.find(text, cursor))
    {
        result.append(text.substr(cursor, match - cursor));
        result.append(replacement);
        cursor = match + pattern.size();
        if (firstOnly)
        {
            break;
        }
    }
    result.append(text.substr(cursor));
    return result;
}

template <class Allocator = std::allocator<char>>
[[nodiscard]] std::expected<std::basic_string<char, std::char_traits<char>, Allocator>, StringReplaceError>
replaceExact(std::string_view text,
             std::string_view pattern,
             std::string_view replacement,
             bool firstOnly,
             Allocator allocator = {},
             std::pmr::memory_resource* scratch = std::pmr::get_default_resource())
{
    auto result = replaceIfChanged(text, pattern, replacement, firstOnly, allocator, scratch);
    if (!result)
    {
        return std::unexpected(result.error());
    }
    if (*result)
    {
        return std::move(**result);
    }
    return std::basic_string<char, std::char_traits<char>, Allocator>(text, allocator);
}
}
