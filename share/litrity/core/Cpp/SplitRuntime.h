#pragma once

#include "Cpp/ArrayValue.h"
#include "Runtime/StringSearch.h"

#include <algorithm>
#include <array>
#include <bit>
#include <array>
#include <charconv>
#include <cstdint>
#include <limits>
#include <string_view>

namespace litrity::cpp_runtime
{

// The suffix extends the open field and contributes zero or more complete
// fields. Its effect on the sum is affine in that open field, even for empty
// fields, arbitrary UTF-8 bytes and wrapping arithmetic.
struct SplitByteSuffix
{
    std::uint32_t factor;
    std::uint32_t addend;
};

[[nodiscard]] constexpr SplitByteSuffix summarizeSplitSuffix(
    std::string_view text, unsigned separator, std::uint32_t initial, std::uint32_t radix, std::uint32_t bias) noexcept
{
    std::uint32_t factor = 1, field = 0, completed = 0;
    bool first = true;
    for (unsigned char byte : text)
    {
        if (byte == separator)
        {
            completed += field;
            field = initial;
            first = false;
        }
        else
        {
            field = field * radix + byte - bias;
            if (first)
            {
                factor *= radix;
            }
        }
    }
    return {factor, completed + field};
}

// Decimal ASCII bytes, zero field seed and a nondigit delimiter. A minus byte either opens a new
// field or contributes its digit offset times ten to the power of the magnitude's decimal width.
[[nodiscard]] constexpr std::uint32_t decimalSplitPrefix(std::int32_t number, unsigned separator) noexcept
{
    if (number >= 0)
    {
        return static_cast<std::uint32_t>(number);
    }
    const std::uint32_t magnitude = std::uint32_t{0} - static_cast<std::uint32_t>(number);
    constexpr auto minus = static_cast<unsigned char>('-');
    if (separator == minus)
    {
        return magnitude;
    }
    // Magnitudes of one binary width cross at most one power of ten.
    static constexpr auto upper = []()
    {
        std::array<std::uint64_t, 33> result{};
        std::uint64_t power = 10;
        for (unsigned width = 1; width < result.size(); ++width)
        {
            if ((std::uint64_t{1} << (width - 1)) >= power)
            {
                power *= 10;
            }
            result[width] = power;
        }
        return result;
    }();
    const auto limit = upper[std::bit_width(magnitude)];
    const auto scale = static_cast<std::uint32_t>(magnitude < limit ? limit : limit * 10);
    return magnitude + (minus - 48U) * scale;
}

[[nodiscard]] inline std::uint32_t decimalSplitSum(std::int32_t number,
                                                   SplitByteSuffix suffix,
                                                   unsigned separator,
                                                   std::uint32_t initial,
                                                   std::uint32_t radix,
                                                   std::uint32_t bias) noexcept
{
    if ('0' == 48 && initial == 0 && radix == 10 && bias == 48 && (separator < 48 || separator > 57))
    {
        return decimalSplitPrefix(number, separator) * suffix.factor + suffix.addend;
    }
    char decimal[std::numeric_limits<std::int32_t>::digits10 + 2];
    const auto end = std::to_chars(decimal, decimal + sizeof(decimal), number).ptr;
    std::uint32_t completed = 0, field = initial;
    for (const char* it = decimal; it != end; ++it)
    {
        const auto byte = static_cast<unsigned char>(*it);
        if (byte == separator)
        {
            completed += field;
            field = initial;
        }
        else
        {
            field = field * radix + byte - bias;
        }
    }
    return completed + field * suffix.factor + suffix.addend;
}

[[nodiscard]] inline std::expected<DynamicArray<String>, DiagnosticCode>
stringSplit(MemoryDomain& memory, const String& input, const String& separator) noexcept
{
    const auto text = input.view();
    const auto delimiter = separator.view();
    if (delimiter.empty())
    {
        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
    }
    const auto unchanged = [&]() noexcept
    {
        return DynamicArray<String>::create(memory,
                                            1,
                                            [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>
                                            {
                                                // A whole-input result can share only storage that outlives this array.
                                                auto piece = input.cloneTo(memory);
                                                if (!piece)
                                                {
                                                    return std::unexpected(piece.error());
                                                }
                                                // create reserved this slot; Element only moves the owned string.
                                                elements.emplace_back(std::move(*piece));
                                                return {};
                                            });
    };
    if (delimiter.size() > text.size())
    {
        return unchanged();
    }
    const auto pieces = [&](std::size_t first,
                            const auto& findNext) noexcept -> std::expected<DynamicArray<String>, DiagnosticCode>
    {
        // Keep a bounded prefix of separator positions across the exact reserve.
        // Sparse splits only search once. Dense single-byte tails can still use
        // the bulk byte count without allocating an index for every field.
        std::array<std::size_t, 16> ends;
        std::size_t saved = 0;
        auto next = first;
        while (next != std::string_view::npos && saved < ends.size())
        {
            ends[saved++] = next;
            next = findNext(next + delimiter.size());
        }
        auto matches = saved;
        if (next != std::string_view::npos && delimiter.size() == 1)
        {
            matches += 1 + static_cast<std::size_t>(std::ranges::count(text.substr(next + 1), delimiter.front()));
        }
        else
        {
            while (next != std::string_view::npos)
            {
                ++matches;
                next = findNext(next + delimiter.size());
            }
        }
        if (matches == std::numeric_limits<std::size_t>::max())
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        return DynamicArray<String>::create(memory,
                                            matches + 1,
                                            [&](auto& elements) noexcept
                                            {
                                                return containAllocation(
                                                    [&]() -> std::expected<void, DiagnosticCode>
                                                    {
                                                        std::size_t cursor = 0;
                                                        for (std::size_t index = 0; index <= matches; ++index)
                                                        {
                                                            const auto end = index < saved      ? ends[index]
                                                                             : index == matches ? text.size()
                                                                                                : findNext(cursor);
                                                            const auto bytes = text.substr(cursor, end - cursor);
                                                            if (bytes.size() <= String::kInlineCapacity)
                                                            {
                                                                // create reserved every slot. A valid UTF-8
                                                                // separator leaves complete scalar boundaries;
                                                                // own the short slice in its final element.
                                                                elements.emplace_back(
                                                                    std::in_place_type<std::string_view>, bytes);
                                                            }
                                                            else
                                                            {
                                                                auto piece = String::copy(memory, bytes);
                                                                if (!piece)
                                                                {
                                                                    return std::unexpected(piece.error());
                                                                }
                                                                elements.emplace_back(std::move(*piece));
                                                            }
                                                            if (index < matches)
                                                            {
                                                                cursor = end + delimiter.size();
                                                            }
                                                        }
                                                        return {};
                                                    });
                                            });
    };
    if (delimiter.size() == 1)
    {
        const auto byte = delimiter.front();
        const auto first = text.find(byte);
        if (first == std::string_view::npos)
        {
            return unchanged();
        }
        if (text.size() <= String::kInlineCapacity)
        {
            // All pieces fit inline. Keep each delimiter offset and the final end
            // so the reserved array can own every piece without searching again.
            static_assert(String::kInlineCapacity <= std::numeric_limits<std::uint8_t>::max());
            std::array<std::uint8_t, String::kInlineCapacity + 1> ends;
            std::size_t count = 0;
            ends[count++] = static_cast<std::uint8_t>(first);
            for (auto index = first + 1; index < text.size(); ++index)
            {
                ends[count] = static_cast<std::uint8_t>(index);
                count += text[index] == byte;
            }
            ends[count++] = static_cast<std::uint8_t>(text.size());
            return DynamicArray<String>::create(memory,
                                                count,
                                                [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>
                                                {
                                                    std::size_t cursor = 0;
                                                    for (std::size_t index = 0; index < count; ++index)
                                                    {
                                                        const auto end = ends[index];
                                                        elements.emplace_back(std::in_place_type<std::string_view>,
                                                                              text.substr(cursor, end - cursor));
                                                        cursor = end + 1;
                                                    }
                                                    return {};
                                                });
        }
        return pieces(first,
                      [&](std::size_t offset) noexcept
                      {
                          return text.find(byte, offset);
                      });
    }
    return containAllocation(
        [&]() -> std::expected<DynamicArray<String>, DiagnosticCode>
        {
            const runtime::BytePattern prepared(delimiter, &memory);
            const auto findNext = [&](std::size_t offset) noexcept
            {
                return prepared.find(text, offset);
            };
            const auto first = findNext(0);
            if (first == std::string_view::npos)
            {
                return unchanged();
            }
            return pieces(first, findNext);
        });
}

}
