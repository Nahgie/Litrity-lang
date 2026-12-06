#pragma once

#include "Runtime/MathFunctions.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <expected>

namespace litrity::runtime
{
// Exact binary decomposition and scaling use only bounded unsigned arithmetic.
// They neither allocate nor depend on the host floating environment or libm.
template <mathDetails::Float T> [[nodiscard]] inline T scaleBinary(T value, std::int64_t exponent) noexcept
{
    using Arithmetic = detail::BinaryArithmetic<T>;
    using Bits = typename Arithmetic::Bits;
    const auto bits = std::bit_cast<Bits>(value);
    const auto magnitude = bits & ~Arithmetic::kSign;
    if (magnitude == 0 || magnitude == Arithmetic::kInfinity)
    {
        return value;
    }
    if (magnitude > Arithmetic::kInfinity)
    {
        return std::bit_cast<T>(Arithmetic::kNan);
    }
    const auto sign = bits & Arithmetic::kSign;
    // Larger shifts already force overflow or round below half the least
    // subnormal for both supported formats. Clamp before any signed addition.
    const auto shift = static_cast<std::int32_t>(std::clamp<std::int64_t>(exponent, -4096, 4096));
    const auto field = static_cast<std::int32_t>(magnitude >> Arithmetic::kFractionBits);
    const auto scaledField = field + shift;
    if (field != 0 && scaledField > 0)
    {
        if (scaledField >= 2 * Arithmetic::kBias + 1)
        {
            return std::bit_cast<T>(static_cast<Bits>(sign | Arithmetic::kInfinity));
        }
        // Normal-to-normal scaling is an exact exponent-field replacement.
        return std::bit_cast<T>(static_cast<Bits>(sign | (magnitude & Arithmetic::kFractionMask) |
                                                  (static_cast<Bits>(scaledField) << Arithmetic::kFractionBits)));
    }
    const auto decoded = Arithmetic::decode(magnitude);
    return std::bit_cast<T>(Arithmetic::round(sign, decoded.exponent + shift, decoded.significand << 3));
}

template <mathDetails::Float T> [[nodiscard]] inline T splitExponent(T value, std::int32_t& exponent) noexcept
{
    using Arithmetic = detail::BinaryArithmetic<T>;
    using Bits = typename Arithmetic::Bits;
    const auto bits = std::bit_cast<Bits>(value);
    const auto magnitude = bits & ~Arithmetic::kSign;
    if (magnitude == 0 || magnitude >= Arithmetic::kInfinity)
    {
        exponent = 0;
        return magnitude > Arithmetic::kInfinity ? std::bit_cast<T>(Arithmetic::kNan) : value;
    }
    const auto decoded = Arithmetic::decode(magnitude);
    exponent = decoded.exponent + 1;
    const auto fraction = static_cast<Bits>(decoded.significand) & Arithmetic::kFractionMask;
    const auto field = static_cast<Bits>(Arithmetic::kBias - 1) << Arithmetic::kFractionBits;
    return std::bit_cast<T>(static_cast<Bits>((bits & Arithmetic::kSign) | field | fraction));
}

template <mathDetails::Float T> [[nodiscard]] inline T splitFraction(T value, T& integral) noexcept
{
    using Arithmetic = detail::BinaryArithmetic<T>;
    using Bits = typename Arithmetic::Bits;
    const auto bits = std::bit_cast<Bits>(value);
    const auto magnitude = bits & ~Arithmetic::kSign;
    const auto sign = bits & Arithmetic::kSign;
    if (magnitude > Arithmetic::kInfinity)
    {
        integral = std::bit_cast<T>(Arithmetic::kNan);
        return integral;
    }
    const auto exponent = static_cast<std::int32_t>(magnitude >> Arithmetic::kFractionBits) - Arithmetic::kBias;
    if (exponent < 0)
    {
        integral = std::bit_cast<T>(sign);
        return value;
    }
    if (exponent >= static_cast<std::int32_t>(Arithmetic::kFractionBits))
    {
        integral = value;
        return std::bit_cast<T>(sign);
    }
    const auto distance = Arithmetic::kFractionBits - static_cast<std::uint32_t>(exponent);
    const auto mask = static_cast<Bits>((Bits{1} << distance) - 1);
    integral = std::bit_cast<T>(static_cast<Bits>(bits & ~mask));
    // Here 1 <= abs(value) < 2^fractionBits and integral has the same sign.
    // Sterbenz subtraction is exact; its nonzero result is at least
    // 2^-fractionBits, hence normal in either format under every FP mode.
    // Restore the input sign explicitly for exact cancellation in any mode.
    const auto residual = std::bit_cast<Bits>(static_cast<T>(value - integral));
    return std::bit_cast<T>(static_cast<Bits>((residual & ~Arithmetic::kSign) | sign));
}

template <mathDetails::Float T>
[[nodiscard]] inline std::expected<std::int32_t, MathError> integerExponent(T value) noexcept
{
    using Arithmetic = detail::BinaryArithmetic<T>;
    const auto magnitude = std::bit_cast<typename Arithmetic::Bits>(value) & ~Arithmetic::kSign;
    if (magnitude == 0)
    {
        return std::unexpected(MathError::Pole);
    }
    if (magnitude >= Arithmetic::kInfinity)
    {
        return std::unexpected(MathError::Domain);
    }
    return Arithmetic::decode(magnitude).exponent;
}

template <mathDetails::Float T>
[[nodiscard]] inline std::expected<T, MathError> quotientRemainder(T first, T second, std::int32_t& quotient) noexcept
{
    using Arithmetic = detail::BinaryArithmetic<T>;
    using Bits = typename Arithmetic::Bits;
    constexpr std::uint64_t kQuotientMask = 0x7fffffff;
    const auto firstBits = std::bit_cast<Bits>(first);
    const auto secondBits = std::bit_cast<Bits>(second);
    const auto firstMagnitude = firstBits & ~Arithmetic::kSign;
    const auto secondMagnitude = secondBits & ~Arithmetic::kSign;
    if (firstMagnitude > Arithmetic::kInfinity || secondMagnitude > Arithmetic::kInfinity)
    {
        quotient = 0;
        return std::bit_cast<T>(Arithmetic::kNan);
    }
    if (firstMagnitude == Arithmetic::kInfinity || secondMagnitude == 0)
    {
        return std::unexpected(MathError::Domain);
    }
    if (firstMagnitude == 0 || secondMagnitude == Arithmetic::kInfinity)
    {
        quotient = 0;
        return first;
    }
    auto sign = firstBits & Arithmetic::kSign;
    const bool negativeQuotient = ((firstBits ^ secondBits) & Arithmetic::kSign) != 0;
    const auto numerator = Arithmetic::decode(firstMagnitude);
    const auto denominator = Arithmetic::decode(secondMagnitude);
    auto distance = numerator.exponent - denominator.exponent;
    if (distance < 0)
    {
        if (distance < -1 || numerator.significand <= denominator.significand)
        {
            quotient = 0;
            return first;
        }
        quotient = negativeQuotient ? -1 : 1;
        const auto residual = (denominator.significand << 1) - numerator.significand;
        return std::bit_cast<T>(Arithmetic::round(sign ^ Arithmetic::kSign, numerator.exponent, residual << 3));
    }
    auto lowQuotient = numerator.significand / denominator.significand;
    auto residual = numerator.significand - lowQuotient * denominator.significand;
    while (distance != 0)
    {
        if (residual == 0)
        {
            lowQuotient = distance >= 31 ? 0 : (lowQuotient << distance) & kQuotientMask;
            break;
        }
        const auto chunk =
            std::min<std::uint32_t>(static_cast<std::uint32_t>(distance), 63 - Arithmetic::kFractionBits);
        const auto extended = residual << chunk;
        const auto digit = extended / denominator.significand;
        residual = extended - digit * denominator.significand;
        lowQuotient = ((lowQuotient << chunk) | digit) & kQuotientMask;
        distance -= static_cast<std::int32_t>(chunk);
    }
    const auto twiceResidual = residual << 1;
    if (twiceResidual > denominator.significand || (twiceResidual == denominator.significand && (lowQuotient & 1) != 0))
    {
        residual = denominator.significand - residual;
        sign ^= Arithmetic::kSign;
        lowQuotient = (lowQuotient + 1) & kQuotientMask;
    }
    const auto resultQuotient = static_cast<std::int32_t>(lowQuotient);
    quotient = negativeQuotient ? -resultQuotient : resultQuotient;
    return std::bit_cast<T>(Arithmetic::round(sign, denominator.exponent, residual << 3));
}
} // namespace litrity::runtime
