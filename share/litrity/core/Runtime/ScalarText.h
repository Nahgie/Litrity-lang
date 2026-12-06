#pragma once

#include <array>
#include <bit>
#include <charconv>
#include <cstdint>
#include <expected>
#include <string_view>
#include <type_traits>

namespace litrity::runtime
{
// Private bridge tags, never public ABI or on-disk values.
enum class ScalarTextKind : std::uint32_t
{
    Boolean,
    Signed,
    Unsigned,
    F32,
    F64,
    Character
};
enum class ScalarTextError : std::uint8_t
{
    InvalidValue,
    ConversionFailure
};

struct ScalarText
{
    std::array<char, 64> bytes{};
    std::uint32_t length = 0;

    [[nodiscard]] std::string_view view() const noexcept
    {
        return {bytes.data(), length};
    }
};

[[nodiscard]] inline std::expected<ScalarText, ScalarTextError> scalarText(std::uint64_t bits,
                                                                           ScalarTextKind kind) noexcept
{
    ScalarText result;
    const auto literal = [&](std::string_view text)
    {
        for (char ch : text)
        {
            result.bytes[result.length++] = ch;
        }
    };
    const auto number = [&](auto value)
    {
        std::to_chars_result converted;
        if constexpr (std::is_floating_point_v<decltype(value)>)
        {
            // Select notation ourselves: a host-library default-format policy
            // change must not change Litrity's frozen output. Scientific form
            // bounds scratch size even for the smallest subnormal.
            converted = std::to_chars(
                result.bytes.data(), result.bytes.data() + result.bytes.size(), value, std::chars_format::scientific);
            if (converted.ec != std::errc{})
            {
                return false;
            }
            const std::string_view scientific(result.bytes.data(), converted.ptr - result.bytes.data());
            const auto exponentAt = scientific.find('e');
            if (exponentAt == std::string_view::npos || exponentAt + 2 >= scientific.size())
            {
                return false;
            }
            std::int32_t exponent = 0;
            for (auto index = exponentAt + 2; index < scientific.size(); ++index)
            {
                exponent = exponent * 10 + (scientific[index] - '0');
            }
            if (scientific[exponentAt + 1] == '-')
            {
                exponent = -exponent;
            }
            const std::size_t sign = scientific.front() == '-' ? 1U : 0U;
            const auto digits = exponentAt - sign - (exponentAt > sign + 1 ? 1U : 0U);
            const std::size_t fixedLength =
                sign + (exponent < 0 ? 1U + static_cast<std::size_t>(-exponent) + digits
                        : static_cast<std::size_t>(exponent + 1) >= digits ? static_cast<std::size_t>(exponent + 1)
                                                                           : digits + 1U);
            if (fixedLength <= scientific.size())
            {
                converted = std::to_chars(
                    result.bytes.data(), result.bytes.data() + result.bytes.size(), value, std::chars_format::fixed);
            }
        }
        else
        {
            converted = std::to_chars(result.bytes.data(), result.bytes.data() + result.bytes.size(), value);
        }
        if (converted.ec != std::errc{})
        {
            return false;
        }
        result.length = static_cast<std::uint32_t>(converted.ptr - result.bytes.data());
        return true;
    };
    switch (kind)
    {
    case ScalarTextKind::Boolean:
        if (bits > 1)
        {
            return std::unexpected(ScalarTextError::InvalidValue);
        }
        literal(bits == 0 ? "false" : "true");
        break;
    case ScalarTextKind::Signed:
        if (!number(std::bit_cast<std::int64_t>(bits)))
        {
            return std::unexpected(ScalarTextError::ConversionFailure);
        }
        break;
    case ScalarTextKind::Unsigned:
        if (!number(bits))
        {
            return std::unexpected(ScalarTextError::ConversionFailure);
        }
        break;
    case ScalarTextKind::F32:
    case ScalarTextKind::F64:
    {
        const bool single = kind == ScalarTextKind::F32;
        const std::uint64_t magnitude = bits & (single ? 0x7FFFFFFFULL : 0x7FFFFFFFFFFFFFFFULL);
        const std::uint64_t infinity = single ? 0x7F800000ULL : 0x7FF0000000000000ULL;
        const bool negative = (bits & (single ? 0x80000000ULL : 0x8000000000000000ULL)) != 0;
        if (magnitude > infinity)
        {
            literal("nan");
        }
        else if (magnitude == infinity)
        {
            literal(negative ? "-inf" : "inf");
        }
        else if (magnitude == 0)
        {
            literal(negative ? "-0" : "0");
        }
        else if (!(single ? number(std::bit_cast<float>(static_cast<std::uint32_t>(bits)))
                          : number(std::bit_cast<double>(bits))))
        {
            return std::unexpected(ScalarTextError::ConversionFailure);
        }
        break;
    }
    case ScalarTextKind::Character:
        if (bits > 0x10FFFF || (bits >= 0xD800 && bits <= 0xDFFF))
        {
            return std::unexpected(ScalarTextError::InvalidValue);
        }
        if (bits <= 0x7F)
        {
            result.bytes[result.length++] = static_cast<char>(bits);
        }
        else
        {
            std::uint32_t shift = bits <= 0x7FF ? 6 : bits <= 0xFFFF ? 12 : 18;
            const std::uint32_t prefix = shift == 6 ? 0xC0 : shift == 12 ? 0xE0 : 0xF0;
            result.bytes[result.length++] = static_cast<char>(prefix | (bits >> shift));
            while (shift != 0)
            {
                shift -= 6;
                result.bytes[result.length++] = static_cast<char>(0x80 | ((bits >> shift) & 0x3F));
            }
        }
        break;
    default:
        return std::unexpected(ScalarTextError::InvalidValue);
    }
    return result;
}
} // namespace litrity::runtime
