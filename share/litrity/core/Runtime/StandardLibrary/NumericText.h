#pragma once

#include "Runtime/StandardLibrary/NumericParsing.h"
#include "Runtime/StandardLibrary/Text.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

namespace litrity::runtime::stdlib
{
struct NumericText
{
    std::array<char, 65> bytes{};
    std::size_t length = 0;

    [[nodiscard]] std::string_view view() const noexcept
    {
        return {bytes.data(), length};
    }
};

template <class Integer>
[[nodiscard]] std::expected<NumericText, ParseError> integerText(Integer value, std::uint32_t radix) noexcept
{
    static_assert(std::is_integral_v<Integer> && !std::is_same_v<Integer, bool> && sizeof(Integer) <= 8);
    if (radix < 2 || radix > 36)
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    NumericText result;
    const auto converted =
        std::to_chars(result.bytes.data(), result.bytes.data() + result.bytes.size(), value, static_cast<int>(radix));
    if (converted.ec != std::errc{})
    {
        return std::unexpected(ParseError::InternalFailure);
    }
    result.length = static_cast<std::size_t>(converted.ptr - result.bytes.data());
    return result;
}

namespace numeric_text_detail
{
inline constexpr std::string_view kHexDigits = "0123456789abcdef";

[[nodiscard]] constexpr std::uint32_t digit(char byte) noexcept
{
    return byte >= '0' && byte <= '9'   ? static_cast<std::uint32_t>(byte - '0')
           : byte >= 'a' && byte <= 'z' ? static_cast<std::uint32_t>(byte - 'a' + 10)
           : byte >= 'A' && byte <= 'Z' ? static_cast<std::uint32_t>(byte - 'A' + 10)
                                        : 36U;
}

[[nodiscard]] constexpr bool whitespace(char byte) noexcept
{
    return byte == ' ' || (byte >= '\t' && byte <= '\r');
}

template <class Checkpoint> void scanCheckpoint(std::size_t position, std::size_t size, Checkpoint& checkpoint)
{
    if ((position & 255U) == 0)
    {
        checkpoint(static_cast<std::uint64_t>(std::min<std::size_t>(256, size - position)));
    }
}

template <class Float> using Bits = std::conditional_t<std::is_same_v<Float, float>, std::uint32_t, std::uint64_t>;

template <class Float> [[nodiscard]] std::string_view special(Float value, bool& negative) noexcept
{
    using UInt = Bits<Float>;
    constexpr auto sign = UInt{1} << (std::numeric_limits<UInt>::digits - 1);
    constexpr auto infinity = std::bit_cast<UInt>(std::numeric_limits<Float>::infinity());
    const auto bits = std::bit_cast<UInt>(value);
    negative = (bits & sign) != 0;
    const auto magnitude = bits & ~sign;
    if (magnitude > infinity)
    {
        return "nan";
    }
    if (magnitude == infinity)
    {
        return negative ? std::string_view("-inf") : std::string_view("inf");
    }
    return {};
}

// At most four times a u64 source length can cancel a parsed binary exponent.
// Two portable limbs preserve that cancellation; larger text exponents saturate
// beyond this bound instead of overflowing an intermediate native integer.
struct ExponentMagnitude
{
    std::uint64_t high = 0;
    std::uint64_t low = 0;

    void append(std::uint32_t decimal) noexcept
    {
        if (high >= 8)
        {
            return;
        }
        const auto eight = low << 3U;
        const auto two = low << 1U;
        const auto sum = eight + two;
        high = high * 10 + (low >> 61U) + (low >> 63U) + (sum < eight ? 1U : 0U);
        low = sum + decimal;
        high += low < sum ? 1U : 0U;
        if (high >= 8)
        {
            high = 8;
            low = 0;
        }
    }
};

[[nodiscard]] inline std::int32_t combineExponent(ExponentMagnitude explicitValue,
                                                  bool explicitNegative,
                                                  std::uint64_t distance,
                                                  bool distanceNegative) noexcept
{
    ExponentMagnitude offset{distance >> 62U, distance << 2U};
    bool negative = explicitNegative;
    if (explicitNegative == distanceNegative)
    {
        const auto sum = explicitValue.low + offset.low;
        explicitValue.high += offset.high + (sum < explicitValue.low ? 1U : 0U);
        explicitValue.low = sum;
    }
    else
    {
        if (explicitValue.high < offset.high || (explicitValue.high == offset.high && explicitValue.low < offset.low))
        {
            std::swap(explicitValue, offset);
            negative = distanceNegative;
        }
        const auto borrow = explicitValue.low < offset.low ? 1U : 0U;
        explicitValue.low -= offset.low;
        explicitValue.high -= offset.high + borrow;
    }
    const auto amount =
        explicitValue.high != 0 || explicitValue.low > 4096 ? 4096 : static_cast<std::int32_t>(explicitValue.low);
    return negative ? -amount : amount;
}
} // namespace numeric_text_detail

template <class Float> [[nodiscard]] NumericText hexadecimalText(Float value) noexcept
{
    using UInt = numeric_text_detail::Bits<Float>;
    constexpr auto sign = UInt{1} << (std::numeric_limits<UInt>::digits - 1);
    NumericText result;
    bool negative = false;
    const auto special = numeric_text_detail::special(value, negative);
    const auto append = [&](std::string_view text)
    {
        std::copy(text.begin(), text.end(), result.bytes.begin() + static_cast<std::ptrdiff_t>(result.length));
        result.length += text.size();
    };
    if (!special.empty())
    {
        append(special);
        return result;
    }
    if (negative)
    {
        append("-");
    }
    const auto magnitude = std::bit_cast<UInt>(value) & ~sign;
    if (magnitude == 0)
    {
        append("0x0p+0");
        return result;
    }
    const auto binary = parsing_detail::decodePositive<Float>(magnitude);
    const auto significant = static_cast<std::uint32_t>(std::bit_width(binary.significand));
    auto exponent = binary.exponent + static_cast<std::int32_t>(significant) - 1;
    const auto digits = (significant - 1 + 3) / 4;
    const auto fraction = binary.significand & ((std::uint64_t{1} << (significant - 1)) - 1);
    const auto aligned = fraction << (digits * 4 - (significant - 1));
    append("0x1");
    if (aligned != 0)
    {
        append(".");
        for (std::uint32_t digit = digits; digit != 0; --digit)
        {
            result.bytes[result.length++] = numeric_text_detail::kHexDigits[(aligned >> ((digit - 1) * 4)) & 15U];
        }
        while (result.bytes[result.length - 1] == '0')
        {
            --result.length;
        }
    }
    append(exponent < 0 ? "p-" : "p+");
    if (exponent < 0)
    {
        exponent = -exponent;
    }
    const auto converted =
        std::to_chars(result.bytes.data() + result.length, result.bytes.data() + result.bytes.size(), exponent);
    result.length = static_cast<std::size_t>(converted.ptr - result.bytes.data());
    return result;
}

class DecimalText
{
public:
    DecimalText() noexcept
    {
    }

