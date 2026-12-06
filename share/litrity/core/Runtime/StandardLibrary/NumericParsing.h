#pragma once

#include "Runtime/StandardLibrary/Kernel.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>

namespace litrity::runtime::stdlib
{
template <class Integer, class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<Integer, ParseError>
parseInteger(std::string_view text, std::uint32_t radix, Checkpoint checkpoint = {})
{
    static_assert(std::is_integral_v<Integer> && !std::is_same_v<Integer, bool> && sizeof(Integer) <= 8);
    if (radix < 2 || radix > 36)
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    if (text.empty())
    {
        return std::unexpected(ParseError::InvalidText);
    }
    const bool negative = text.front() == '-';
    if (negative || text.front() == '+')
    {
        text.remove_prefix(1);
    }
    if (text.empty() || (negative && !std::is_signed_v<Integer>))
    {
        return std::unexpected(ParseError::InvalidText);
    }
    const std::uint64_t maximum = static_cast<std::uint64_t>(std::numeric_limits<Integer>::max());
    const std::uint64_t limit = maximum + (negative ? std::uint64_t{1} : std::uint64_t{0});
    const std::uint64_t quotient = limit / radix;
    const std::uint64_t remainder = limit % radix;
    std::uint64_t magnitude = 0;
    bool overflow = false;
    std::size_t position = 0;
    for (const char character : text)
    {
        if ((position & 255U) == 0)
        {
            checkpoint(static_cast<std::uint64_t>(text.size() - position < 256 ? text.size() - position : 256));
        }
        ++position;
        const auto byte = static_cast<std::uint8_t>(character);
        const std::uint32_t digit = byte >= '0' && byte <= '9'   ? byte - '0'
                                    : byte >= 'a' && byte <= 'z' ? byte - 'a' + 10U
                                    : byte >= 'A' && byte <= 'Z' ? byte - 'A' + 10U
                                                                 : 36U;
        if (digit >= radix)
        {
            return std::unexpected(ParseError::InvalidText);
        }
        if (!overflow)
        {
            overflow = magnitude > quotient || (magnitude == quotient && digit > remainder);
            if (!overflow)
            {
                magnitude = magnitude * radix + digit;
            }
        }
    }
    if (overflow)
    {
        return std::unexpected(ParseError::OutOfRange);
    }
    if constexpr (std::is_signed_v<Integer>)
    {
        if (negative)
        {
            if (magnitude == maximum + 1)
            {
                return std::numeric_limits<Integer>::min();
            }
            return static_cast<Integer>(-static_cast<std::int64_t>(magnitude));
        }
    }
    return static_cast<Integer>(magnitude);
}

namespace parsing_detail
{
struct Decimal
{
    std::string_view digits;
    std::size_t first = 0;
    std::size_t last = 0;
    std::int32_t exponent = 0;
    std::int32_t lastExponent = 0;
    bool negative = false;
    bool zero = true;
};

[[nodiscard]] inline std::int32_t
combineExponent(bool firstNegative, std::uint64_t first, bool secondNegative, std::uint64_t second) noexcept
{
    constexpr std::uint64_t kLimit = 4096;
    bool negative = firstNegative;
    std::uint64_t magnitude = 0;
    if (firstNegative == secondNegative)
    {
        magnitude = first >= kLimit || second >= kLimit ? kLimit : first + second;
    }
    else if (first >= second)
    {
        magnitude = first - second;
    }
    else
    {
        negative = secondNegative;
        magnitude = second - first;
    }
    const auto bounded = static_cast<std::int32_t>(magnitude > kLimit ? kLimit : magnitude);
    return negative ? -bounded : bounded;
}

enum class DecimalUse : std::uint8_t
{
    General,
    ValidatedJsonInteger
};

template <DecimalUse Use = DecimalUse::General, class Checkpoint>
[[nodiscard]] std::expected<Decimal, ParseError> scanDecimal(std::string_view text, Checkpoint checkpoint)
{
    Decimal result;
    result.negative = text.front() == '-';
    if (result.negative || text.front() == '+')
    {
        text.remove_prefix(1);
    }
    if (text.empty())
    {
        return std::unexpected(ParseError::InvalidText);
    }
    std::size_t cursor = 0;
    std::size_t digitCount = 0;
    std::size_t integralCount = 0;
    std::size_t firstOrdinal = 0;
    std::size_t lastOrdinal = 0;
    bool point = false;
    for (; cursor < text.size(); ++cursor)
    {
        if ((cursor & 255U) == 0)
        {
            checkpoint(static_cast<std::uint64_t>(text.size() - cursor < 256 ? text.size() - cursor : 256));
            if constexpr (Use == DecimalUse::ValidatedJsonInteger)
            {
                // A full block of ASCII zeros moves the decimal point's digit
                // counts but cannot change the first or last significant digit.
                static constexpr auto zeros = []
                {
                    std::array<char, 256> block{};
                    block.fill('0');
                    return block;
                }();
                if (text.size() - cursor >= zeros.size() &&
                    text.compare(cursor, zeros.size(), zeros.data(), zeros.size()) == 0)
                {
                    digitCount += zeros.size();
                    if (!point)
                    {
                        integralCount += zeros.size();
                    }
                    cursor += zeros.size() - 1;
                    continue;
                }
            }
        }
        const char character = text[cursor];
        if (character == '.')
        {
            if (point)
            {
                return std::unexpected(ParseError::InvalidText);
            }
            point = true;
            continue;
        }
        if (character < '0' || character > '9')
        {
            break;
        }
        if (!point)
        {
            ++integralCount;
        }
        if (character != '0')
        {
            if (result.zero)
            {
                firstOrdinal = digitCount;
                result.first = cursor;
                result.zero = false;
            }
            if constexpr (Use == DecimalUse::ValidatedJsonInteger)
            {
                // An exponent moves the point but cannot shorten the span
                // between nonzero digits. No 64-bit integer spans 21 digits.
                if (digitCount - firstOrdinal >= 20)
                {
                    // The current block was already charged. In validated JSON
                    // the only sign after the mantissa starts is an exponent
                    // sign, which the ordinary scanner steps over uncharged.
                    auto block = cursor - cursor % 256;
                    while (text.size() - block > 256)
                    {
                        block += 256;
                        if (text[block] != '+' && text[block] != '-')
                        {
                            checkpoint(static_cast<std::uint64_t>(std::min<std::size_t>(256, text.size() - block)));
                        }
                    }
                    return std::unexpected(ParseError::OutOfRange);
                }
            }
            lastOrdinal = digitCount;
            result.last = cursor;
        }
        ++digitCount;
    }
    if (digitCount == 0)
    {
        return std::unexpected(ParseError::InvalidText);
    }
    result.digits = text.substr(0, cursor);
    bool exponentNegative = false;
    std::uint64_t exponent = 0;
    if (cursor != text.size())
    {
        if (text[cursor] != 'e' && text[cursor] != 'E')
        {
            return std::unexpected(ParseError::InvalidText);
        }
        ++cursor;
        if (cursor < text.size() && (text[cursor] == '+' || text[cursor] == '-'))
        {
            exponentNegative = text[cursor] == '-';
            ++cursor;
        }
        if (cursor == text.size())
        {
            return std::unexpected(ParseError::InvalidText);
        }
        const std::uint64_t length = static_cast<std::uint64_t>(text.size());
        const std::uint64_t limit = length > std::numeric_limits<std::uint64_t>::max() - 4096
                                        ? std::numeric_limits<std::uint64_t>::max()
                                        : length + 4096;
        for (; cursor < text.size(); ++cursor)
        {
            if ((cursor & 255U) == 0)
            {
                checkpoint(static_cast<std::uint64_t>(text.size() - cursor < 256 ? text.size() - cursor : 256));
            }
            const char character = text[cursor];
            if (character < '0' || character > '9')
            {
                return std::unexpected(ParseError::InvalidText);
            }
            const auto digit = static_cast<std::uint32_t>(character - '0');
            exponent = exponent > (limit - digit) / 10 ? limit : exponent * 10 + digit;
        }
    }
    if (!result.zero)
    {
        const bool shiftNegative = integralCount <= firstOrdinal;
        const auto shift = static_cast<std::uint64_t>(shiftNegative ? firstOrdinal + 1 - integralCount
                                                                    : integralCount - firstOrdinal - 1);
        result.exponent = combineExponent(exponentNegative, exponent, shiftNegative, shift);
        const bool lastNegative = integralCount <= lastOrdinal;
        const auto lastShift = static_cast<std::uint64_t>(lastNegative ? lastOrdinal + 1 - integralCount
                                                                       : integralCount - lastOrdinal - 1);
        result.lastExponent = combineExponent(exponentNegative, exponent, lastNegative, lastShift);
    }
    return result;
}

inline constexpr std::uint64_t kDecimalLimbBase = 1000000000;

template <std::size_t Capacity>
constexpr void
multiplyDecimalLimbs(std::array<std::uint32_t, Capacity>& limbs, std::size_t& count, std::uint32_t factor) noexcept
{
    std::uint64_t carry = 0;
    for (std::size_t index = 0; index < count; ++index)
    {
        const auto product = static_cast<std::uint64_t>(limbs[index]) * factor + carry;
        limbs[index] = static_cast<std::uint32_t>(product % kDecimalLimbBase);
        carry = product / kDecimalLimbBase;
    }
    if (carry != 0)
    {
        limbs[count++] = static_cast<std::uint32_t>(carry);
    }
}

template <std::uint32_t Factor, std::uint32_t Step>
constexpr void advanceDecimalPower(std::array<std::uint32_t, 128>& limbs, std::size_t& count) noexcept
{
    constexpr auto batch = Factor == 5 ? 12U : 29U;
    std::uint32_t remaining = Step;
    while (remaining != 0)
    {
        const auto amount = std::min(remaining, batch);
        std::uint32_t factor = 1;
        for (std::uint32_t index = 0; index < amount; ++index)
        {
            factor *= Factor;
        }
        multiplyDecimalLimbs(limbs, count, factor);
        remaining -= amount;
    }
}

template <std::uint32_t Factor, std::uint32_t Step, std::size_t Rows>
[[nodiscard]] consteval std::size_t decimalPowerTableSize()
{
    std::array<std::uint32_t, 128> limbs{};
    limbs[0] = 1;
    std::size_t count = 1;
    std::size_t total = 0;
    for (std::size_t row = 0; row < Rows; ++row)
    {
        total += count;
        advanceDecimalPower<Factor, Step>(limbs, count);
    }
    return total;
}

template <std::uint32_t Factor, std::uint32_t Step, std::size_t Rows> class DecimalPowerTable
{
public:
    consteval DecimalPowerTable()
    {
        std::array<std::uint32_t, 128> limbs{};
        limbs[0] = 1;
        std::size_t count = 1;
        std::size_t position = 0;
        for (std::size_t row = 0; row < Rows; ++row)
        {
            offsets_[row] = static_cast<std::uint16_t>(position);
            for (std::size_t index = 0; index < count; ++index)
            {
                digits_[position++] = limbs[index];
            }
            advanceDecimalPower<Factor, Step>(limbs, count);
        }
        offsets_[Rows] = static_cast<std::uint16_t>(position);
    }

    [[nodiscard]] std::span<const std::uint32_t> row(std::size_t index) const noexcept
    {
        return {digits_.data() + offsets_[index], static_cast<std::size_t>(offsets_[index + 1] - offsets_[index])};
    }

private:
    static constexpr auto kDigits = decimalPowerTableSize<Factor, Step, Rows>();
    static_assert(kDigits <= std::numeric_limits<std::uint16_t>::max());
    std::array<std::uint32_t, kDigits> digits_{};
    std::array<std::uint16_t, Rows + 1> offsets_{};
};

// Compact exact powers are constant-initialized read-only data, with no cold
// allocator/cache setup. Small exponents bypass these tables entirely.
inline constexpr DecimalPowerTable<5, 48, 23> kFractionalPowers;
inline constexpr DecimalPowerTable<2, 116, 9> kIntegralPowers;

// Exact binary midpoint expansion is bounded by binary64's 1075 fractional bits.
// It is only needed for range boundaries and possible decimal halfway values;
// ordinary decimal inputs use the standard correctly rounded conversion directly.
class BinaryDecimal
{
public:
    struct Expansion
    {
        std::size_t length;
        std::int32_t exponent;
    };

