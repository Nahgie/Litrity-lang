#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

namespace litrity::detail
{
// The lexer owns separator placement. This conversion preserves its original
// magnitude semantics, including ignored separators and lowercase radix prefixes.
[[nodiscard]] inline std::optional<std::uint64_t> integerLiteralMagnitude(std::string_view text) noexcept
{
    // A bounded decimal specialization avoids general conversion setup for the
    // common one/two-digit case. Other spellings keep the normal radix path.
    if (text.size() == 1 || text.size() == 2)
    {
        const std::uint32_t first =
            static_cast<std::uint32_t>(static_cast<unsigned char>(text[0])) - std::uint32_t{'0'};
        if (first < 10)
        {
            if (text.size() == 1)
            {
                return first;
            }
            const std::uint32_t second =
                static_cast<std::uint32_t>(static_cast<unsigned char>(text[1])) - std::uint32_t{'0'};
            if (second < 10)
            {
                return first * 10U + second;
            }
        }
    }
    std::int32_t radix = 10;
    if (text.size() >= 2 && text.front() == '0')
    {
        switch (text[1])
        {
        case 'x':
            radix = 16;
            break;
        case 'b':
            radix = 2;
            break;
        case 'o':
            radix = 8;
            break;
        default:
            break;
        }
        if (radix != 10)
        {
            text.remove_prefix(2);
        }
    }
    if (text.empty())
    {
        return std::uint64_t{0};
    }

    std::uint64_t value = 0;
    // Locate separators before conversion so separated input is parsed only
    // once. The short decimal path above avoids this scan for tiny literals.
    if (text.find('_') == std::string_view::npos)
    {
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value, radix);
        return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() ? std::optional<std::uint64_t>(value)
                                                                                   : std::nullopt;
    }
    std::array<char, 64> normalized;
    std::size_t count = 0;
    if (text.size() <= normalized.size())
    {
        // Output cannot exceed the known input bound; no per-byte capacity or
        // leading-zero branch is needed on the ordinary short normalization.
        count = static_cast<std::size_t>(std::remove_copy(text.begin(), text.end(), normalized.begin(), '_') -
                                         normalized.begin());
    }
    else
    {
        for (const char character : text)
        {
            if (character == '_' || (count == 0 && character == '0'))
            {
                continue;
            }
            // Even binary u64 needs at most 64 significant digits. Leading
            // zeros are omitted, so longer input cannot represent a magnitude.
            if (count == normalized.size())
            {
                return std::nullopt;
            }
            normalized[count++] = character;
        }
    }
    if (count == 0)
    {
        return std::uint64_t{0};
    }
    const auto complete = std::from_chars(normalized.data(), normalized.data() + count, value, radix);
    return complete.ec == std::errc{} && complete.ptr == normalized.data() + count ? std::optional<std::uint64_t>(value)
                                                                                   : std::nullopt;
}
}