    DecimalText(const DecimalText& other) noexcept
        : length(other.length)
        , exponent(other.exponent)
        , precision(other.precision)
        , negative(other.negative)
        , scientific(other.scientific)
        , special(other.special)
    {
        std::copy_n(other.digits.data(), length, digits.data());
    }

    DecimalText(DecimalText&& other) noexcept
        : DecimalText(static_cast<const DecimalText&>(other))
    {
    }

    DecimalText& operator=(const DecimalText& other) noexcept
    {
        if (this != &other)
        {
            std::copy_n(other.digits.data(), other.length, digits.data());
            length = other.length;
            exponent = other.exponent;
            precision = other.precision;
            negative = other.negative;
            scientific = other.scientific;
            special = other.special;
        }
        return *this;
    }

    DecimalText& operator=(DecimalText&& other) noexcept
    {
        return *this = static_cast<const DecimalText&>(other);
    }

    // Only [0,length) contains characters. Explicit copy/move operations never
    // read the unused tail, including when optional NRVO is not performed.
    std::array<char, 1153> digits;
    std::size_t length = 0;
    std::int32_t exponent = 0;
    std::uint32_t precision = 0;
    bool negative = false;
    bool scientific = false;
    std::string_view special;
};

namespace numeric_text_detail
{
struct RoundedDecimal
{
    std::uint64_t significand = 0;
    std::int32_t exponent = 0;

    [[nodiscard]] bool operator==(const RoundedDecimal&) const noexcept = default;
};

// Four leading base-1e9 limbs enclose the omitted tail between adjacent
// integers. Multiplication keeps that interval exact. At most 36 + 16 + 35
// decimal digits are needed, so twelve limbs cover every binary64 input.
class LeadingDecimal
{
public:
    // Exact ordinary-range expansion: 0 < significand <= 2^53-1 and
    // -95 <= exponent <= 231. At most 86 decimal digits fit in twelve limbs.
    LeadingDecimal(std::uint64_t significand, std::int32_t exponent) noexcept
        : count_(0)
    {
        const bool fractional = exponent < 0;
        const auto amount = fractional ? -exponent : exponent;
        const auto step = fractional ? 48 : 116;
        if (amount >= step)
        {
            // This range uses only complete rows of at most four limbs.
            const auto power =
                fractional ? parsing_detail::kFractionalPowers.row(1) : parsing_detail::kIntegralPowers.row(1);
            count_ = power.size();
            std::copy_n(power.data(), count_, limbs_.data());
            multiply(significand);
            advance(amount - step, fractional);
            return;
        }
        do
        {
            limbs_[count_++] = static_cast<std::uint32_t>(significand % parsing_detail::kDecimalLimbBase);
            significand /= parsing_detail::kDecimalLimbBase;
        } while (significand != 0);
        advance(amount, fractional);
    }

    explicit LeadingDecimal(std::span<const std::uint32_t> power) noexcept
        : count_(std::min<std::size_t>(power.size(), 4))
    {
        std::copy_n(power.data() + power.size() - count_, count_, limbs_.data());
    }

    void increment() noexcept
    {
        std::size_t index = 0;
        while (index < count_ && limbs_[index] == parsing_detail::kDecimalLimbBase - 1)
        {
            limbs_[index++] = 0;
        }
        if (index == count_)
        {
            limbs_[count_++] = 1;
        }
        else
        {
            ++limbs_[index];
        }
    }

