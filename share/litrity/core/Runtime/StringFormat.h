#pragma once

#include <cstdint>
#include <algorithm>
#include <cstddef>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace litrity::runtime
{
enum class FormatError : std::uint8_t
{
    Malformed,
    MissingBinding,
    ExtraBinding
};

struct FormatBinding
{
    std::size_t index;
    std::string_view value;
};

// LANGUAGE_SPEC 3.2/3.3: placeholder identifiers have the same reserved-word
// exclusions as source bindings. Kept local to this optional formatting helper;
// the runtime does not acquire a compiler/lexer dependency.
[[nodiscard]] inline bool reservedFormatIdentifier(std::string_view name) noexcept
{
    static constexpr std::string_view kReserved[] = {
        "_",
        "and",
        "bool",
        "break",
        "case",
        "char",
        "const",
        "continue",
        "default",
        "else",
        "elseif",
        "end",
        "entry",
        "enum",
        "f32",
        "f64",
        "false",
        "flags",
        "fn",
        "for",
        "foreach",
        "global",
        "goto",
        "i16",
        "i32",
        "i64",
        "i8",
        "if",
        "in",
        "include",
        "local",
        "map",
        "not",
        "null",
        "or",
        "ref",
        "return",
        "self",
        "static",
        "string",
        "struct",
        "switch",
        "true",
        "u16",
        "u32",
        "u64",
        "u8",
        "void",
        "while",
    };
    static_assert(std::is_sorted(std::begin(kReserved), std::end(kReserved)));
    return std::binary_search(std::begin(kReserved), std::end(kReserved), name);
}

// Shared ASCII placeholder grammar. Literal bytes (including UTF-8 and NUL)
// are opaque; replacement text is never interpreted as another template.
template <typename Literal, typename Placeholder>
[[nodiscard]] std::expected<void, FormatError>
scanFormat(std::string_view text, Literal&& literal, Placeholder&& placeholder)
{
    const auto start = [](char ch)
    {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_';
    };
    std::size_t cursor = 0;
    while (cursor < text.size())
    {
        const auto begin = cursor;
        while (cursor < text.size() && text[cursor] != '{' && text[cursor] != '}')
        {
            ++cursor;
        }
        if (cursor != begin)
        {
            literal(text.substr(begin, cursor - begin));
        }
        if (cursor == text.size())
        {
            break;
        }
        const char brace = text[cursor++];
        if (cursor < text.size() && text[cursor] == brace)
        {
            literal(text.substr(cursor++, 1));
            continue;
        }
        if (brace == '}' || cursor == text.size() || !start(text[cursor]))
        {
            return std::unexpected(FormatError::Malformed);
        }
        const auto name = cursor++;
        while (cursor < text.size() && (start(text[cursor]) || (text[cursor] >= '0' && text[cursor] <= '9')))
        {
            ++cursor;
        }
        if (cursor == text.size() || text[cursor] != '}')
        {
            return std::unexpected(FormatError::Malformed);
        }
        const auto identifier = text.substr(name, cursor - name);
        if (reservedFormatIdentifier(identifier))
        {
            return std::unexpected(FormatError::Malformed);
        }
        const auto status = placeholder(identifier);
        if (!status)
        {
            return std::unexpected(status.error());
        }
        ++cursor;
    }
    return {};
}

// Resolve borrows immutable binding storage throughout both passes. Returned
// dense indices permit exact extra-binding validation without re-evaluating
// user expressions or allocating a temporary string for every lookup.
namespace format_detail
{
enum class MarkerStorage : std::uint8_t
{
    Empty,
    Inline,
    Allocated
};

inline constexpr std::size_t kInlineBindings = std::numeric_limits<std::uint64_t>::digits;

template <MarkerStorage Storage, typename Resolve, typename Allocator>
[[nodiscard]] std::expected<std::basic_string<char, std::char_traits<char>, Allocator>, FormatError>
formatString(std::string_view text, std::size_t suppliedCount, Resolve&& resolve, Allocator& allocator)
{
    // Empty maps cannot need marker storage. A bounded specialization removes
    // that state and its branches while retaining identical template validation.
    const auto bindingCount = Storage == MarkerStorage::Empty ? std::size_t{0} : suppliedCount;
    using MarkerAllocator = typename std::allocator_traits<Allocator>::template rebind_alloc<std::uint8_t>;
    // Most templates have only a few bindings. Their exact used-set fits in a
    // bounded scalar, avoiding a scratch allocation without retaining a cache.
    // Larger maps keep the same selected allocator and linear space bound.
    std::uint64_t usedBits = 0;
    std::vector<std::uint8_t, MarkerAllocator> used(
        Storage == MarkerStorage::Allocated ? bindingCount : 0, 0, MarkerAllocator(allocator));
    std::basic_string<char, std::char_traits<char>, Allocator> output(allocator);
    std::size_t length = 0;
    const auto count = [&](std::string_view part)
    {
        if (part.size() > output.max_size() - length)
        {
            throw std::length_error("formatted string exceeds storage limit");
        }
        length += part.size();
    };
    const auto measure = scanFormat(text,
                                    count,
                                    [&](std::string_view name) -> std::expected<void, FormatError>
                                    {
                                        const auto binding = resolve(name);
                                        if (!binding)
                                        {
                                            return std::unexpected(FormatError::MissingBinding);
                                        }
                                        if (binding->index >= bindingCount)
                                        {
                                            throw std::logic_error("invalid format binding index");
                                        }
                                        if constexpr (Storage == MarkerStorage::Inline)
                                        {
                                            usedBits |= std::uint64_t{1} << binding->index;
                                        }
                                        else
                                        {
                                            used[binding->index] = 1;
                                        }
                                        count(binding->value);
                                        return {};
                                    });
    if (!measure)
    {
        return std::unexpected(measure.error());
    }
    if constexpr (Storage == MarkerStorage::Inline)
    {
        const auto allUsed = bindingCount == kInlineBindings ? std::numeric_limits<std::uint64_t>::max()
                                                             : (std::uint64_t{1} << bindingCount) - 1;
        if (usedBits != allUsed)
        {
            return std::unexpected(FormatError::ExtraBinding);
        }
    }
    else
    {
        for (auto item : used)
        {
            if (item == 0)
            {
                return std::unexpected(FormatError::ExtraBinding);
            }
        }
    }
    output.reserve(length);
    const auto emit = scanFormat(
        text,
        [&](std::string_view part)
        {
            output.append(part);
        },
        [&](std::string_view name) -> std::expected<void, FormatError>
        {
            const auto binding = resolve(name);
            if (!binding || binding->index >= bindingCount)
            {
                throw std::logic_error("format binding changed during execution");
            }
            output.append(binding->value);
            return {};
        });
    if (!emit)
    {
        throw std::logic_error("format template changed during execution");
    }
    return output;
}
}

template <typename Resolve, typename Allocator = std::allocator<char>>
[[nodiscard]] std::expected<std::basic_string<char, std::char_traits<char>, Allocator>, FormatError>
formatString(std::string_view text, std::size_t bindingCount, Resolve&& resolve, Allocator allocator = {})
{
    if (bindingCount == 0)
    {
        return format_detail::formatString<format_detail::MarkerStorage::Empty>(
            text, 0, std::forward<Resolve>(resolve), allocator);
    }
    if (bindingCount <= format_detail::kInlineBindings)
    {
        return format_detail::formatString<format_detail::MarkerStorage::Inline>(
            text, bindingCount, std::forward<Resolve>(resolve), allocator);
    }
    return format_detail::formatString<format_detail::MarkerStorage::Allocated>(
        text, bindingCount, std::forward<Resolve>(resolve), allocator);
}
} // namespace litrity::runtime
