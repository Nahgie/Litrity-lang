#pragma once

#include "Runtime/MathFunctions.h"
#include "Runtime/ComplexExponentialTable.h"
#include "Runtime/ComplexLogarithmTable.h"
#include "Runtime/ComplexArctangentTable.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>

namespace litrity::runtime::complexTranscendental::boundedArithmetic
{
using mathDetails::Double;
using mathDetails::Binary;

// The representation round trip observes a materialized binary64 object.
// It is not a compiler or hardware barrier: strict FP/no contraction retain
// the individual rounded arithmetic operations. Excess-precision methods
// continue through the original general arithmetic fallback.
[[nodiscard]] inline double represented(double value) noexcept
{
    return std::bit_cast<double>(std::bit_cast<std::uint64_t>(value));
}

// The existing integer finishDouble rounds the exact sum once and returns
// +0 for an exact-zero sum. The bounded native case has the same result under
// the canonical FE state. Boundary scales and excess precision retain that kernel.
[[nodiscard]] inline std::uint64_t finishBinary64(Double value, std::int32_t exponent = 0) noexcept
{
    if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
    {
        const auto high = std::bit_cast<std::uint64_t>(value.high) & ~Binary<double>::kSign;
        const auto low = std::bit_cast<std::uint64_t>(value.low) & ~Binary<double>::kSign;
        constexpr auto kLimit = std::bit_cast<std::uint64_t>(0x1p500);
        if (high <= kLimit && low <= kLimit)
        {
            const auto result = std::bit_cast<std::uint64_t>(represented(value.high + value.low));
            if (exponent == 0)
            {
                return (result & ~Binary<double>::kSign) == 0 ? std::uint64_t{0} : result;
            }
            const auto sourceExponent = static_cast<std::int64_t>((result & ~Binary<double>::kSign) >> 52);
            const auto targetExponent = sourceExponent + static_cast<std::int64_t>(exponent);
            if (sourceExponent > 0 && targetExponent >= 2 && targetExponent <= 2045)
            {
                return (result & (Binary<double>::kSign | Binary<double>::kFractionMask)) |
                       (static_cast<std::uint64_t>(targetExponent) << 52);
            }
        }
    }
    return mathDetails::finishDouble<double>(value, exponent);
}

template <FloatingOperation Operation>
[[nodiscard]] inline double calculateBounded(double first, double second) noexcept
{
    static_assert(Operation == FloatingOperation::Add || Operation == FloatingOperation::Subtract ||
                  Operation == FloatingOperation::Multiply);
    if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
    {
        if constexpr (Operation == FloatingOperation::Add)
        {
            return represented(first + second);
        }
        else if constexpr (Operation == FloatingOperation::Subtract)
        {
            return represented(first - second);
        }
        else
        {
            return represented(first * second);
        }
    }
    else
    {
        return mathDetails::calculateBounded<Operation>(first, second);
    }
}

// Callers prove finite elementary expressions. Reduced polynomials retain
// their existing bounds; inverse composition admits wider normalized DDs.
// Multiplicand components stay below 2^508, with partials below 2^1020.
// Add/subtract inputs stay below 2^1008, with intermediates below 2^1012.
// Thus native finite-overflow checks are redundant. Binary64 rounding points
// remain; standard fma computes the once-rounded residual including underflow.
[[nodiscard]] inline double residual(double first, double second, double rounded) noexcept
{
    // The caller supplies finite multiplicands and their finite rounded
    // product. The standard fused operation rounds the exact residual once,
    // including gradual underflow; exact cancellation is positive zero.
    return std::fma(first, second, -rounded);
}

[[nodiscard]] inline Double twoSum(double first, double second) noexcept
{
    const auto high = calculateBounded<FloatingOperation::Add>(first, second);
    const auto representedSecond = calculateBounded<FloatingOperation::Subtract>(high, first);
    const auto low = calculateBounded<FloatingOperation::Add>(
        calculateBounded<FloatingOperation::Subtract>(
            first, calculateBounded<FloatingOperation::Subtract>(high, representedSecond)),
        calculateBounded<FloatingOperation::Subtract>(second, representedSecond));
    return {high, low};
}

[[nodiscard]] inline Double quickSum(double first, double second) noexcept
{
    // The caller establishes |first| >= |second|.
    const auto high = calculateBounded<FloatingOperation::Add>(first, second);
    const auto low = calculateBounded<FloatingOperation::Subtract>(
        second, calculateBounded<FloatingOperation::Subtract>(high, first));
    return {high, low};
}

[[nodiscard]] inline Double add(Double first, Double second) noexcept
{
    const auto primary = twoSum(first.high, second.high);
    if (first.low == 0 && second.low == 0)
    {
        return primary;
    }
    const auto residual = calculateBounded<FloatingOperation::Add>(first.low, second.low);
    const auto low = calculateBounded<FloatingOperation::Add>(primary.low, residual);
    return (std::bit_cast<std::uint64_t>(primary.high) & ~Binary<double>::kSign) >=
                   (std::bit_cast<std::uint64_t>(low) & ~Binary<double>::kSign)
               ? quickSum(primary.high, low)
               : twoSum(primary.high, low);
}

[[nodiscard]] inline Double subtract(Double first, Double second) noexcept
{
    return boundedArithmetic::add(first, mathDetails::negate(second));
}

[[nodiscard]] inline Double multiply(Double first, Double second) noexcept
{
    const auto high = calculateBounded<FloatingOperation::Multiply>(first.high, second.high);
    const auto productError = residual(first.high, second.high, high);
    if (first.low == 0)
    {
        if (second.low == 0)
        {
            return {high, productError};
        }
        const auto low = calculateBounded<FloatingOperation::Add>(
            productError, calculateBounded<FloatingOperation::Multiply>(first.high, second.low));
        return quickSum(high, low);
    }
    if (second.low == 0)
    {
        const auto low = calculateBounded<FloatingOperation::Add>(
            productError, calculateBounded<FloatingOperation::Multiply>(first.low, second.high));
        return quickSum(high, low);
    }
    const auto cross =
        calculateBounded<FloatingOperation::Add>(calculateBounded<FloatingOperation::Multiply>(first.high, second.low),
                                                 calculateBounded<FloatingOperation::Multiply>(first.low, second.high));
    const auto low = calculateBounded<FloatingOperation::Add>(
        productError,
        calculateBounded<FloatingOperation::Add>(cross,
                                                 calculateBounded<FloatingOperation::Multiply>(first.low, second.low)));
    return quickSum(high, low);
}

// Used only after complex exp/log/atan range reduction: |input| < 1,
// coefficient magnitudes <= 2, accumulated component magnitudes < 8.
template <std::size_t Compensated, std::size_t Terms, std::size_t Size>
[[nodiscard]] inline Double polynomial(Double input, const std::array<Double, Size>& coefficients) noexcept
{
    static_assert(Terms <= Size && Terms > Compensated);
    double high = coefficients[Terms - 1].high;
    for (std::size_t index = Terms - 1; index > Compensated; --index)
    {
        high = calculateBounded<FloatingOperation::Add>(calculateBounded<FloatingOperation::Multiply>(high, input.high),
                                                        coefficients[index - 1].high);
    }
    Double result{high, 0};
    for (std::size_t index = Compensated; index != 0; --index)
    {
        result = boundedArithmetic::add(boundedArithmetic::multiply(result, input), coefficients[index - 1]);
    }
    return result;
}

template <std::size_t Size>
[[nodiscard]] inline Double compensatedPolynomial(Double input, const std::array<Double, Size>& coefficients) noexcept
{
    auto result = coefficients.back();
    for (std::size_t index = Size - 1; index != 0; --index)
    {
        result = boundedArithmetic::add(boundedArithmetic::multiply(result, input), coefficients[index - 1]);
    }
    return result;
}

// Only the existing reduced complex angle enters: |high+low| <= pi/4.
// Its square is below 0.618; the unchanged sine/cosine coefficients are
// at most one in magnitude and every Horner component remains below four.
// Retain term counts, evaluation order, small-angle and quadrant handling.
// Identical small-angle reduction with the same constants and thresholds.
// original < 2^20 bounds the quadrant multiplier and every DD component
// below 2^22. Near-axis and large inputs keep the complete existing reducer.
[[nodiscard]] inline mathDetails::ReducedAngle reduceAngle(std::uint64_t magnitudeBits) noexcept
{
    const auto original = std::bit_cast<double>(magnitudeBits);
    if (original <= mathDetails::kQuarterPi.high)
    {
        return {Double{original, 0}, 0, 0};
    }
    if (original < 0x1p20)
    {
        const auto multiple = static_cast<std::uint32_t>(calculateBounded<FloatingOperation::Add>(
            calculateBounded<FloatingOperation::Multiply>(original, 0x1.45f306dc9c883p-1), 0.5));
        const auto reduced =
            boundedArithmetic::add(Double{original, 0},
                                   mathDetails::negate(boundedArithmetic::multiply(
                                       Double{static_cast<double>(multiple), 0}, mathDetails::kHalfPi)));
        if (std::bit_cast<std::uint64_t>(reduced.high) << 1 >= std::bit_cast<std::uint64_t>(0x1p-20) << 1)
        {
            return {reduced, 0, multiple & 3};
        }
    }
    return mathDetails::reduceAngle<double>(magnitudeBits);
}

[[nodiscard]] inline mathDetails::SineCosine sineCosine(Double reduced) noexcept
{
    const auto squared = boundedArithmetic::multiply(reduced, reduced);
    return {
        boundedArithmetic::multiply(reduced, boundedArithmetic::polynomial<1, 11>(squared, mathDetails::kSineSeries)),
        boundedArithmetic::polynomial<1, 12>(squared, mathDetails::kCosineSeries)};
}

// Reduced log/atan ratios and normalized complex angles only: finite
// |numerator| < 2^64, 0.5 <= denominator < 2^62. The corrected DD
// quotient and residual products remain below 2^128.
// Both divisions have a normal nonzero denominator and a finite result;
// gradual underflow remains correctly rounded. General DD inputs still use
// mathDetails::divide, including the logarithm's full-scale low/high correction.
[[nodiscard]] inline double reducedQuotient(double numerator, double denominator) noexcept
{
    if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
    {
        return represented(numerator / denominator);
    }
    else
    {
        return mathDetails::calculate<FloatingOperation::Divide>(numerator, denominator);
    }
}

[[nodiscard]] inline Double divideReduced(Double first, Double second) noexcept
{
    const auto high = reducedQuotient(first.high, second.high);
    const auto residual =
        boundedArithmetic::add(first, mathDetails::negate(boundedArithmetic::multiply(second, Double{high, 0})));
    const auto low = reducedQuotient(residual.high, second.high);
    return boundedArithmetic::twoSum(high, low);
}

// Same approximation, coefficients, order and rounding points as the real
// atan kernel. Only finite normalized operands reach the bounded arithmetic.
[[nodiscard]] inline Double roundedArctangent(Double value) noexcept
{
    if (value.high < 0x1p-27)
    {
        return value;
    }
    Double offset;
    Double reduced;
    if (value.high > 0x1p60)
    {
        return mathDetails::kHalfPi;
    }
    if (value.high > 0x1.3504f333f9de6p+1)
    {
        offset = mathDetails::kHalfPi;
        reduced = mathDetails::negate(boundedArithmetic::divideReduced(Double{1, 0}, value));
    }
    else if (value.high > 0x1.a827999fcef32p-2)
    {
        offset = mathDetails::kQuarterPi;
        reduced = boundedArithmetic::divideReduced(boundedArithmetic::subtract(value, Double{1, 0}),
                                                   boundedArithmetic::add(value, Double{1, 0}));
    }
    else
    {
        reduced = value;
    }
    const auto squared = boundedArithmetic::multiply(reduced, reduced);
    return boundedArithmetic::add(
        offset,
        boundedArithmetic::multiply(reduced,
                                    boundedArithmetic::polynomial<1, 24>(squared, mathDetails::kArctangentSeries)));
}

[[nodiscard]] inline Double angleRatio(double numerator, double denominator) noexcept
{
    // Positive finite inputs. Preserve the general division for full-range
    // overflow/subnormal ratios before normalizing the admitted middle range.
    const auto ratio = mathDetails::calculate<FloatingOperation::Divide>(numerator, denominator);
    if (ratio < 0x1p-30)
    {
        return {ratio, 0};
    }
    if (ratio > 0x1p60)
    {
        return mathDetails::kHalfPi;
    }
    const auto numeratorParts = Binary<double>::decode(std::bit_cast<std::uint64_t>(numerator));
    const auto denominatorParts = Binary<double>::decode(std::bit_cast<std::uint64_t>(denominator));
    const auto normalizedNumerator = std::bit_cast<double>(
        Binary<double>::round(0, numeratorParts.exponent - denominatorParts.exponent, numeratorParts.significand << 3));
    const auto normalizedDenominator =
        std::bit_cast<double>(Binary<double>::round(0, 0, denominatorParts.significand << 3));
    return boundedArithmetic::roundedArctangent(
        boundedArithmetic::divideReduced(Double{normalizedNumerator, 0}, Double{normalizedDenominator, 0}));
}

// Positive normalized DD input. In the gated range high is normal and
// |low/high| <= 2^-52. Both quotient results are finite; all residual DD
// components are below 2^400. Preserve general division outside this range.
[[nodiscard]] inline Double logarithmTail(Double value) noexcept
{
    const auto highBits = std::bit_cast<std::uint64_t>(value.high);
    if (highBits < std::bit_cast<std::uint64_t>(0x1p-450) || highBits > std::bit_cast<std::uint64_t>(0x1p450))
    {
        return mathDetails::divide({value.low, 0}, {value.high, 0});
    }
    const auto quotient = [](double numerator, double denominator) noexcept
    {
        if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
        {
            return represented(numerator / denominator);
        }
        else
        {
            return mathDetails::calculate<FloatingOperation::Divide>(numerator, denominator);
        }
    };
    const auto high = quotient(value.low, value.high);
    const auto residual = boundedArithmetic::subtract(
        Double{value.low, 0}, boundedArithmetic::multiply(Double{value.high, 0}, Double{high, 0}));
    const auto low = quotient(residual.high, value.high);
    return boundedArithmetic::twoSum(high, low);
}

[[nodiscard]] inline Double composedLogarithm(Double value) noexcept
{
    const auto decoded = Binary<double>::decode(std::bit_cast<std::uint64_t>(value.high));
    auto exponent = decoded.exponent;
    auto normalized = std::bit_cast<double>(Binary<double>::round(0, 0, decoded.significand << 3));
    if (normalized > 0x1.6a09e667f3bcdp+0)
    {
        normalized = std::bit_cast<double>(Binary<double>::round(0, -1, decoded.significand << 3));
        ++exponent;
    }
    // Normalization bounds m to [sqrt(1/2), sqrt(2)]. Selecting the
    // nearest k/128 gives 91 <= k <= 181 and |(m-c)/(m+c)| < 1/362.
    // Integer indexing observes binary64 bits and has no rounding-mode cast.
    const auto raw = std::bit_cast<std::uint64_t>(normalized);
    const auto significand = (raw & Binary<double>::kFractionMask) | (std::uint64_t{1} << 52);
    const auto shift = (raw >> 52) == Binary<double>::kBias ? 45U : 46U;
    const auto centerIndex = (significand + (std::uint64_t{1} << (shift - 1))) >> shift;
    const double center = static_cast<double>(centerIndex) * 0x1p-7;
    const auto ratio = boundedArithmetic::divideReduced(
        boundedArithmetic::add(Double{normalized, 0}, mathDetails::negate(Double{center, 0})),
        boundedArithmetic::add(Double{normalized, 0}, {center, 0}));
    const auto squared = boundedArithmetic::multiply(ratio, ratio);
    const auto correction = boundedArithmetic::multiply(
        boundedArithmetic::multiply(ratio, boundedArithmetic::polynomial<4, 7>(squared, mathDetails::kLogarithmSeries)),
        {2, 0});
    const auto centered = boundedArithmetic::add(kLogarithmCenters[centerIndex - 91], correction);
    auto result = boundedArithmetic::add(
        centered, boundedArithmetic::multiply(mathDetails::kLn2, {static_cast<double>(exponent), 0}));
    if (value.low != 0)
    {
        const auto tail = logarithmTail(value);
        result = boundedArithmetic::add(
            result,
            boundedArithmetic::subtract(
                tail, boundedArithmetic::multiply(boundedArithmetic::multiply(tail, tail), {0.5, 0})));
    }
    return result;
}

// Callers classify/saturate extents outside [-4096,4096] first. The
// signed index is below 380000; the Euclidean remainder is in [0,63].
// The quotient is below 5910 and the DD reduction intermediates below 8193.
// Reduction leaves |r| < 0.0055. Three compensated leading terms keep
// scalar-tail error below the preceding six-stage/24-term error budget.
[[nodiscard]] inline mathDetails::Exponential composedExponential(Double value) noexcept
{
    const auto quotient = boundedArithmetic::reducedQuotient(value.high, mathDetails::kLn2.high);
    const auto scaled = calculateBounded<FloatingOperation::Multiply>(quotient, 64.0);
    const auto index =
        static_cast<std::int32_t>(calculateBounded<FloatingOperation::Add>(scaled, scaled < 0 ? -0.5 : 0.5));
    auto exponent = index / 64;
    auto position = index % 64;
    if (position < 0)
    {
        position += 64;
        --exponent;
    }
    const auto multiple = static_cast<double>(static_cast<double>(index) * 0x1p-6);
    const auto reduced =
        boundedArithmetic::subtract(value, boundedArithmetic::multiply(mathDetails::kLn2, {multiple, 0}));
    const auto polynomial = boundedArithmetic::polynomial<3, 12>(reduced, mathDetails::kExponentialSeries);
    return {boundedArithmetic::multiply(kExponentialCenters[static_cast<std::size_t>(position)], polynomial), exponent};
}

// The existing reciprocal/pi/4 reduction establishes |input| < 0.415.
// A nearest k/16 center gives |ratio| < 0.03125000000000002.
// The degree-21 odd series has truncation below 2^-118; six compensated
// leading stages also suppress the scalar tail below the DD rounding budget.
[[nodiscard]] inline Double reducedArctangent(Double input) noexcept
{
    const auto negative = (std::bit_cast<std::uint64_t>(input.high) & Binary<double>::kSign) != 0;
    const auto magnitude = negative ? mathDetails::negate(input) : input;
    const auto scaled = calculateBounded<FloatingOperation::Multiply>(magnitude.high, 16.0);
    const auto index = static_cast<std::uint32_t>(calculateBounded<FloatingOperation::Add>(scaled, 0.5));
    const auto exactCenter = static_cast<double>(static_cast<double>(index) * 0.0625);
    const Double center{exactCenter, 0};
    const auto ratio = index == 0
                           ? magnitude
                           : boundedArithmetic::divideReduced(
                                 boundedArithmetic::add(magnitude, mathDetails::negate(center)),
                                 boundedArithmetic::add(Double{1, 0}, boundedArithmetic::multiply(magnitude, center)));
    const auto squared = boundedArithmetic::multiply(ratio, ratio);
    const auto correction = boundedArithmetic::multiply(
        ratio, boundedArithmetic::polynomial<6, 11>(squared, mathDetails::kArctangentSeries));
    const auto result = boundedArithmetic::add(kArctangentCenters[index], correction);
    return negative ? mathDetails::negate(result) : result;
}

} // namespace litrity::runtime::complexTranscendental::boundedArithmetic