    void multiply(std::uint64_t value) noexcept
    {
        constexpr auto base = parsing_detail::kDecimalLimbBase;
        if (value < base)
        {
            parsing_detail::multiplyDecimalLimbs(limbs_, count_, static_cast<std::uint32_t>(value));
            return;
        }
        const auto original = limbs_;
        const auto originalCount = count_;
        parsing_detail::multiplyDecimalLimbs(limbs_, count_, static_cast<std::uint32_t>(value % base));
        const auto high = value / base;
        std::uint64_t carry = 0;
        for (std::size_t index = 0; index < originalCount; ++index)
        {
            const auto product = static_cast<std::uint64_t>(original[index]) * high +
                                 (index + 1 < count_ ? limbs_[index + 1] : 0U) + carry;
            limbs_[index + 1] = static_cast<std::uint32_t>(product % base);
            carry = product / base;
        }
        count_ = originalCount + 1;
        if (carry != 0)
        {
            limbs_[count_++] = static_cast<std::uint32_t>(carry);
        }
    }

    void advance(std::int32_t remaining, bool fractional) noexcept
    {
        constexpr std::array<std::uint32_t, 13> powers{
            1, 5, 25, 125, 625, 3125, 15625, 78125, 390625, 1953125, 9765625, 48828125, 244140625};
        while (remaining != 0)
        {
            const auto amount = std::min(remaining, fractional ? 12 : 29);
            const auto factor = fractional ? powers[static_cast<std::size_t>(amount)] : std::uint32_t{1} << amount;
            parsing_detail::multiplyDecimalLimbs(limbs_, count_, factor);
            remaining -= amount;
        }
    }