    BinaryDecimal(const BinaryDecimal&) = delete;
    BinaryDecimal& operator=(const BinaryDecimal&) = delete;

    [[nodiscard]] std::string_view digits() const noexcept
    {
        return {bytes_.data(), expansion_.length};
    }

    [[nodiscard]] std::int32_t exponent() const noexcept
    {
        return expansion_.exponent;
    }

    BinaryDecimal(std::uint64_t significand, std::int32_t exponent) noexcept
        : expansion_(write(significand, exponent, bytes_))
    {
    }

    [[nodiscard]] static Expansion
    write(std::uint64_t significand, std::int32_t exponent, std::span<char, 1152> bytes) noexcept
    {
        constexpr std::uint64_t kBase = kDecimalLimbBase;
        // Ordinary construction/copy initializes [0,count); multiplication
        // reads only that prefix and initializes each appended carry. Only
        // convolution accumulates into fresh slots, so clear its exact extent.
        std::array<std::uint32_t, 128> limbs;
        std::size_t count = 0;
        auto remaining = exponent < 0 ? -exponent : exponent;
        if ((exponent <= -96 && remaining / 48 < 23) || (exponent >= 116 && remaining / 116 < 9))
        {
            const auto step = exponent < 0 ? 48 : 116;
            const auto power = exponent < 0 ? kFractionalPowers.row(static_cast<std::size_t>(remaining / step))
                                            : kIntegralPowers.row(static_cast<std::size_t>(remaining / step));
            remaining %= step;
            if (significand == 1)
            {
                count = power.size();
                std::copy_n(power.data(), count, limbs.data());
            }
            else
            {
                std::fill_n(limbs.data(), power.size() + 3, std::uint32_t{0});
                std::size_t shift = 0;
                do
                {
                    const auto part = significand % kBase;
                    significand /= kBase;
                    std::uint64_t carry = 0;
                    for (std::size_t index = 0; index < power.size(); ++index)
                    {
                        const auto product =
                            static_cast<std::uint64_t>(power[index]) * part + limbs[index + shift] + carry;
                        limbs[index + shift] = static_cast<std::uint32_t>(product % kBase);
                        carry = product / kBase;
                    }
                    count = power.size() + shift;
                    limbs[count++] = static_cast<std::uint32_t>(carry);
                    ++shift;
                } while (significand != 0);
                while (count > 1 && limbs[count - 1] == 0)
                {
                    --count;
                }
            }
        }
        else
        {
            do
            {
                limbs[count++] = static_cast<std::uint32_t>(significand % kBase);
                significand /= kBase;
            } while (significand != 0);
        }
        // Batch exact powers while keeping (base-1)*factor+carry below u64.
        // This reduces binary64's longest fractional expansion from 1075
        // whole-limb passes to 90 without changing a single decimal digit.
        constexpr std::array<std::uint32_t, 13> kFivePowers{
            1, 5, 25, 125, 625, 3125, 15625, 78125, 390625, 1953125, 9765625, 48828125, 244140625};
        while (remaining != 0)
        {
            const auto step = std::min(remaining, exponent < 0 ? 12 : 29);
            const std::uint32_t factor =
                exponent < 0 ? kFivePowers[static_cast<std::size_t>(step)] : std::uint32_t{1} << step;
            multiplyDecimalLimbs(limbs, count, factor);
            remaining -= step;
        }
        const auto leading = std::to_chars(bytes.data(), bytes.data() + bytes.size(), limbs[count - 1]);
        auto length = static_cast<std::size_t>(leading.ptr - bytes.data());
        while (--count != 0)
        {
            std::uint32_t value = limbs[count - 1];
            for (std::size_t digit = 9; digit != 0; --digit)
            {
                bytes[length + digit - 1] = static_cast<char>('0' + value % 10);
                value /= 10;
            }
            length += 9;
        }
        return {length, static_cast<std::int32_t>(length) - 1 + (exponent < 0 ? exponent : 0)};
    }

