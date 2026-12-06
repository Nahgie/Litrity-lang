#pragma once

#include <bit>
#include <cfloat>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace litrity::runtime
{
namespace detail
{
// Round the magnitude using integer bits, independently of the host rounding
// mode and FTZ/DAZ. Signed zeros and already integral/special values survive.
// Restore Bits after arithmetic promotions before interpreting its representation.
template <typename Float, typename Bits, std::uint32_t FractionBits, std::uint32_t Bias>
[[nodiscard]] constexpr Float roundBinaryTiesToEven(Float value) noexcept
{
    static_assert(std::numeric_limits<Float>::is_iec559);
    constexpr std::uint32_t kBitCount = sizeof(Bits) * 8;
    constexpr Bits kSign = Bits{1} << (kBitCount - 1);
    constexpr Bits kOne = Bits{Bias} << FractionBits;
    constexpr Bits kHalf = (static_cast<Bits>(Bias - 1)) << FractionBits;
    const Bits bits = std::bit_cast<Bits>(value);
    const Bits sign = bits & kSign;
    const Bits magnitude = bits & ~kSign;
    const std::uint32_t exponent = static_cast<std::uint32_t>(magnitude >> FractionBits);
    if (exponent >= Bias + FractionBits)
    {
        return value;
    }
    if (exponent < Bias)
    {
        return std::bit_cast<Float>(static_cast<Bits>(sign | (magnitude > kHalf ? kOne : Bits{0})));
    }

    const std::uint32_t shift = Bias + FractionBits - exponent; // 1..FractionBits
    const Bits unit = Bits{1} << shift;
    const Bits fraction = magnitude & (unit - 1);
    Bits integral = magnitude & ~(unit - 1);
    if (fraction > unit / 2 || (fraction == unit / 2 && (integral & unit) != 0))
    {
        integral += unit;
    }
    return std::bit_cast<Float>(static_cast<Bits>(sign | integral));
}
} // namespace detail

// Round once at the destination precision. A floating intermediate can round
// twice, and a C++ integer cast need not select the specified nearest-even value.
template <typename Float, typename Integer> [[nodiscard]] constexpr Float integerToFloating(Integer value) noexcept
{
    static_assert(std::is_same_v<Float, float> || std::is_same_v<Float, double>);
    static_assert(std::is_integral_v<Integer> && !std::is_same_v<Integer, bool> && sizeof(Integer) <= 8);
    static_assert(std::numeric_limits<Float>::is_iec559);
    if constexpr (std::numeric_limits<Float>::radix == 2 &&
                  std::numeric_limits<Integer>::digits <= std::numeric_limits<Float>::digits &&
                  std::numeric_limits<Integer>::digits <= std::numeric_limits<std::int64_t>::digits)
    {
        // Every source value is exact, including the signed minimum. Keep the
        // signed intermediate so unsigned conversion helpers cannot introduce
        // negative zero under a caller's downward rounding mode.
        return static_cast<Float>(static_cast<std::int64_t>(value));
    }
    else
    {
        using Bits = std::conditional_t<std::is_same_v<Float, float>, std::uint32_t, std::uint64_t>;
        constexpr std::uint32_t kFractionBits = std::numeric_limits<Float>::digits - 1;
        constexpr std::uint32_t kBias = std::numeric_limits<Float>::max_exponent - 1;
        constexpr Bits kSign = Bits{1} << (sizeof(Bits) * 8 - 1);
        constexpr Bits kFractionMask = (Bits{1} << kFractionBits) - 1;

        bool negative = false;
        if constexpr (std::is_signed_v<Integer>)
        {
            negative = value < 0;
        }
        const auto raw = static_cast<std::uint64_t>(value);
        const std::uint64_t magnitude = negative ? std::uint64_t{0} - raw : raw;
        // Every integer through 2^precision is exact, so a direct cast is both
        // independent of rounding mode and cheaper than constructing its bits.
        if (magnitude <= (std::uint64_t{1} << (kFractionBits + 1)))
        {
            // The exact range fits int64_t. A signed cast also avoids unsigned
            // conversion helpers that obtain zero by subtraction under downward rounding.
            return static_cast<Float>(static_cast<std::int64_t>(value));
        }

        std::uint32_t exponent = static_cast<std::uint32_t>(std::bit_width(magnitude) - 1);
        const std::uint32_t shift = exponent - kFractionBits; // 1..40 for binary32, 1..11 for binary64.
        const std::uint64_t unit = std::uint64_t{1} << shift;
        const std::uint64_t remainder = magnitude & (unit - 1);
        std::uint64_t significand = magnitude >> shift;
        if (remainder > unit / 2 || (remainder == unit / 2 && (significand & 1) != 0))
        {
            ++significand;
            if (significand == (std::uint64_t{1} << (kFractionBits + 1)))
            {
                significand >>= 1;
                ++exponent;
            }
        }
        return std::bit_cast<Float>(static_cast<Bits>((negative ? kSign : Bits{0}) |
                                                      (static_cast<Bits>(exponent + kBias) << kFractionBits) |
                                                      (static_cast<Bits>(significand) & kFractionMask)));
    }
}

// Callers first validate a finite integral value in [0, 2^64). On excess-
// precision targets, decode it without a floating-to-unsigned runtime helper.
// The established range bounds the left shift to 0..11 and the right to 1..52.
[[nodiscard]] inline std::uint64_t finiteIntegralToUnsigned(double value) noexcept
{
    if constexpr (FLT_EVAL_METHOD == 0)
    {
        return static_cast<std::uint64_t>(value);
    }
    else
    {
        const auto bits = std::bit_cast<std::uint64_t>(value);
        const std::uint32_t encodedExponent = static_cast<std::uint32_t>((bits >> 52) & 0x7ff);
        if (encodedExponent == 0)
        {
            return 0;
        }
        const std::uint32_t exponent = encodedExponent - 1023;
        const std::uint64_t significand = (bits & std::uint64_t{0x000fffffffffffff}) | (std::uint64_t{1} << 52);
        return exponent < 52 ? significand >> (52 - exponent) : significand << (exponent - 52);
    }
}

// magnitudeBits is the validated integer width minus its sign bit (7..64).
// The exclusive power-of-two bound remains exact even when the maximum does not.
[[nodiscard]] constexpr double integerUpperExclusive(std::uint32_t magnitudeBits) noexcept
{
    const std::uint64_t bits = static_cast<std::uint64_t>(1023 + magnitudeBits) << 52;
    return std::bit_cast<double>(bits);
}

[[nodiscard]] constexpr float roundTiesToEven(float value) noexcept
{
    return detail::roundBinaryTiesToEven<float, std::uint32_t, 23, 127>(value);
}

[[nodiscard]] constexpr double roundTiesToEven(double value) noexcept
{
    return detail::roundBinaryTiesToEven<double, std::uint64_t, 52, 1023>(value);
}
} // namespace litrity::runtime