    template <bool ShortInteger = true>
    [[nodiscard]] RoundedDecimal rounded(std::uint32_t precision, std::int32_t scale) const noexcept
    {
        // Both callers provide a positive integer and precision in [1,18].
        constexpr std::array<std::uint32_t, 10> powers{
            1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000};
        auto leading = limbs_[count_ - 1];
        std::uint32_t leadingDigits = 1;
        while (leading >= 10)
        {
            leading /= 10;
            ++leadingDigits;
        }
        const auto digits = static_cast<std::uint32_t>((count_ - 1) * 9) + leadingDigits;
        std::uint64_t retained = 0;
        if (ShortInteger && digits <= precision)
        {
            // The complete exact integer has at most eighteen digits.
            for (auto index = count_; index != 0;)
            {
                retained = retained * parsing_detail::kDecimalLimbBase + limbs_[--index];
            }
        }
        else
        {
            const auto removed = digits - precision;
            const auto whole = static_cast<std::size_t>(removed / 9);
            const auto partial = removed % 9;
            for (auto index = count_; index > whole + 1;)
            {
                retained = retained * parsing_detail::kDecimalLimbBase + limbs_[--index];
            }
            retained = retained * powers[9 - partial] + limbs_[whole] / powers[partial];
            const auto discarded = partial == 0 ? limbs_[whole - 1] : limbs_[whole] % powers[partial];
            const auto halfway = partial == 0 ? powers[9] / 2 : powers[partial] / 2;
            bool sticky = false;
            for (std::size_t index = 0; index < whole - (partial == 0 ? 1U : 0U); ++index)
            {
                sticky |= limbs_[index] != 0;
            }
            retained += discarded > halfway || (discarded == halfway && (sticky || (retained & 1U) != 0)) ? 1U : 0U;
        }
        auto exponent = static_cast<std::int32_t>(digits) - 1 + scale;
        std::uint64_t boundary = powers[precision % 9];
        for (auto remaining = precision / 9; remaining != 0; --remaining)
        {
            boundary *= parsing_detail::kDecimalLimbBase;
        }
        if (retained == boundary)
        {
            retained /= 10;
            ++exponent;
        }
        while (retained % 10 == 0)
        {
            retained /= 10;
        }
        return {retained, exponent};
    }

private:
    std::array<std::uint32_t, 12> limbs_{};
    std::size_t count_;
};

[[nodiscard]] inline std::optional<RoundedDecimal>
roundedLeadingDecimal(std::uint64_t significand, std::int32_t exponent, std::uint32_t precision) noexcept
{
    const bool fractional = exponent < 0;
    const auto amount = fractional ? -exponent : exponent;
    const auto step = fractional ? 48 : 116;
    const auto power = fractional ? parsing_detail::kFractionalPowers.row(static_cast<std::size_t>(amount / step))
                                  : parsing_detail::kIntegralPowers.row(static_cast<std::size_t>(amount / step));
    if (power.size() <= 4)
    {
        return std::nullopt;
    }
    const auto scale = static_cast<std::int32_t>((power.size() - 4) * 9) + (fractional ? exponent : 0);
    LeadingDecimal lower(power);
    LeadingDecimal upper = lower;
    upper.increment();
    lower.multiply(significand);
    upper.multiply(significand);
    lower.advance(amount % step, fractional);
    upper.advance(amount % step, fractional);
    // Interval endpoints retain at least 28 digits, exceeding precision <= 18.
    const auto rounded = lower.rounded<false>(precision, scale);
    // Round-to-nearest-even is monotone. Matching endpoints prove the result
    // for the complete exact value; a boundary crossing uses the full path.
    return rounded == upper.rounded<false>(precision, scale) ? std::optional<RoundedDecimal>{rounded} : std::nullopt;
}
} // namespace numeric_text_detail

template <class Float, bool Scientific, bool LeadingInterval = false>
[[nodiscard]] DecimalText decimalTextPlan(Float value, std::uint32_t precision) noexcept
{
    using UInt = numeric_text_detail::Bits<Float>;
    constexpr auto sign = UInt{1} << (std::numeric_limits<UInt>::digits - 1);
    DecimalText result;
    result.precision = precision;
    result.scientific = Scientific;
    result.special = numeric_text_detail::special(value, result.negative);
    if (!result.special.empty())
    {
        return result;
    }
    const auto magnitude = std::bit_cast<UInt>(value) & ~sign;
    if (magnitude == 0)
    {
        return result;
    }
    auto binary = parsing_detail::decodePositive<Float>(magnitude);
    const auto trailing = static_cast<std::int32_t>(std::countr_zero(binary.significand));
    binary.significand >>= trailing;
    binary.exponent += trailing;
    std::size_t exactLength = 0;
    if constexpr (!Scientific || LeadingInterval)
    {
        if (binary.exponent >= -2 && binary.exponent <= 6)
        {
            // For m <= 2^53-1, m*25 and m*2^6 have at most eighteen digits.
            // These are the same digits and decimal exponent as BinaryDecimal::write.
            // Fixed and significant-digit formatting share the rounding below.
            const auto integer = binary.exponent < 0 ? binary.significand * (binary.exponent == -1 ? 5U : 25U)
                                                     : binary.significand << binary.exponent;
            const auto converted =
                std::to_chars(result.digits.data(), result.digits.data() + result.digits.size(), integer);
            exactLength = static_cast<std::size_t>(converted.ptr - result.digits.data());
            result.exponent = static_cast<std::int32_t>(exactLength) - 1 + (binary.exponent < 0 ? binary.exponent : 0);
        }
        else if (!Scientific && precision <= 6 && binary.exponent < -static_cast<std::int32_t>(precision) - 4)
        {
            // floor(significand * 5^precision / 16) < 2^63 since significand < 2^53 and 5^6 < 2^14.
            // Both factors are odd, so the discarded four bits are nonzero. A halfway value
            // after truncation is strictly above halfway for the exact product.
            const auto shift = -(binary.exponent + static_cast<std::int32_t>(precision) + 4);
            if (shift >= 64)
            {
                return result;
            }
            constexpr std::array<std::uint32_t, 7> powers{1, 5, 25, 125, 625, 3125, 15625};
            const auto factor = powers[precision];
            const auto scaled = (binary.significand >> 4) * factor + (((binary.significand & 15U) * factor) >> 4);
            const auto rounded = (scaled + (std::uint64_t{1} << (shift - 1))) >> shift;
            if (rounded != 0)
            {
                const auto converted =
                    std::to_chars(result.digits.data(), result.digits.data() + result.digits.size(), rounded);
                result.length = static_cast<std::size_t>(converted.ptr - result.digits.data());
                result.exponent = static_cast<std::int32_t>(result.length) - 1 - static_cast<std::int32_t>(precision);
            }
            return result;
        }
        else if (LeadingInterval && Scientific && precision < 18)
        {
            const auto rounded = [&]() -> std::optional<numeric_text_detail::RoundedDecimal>
            {
                if (binary.exponent <= -96 || binary.exponent >= 232)
                {
                    return numeric_text_detail::roundedLeadingDecimal(
                        binary.significand, binary.exponent, precision + 1);
                }
                const numeric_text_detail::LeadingDecimal exact(binary.significand, binary.exponent);
                return exact.rounded(precision + 1, binary.exponent < 0 ? binary.exponent : 0);
            }();
            if (rounded)
            {
                result.exponent = rounded->exponent;
                const auto converted = std::to_chars(
                    result.digits.data(), result.digits.data() + result.digits.size(), rounded->significand);
                result.length = static_cast<std::size_t>(converted.ptr - result.digits.data());
                return result;
            }
        }
    }
    // Expand directly into the plan's storage. Rounding reads its written tail
    // before changing the retained prefix, avoiding a second full digit buffer.
    if (exactLength == 0)
    {
        const auto exact = parsing_detail::BinaryDecimal::write(
            binary.significand, binary.exponent, std::span(result.digits).template first<1152>());
        exactLength = exact.length;
        result.exponent = exact.exponent;
    }
    const std::string_view digits(result.digits.data(), exactLength);
    const std::int64_t keep = Scientific ? static_cast<std::int64_t>(precision) + 1
                                         : static_cast<std::int64_t>(result.exponent) + 1 + precision;
    if (keep < 0)
    {
        result.exponent = 0;
        return result;
    }
    const auto retained = std::min(static_cast<std::uint64_t>(keep), static_cast<std::uint64_t>(digits.size()));
    result.length = static_cast<std::size_t>(retained);
    bool increment = false;
    if (static_cast<std::uint64_t>(keep) < digits.size())
    {
        const auto first = digits[result.length];
        const auto tail = digits.substr(result.length + 1);
        increment = first > '5' ||
                    (first == '5' && ((result.length != 0 && ((result.digits[result.length - 1] - '0') & 1) != 0) ||
                                      tail.find_first_not_of('0') != std::string_view::npos));
    }
    if (increment)
    {
        auto position = result.length;
        while (position != 0 && result.digits[position - 1] == '9')
        {
            result.digits[--position] = '0';
        }
        if (position != 0)
        {
            ++result.digits[position - 1];
        }
        else
        {
            result.digits[0] = '1';
            if (result.length != 0)
            {
                result.digits[result.length] = '0';
            }
            ++result.length;
            ++result.exponent;
        }
    }
    if (result.length == 0)
    {
        result.exponent = 0;
    }
    return result;
}

template <class Float, bool LeadingInterval = false>
[[nodiscard]] DecimalText decimalText(Float value, std::uint32_t precision, bool scientific) noexcept
{
    // Call sites with a known format select one private bounded specialization;
    // the general-format helper does not carry a redundant runtime style flag.
    return scientific ? decimalTextPlan<Float, true, LeadingInterval>(value, precision)
                      : decimalTextPlan<Float, false>(value, precision);
}

// Round once to significant digits before selecting the notation. Discarding
// exact trailing zeroes bounds general-format output by the binary float domain,
// even when the requested precision is the largest u32 value.
template <class Float> [[nodiscard]] DecimalText generalText(Float value, std::uint32_t significantDigits) noexcept
{
    const auto precision = std::max(significantDigits, std::uint32_t{1});
    auto result = decimalTextPlan<Float, true, true>(value, precision - 1);
    while (result.length != 0 && result.digits[result.length - 1] == '0')
    {
        --result.length;
    }
    result.scientific = result.exponent < -4 || static_cast<std::int64_t>(result.exponent) >= precision;
    const auto fractional = result.scientific ? static_cast<std::int64_t>(result.length) - 1
                                              : static_cast<std::int64_t>(result.length) - result.exponent - 1;
    result.precision = static_cast<std::uint32_t>(std::max(fractional, std::int64_t{0}));
    return result;
}

[[nodiscard]] inline std::size_t decimalTextSize(const DecimalText& value)
{
    if (!value.special.empty())
    {
        return value.special.size();
    }
    std::size_t bytes = value.negative ? 1 : 0;
    bytes =
        text_detail::addSize(bytes, value.scientific ? 1 : static_cast<std::size_t>(std::max(value.exponent + 1, 1)));
    if (value.precision != 0)
    {
        bytes = text_detail::addSize(text_detail::addSize(bytes, value.precision), 1);
    }
    if (value.scientific)
    {
        const auto exponent = value.exponent < 0 ? -value.exponent : value.exponent;
        bytes = text_detail::addSize(bytes, exponent >= 100 ? 5 : 4);
    }
    return bytes;
}

template <class Checkpoint = UnmeteredWork>
void decimalTextTo(std::span<char> destination, const DecimalText& value, Checkpoint checkpoint = {})
{
    if (!value.special.empty())
    {
        text_detail::copy(destination, value.special, checkpoint);
        return;
    }
    std::size_t position = 0;
    const auto zeros = [&](std::size_t count)
    {
        while (count != 0)
        {
            const auto amount = std::min(text_detail::kWorkChunk, count);
            checkpoint(static_cast<std::uint64_t>(amount));
            std::fill_n(destination.data() + position, amount, '0');
            position += amount;
            count -= amount;
        }
    };
    const auto digits = [&](std::int64_t first, std::size_t count)
    {
        if (first < 0)
        {
            const auto leading = std::min(count, static_cast<std::size_t>(-first));
            zeros(leading);
            count -= leading;
            first += static_cast<std::int64_t>(leading);
        }
        if (first >= 0 && static_cast<std::uint64_t>(first) < value.length)
        {
            const auto start = static_cast<std::size_t>(first);
            const auto available = std::min(count, value.length - start);
            text_detail::copy(destination.subspan(position, available),
                              std::string_view(value.digits.data() + start, available),
                              checkpoint);
            position += available;
            count -= available;
        }
        zeros(count);
    };
    const auto exponent = static_cast<std::uint32_t>(value.exponent < 0 ? -value.exponent : value.exponent);
    checkpoint(static_cast<std::uint64_t>((value.negative ? 1 : 0) + (value.precision != 0 ? 1 : 0) +
                                          (value.scientific ? (exponent >= 100 ? 5 : 4) : 0)));
    if (value.negative)
    {
        destination[position++] = '-';
    }
    const auto integral = value.scientific ? 1 : std::max(value.exponent + 1, 1);
    if (!value.scientific && value.exponent < 0)
    {
        zeros(1);
    }
    else
    {
        digits(0, static_cast<std::size_t>(integral));
    }
    if (value.precision != 0)
    {
        destination[position++] = '.';
        digits(value.scientific ? 1 : value.exponent + 1, value.precision);
    }
    if (value.scientific)
    {
        destination[position++] = 'e';
        destination[position++] = value.exponent < 0 ? '-' : '+';
        if (exponent >= 100)
        {
            destination[position++] = static_cast<char>('0' + exponent / 100);
        }
        destination[position++] = static_cast<char>('0' + exponent / 10 % 10);
        destination[position] = static_cast<char>('0' + exponent % 10);
    }
}

template <class Float, bool RequireExponent = true, class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<Float, ParseError>
parseHexFloat(std::string_view text, Checkpoint checkpoint = {}, std::uint64_t* consumed = nullptr)
{
    using UInt = numeric_text_detail::Bits<Float>;
    constexpr auto fraction = std::numeric_limits<Float>::digits - 1;
    constexpr auto signBit = UInt{1} << (std::numeric_limits<UInt>::digits - 1);
    if (text == "nan" || text == "inf" || text == "+inf" || text == "-inf")
    {
        return parseFloat<Float>(text, checkpoint);
    }
    if (text.empty())
    {
        return std::unexpected(ParseError::InvalidText);
    }
    const bool negative = text.front() == '-';
    const auto signBytes = negative || text.front() == '+' ? std::uint64_t{1} : std::uint64_t{0};
    if (signBytes != 0)
    {
        text.remove_prefix(1);
    }
    if (text.size() < 3 || text[0] != '0' || (text[1] != 'x' && text[1] != 'X'))
    {
        return std::unexpected(ParseError::InvalidText);
    }
    std::size_t position = 2;
    std::uint64_t digitCount = 0;
    std::uint64_t integralCount = 0;
    std::uint64_t firstOrdinal = 0;
    std::uint64_t significand = 0;
    std::uint32_t first = 0;
    std::uint32_t kept = 0;
    bool point = false;
    bool sticky = false;
    for (; position < text.size(); ++position)
    {
        if ((position & 255U) == 2)
        {
            checkpoint(static_cast<std::uint64_t>(std::min<std::size_t>(256, text.size() - position)));
        }
        const auto byte = text[position];
        if (first == 0 && byte == '0' && text.size() - position >= 32)
        {
            // Batch zero prefixes between the existing cancellation boundaries.
            // The standard contiguous search can vectorize without exposing
            // CPU-specific code; no discarded nonzero digit loses sticky state.
            const auto amount = std::min<std::size_t>(256 - ((position - 2) & 255U), text.size() - position);
            const auto nonzero = text.substr(position, amount).find_first_not_of('0');
            const auto zeros = nonzero == std::string_view::npos ? amount : nonzero;
            digitCount += zeros;
            integralCount += point ? 0 : zeros;
            position += zeros - 1;
            continue;
        }
        if (byte == '.' && !point)
        {
            point = true;
            continue;
        }
        const auto digit = numeric_text_detail::digit(byte);
        if (digit >= 16)
        {
            break;
        }
        if (!point)
        {
            ++integralCount;
        }
        if (first == 0 && digit != 0)
        {
            first = digit;
            firstOrdinal = digitCount;
        }
        if (first != 0)
        {
            if (kept < 16)
            {
                significand = (significand << 4U) | digit;
                ++kept;
            }
            else
            {
                sticky |= digit != 0;
            }
        }
        ++digitCount;
    }
    if (digitCount == 0)
    {
        return std::unexpected(ParseError::InvalidText);
    }
    const bool hasExponent = position != text.size() && (text[position] == 'p' || text[position] == 'P');
    if constexpr (RequireExponent)
    {
        if (!hasExponent)
        {
            return std::unexpected(ParseError::InvalidText);
        }
    }
    bool exponentNegative = false;
    numeric_text_detail::ExponentMagnitude exponent;
    if (hasExponent)
    {
        const auto marker = position;
        ++position;
        if (position != text.size() && (text[position] == '-' || text[position] == '+'))
        {
            exponentNegative = text[position++] == '-';
        }
        const auto firstDigit = position;
        for (; position < text.size(); ++position)
        {
            if ((position & 255U) == 0)
            {
                checkpoint(static_cast<std::uint64_t>(std::min<std::size_t>(256, text.size() - position)));
            }
            if (text[position] < '0' || text[position] > '9')
            {
                break;
            }
            exponent.append(static_cast<std::uint32_t>(text[position] - '0'));
        }
        if constexpr (RequireExponent)
        {
            if (position == firstDigit || position != text.size())
            {
                return std::unexpected(ParseError::InvalidText);
            }
        }
        else if (position == firstDigit)
        {
            position = marker;
            exponentNegative = false;
        }
    }
    if constexpr (!RequireExponent)
    {
        if (consumed != nullptr)
        {
            *consumed = static_cast<std::uint64_t>(position) + signBytes;
        }
    }
    const UInt sign = negative ? signBit : UInt{0};
    if (first == 0)
    {
        return std::bit_cast<Float>(sign);
    }
    const bool distanceNegative = integralCount <= firstOrdinal;
    const auto distance = distanceNegative ? firstOrdinal + 1 - integralCount : integralCount - firstOrdinal - 1;
    auto highest = numeric_text_detail::combineExponent(exponent, exponentNegative, distance, distanceNegative) +
                   static_cast<std::int32_t>(std::bit_width(first)) - 1;
    constexpr auto minimum = std::numeric_limits<Float>::min_exponent - 1;
    constexpr auto maximum = std::numeric_limits<Float>::max_exponent - 1;
    if (highest > maximum)
    {
        return std::unexpected(ParseError::OutOfRange);
    }
    const auto quantum = std::max(highest, minimum) - fraction;
    const auto shift = static_cast<std::int32_t>(std::bit_width(significand)) - 1 - (highest - quantum);
    std::uint64_t rounded = 0;
    if (shift <= 0)
    {
        rounded = significand << static_cast<std::uint32_t>(-shift);
    }
    else if (shift <= 64)
    {
        rounded = shift == 64 ? 0 : significand >> static_cast<std::uint32_t>(shift);
        const auto guard = (significand >> static_cast<std::uint32_t>(shift - 1)) & 1U;
        const auto below = significand & ((std::uint64_t{1} << static_cast<std::uint32_t>(shift - 1)) - 1);
        rounded += guard != 0 && (below != 0 || sticky || (rounded & 1U) != 0) ? 1U : 0U;
    }
    UInt encoded = 0;
    if (highest < minimum)
    {
        encoded = static_cast<UInt>(rounded);
    }
    else
    {
        if (rounded == (std::uint64_t{1} << (fraction + 1)))
        {
            rounded >>= 1U;
            ++highest;
        }
        if (highest > maximum)
        {
            return std::unexpected(ParseError::OutOfRange);
        }
        encoded = static_cast<UInt>((static_cast<std::uint64_t>(highest + maximum) << fraction) |
                                    (rounded & ((std::uint64_t{1} << fraction) - 1)));
    }
    return std::bit_cast<Float>(static_cast<UInt>(sign | encoded));
}

template <class Value> struct ParsedPrefix
{
    Value value;
    std::uint64_t consumed;
};

template <class Integer, class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<ParsedPrefix<Integer>, ParseError>
parseIntegerPrefix(std::string_view text, std::uint32_t radix, Checkpoint checkpoint = {})
{
    if (radix < 2 || radix > 36)
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    std::size_t start = 0;
    while (start < text.size() && numeric_text_detail::whitespace(text[start]))
    {
        numeric_text_detail::scanCheckpoint(start, text.size(), checkpoint);
        ++start;
    }
    auto end = start;
    const bool negative = end < text.size() && text[end] == '-';
    if (end < text.size() && (text[end] == '+' || text[end] == '-'))
    {
        ++end;
    }
    if (negative && !std::is_signed_v<Integer>)
    {
        return std::unexpected(ParseError::InvalidText);
    }
    const auto first = end;
    const auto maximum = static_cast<std::uint64_t>(std::numeric_limits<Integer>::max());
    const auto limit = maximum + (negative ? std::uint64_t{1} : std::uint64_t{0});
    const auto quotient = limit / radix;
    const auto remainder = limit % radix;
    std::uint64_t magnitude = 0;
    bool overflow = false;
    while (end < text.size())
    {
        numeric_text_detail::scanCheckpoint(end, text.size(), checkpoint);
        const auto digit = numeric_text_detail::digit(text[end]);
        if (digit >= radix)
        {
            break;
        }
        if (!overflow)
        {
            overflow = magnitude > quotient || (magnitude == quotient && digit > remainder);
            if (!overflow)
            {
                magnitude = magnitude * radix + digit;
            }
        }
        ++end;
    }
    if (end == first)
    {
        return std::unexpected(ParseError::InvalidText);
    }
    if (overflow)
    {
        return std::unexpected(ParseError::OutOfRange);
    }
    Integer value = 0;
    if constexpr (std::is_signed_v<Integer>)
    {
        value = negative ? (magnitude == maximum + 1 ? std::numeric_limits<Integer>::min()
                                                     : static_cast<Integer>(-static_cast<std::int64_t>(magnitude)))
                         : static_cast<Integer>(magnitude);
    }
    else
    {
        value = static_cast<Integer>(magnitude);
    }
    return ParsedPrefix<Integer>{value, static_cast<std::uint64_t>(end)};
}

template <class Integer, class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<ParsedPrefix<Integer>, ParseError> parseIntegerNumberPrefix(std::string_view text,
                                                                                        Checkpoint checkpoint = {})
{
    static_assert(std::is_integral_v<Integer> && !std::is_same_v<Integer, bool> && sizeof(Integer) <= 8);
    std::size_t start = 0;
    while (start < text.size() && numeric_text_detail::whitespace(text[start]))
    {
        numeric_text_detail::scanCheckpoint(start, text.size(), checkpoint);
        ++start;
    }
    const bool negative = start < text.size() && text[start] == '-';
    if (start < text.size() && (text[start] == '+' || text[start] == '-'))
    {
        ++start;
    }
    if (start == text.size() || (negative && !std::is_signed_v<Integer>))
    {
        return std::unexpected(ParseError::InvalidText);
    }
    std::uint32_t radix = text[start] == '0' ? 8U : 10U;
    if (radix == 8 && text.size() - start >= 3 && (text[start + 1] == 'x' || text[start + 1] == 'X') &&
        numeric_text_detail::digit(text[start + 2]) < 16)
    {
        radix = 16;
        start += 2;
    }
    // The shared parser must begin at a digit: otherwise its independent
    // whitespace/sign grammar could admit a second sign or embedded whitespace.
    if (numeric_text_detail::digit(text[start]) >= radix)
    {
        return std::unexpected(ParseError::InvalidText);
    }
    using Unsigned = std::make_unsigned_t<Integer>;
    // The already skipped prefix is not rescanned. Reuse the existing checked
    // magnitude scan, including overflow-tail scanning and bounded checkpoints.
    const auto parsed = parseIntegerPrefix<Unsigned>(text.substr(start), radix, checkpoint);
    if (!parsed)
    {
        return std::unexpected(parsed.error());
    }
    const auto magnitude = static_cast<std::uint64_t>(parsed->value);
    const auto maximum = static_cast<std::uint64_t>(std::numeric_limits<Integer>::max());
    const auto limit = maximum + (negative ? std::uint64_t{1} : std::uint64_t{0});
    if (magnitude > limit)
    {
        return std::unexpected(ParseError::OutOfRange);
    }
    Integer value = 0;
    if constexpr (std::is_signed_v<Integer>)
    {
        value = negative ? (magnitude == maximum + 1 ? std::numeric_limits<Integer>::min()
                                                     : static_cast<Integer>(-static_cast<std::int64_t>(magnitude)))
                         : static_cast<Integer>(magnitude);
    }
    else
    {
        value = static_cast<Integer>(magnitude);
    }
    return ParsedPrefix<Integer>{value, static_cast<std::uint64_t>(start) + parsed->consumed};
}

template <class Float, class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<ParsedPrefix<Float>, ParseError> parseFloatPrefix(std::string_view text,
                                                                              Checkpoint checkpoint = {})
{
    std::size_t start = 0;
    while (start < text.size() && numeric_text_detail::whitespace(text[start]))
    {
        numeric_text_detail::scanCheckpoint(start, text.size(), checkpoint);
        ++start;
    }
    auto end = start;
    if (end < text.size() && (text[end] == '+' || text[end] == '-'))
    {
        ++end;
    }
    if (text.substr(start).starts_with("nan"))
    {
        end = start + 3;
    }
    else if (text.substr(end).starts_with("inf"))
    {
        end += 3;
    }
    else
    {
        while (end < text.size() && text[end] >= '0' && text[end] <= '9')
        {
            numeric_text_detail::scanCheckpoint(end, text.size(), checkpoint);
            ++end;
        }
        if (end < text.size() && text[end] == '.')
        {
            ++end;
            while (end < text.size() && text[end] >= '0' && text[end] <= '9')
            {
                numeric_text_detail::scanCheckpoint(end, text.size(), checkpoint);
                ++end;
            }
        }
        if (end < text.size() && (text[end] == 'e' || text[end] == 'E'))
        {
            auto exponent = end + 1;
            if (exponent < text.size() && (text[exponent] == '+' || text[exponent] == '-'))
            {
                ++exponent;
            }
            const auto digits = exponent;
            while (exponent < text.size() && text[exponent] >= '0' && text[exponent] <= '9')
            {
                numeric_text_detail::scanCheckpoint(exponent, text.size(), checkpoint);
                ++exponent;
            }
            if (exponent != digits)
            {
                end = exponent;
            }
        }
    }
    const auto value = parseFloat<Float>(text.substr(start, end - start), checkpoint);
    return value ? std::expected<ParsedPrefix<Float>, ParseError>{{*value, static_cast<std::uint64_t>(end)}}
                 : std::unexpected(value.error());
}

template <class Float, class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<ParsedPrefix<Float>, ParseError> parseNumberPrefix(std::string_view text,
                                                                               Checkpoint checkpoint = {})
{
    std::size_t start = 0;
    while (start < text.size() && numeric_text_detail::whitespace(text[start]))
    {
        numeric_text_detail::scanCheckpoint(start, text.size(), checkpoint);
        ++start;
    }
    auto position = start;
    const bool negative = position < text.size() && text[position] == '-';
    if (position < text.size() && (text[position] == '+' || text[position] == '-'))
    {
        ++position;
    }
    const auto word = [&](std::string_view expected)
    {
        if (expected.size() > text.size() - position)
        {
            return false;
        }
        for (std::size_t index = 0; index < expected.size(); ++index)
        {
            const auto byte = text[position + index];
            const auto lower = byte >= 'A' && byte <= 'Z' ? static_cast<char>(byte + ('a' - 'A')) : byte;
            if (lower != expected[index])
            {
                return false;
            }
        }
        return true;
    };
    if (word("inf"))
    {
        position += word("infinity") ? 8 : 3;
        const auto value = std::numeric_limits<Float>::infinity();
        return ParsedPrefix<Float>{negative ? -value : value, static_cast<std::uint64_t>(position)};
    }
    if (word("nan"))
    {
        position += 3;
        auto end = position;
        if (position < text.size() && text[position] == '(')
        {
            auto payload = position + 1;
            while (payload < text.size() && (numeric_text_detail::digit(text[payload]) < 36 || text[payload] == '_'))
            {
                numeric_text_detail::scanCheckpoint(payload, text.size(), checkpoint);
                ++payload;
            }
            if (payload < text.size() && text[payload] == ')')
            {
                end = payload + 1;
            }
        }
        return ParsedPrefix<Float>{std::numeric_limits<Float>::quiet_NaN(), static_cast<std::uint64_t>(end)};
    }
    if (text.size() - position >= 2 && text[position] == '0' &&
        (text[position + 1] == 'x' || text[position + 1] == 'X'))
    {
        std::uint64_t consumed = 0;
        const auto value = parseHexFloat<Float, false>(text.substr(start), checkpoint, &consumed);
        if (value)
        {
            return ParsedPrefix<Float>{*value, consumed + static_cast<std::uint64_t>(start)};
        }
        if (value.error() != ParseError::InvalidText)
        {
            return std::unexpected(value.error());
        }
    }
    // The existing decimal-only scanner retains its strict grammar and rounding
    // implementation. No copied or appended string is required for either form.
    const auto decimal = parseFloatPrefix<Float>(text.substr(start), checkpoint);
    return decimal
               ? std::expected<ParsedPrefix<Float>, ParseError>{{decimal->value,
                                                                 decimal->consumed + static_cast<std::uint64_t>(start)}}
               : std::unexpected(decimal.error());
}
} // namespace litrity::runtime::stdlib