    [[nodiscard]] std::int32_t compare(const Decimal& decimal) const noexcept
    {
        if (decimal.exponent != expansion_.exponent)
        {
            return decimal.exponent < expansion_.exponent ? -1 : 1;
        }
        std::size_t input = decimal.first;
        std::size_t target = 0;
        while (input <= decimal.last || target < expansion_.length)
        {
            if (target == expansion_.length && input <= decimal.last)
            {
                // last identifies a nonzero digit: the remaining positive tail
                // cannot equal a terminating binary expansion.
                return 1;
            }
            if (input <= decimal.last && decimal.digits[input] == '.')
            {
                ++input;
                continue;
            }
            const char left = input <= decimal.last ? decimal.digits[input++] : '0';
            const char right = target < expansion_.length ? bytes_[target++] : '0';
            if (left != right)
            {
                return left < right ? -1 : 1;
            }
        }
        return 0;
    }

private:
    // The constructor writes [0,expansion_.length); queries read only that prefix.
    // This local scratch value cannot be copied or moved with an unwritten tail.
    std::array<char, 1152> bytes_;
    Expansion expansion_;
};

struct BinaryValue
{
    std::uint64_t significand;
    std::int32_t exponent;
};

template <class Float> [[nodiscard]] constexpr BinaryValue decodePositive(std::uint64_t bits) noexcept
{
    constexpr std::uint32_t kFraction = std::numeric_limits<Float>::digits - 1;
    constexpr std::int32_t kBias = std::numeric_limits<Float>::max_exponent - 1;
    const auto exponent = static_cast<std::int32_t>(bits >> kFraction);
    const std::uint64_t fraction = bits & ((std::uint64_t{1} << kFraction) - 1);
    return {fraction | (exponent == 0 ? 0 : std::uint64_t{1} << kFraction),
            (exponent == 0 ? 1 : exponent) - kBias - static_cast<std::int32_t>(kFraction)};
}

template <class Float> [[nodiscard]] constexpr BinaryValue midpointAbove(std::uint64_t lower) noexcept
{
    const auto first = decodePositive<Float>(lower);
    const auto second = decodePositive<Float>(lower + 1);
    const auto difference = static_cast<std::uint32_t>(second.exponent - first.exponent);
    return {first.significand + (second.significand << difference), first.exponent - 1};
}

[[nodiscard]] inline bool isExactMidpoint(const Decimal& decimal, BinaryValue midpoint) noexcept
{
    const auto trailing = static_cast<std::int32_t>(std::countr_zero(midpoint.significand));
    midpoint.significand >>= trailing;
    midpoint.exponent += trailing;
    if ((midpoint.exponent < 0 && decimal.lastExponent != midpoint.exponent) ||
        (midpoint.exponent >= 0 && decimal.lastExponent < 0))
    {
        return false;
    }
    return BinaryDecimal(midpoint.significand, midpoint.exponent).compare(decimal) == 0;
}
}

template <class Float, class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<Float, ParseError> parseFloat(std::string_view text, Checkpoint checkpoint = {})
{
    static_assert(std::is_same_v<Float, float> || std::is_same_v<Float, double>);
    static_assert(std::numeric_limits<Float>::is_iec559 && std::numeric_limits<Float>::radix == 2);
    using Bits = std::conditional_t<std::is_same_v<Float, float>, std::uint32_t, std::uint64_t>;
    constexpr Bits kSign = Bits{1} << (std::numeric_limits<Bits>::digits - 1);
    constexpr Bits kInfinity = std::bit_cast<Bits>(std::numeric_limits<Float>::infinity());
    if (text == "nan")
    {
        return std::numeric_limits<Float>::quiet_NaN();
    }
    if (text == "inf" || text == "+inf")
    {
        return std::numeric_limits<Float>::infinity();
    }
    if (text == "-inf")
    {
        return -std::numeric_limits<Float>::infinity();
    }
    if (text.empty())
    {
        return std::unexpected(ParseError::InvalidText);
    }
    const auto scanned = parsing_detail::scanDecimal(text, checkpoint);
    if (!scanned)
    {
        return std::unexpected(scanned.error());
    }
    const auto& decimal = *scanned;
    const Bits sign = decimal.negative ? kSign : Bits{0};
    if (decimal.zero)
    {
        return std::bit_cast<Float>(sign);
    }
    if (text.front() == '+')
    {
        text.remove_prefix(1);
    }
    Float value = 0;
    const auto converted = std::from_chars(text.data(), text.data() + text.size(), value, std::chars_format::general);
    if (converted.ptr != text.data() + text.size())
    {
        return std::unexpected(ParseError::InternalFailure);
    }
    if (converted.ec == std::errc::result_out_of_range)
    {
        if (decimal.exponent < 0)
        {
            constexpr std::int32_t kHalfMinimum =
                std::numeric_limits<Float>::min_exponent - std::numeric_limits<Float>::digits - 1;
            const parsing_detail::BinaryDecimal halfMinimum(1, kHalfMinimum);
            if (halfMinimum.compare(decimal) <= 0)
            {
                return std::bit_cast<Float>(sign);
            }
            return std::unexpected(ParseError::InternalFailure);
        }
        const auto midpoint = parsing_detail::midpointAbove<Float>(kInfinity - 1);
        if (parsing_detail::BinaryDecimal(midpoint.significand, midpoint.exponent).compare(decimal) < 0)
        {
            return std::bit_cast<Float>(static_cast<Bits>(sign | (kInfinity - 1)));
        }
        return std::unexpected(ParseError::OutOfRange);
    }
    if (converted.ec != std::errc{})
    {
        return std::unexpected(ParseError::InternalFailure);
    }
    Bits magnitude = std::bit_cast<Bits>(value) & ~kSign;
    if (magnitude >= kInfinity)
    {
        return std::unexpected(ParseError::OutOfRange);
    }
    if (magnitude == kInfinity - 1)
    {
        const auto midpoint = parsing_detail::midpointAbove<Float>(magnitude);
        if (parsing_detail::BinaryDecimal(midpoint.significand, midpoint.exponent).compare(decimal) >= 0)
        {
            return std::unexpected(ParseError::OutOfRange);
        }
    }
    if ((magnitude & 1U) != 0)
    {
        // The C++ conversion permits either nearest value at a halfway tie.
        // Pin that otherwise ambiguous choice to the even binary significand.
        if (parsing_detail::isExactMidpoint(decimal, parsing_detail::midpointAbove<Float>(magnitude - 1)))
        {
            --magnitude;
        }
        else if (magnitude + 1 < kInfinity &&
                 parsing_detail::isExactMidpoint(decimal, parsing_detail::midpointAbove<Float>(magnitude)))
        {
            ++magnitude;
        }
    }
    return std::bit_cast<Float>(static_cast<Bits>(sign | magnitude));
}
}
