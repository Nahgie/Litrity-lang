#pragma once

#include "Runtime/ComplexPowerReductionTable.h"
#include "Runtime/ComplexSmallTangent.h"
#include "Runtime/ComplexStandardExponential.h"
#include "Runtime/ComplexStandardLog.h"

#include "Runtime/ComplexTypes.h"
#include "Runtime/ComplexFinish32.h"
#include "Runtime/ComplexBoundedArithmetic.h"
#include "Runtime/ComplexHyperbolic.h"
#include "Runtime/ComplexPowerPrecision.h"
#include "Runtime/StandardMath.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace litrity::runtime::complexTranscendental
{
using Double = mathDetails::Double;
using Arithmetic = mathDetails::Binary<double>;
using mathDetails::add;
using mathDetails::subtract;
using mathDetails::multiply;
using mathDetails::divide;
using mathDetails::negate;

template <mathDetails::Float T> using Binary = mathDetails::Binary<T>;
template <mathDetails::Float T> using Bits = typename Binary<T>::Bits;

template <mathDetails::Float T> [[nodiscard]] Bits<T> bits(T value) noexcept
{
    return std::bit_cast<Bits<T>>(value);
}

template <mathDetails::Float T> [[nodiscard]] Bits<T> magnitude(T value) noexcept
{
    return bits(value) & ~Binary<T>::kSign;
}

template <mathDetails::Float T> [[nodiscard]] T value(Bits<T> input) noexcept
{
    return std::bit_cast<T>((input & ~Binary<T>::kSign) > Binary<T>::kInfinity ? Binary<T>::kNan : input);
}

template <mathDetails::Float T> [[nodiscard]] T flipped(T input) noexcept
{
    return value<T>(bits(input) ^ Binary<T>::kSign);
}

template <mathDetails::Float T> [[nodiscard]] ComplexValue<T> pair(Bits<T> real, Bits<T> imaginary) noexcept
{
    return {value<T>(real), value<T>(imaginary)};
}

template <mathDetails::Float T> [[nodiscard]] Bits<T> finishBits(Double input, std::int32_t exponent = 0) noexcept
{
    const auto high = bits(input.high);
    const auto mag = high & ~Arithmetic::kSign;
    const auto sign = (high & Arithmetic::kSign) != 0 ? Binary<T>::kSign : Bits<T>{0};
    if (mag >= Arithmetic::kInfinity)
    {
        return mag > Arithmetic::kInfinity ? Binary<T>::kNan : Binary<T>::kInfinity | sign;
    }
    if (mag == 0 && input.low == 0)
    {
        return sign;
    }
    if constexpr (std::same_as<T, double>)
    {
        return boundedArithmetic::finishBinary64(input, exponent);
    }
    if constexpr (std::same_as<T, float>)
    {
        return finishBinary32(input, exponent);
    }
    return mathDetails::finishDouble<T>(input, exponent);
}

template <mathDetails::Float T> [[nodiscard]] ComplexValue<T> finish(Double real, Double imaginary) noexcept
{
    return pair<T>(finishBits<T>(real), finishBits<T>(imaginary));
}

template <MathFunction Operation> [[nodiscard]] double real(double first, double second = 0) noexcept
{
    if constexpr (totalFloatingMath(Operation))
    {
        return mathFunctionValue<Operation>(first, second);
    }
    else
    {
        const auto result = mathFunction<Operation>(first, second);
        return result ? *result : value<double>(Arithmetic::kNan);
    }
}

[[nodiscard]] inline double absolute(double input) noexcept
{
    return std::bit_cast<double>(magnitude(input));
}

[[nodiscard]] inline double scale(double input, std::int32_t exponent) noexcept
{
    const auto inputBits = bits(input);
    if ((inputBits & ~Arithmetic::kSign) == 0)
    {
        return input;
    }
    // Normal-to-normal power-of-two scaling is exact: keep sign and all
    // fraction bits, changing only the exponent. Wide addition avoids any
    // integer overflow in the admission check. Gradual underflow and overflow
    // still use the existing integer rounding path below.
    const auto sourceExponent = (inputBits & ~Arithmetic::kSign) >> Arithmetic::kFractionBits;
    const auto targetExponent = static_cast<std::int64_t>(sourceExponent) + exponent;
    if (sourceExponent > 0 && sourceExponent < 2047 && targetExponent > 0 && targetExponent < 2047)
    {
        return std::bit_cast<double>((inputBits & (Arithmetic::kSign | Arithmetic::kFractionMask)) |
                                     (static_cast<std::uint64_t>(targetExponent) << Arithmetic::kFractionBits));
    }
    const auto decoded = Arithmetic::decode(inputBits & ~Arithmetic::kSign);
    return std::bit_cast<double>(
        Arithmetic::round(inputBits & Arithmetic::kSign, decoded.exponent + exponent, decoded.significand << 3));
}

[[nodiscard]] inline Double scale(Double input, std::int32_t exponent) noexcept
{
    return {scale(input.high, exponent), scale(input.low, exponent)};
}

[[nodiscard]] inline Double argument(double x, double y) noexcept
{
    const auto ax = absolute(x);
    const auto ay = absolute(y);
    Double result;
    if (ay == 0)
    {
        result = (bits(x) & Arithmetic::kSign) != 0 ? mathDetails::kPi : Double{};
    }
    else if (ax == 0)
    {
        result = mathDetails::kHalfPi;
    }
    else
    {
        result = boundedArithmetic::angleRatio(ay, ax);
        if ((bits(x) & Arithmetic::kSign) != 0)
        {
            result = subtract(mathDetails::kPi, result);
        }
    }
    return (bits(y) & Arithmetic::kSign) != 0 ? negate(result) : result;
}

// Finite callers exclude the zero pair. After sorting, near-unit
// components stay below 8; normalized components stay below 2.
// The composed logarithm and exponent terms stay below 1024.
// The near-unit expression retains the low part of x*x+y*y-1. Elsewhere,
// normalization avoids both overflow of hypot and underflow of its square.
[[nodiscard]] inline Double logMagnitude(double x, double y) noexcept
{
    x = absolute(x);
    y = absolute(y);
    if (x < y)
    {
        std::swap(x, y);
    }
    if (x >= 0.5 && x <= 2)
    {
        const auto delta =
            boundedArithmetic::add(boundedArithmetic::multiply(boundedArithmetic::subtract(Double{x, 0}, {1, 0}),
                                                               boundedArithmetic::add(Double{x, 0}, {1, 0})),
                                   boundedArithmetic::multiply(Double{y, 0}, {y, 0}));
        return boundedArithmetic::multiply(
            boundedArithmetic::composedLogarithm(boundedArithmetic::add(Double{1, 0}, delta)), {0.5, 0});
    }
    const auto exponent = Arithmetic::decode(magnitude(x)).exponent;
    const auto sx = scale(x, -exponent);
    const auto sy = scale(y, -exponent);
    const auto squared = boundedArithmetic::add(boundedArithmetic::multiply(Double{sx, 0}, {sx, 0}),
                                                boundedArithmetic::multiply(Double{sy, 0}, {sy, 0}));
    return boundedArithmetic::add(boundedArithmetic::multiply(boundedArithmetic::composedLogarithm(squared), {0.5, 0}),
                                  boundedArithmetic::multiply(mathDetails::kLn2, {static_cast<double>(exponent), 0}));
}

// A widened binary32 square has at most 48 significant bits. For equal
// magnitudes, form the exact sum of the two squares once. The near-unit
// predecessor (x-1)*(x+1)+x*x+1 has at most 50 significant bits at every
// stage, so both constructions pass the identical {2*x*x,+0} DD value.
template <mathDetails::Float T> [[nodiscard]] inline Double logMagnitudeFor(T x, T y) noexcept
{
    if constexpr (std::same_as<T, float>)
    {
        const auto ax = absolute(static_cast<double>(x));
        const auto ay = absolute(static_cast<double>(y));
        if (ax != 0 && ax == ay)
        {
            if (ax >= 0.5 && ax <= 2)
            {
                const auto square = boundedArithmetic::calculateBounded<FloatingOperation::Multiply>(ax, ax);
                const auto squared = boundedArithmetic::calculateBounded<FloatingOperation::Add>(square, square);
                return boundedArithmetic::multiply(boundedArithmetic::composedLogarithm(Double{squared, 0}), {0.5, 0});
            }
            const auto exponent = Arithmetic::decode(magnitude(ax)).exponent;
            const auto scaled = scale(ax, -exponent);
            const auto square = boundedArithmetic::calculateBounded<FloatingOperation::Multiply>(scaled, scaled);
            const auto squared = boundedArithmetic::calculateBounded<FloatingOperation::Add>(square, square);
            return boundedArithmetic::add(
                boundedArithmetic::multiply(boundedArithmetic::composedLogarithm(Double{squared, 0}), {0.5, 0}),
                boundedArithmetic::multiply(mathDetails::kLn2, {static_cast<double>(exponent), 0}));
        }
    }
    return logMagnitude(static_cast<double>(x), static_cast<double>(y));
}

// Power may amplify cancellation in log(abs(z)); preserve the norm delta's
// low component before applying log1p. Each TwoSum expansion is exact for
// these finite bounded inputs; only the final DD compression is rounded.
[[nodiscard]] inline Double powerNormDelta(double x, double y) noexcept
{
    if (x == 1)
    {
        // The exact delta is just y*y; no unit-circle subtraction remains.
        return boundedArithmetic::multiply(Double{y, 0}, {y, 0});
    }
    const auto first = boundedArithmetic::multiply(Double{x, 0}, {x, 0});
    const auto second = boundedArithmetic::multiply(Double{y, 0}, {y, 0});
    const std::array terms{first.high, first.low, second.high, second.low, -1.0};
    std::array<double, 5> expansion{};
    std::size_t count = 0;
    for (const auto term : terms)
    {
        std::array<double, 5> next{};
        std::size_t nextCount = 0;
        auto accumulated = term;
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto sum = boundedArithmetic::twoSum(accumulated, expansion[index]);
            if (sum.low != 0)
            {
                next[nextCount++] = sum.low;
            }
            accumulated = sum.high;
        }
        if (accumulated != 0)
        {
            next[nextCount++] = accumulated;
        }
        expansion = next;
        count = nextCount;
    }
    if (count == 0)
    {
        return {};
    }
    // A nonoverlapping expansion can still have adjacent magnitudes near
    // cancellation. Compress in both directions before rounding its tail.
    std::array<double, 5> compressed{};
    auto accumulated = expansion[count - 1];
    auto bottom = count - 1;
    for (auto index = count - 1; index != 0; --index)
    {
        const auto sum = boundedArithmetic::twoSum(accumulated, expansion[index - 1]);
        if (sum.low != 0)
        {
            compressed[bottom--] = sum.high;
            accumulated = sum.low;
        }
        else
        {
            accumulated = sum.high;
        }
    }
    compressed[bottom] = accumulated;
    std::size_t packed = 0;
    for (auto index = bottom + 1; index < count; ++index)
    {
        const auto sum = boundedArithmetic::twoSum(compressed[index], accumulated);
        if (sum.low != 0)
        {
            expansion[packed++] = sum.low;
        }
        accumulated = sum.high;
    }
    expansion[packed++] = accumulated;
    count = packed;
    double low = 0;
    for (std::size_t index = 0; index + 1 < count; ++index)
    {
        low = boundedArithmetic::calculateBounded<FloatingOperation::Add>(low, expansion[index]);
    }
    return boundedArithmetic::twoSum(expansion[count - 1], low);
}

template <mathDetails::Float T> [[nodiscard]] inline Double powerLogMagnitudeFor(T real, T imaginary) noexcept
{
    const auto x = std::max(absolute(static_cast<double>(real)), absolute(static_cast<double>(imaginary)));
    const auto y = std::min(absolute(static_cast<double>(real)), absolute(static_cast<double>(imaginary)));
    if (x < 0.5 || x > 2)
    {
        return logMagnitudeFor(real, imaginary);
    }
    if (x == 1 && y < 0x1p-250)
    {
        // The following powerLogMagnitude call carries y*y/2 with its own
        // exponent. Avoid an unscaled approximation that would be discarded.
        return {};
    }
    const auto squared = boundedArithmetic::calculateBounded<FloatingOperation::Add>(
        boundedArithmetic::calculateBounded<FloatingOperation::Multiply>(x, x),
        boundedArithmetic::calculateBounded<FloatingOperation::Multiply>(y, y));
    const auto estimate = boundedArithmetic::calculateBounded<FloatingOperation::Subtract>(squared, 1.0);
    if (absolute(estimate) >= 0x1p-8)
    {
        return logMagnitudeFor(real, imaginary);
    }
    const auto delta = powerNormDelta(x, y);
    const auto ratio = boundedArithmetic::divideReduced(delta, boundedArithmetic::add(Double{2, 0}, delta));
    const auto ratioSquared = boundedArithmetic::multiply(ratio, ratio);
    // The scalar gate gives |delta/(2+delta)|<1/500, inside the certified
    // polynomial radius. Only the exact expansion supplies its argument.
    return boundedArithmetic::multiply(
        ratio, boundedArithmetic::polynomial<4, 7>(ratioSquared, mathDetails::kLogarithmSeries));
}

struct SinCos
{
    Double sine;
    Double cosine;
    std::int32_t sineExponent = 0;
    std::int32_t cosineExponent = 0;
};

[[nodiscard]] inline SinCos sinCos(double input) noexcept
{
    const auto reduced = boundedArithmetic::reduceAngle(magnitude(input));
    SinCos result;
    if (reduced.exponent != 0)
    {
        result = {reduced.value, {1, 0}, reduced.exponent, 0};
    }
    else
    {
        const auto values = boundedArithmetic::sineCosine(reduced.value);
        result = {values.sine, values.cosine};
    }
    if ((reduced.quadrant & 1) != 0)
    {
        std::swap(result.sine, result.cosine);
        std::swap(result.sineExponent, result.cosineExponent);
    }
    if (reduced.quadrant >= 2)
    {
        result.sine = negate(result.sine);
    }
    if (reduced.quadrant == 1 || reduced.quadrant == 2)
    {
        result.cosine = negate(result.cosine);
    }
    if ((bits(input) & Arithmetic::kSign) != 0)
    {
        result.sine = negate(result.sine);
    }
    return result;
}

// A finite pow phase can exceed binary64's exponent range by a few bits.
// Reduce a representable scaled component first, then use bounded angle
// doubling. This preserves totality without converting an infinity to an int.
[[nodiscard]] inline SinCos scaledSinCos(double input, std::int32_t exponent) noexcept
{
    if (input == 0)
    {
        return {{input, 0}, {1, 0}};
    }
    const auto decoded = Arithmetic::decode(magnitude(input));
    if (decoded.exponent + exponent < -500)
    {
        return {{input, 0}, {1, 0}, exponent, 0};
    }
    const auto excess = std::max<std::int32_t>(0, decoded.exponent + exponent - 1023);
    auto result = sinCos(scale(input, exponent - excess));
    result.sine = scale(result.sine, result.sineExponent);
    result.cosine = scale(result.cosine, result.cosineExponent);
    result.sineExponent = result.cosineExponent = 0;
    for (std::int32_t index = 0; index < excess; ++index)
    {
        const auto sine = multiply(multiply(result.sine, result.cosine), {2, 0});
        const auto cosine = subtract(multiply(result.cosine, result.cosine), multiply(result.sine, result.sine));
        result.sine = sine;
        result.cosine = cosine;
    }
    return result;
}

struct Scaled
{
    Double value;
    std::int32_t exponent = 0;
};

[[nodiscard]] inline Scaled normalized(Double input, std::int32_t exponent = 0) noexcept
{
    if (input.high == 0)
    {
        return {input, exponent};
    }
    const auto shift = Arithmetic::decode(magnitude(input.high)).exponent;
    return {scale(input, -shift), exponent + shift};
}

// Scaled inputs carry normalized finite components (or exact zero).
// Alignment only scales downward; the DD sum/product stays below 8.
[[nodiscard]] inline Scaled scaledAdd(Scaled first, Scaled second) noexcept
{
    if (first.value.high == 0)
    {
        return second;
    }
    if (second.value.high == 0)
    {
        return first;
    }
    if (first.exponent < second.exponent)
    {
        std::swap(first, second);
    }
    return normalized(boundedArithmetic::add(first.value, scale(second.value, second.exponent - first.exponent)),
                      first.exponent);
}

[[nodiscard]] inline Scaled scaledMultiply(Scaled first, Scaled second) noexcept
{
    return normalized(boundedArithmetic::multiply(first.value, second.value), first.exponent + second.exponent);
}

// SinCos producers retain finite DD values. When all stored exponents
// are zero, high magnitudes are at most two and low components are bounded
// by their high component. The minimum admitted quantum is 2^-252;
// all products and cancellation residuals are normal binary64 or exact zero.
[[nodiscard]] inline bool directAngleComponent(Double input) noexcept
{
    constexpr auto kMinimum = std::bit_cast<std::uint64_t>(0x1p-200);
    return magnitude(input.high) >= kMinimum && (input.low == 0 || magnitude(input.low) >= kMinimum);
}

[[nodiscard]] inline Double directAngleAdd(Double first, Double second) noexcept
{
    if (first.high == 0)
    {
        return second;
    }
    if (second.high == 0)
    {
        return first;
    }
    return boundedArithmetic::add(first, second);
}

[[nodiscard]] inline SinCos combine(SinCos first, SinCos second) noexcept
{
    if ((first.sineExponent | first.cosineExponent | second.sineExponent | second.cosineExponent) == 0 &&
        directAngleComponent(first.sine) && directAngleComponent(first.cosine) && directAngleComponent(second.sine) &&
        directAngleComponent(second.cosine))
    {
        const auto sine = normalized(directAngleAdd(boundedArithmetic::multiply(first.sine, second.cosine),
                                                    boundedArithmetic::multiply(first.cosine, second.sine)));
        const auto cosine = normalized(directAngleAdd(boundedArithmetic::multiply(first.cosine, second.cosine),
                                                      negate(boundedArithmetic::multiply(first.sine, second.sine))));
        return {sine.value, cosine.value, sine.exponent, cosine.exponent};
    }
    const auto fs = normalized(first.sine, first.sineExponent);
    const auto fc = normalized(first.cosine, first.cosineExponent);
    const auto ss = normalized(second.sine, second.sineExponent);
    const auto sc = normalized(second.cosine, second.cosineExponent);
    const auto sine = scaledAdd(scaledMultiply(fs, sc), scaledMultiply(fc, ss));
    auto negative = scaledMultiply(fs, ss);
    negative.value = negate(negative.value);
    const auto cosine = scaledAdd(scaledMultiply(fc, sc), negative);
    return {sine.value, cosine.value, sine.exponent, cosine.exponent};
}

[[nodiscard]] inline SinCos scaledSinCos(Double input, std::int32_t exponent) noexcept
{
    const auto high = scaledSinCos(input.high, exponent);
    return input.low == 0 ? high : combine(high, scaledSinCos(input.low, exponent));
}

// Positive finite power ratio: |input| < 2^502. The tiny cubic's
// elementary operations cannot overflow; its underflow residual fallback
// is unchanged. The ordinary reduction has components below four.
[[nodiscard]] inline Double preciseArctangent(Double input) noexcept
{
    if (input.high < 0x1p-30)
    {
        // The cubic term matters after phase amplification. The omitted
        // fifth and later terms have relative magnitude below 2^-120.
        const auto cubic = boundedArithmetic::multiply(boundedArithmetic::multiply(input, input), input);
        return boundedArithmetic::subtract(input, boundedArithmetic::divideReduced(cubic, {3, 0}));
    }
    Double offset;
    Double reduced;
    if (input.high > 0x1.3504f333f9de6p+1)
    {
        offset = mathDetails::kHalfPi;
        // The normal reciprocal window meets divideReduced's denominator
        // bound. Larger arguments retain the general DD quotient.
        reduced = negate(input.high < 0x1p62 ? boundedArithmetic::divideReduced(Double{1, 0}, input)
                                             : divide(Double{1, 0}, input));
    }
    else if (input.high > 0x1.a827999fcef32p-2)
    {
        offset = mathDetails::kQuarterPi;
        reduced = boundedArithmetic::divideReduced(boundedArithmetic::subtract(input, {1, 0}),
                                                   boundedArithmetic::add(input, {1, 0}));
    }
    else
    {
        reduced = input;
    }
    return boundedArithmetic::add(offset, boundedArithmetic::reducedArctangent(reduced));
}

struct PowerAngle
{
    Double principal;
    Scaled tail;
    std::int32_t eighthTurns = -1;
};

[[nodiscard]] inline PowerAngle powerAngle(double x, double y) noexcept
{
    const auto ax = absolute(x);
    const auto ay = absolute(y);
    const auto negativeX = (bits(x) & Arithmetic::kSign) != 0;
    const auto negativeY = (bits(y) & Arithmetic::kSign) != 0;
    PowerAngle result;
    if (ay == 0)
    {
        result.eighthTurns = negativeX ? 4 : 0;
        result.principal = negativeX ? mathDetails::kPi : Double{};
    }
    else if (ax == 0)
    {
        result.eighthTurns = 2;
        result.principal = mathDetails::kHalfPi;
    }
    else if (ax == ay)
    {
        result.eighthTurns = negativeX ? 3 : 1;
        result.principal =
            boundedArithmetic::multiply(mathDetails::kQuarterPi, {static_cast<double>(result.eighthTurns), 0});
    }
    else
    {
        const auto xe = Arithmetic::decode(bits(ax)).exponent;
        const auto ye = Arithmetic::decode(bits(ay)).exponent;
        // Positive finite significands normalize to [1,2); their quotient
        // and its reciprocal stay in [0.5,2]. Keep all phase branches.
        const auto ratio = boundedArithmetic::divideReduced(Double{scale(ay, -ye), 0}, {scale(ax, -xe), 0});
        if (ye - xe < -500)
        {
            result.eighthTurns = negativeX ? 4 : 0;
            result.principal = negativeX ? mathDetails::kPi : Double{};
            result.tail = normalized(negativeX ? negate(ratio) : ratio, ye - xe);
        }
        else if (ye - xe > 500)
        {
            result.eighthTurns = 2;
            result.principal = mathDetails::kHalfPi;
            result.tail = normalized(boundedArithmetic::divideReduced(Double{1, 0}, ratio), xe - ye);
            if (!negativeX)
            {
                result.tail.value = negate(result.tail.value);
            }
        }
        else
        {
            result.principal = preciseArctangent(scale(ratio, ye - xe));
            if (negativeX)
            {
                result.principal = boundedArithmetic::subtract(mathDetails::kPi, result.principal);
            }
        }
    }
    if (negativeY)
    {
        result.principal = negate(result.principal);
        result.tail.value = negate(result.tail.value);
    }
    return result;
}

// Float significands have at most 24 bits. A common exact binary scale
// makes b in [1,2); the selected sums/differences have at most 26 bits.
// Construct the table's rational argument before dividing, avoiding two
// rounded DD quotients. Axes, diagonals and tiny ratios keep the old path.
template <mathDetails::Float T> [[nodiscard]] inline PowerAngle powerAngleFor(T x, T y) noexcept
{
    if constexpr (std::same_as<T, float>)
    {
        const auto ax = absolute(static_cast<double>(x));
        const auto ay = absolute(static_cast<double>(y));
        if (ax == 0 || ay == 0 || ax == ay)
        {
            return powerAngle(static_cast<double>(x), static_cast<double>(y));
        }
        const bool swapped = ay > ax;
        const auto maximum = swapped ? ay : ax;
        const auto minimum = swapped ? ax : ay;
        const auto exponent = Arithmetic::decode(magnitude(maximum)).exponent;
        const auto a = scale(minimum, -exponent);
        const auto b = scale(maximum, -exponent);
        const auto ratio = boundedArithmetic::reducedQuotient(a, b);
        if (ratio < 0x1p-30)
        {
            return powerAngle(static_cast<double>(x), static_cast<double>(y));
        }
        const bool complementary = ratio > 0x1.a827999fcef32p-2;
        const auto p = complementary ? boundedArithmetic::calculateBounded<FloatingOperation::Subtract>(b, a) : a;
        const auto q = complementary ? boundedArithmetic::calculateBounded<FloatingOperation::Add>(b, a) : b;
        const auto estimate = boundedArithmetic::reducedQuotient(p, q);
        const auto index = static_cast<std::uint32_t>(boundedArithmetic::calculateBounded<FloatingOperation::Add>(
            boundedArithmetic::calculateBounded<FloatingOperation::Multiply>(estimate, 16.0), 0.5));
        const auto center = static_cast<double>(static_cast<double>(index) * 0.0625);
        // index<=7. When nonzero, p/q>=1/32-epsilon: every center
        // product/sum/difference below is an exact <=35-bit dyadic.
        const auto numerator = boundedArithmetic::calculateBounded<FloatingOperation::Subtract>(
            p, boundedArithmetic::calculateBounded<FloatingOperation::Multiply>(center, q));
        const auto denominator = boundedArithmetic::calculateBounded<FloatingOperation::Add>(
            q, boundedArithmetic::calculateBounded<FloatingOperation::Multiply>(center, p));
        const auto reduced = boundedArithmetic::divideReduced(Double{numerator, 0}, Double{denominator, 0});
        const auto squared = boundedArithmetic::multiply(reduced, reduced);
        const auto correction = boundedArithmetic::multiply(
            reduced, boundedArithmetic::polynomial<6, 11>(squared, mathDetails::kArctangentSeries));
        auto angle = boundedArithmetic::add(boundedArithmetic::kArctangentCenters[index], correction);
        if (complementary)
        {
            angle = boundedArithmetic::subtract(mathDetails::kQuarterPi, angle);
        }
        if (swapped)
        {
            angle = boundedArithmetic::subtract(mathDetails::kHalfPi, angle);
        }
        if ((bits(x) & Binary<T>::kSign) != 0)
        {
            angle = boundedArithmetic::subtract(mathDetails::kPi, angle);
        }
        if ((bits(y) & Binary<T>::kSign) != 0)
        {
            angle = negate(angle);
        }
        return {angle, {}, -1};
    }
    else
    {
        return powerAngle(static_cast<double>(x), static_cast<double>(y));
    }
}

[[nodiscard]] inline Scaled powerLogMagnitude(double x, double y, Double result) noexcept
{
    const auto large = std::max(absolute(x), absolute(y));
    const auto small = std::min(absolute(x), absolute(y));
    if (result.high != 0 && !(large == 1 && small != 0 && small < 0x1p-250))
    {
        return normalized(result);
    }
    if (large == 1 && small != 0)
    {
        const auto input = normalized({small, 0});
        auto square = scaledMultiply(input, input);
        --square.exponent;
        return square;
    }
    return {result, 0};
}

struct RationalPowerPhase
{
    Scaled value;
    std::int32_t quadrant;
};

[[nodiscard]] inline RationalPowerPhase
reducedRationalPowerPhase(double exponent, std::int32_t eighthTurns, bool negativeAngle) noexcept
{
    const auto remainder = mathFunction<MathFunction::Fmod>(exponent, 8.0);
    auto turns = multiply(Double{*remainder, 0}, {static_cast<double>(eighthTurns), 0});
    if (negativeAngle)
    {
        turns = negate(turns);
    }
    // The exact remainder times an integer has at most55 significant bits.
    // Pick a nearby even integer using only the high word, then subtract it
    // exactly in DD. A tie may choose either neighboring quadrant.
    const auto half = boundedArithmetic::calculateBounded<FloatingOperation::Multiply>(turns.high, 0.5);
    const auto nearest = boundedArithmetic::calculateBounded<FloatingOperation::Add>(half, half < 0 ? -0.5 : 0.5);
    const auto quadrant = static_cast<std::int32_t>(nearest);
    const auto residual = boundedArithmetic::subtract(turns, {static_cast<double>(2 * quadrant), 0});
    const auto scaled = normalized(residual);
    return {normalized(boundedArithmetic::multiply(scaled.value, mathDetails::kQuarterPi), scaled.exponent), quadrant};
}

// Eighth-turn reduction uses the exact binary remainder of the exponent.
// Consequently i^(2^1023), and integer powers near a negative-real cut, do
// not amplify an approximation of pi before argument reduction.
[[nodiscard]] inline SinCos rationalSinCos(double exponent, std::int32_t eighthTurns, bool negativeAngle) noexcept
{
    const auto remainder = mathFunction<MathFunction::Fmod>(exponent, 8.0);
    const auto q = multiply(Double{*remainder, 0}, {static_cast<double>(eighthTurns), 0});
    const auto whole = static_cast<std::int32_t>(q.high);
    SinCos result;
    if (q.high == static_cast<double>(whole) && q.low == 0)
    {
        const auto residue = static_cast<std::uint32_t>((whole % 8 + 8) % 8);
        const auto diagonal = mathDetails::composedSquareRoot({0.5, 0});
        const Double zero{};
        const Double one{1, 0};
        constexpr std::array<std::int32_t, 8> sineIndex{0, 1, 2, 1, 0, -1, -2, -1};
        constexpr std::array<std::int32_t, 8> cosineIndex{2, 1, 0, -1, -2, -1, 0, 1};
        const auto select = [&](std::int32_t index)
        {
            auto value = index == 0 ? zero : index == 2 || index == -2 ? one : diagonal;
            return index < 0 ? negate(value) : value;
        };
        result = {select(sineIndex[residue]), select(cosineIndex[residue])};
    }
    else
    {
        if (directAngleComponent(q))
        {
            result = scaledSinCos(multiply(q, mathDetails::kQuarterPi), 0);
        }
        else
        {
            // Preserve tiny phase bits before exponential scaling can make
            // the final component normal. The direct product would round
            // its low residual in the subnormal grid too early.
            const auto reduced = normalized(q);
            result =
                scaledSinCos(boundedArithmetic::multiply(reduced.value, mathDetails::kQuarterPi), reduced.exponent);
        }
    }
    if (negativeAngle)
    {
        result.sine = negate(result.sine);
    }
    return result;
}

// The caller has excluded a zero factor and saturated exponent.
template <mathDetails::Float T>
[[nodiscard]] Bits<T>
exponentialProduct(const mathDetails::Exponential& evaluated, Double factor, std::int32_t factorExponent) noexcept
{
    const auto decoded = Arithmetic::decode(magnitude(factor.high));
    const auto normalized = scale(factor, -decoded.exponent);
    return finishBits<T>(boundedArithmetic::multiply(evaluated.significand, normalized),
                         evaluated.exponent + decoded.exponent + factorExponent);
}

template <mathDetails::Float T>
[[nodiscard]] Bits<T> scaledExponentialProduct(Double exponent, Double factor, std::int32_t factorExponent = 0) noexcept
{
    const auto sign = (bits(factor.high) & Arithmetic::kSign) != 0 ? Binary<T>::kSign : Bits<T>{0};
    if (factor.high == 0 && factor.low == 0)
    {
        return sign;
    }
    if (exponent.high > 4096)
    {
        return sign | Binary<T>::kInfinity;
    }
    if (exponent.high < -4096)
    {
        return sign;
    }
    return exponentialProduct<T>(boundedArithmetic::composedExponential(exponent), factor, factorExponent);
}

template <mathDetails::Float T>
[[nodiscard]] ComplexValue<T> scaledExponentialPair(Double exponent, const SinCos& angles) noexcept
{
    // Keep saturation and one-zero paths exactly on the scalar helper. A zero
    // factor must stay zero even when the common exponential overflows.
    if (exponent.high > 4096 || exponent.high < -4096 || (angles.cosine.high == 0 && angles.cosine.low == 0) ||
        (angles.sine.high == 0 && angles.sine.low == 0))
    {
        return pair<T>(scaledExponentialProduct<T>(exponent, angles.cosine, angles.cosineExponent),
                       scaledExponentialProduct<T>(exponent, angles.sine, angles.sineExponent));
    }
    const auto evaluated = boundedArithmetic::composedExponential(exponent);
    return pair<T>(exponentialProduct<T>(evaluated, angles.cosine, angles.cosineExponent),
                   exponentialProduct<T>(evaluated, angles.sine, angles.sineExponent));
}

struct ExponentialBoundaryProduct
{
    Double value;
    std::int32_t exponent;
};

[[nodiscard]] inline ExponentialBoundaryProduct exponentialBoundaryProduct(const mathDetails::Exponential& evaluated,
                                                                           Double factor,
                                                                           std::int32_t factorExponent) noexcept
{
    const auto decoded = Arithmetic::decode(magnitude(factor.high));
    const auto normalized = scale(factor, -decoded.exponent);
    return {boundedArithmetic::multiply(evaluated.significand, normalized),
            evaluated.exponent + decoded.exponent + factorExponent};
}

template <mathDetails::Float T>
[[nodiscard]] bool nearExponentialBoundary(const ExponentialBoundaryProduct& input) noexcept
{
    constexpr auto maximumExponent = Binary<T>::kBias;
    if (input.exponent < maximumExponent - 1 || input.exponent > maximumExponent + 1)
    {
        return false;
    }
    const auto high = scale(absolute(input.value.high), input.exponent - maximumExponent);
    constexpr auto center = std::same_as<T, float> ? 0x1.ffffffp+0 : 2.0;
    return absolute(boundedArithmetic::calculateBounded<FloatingOperation::Subtract>(high, center)) <= 0x1p-40;
}

[[nodiscard]] inline complexPowerPrecision::Signed largeExponentialGridAngle(double inputMagnitude,
                                                                             std::uint32_t& quadrant) noexcept
{
    auto halfPi = complexPowerPrecision::Natural(complexPowerPrecision::kPi);
    halfPi.shiftRight(1);
    auto quarterPi = halfPi;
    quarterPi.shiftRight(1);
    auto remainder = complexPowerPrecision::fromDouble(inputMagnitude);
    remainder.add(quarterPi);
    const auto quotient = remainder.quotient(halfPi);
    quadrant = quotient.low() & 3U;
    if (remainder.compare(quarterPi) >= 0)
    {
        remainder.subtract(quarterPi);
        return {remainder, false};
    }
    quarterPi.subtract(remainder);
    return {quarterPi, true};
}

// This fixed-work reduction is reserved for a component near overflow. The
// 2304-bit pi remainder and fully compensated series give relative error
// below 2^-90; the decision below also accounts for exp and product errors.
[[nodiscard]] inline SinCos exponentialBoundaryAngles(double input) noexcept
{
    const auto negative = (bits(input) & Arithmetic::kSign) != 0;
    const auto inputMagnitude = absolute(input);
    Double reduced{inputMagnitude, 0};
    std::uint32_t quadrant = 0;
    if (inputMagnitude > mathDetails::kQuarterPi.high)
    {
        const auto angle = largeExponentialGridAngle(inputMagnitude, quadrant);
        const auto narrowed = complexPowerPrecision::narrow(angle);
        reduced = scale(narrowed.value, narrowed.exponent);
    }
    const auto squared = boundedArithmetic::multiply(reduced, reduced);
    SinCos result{boundedArithmetic::multiply(
                      reduced, boundedArithmetic::compensatedPolynomial(squared, mathDetails::kSineSeries)),
                  boundedArithmetic::compensatedPolynomial(squared, mathDetails::kCosineSeries)};
    if ((quadrant & 1U) != 0)
    {
        std::swap(result.sine, result.cosine);
    }
    if (quadrant >= 2)
    {
        result.sine = negate(result.sine);
    }
    if (quadrant == 1 || quadrant == 2)
    {
        result.cosine = negate(result.cosine);
    }
    if (negative)
    {
        result.sine = negate(result.sine);
    }
    return result;
}

// Resolve the narrow binary64 strip against the original amplitude. Normalize
// a sine residual before truncating its leading word, including normal angles
// near 2^-1022. The direct reciprocal exponential is below the enclosure.
[[nodiscard]] inline std::uint64_t
normalExponentialBoundary(double amplitude, double angle, bool half, bool imaginary, std::uint64_t original) noexcept
{
    using namespace complexPowerPrecision;
    const auto magnitude = absolute(angle);
    std::uint32_t quadrant = 0;
    const auto residual = magnitude > mathDetails::kQuarterPi.high ? largeExponentialGridAngle(magnitude, quadrant)
                                                                   : Signed{fromDouble(magnitude), false};
    const bool sine = imaginary != ((quadrant & 1U) != 0);
    const auto shift = sine ? kFraction + 1 - residual.magnitude.width() : 0U;
    const auto center = Natural(kLn2).product(Natural(1024U + static_cast<unsigned>(half) + shift));
    const auto delta = complexPowerPrecision::add({fromDouble(amplitude), false}, {center, true});
    if (delta.magnitude.width() > kFraction + 1)
    {
        return original;
    }
    for (const unsigned precision : {192U, 384U, 768U})
    {
        const auto radial = boundaryExponential(delta, precision);
        const auto factor = boundaryTrig(residual.magnitude, sine, precision, shift);
        const auto product = boundaryProduct(radial, factor, precision);
        Natural midpoint;
        midpoint.setBit(precision);
        Natural gap;
        gap.setBit(precision - 54);
        midpoint.subtract(gap);
        const bool overflow = product.compare(midpoint) >= 0;
        auto distance = overflow ? product : midpoint;
        distance.subtract(overflow ? midpoint : product);
        if (distance.width() > 32)
        {
            return (original & Arithmetic::kSign) | (Arithmetic::kInfinity - static_cast<unsigned>(!overflow));
        }
    }
    return original;
}

template <mathDetails::Float T>
[[nodiscard]] Bits<T> finishExponentialBoundary(const ExponentialBoundaryProduct& input,
                                                Bits<T> original,
                                                double amplitude = 0,
                                                double angle = 0,
                                                bool half = false,
                                                bool imaginary = false) noexcept
{
    constexpr auto maximumExponent = Binary<T>::kBias;
    constexpr auto precision = static_cast<std::int32_t>(Binary<T>::kFractionBits) + 1;
    const auto sign = (bits(input.value.high) & Arithmetic::kSign) != 0 ? Binary<T>::kSign : Bits<T>{0};
    const auto inputMagnitude = sign != 0 ? negate(input.value) : input.value;
    const auto normalized = scale(inputMagnitude, input.exponent - maximumExponent);
    const auto difference = boundedArithmetic::subtract(normalized, Double{2, -scale(1.0, -precision)});
    // A source-bound error ledger bounds the normalized difference error by
    // less than 0.50001 * 2^-70. A closer binary64 result uses the integer
    // refinement outside the independently certified tiny-cosine domain.
    if (difference.high > 0x1p-70)
    {
        return sign | Binary<T>::kInfinity;
    }
    if (difference.high < -0x1p-70)
    {
        return finishBits<T>(input.value, input.exponent);
    }
    if constexpr (std::same_as<T, double>)
    {
        if (amplitude >= 700 && (imaginary || absolute(angle) > 0x1p-12))
        {
            return normalExponentialBoundary(amplitude, angle, half, imaginary, original);
        }
    }
    return original;
}

// The original amplitude and three-part threshold avoid cancellation in
// exp(a)*cos(y) near overflow. Publish only outside the proved log-error band.
[[nodiscard]] inline std::uint64_t
correctTinyCosineBoundary(double amplitude, double imaginary, bool half, std::uint64_t original) noexcept
{
    const auto angle = absolute(imaginary);
    if (amplitude < 700 || amplitude > 720 || angle <= 0x1p-22 || angle > 0x1p-12)
    {
        return original;
    }
    constexpr std::array<double, 3> kExponentialBoundary{
        0x1.62e42fefa39efp+9, 0x1.aac9e3b39803fp-46, 0x1.7a57a079a1934p-101};
    constexpr std::array<double, 3> kDirectBoundary{
        0x1.633ce8fb9f87ep+9, -0x1.3b6594e9bd8b0p-45, -0x1.81d2626790012p-99};
    const auto& boundary = half ? kDirectBoundary : kExponentialBoundary;
    const auto leading = boundedArithmetic::calculateBounded<FloatingOperation::Subtract>(amplitude, boundary[0]);
    auto delta = boundedArithmetic::twoSum(leading, -boundary[1]);
    if (absolute(delta.high) > 0x1p-20)
    {
        return original;
    }
    delta = boundedArithmetic::add(delta, {-boundary[2], 0});
    constexpr std::array<Double, 5> kLogCosine{{
        {-0x1.0000000000000p-1, 0x0.0p+0},
        {-0x1.5555555555555p-4, -0x1.5555555555555p-58},
        {-0x1.6c16c16c16c17p-6, 0x1.f49f49f49f49fp-61},
        {-0x1.ba1ba1ba1ba1cp-8, 0x1.7917917917918p-62},
        {-0x1.1ea5d39bcda62p-9, 0x1.c2a1da78ad3b3p-63},
    }};
    const auto squared = boundedArithmetic::multiply(Double{angle, 0}, {angle, 0});
    const auto logarithm =
        boundedArithmetic::multiply(squared, boundedArithmetic::compensatedPolynomial(squared, kLogCosine));
    const auto difference = boundedArithmetic::add(delta, logarithm);
    if (difference.high > 0x1p-115)
    {
        return Arithmetic::kInfinity;
    }
    if (difference.high < -0x1p-115 && original == Arithmetic::kInfinity)
    {
        return Arithmetic::kInfinity - 1;
    }
    return original;
}

// In the narrow binary64 overflow strip, exp(a/2048) has an exactly dyadic
// argument below 3/4. Accumulate its positive series on a 192-bit fractional
// grid and square eleven times. The integer comparison includes the scale of
// the original subnormal and the factor of two used by the direct functions.
[[nodiscard]] inline std::uint64_t subnormalSineBoundary(double amplitude, double angle, bool half) noexcept
{
    using complexPowerPrecision::Natural;
    constexpr unsigned fraction = 192;
    const Natural index(Arithmetic::decode(bits(amplitude)).significand);
    Natural term;
    term.setBit(fraction);
    auto sum = term;
    for (unsigned k = 1; k <= 64; ++k)
    {
        term = term.product(index);
        term.shiftRight(53);
        term.divideSmall(k);
        if (term.zero())
        {
            break;
        }
        sum.add(term);
    }
    for (unsigned i = 0; i < 11; ++i)
    {
        sum = sum.product(sum);
        sum.shiftRight(fraction);
    }
    const auto product = sum.product(Natural(magnitude(angle)));
    Natural midpoint((std::uint64_t{1} << 54) - 1);
    midpoint.shiftLeft(2044 + fraction + static_cast<unsigned>(half));
    return (bits(angle) & Arithmetic::kSign) |
           (product.compare(midpoint) >= 0 ? Arithmetic::kInfinity : Arithmetic::kInfinity - 1);
}

template <mathDetails::Float T>
[[nodiscard]] ComplexValue<T>
exponentialBoundaryPair(Double exponent, double imaginary, const SinCos& angles, double amplitude, bool half) noexcept
{
    constexpr auto lower = std::same_as<T, float> ? 80.0 : 700.0;
    if (exponent.high < lower || exponent.high > 4096 || (angles.cosine.high == 0 && angles.cosine.low == 0) ||
        (angles.sine.high == 0 && angles.sine.low == 0))
    {
        return scaledExponentialPair<T>(exponent, angles);
    }
    const auto evaluated = boundedArithmetic::composedExponential(exponent);
    const auto realProduct = exponentialBoundaryProduct(evaluated, angles.cosine, angles.cosineExponent);
    const auto imaginaryProduct = exponentialBoundaryProduct(evaluated, angles.sine, angles.sineExponent);
    auto realBits = finishBits<T>(realProduct.value, realProduct.exponent);
    auto imaginaryBits = finishBits<T>(imaginaryProduct.value, imaginaryProduct.exponent);
    const auto refineReal = nearExponentialBoundary<T>(realProduct);
    const auto refineImaginary = nearExponentialBoundary<T>(imaginaryProduct);
    if constexpr (std::same_as<T, double>)
    {
        if (refineImaginary && magnitude(imaginary) <= Arithmetic::kFractionMask && amplitude >= 1400 &&
            amplitude <= 1500)
        {
            const auto factor =
                imaginaryProduct.value.high < 0 ? negate(imaginaryProduct.value) : imaginaryProduct.value;
            const auto normalized = scale(factor, imaginaryProduct.exponent - Arithmetic::kBias);
            const auto distance = boundedArithmetic::subtract(normalized, {2, -0x1p-53});
            if (absolute(distance.high) <= 0x1p-68)
            {
                imaginaryBits = subnormalSineBoundary(amplitude, imaginary, half);
            }
        }
    }
    if ((refineReal || refineImaginary) && magnitude(imaginary) > Arithmetic::kFractionMask)
    {
        const auto refined = exponentialBoundaryAngles(imaginary);
        if (refineReal)
        {
            realBits = finishExponentialBoundary<T>(
                exponentialBoundaryProduct(evaluated, refined.cosine, refined.cosineExponent),
                realBits,
                amplitude,
                imaginary,
                half,
                false);
            if constexpr (std::same_as<T, double>)
            {
                realBits = correctTinyCosineBoundary(amplitude, imaginary, half, realBits);
            }
        }
        if (refineImaginary)
        {
            imaginaryBits =
                finishExponentialBoundary<T>(exponentialBoundaryProduct(evaluated, refined.sine, refined.sineExponent),
                                             imaginaryBits,
                                             amplitude,
                                             imaginary,
                                             half,
                                             true);
        }
    }
    return pair<T>(realBits, imaginaryBits);
}

template <mathDetails::Float T> [[nodiscard]] ComplexValue<T> exponential(ComplexValue<T> input) noexcept
{
    const auto x = magnitude(input.real);
    const auto y = magnitude(input.imaginary);
    const auto sy = bits(input.imaginary) & Binary<T>::kSign;
    if (y == 0)
    {
        return {mathFunctionValue<MathFunction::Exp>(input.real), value<T>(sy)};
    }
    if (x >= Binary<T>::kInfinity)
    {
        if (x > Binary<T>::kInfinity)
        {
            return pair<T>(Binary<T>::kNan, Binary<T>::kNan);
        }
        if ((bits(input.real) & Binary<T>::kSign) != 0 && y >= Binary<T>::kInfinity)
        {
            return pair<T>(0, sy);
        }
        if (y >= Binary<T>::kInfinity)
        {
            return pair<T>(Binary<T>::kInfinity, Binary<T>::kNan);
        }
    }
    else if (y >= Binary<T>::kInfinity)
    {
        return pair<T>(Binary<T>::kNan, Binary<T>::kNan);
    }
    if constexpr (std::same_as<T, float>)
    {
        ComplexValue<float> result;
        if (standardExponential::evaluate(input, result))
        {
            return result;
        }
    }
    const auto angles = sinCos(static_cast<double>(input.imaginary));
    const Double exponent{static_cast<double>(input.real), 0};
    return exponentialBoundaryPair<T>(
        exponent, static_cast<double>(input.imaginary), angles, static_cast<double>(input.real), false);
}

template <mathDetails::Float T> [[nodiscard]] T logarithmAngle(ComplexValue<T> input) noexcept
{
    const auto x = magnitude(input.real);
    const auto y = magnitude(input.imaginary);
    if (x == 0 || y == 0 || x >= Binary<T>::kInfinity || y >= Binary<T>::kInfinity)
    {
        return mathFunctionValue<MathFunction::Atan2>(input.imaginary, input.real);
    }
    auto angle = boundedArithmetic::angleRatio(mathDetails::widen<T>(y), mathDetails::widen<T>(x));
    if ((bits(input.real) & Binary<T>::kSign) != 0)
    {
        angle = boundedArithmetic::subtract(mathDetails::kPi, angle);
    }
    return value<T>(finishBits<T>(angle) | (bits(input.imaginary) & Binary<T>::kSign));
}

// In the bounded rectangle all nonzero square residuals are normal.
[[nodiscard]] inline Double boundedSquaredNorm(double x, double y) noexcept
{
    const auto xx = x * x;
    const auto yy = y * y;
    const auto sum = boundedArithmetic::twoSum(xx, yy);
    return {sum.high, sum.low + (std::fma(x, x, -xx) + std::fma(y, y, -yy))};
}

template <ComplexFunction Operation>
[[nodiscard]] inline std::optional<ComplexValue<double>> standardInverseOrLog(ComplexValue<double> input) noexcept
{
    const auto bounded = [](double v)
    {
        return magnitude(v) - bits(0.5) <= bits(8.0) - bits(0.5);
    };
    if (!bounded(input.real) || !bounded(input.imaginary))
    {
        return std::nullopt;
    }
    const standardMath::SavedErrno saved;
    const auto x = input.real;
    const auto y = input.imaginary;
    switch (Operation)
    {
    case ComplexFunction::Acos:
    {
        if (absolute(y) < 0.125 * absolute(x))
        {
            return std::nullopt;
        }
        const auto z = std::acos(std::complex<double>{x, y});
        return ComplexValue<double>{z.real(), z.imag()};
    }
    case ComplexFunction::Log:
    {
        const auto norm = boundedSquaredNorm(x, y);
        if (absolute(norm.high - 1.0) < 0.25)
        {
            return std::nullopt;
        }
        return ComplexValue<double>{0.5 * (std::log(norm.high) + norm.low / norm.high), std::atan2(y, x)};
    }
    default:
    {
        static_assert(Operation == ComplexFunction::Acos || Operation == ComplexFunction::Log ||
                      Operation == ComplexFunction::Atanh);
        // Positive log1p argument avoids subtracting nearly equal logarithms.
        // 1-|x| is exact here. Recover the residual in 4|x| / |1-|x|+iy|^2.
        const auto ax = absolute(x);
        const auto dx = 1.0 - ax;
        const auto norm = boundedSquaredNorm(dx, y);
        const auto r = (4.0 * ax) / norm.high;
        const auto low = (std::fma(-r, norm.high, 4.0 * ax) - r * norm.low) / norm.high;
        const auto real = 0.25 * (std::log1p(r) + low / (1.0 + r));
        const auto difference = boundedArithmetic::twoSum(2.0 * dx, -norm.high);
        const auto denominator = difference.high + (difference.low - norm.low);
        return ComplexValue<double>{std::copysign(real, x), 0.5 * std::atan2(2.0 * y, denominator)};
    }
    }
}

template <mathDetails::Float T> [[nodiscard]] ComplexValue<T> logarithm(ComplexValue<T> input) noexcept
{
    if constexpr (std::same_as<T, float>)
    {
        ComplexValue<float> result;
        if (standardLog32(input, result))
        {
            return result;
        }
    }
    const auto x = magnitude(input.real);
    const auto y = magnitude(input.imaginary);
    const auto angle = logarithmAngle(input);
    if (x == Binary<T>::kInfinity || y == Binary<T>::kInfinity)
    {
        return {value<T>(Binary<T>::kInfinity), angle};
    }
    if (x > Binary<T>::kInfinity || y > Binary<T>::kInfinity)
    {
        return pair<T>(Binary<T>::kNan, Binary<T>::kNan);
    }
    if (x == 0 && y == 0)
    {
        return {value<T>(Binary<T>::kInfinity | Binary<T>::kSign), angle};
    }
    return {
        value<T>(finishBits<T>(logMagnitude(static_cast<double>(input.real), static_cast<double>(input.imaginary)))),
        angle};
}

// The small nonaxis hyperbolic branch has nonzero scalar and trigonometric
// factors. Gradual underflow inside its DD product may erase a zero sign;
// restore the exact product sign only when final conversion returns zero.
template <mathDetails::Float T>
[[nodiscard]] Bits<T> finishHyperbolicProduct(double scalar, Double angle, std::int32_t exponent) noexcept
{
    const auto result = finishBits<T>(boundedArithmetic::multiply({scalar, 0}, angle), exponent);
    if ((result & ~Binary<T>::kSign) == 0)
    {
        return ((bits(scalar) ^ bits(angle.high)) & Arithmetic::kSign) != 0 ? Binary<T>::kSign : Bits<T>{0};
    }
    return result;
}

template <bool Cosine, mathDetails::Float T> [[nodiscard]] ComplexValue<T> hyperbolic(ComplexValue<T> input) noexcept
{
    const auto x = magnitude(input.real);
    const auto y = magnitude(input.imaginary);
    const auto sx = bits(input.real) & Binary<T>::kSign;
    const auto sy = bits(input.imaginary) & Binary<T>::kSign;
    if (y >= Binary<T>::kInfinity)
    {
        if (x == 0)
        {
            return Cosine ? pair<T>(Binary<T>::kNan, sy ^ sx) : pair<T>(sx, Binary<T>::kNan);
        }
        if (x == Binary<T>::kInfinity)
        {
            return pair<T>(Binary<T>::kInfinity | (Cosine ? Bits<T>{0} : sx), Binary<T>::kNan);
        }
        return pair<T>(Binary<T>::kNan, Binary<T>::kNan);
    }
    if (x > Binary<T>::kInfinity)
    {
        return pair<T>(Binary<T>::kNan, y == 0 ? sy : Binary<T>::kNan);
    }
    if (y == 0)
    {
        return {Cosine ? mathFunctionValue<MathFunction::Cosh>(input.real)
                       : mathFunctionValue<MathFunction::Sinh>(input.real),
                value<T>(sy ^ (Cosine ? sx : Bits<T>{0}))};
    }
    const auto angles = sinCos(static_cast<double>(input.imaginary));
    if (x == 0)
    {
        const auto sine = finishBits<T>(angles.sine, angles.sineExponent);
        const auto cosine = finishBits<T>(angles.cosine, angles.cosineExponent);
        return Cosine ? pair<T>(cosine, sx ^ (sine & Binary<T>::kSign))
                      : pair<T>(sx ^ (cosine & Binary<T>::kSign), sine);
    }
    const auto ax = mathDetails::widen<T>(x);
    if (ax > 20)
    {
        const auto exponent = x == Binary<T>::kInfinity ? Double{ax, 0} : subtract(Double{ax, 0}, mathDetails::kLn2);
        const auto result =
            exponentialBoundaryPair<T>(exponent, static_cast<double>(input.imaginary), angles, ax, true);
        auto r = bits(result.real);
        auto i = bits(result.imaginary);
        if constexpr (Cosine)
        {
            i ^= sx;
        }
        else
        {
            r ^= sx;
        }
        return pair<T>(r, i);
    }
    const auto components = hyperbolicDetails::pair(static_cast<double>(input.real));
    const auto sh = components.sine;
    const auto ch = components.cosine;
    return pair<T>(finishHyperbolicProduct<T>(Cosine ? ch : sh, angles.cosine, angles.cosineExponent),
                   finishHyperbolicProduct<T>(Cosine ? sh : ch, angles.sine, angles.sineExponent));
}

// Private ordinary binary32 tangent path. Input real magnitude is in
// [2^-60,10]; rounded sine/cosine magnitudes lie in [2^-200,2].
// A result is used only when its binary32 rounding cell has ample margin
// for the certified old/new componentwise error envelope.
[[nodiscard]] inline bool ordinaryTangentStable(double input) noexcept
{
    constexpr std::uint64_t kRemainderMask = (std::uint64_t{1} << 29) - 1;
    constexpr std::uint64_t kMidpoint = std::uint64_t{1} << 28;
    constexpr std::uint64_t kMargin = std::uint64_t{1} << 16;
    const auto raw = magnitude(input);
    const auto exponent = raw >> 52;
    if (exponent < 898 || exponent > 1149)
    {
        return false;
    }
    const auto remainder = raw & kRemainderMask;
    const auto distance = remainder > kMidpoint ? remainder - kMidpoint : kMidpoint - remainder;
    return distance > kMargin;
}

[[nodiscard]] inline smallTangentDetails::Pair ordinaryTangent(double x, double sine, double cosine) noexcept
{
    namespace scalar = smallTangentDetails;
    const auto tail =
        std::bit_cast<double>(boundedArithmetic::finishBinary64(hyperbolicDetails::expm1(scalar::multiply(2, x))));
    const auto fourExponential = scalar::multiply(4, scalar::add(tail, 1));
    const auto denominator =
        scalar::add(scalar::multiply(tail, tail), scalar::multiply(fourExponential, scalar::multiply(cosine, cosine)));
    const auto realNumerator = scalar::multiply(tail, scalar::add(tail, 2));
    const auto imaginaryNumerator = scalar::multiply(fourExponential, scalar::multiply(sine, cosine));
    return {scalar::quotient(realNumerator, denominator), scalar::quotient(imaginaryNumerator, denominator)};
}

template <mathDetails::Float T> [[nodiscard]] ComplexValue<T> generalHyperbolicTangent(ComplexValue<T> input) noexcept
{
    const auto x = magnitude(input.real);
    const auto y = magnitude(input.imaginary);
    const auto sx = bits(input.real) & Binary<T>::kSign;
    const auto sy = bits(input.imaginary) & Binary<T>::kSign;
    if (x == Binary<T>::kInfinity)
    {
        const auto angle = y < Binary<T>::kInfinity ? sinCos(static_cast<double>(input.imaginary)) : SinCos{};
        const auto zeroSign = y < Binary<T>::kInfinity
                                  ? ((bits(angle.sine.high) ^ bits(angle.cosine.high)) & Arithmetic::kSign) != 0
                                  : sy != 0;
        return pair<T>(bits(T{1}) | sx, zeroSign ? Binary<T>::kSign : Bits<T>{0});
    }
    if (x > Binary<T>::kInfinity || y >= Binary<T>::kInfinity)
    {
        return pair<T>(Binary<T>::kNan, y == 0 ? sy : Binary<T>::kNan);
    }
    if (y == 0)
    {
        return {mathFunctionValue<MathFunction::Tanh>(input.real), value<T>(sy)};
    }
    if constexpr (std::same_as<T, float>)
    {
        constexpr std::uint32_t kSmallLimit = 0x3c800000U;
        if (x != 0 && x <= kSmallLimit && y <= kSmallLimit)
        {
            const auto result = smallTangentDetails::evaluate(mathDetails::widen<T>(x), mathDetails::widen<T>(y));
            return pair<T>(finishBits<T>({result.real, 0}) | sx, finishBits<T>({result.imaginary, 0}) | sy);
        }
    }
    if constexpr (std::same_as<T, double>)
    {
        constexpr std::uint64_t kSmallLower = 0x3370000000000000ULL;
        constexpr std::uint64_t kSmallUpper = 0x3f90000000000000ULL;
        if (x != 0 && x <= kSmallUpper && y <= kSmallUpper)
        {
            if (x >= kSmallLower && y >= kSmallLower)
            {
                const auto result = smallTangentDetails::evaluate64(mathDetails::widen<T>(x), mathDetails::widen<T>(y));
                return pair<T>(bits(result.real) | sx, bits(result.imaginary) | sy);
            }
        }
    }
    const auto angles = sinCos(static_cast<double>(input.imaginary));
    const auto sine = scale(angles.sine, angles.sineExponent);
    const auto cosine = scale(angles.cosine, angles.cosineExponent);
    const auto ax = mathDetails::widen<T>(x);
    if (ax > 20)
    {
        const auto factor = boundedArithmetic::multiply(boundedArithmetic::multiply(sine, cosine), {4, 0});
        return pair<T>(bits(T{1}) | sx,
                       scaledExponentialProduct<T>({static_cast<double>(ax > 2048 ? -4097.0 : -2 * ax), 0}, factor));
    }
    if (x == 0)
    {
        return pair<T>(sx, finishBits<T>(divide(sine, cosine)));
    }
    if constexpr (std::same_as<T, float>)
    {
        if (ax >= 0x1p-60 && ax <= 10)
        {
            const auto roundedSine = std::bit_cast<double>(boundedArithmetic::finishBinary64(sine));
            const auto roundedCosine = std::bit_cast<double>(boundedArithmetic::finishBinary64(cosine));
            constexpr std::uint64_t kComponentLower = 0x3370000000000000ULL;
            constexpr std::uint64_t kComponentUpper = 0x4000000000000000ULL;
            const auto sineMagnitude = magnitude(roundedSine);
            const auto cosineMagnitude = magnitude(roundedCosine);
            if (sineMagnitude >= kComponentLower && sineMagnitude <= kComponentUpper &&
                cosineMagnitude >= kComponentLower && cosineMagnitude <= kComponentUpper)
            {
                const auto result = ordinaryTangent(ax, roundedSine, roundedCosine);
                if (ordinaryTangentStable(result.real) && ordinaryTangentStable(result.imaginary))
                {
                    return pair<T>(finishBits<T>({result.real, 0}) | sx, finishBits<T>({result.imaginary, 0}));
                }
            }
        }
    }
    const auto components = hyperbolicDetails::pair(ax);
    const Double sh{components.sine, 0};
    const Double ch{components.cosine, 0};
    const auto denominator =
        boundedArithmetic::add(boundedArithmetic::multiply(sh, sh), boundedArithmetic::multiply(cosine, cosine));
    const auto realNumerator = boundedArithmetic::multiply(sh, ch);
    const auto imaginaryNumerator = boundedArithmetic::multiply(sine, cosine);
    if (denominator.high >= 0.5)
    {
        return pair<T>(finishBits<T>(boundedArithmetic::divideReduced(realNumerator, denominator)) | sx,
                       finishBits<T>(boundedArithmetic::divideReduced(imaginaryNumerator, denominator)));
    }
    return pair<T>(finishBits<T>(divide(realNumerator, denominator)) | sx,
                   finishBits<T>(divide(imaginaryNumerator, denominator)));
}

// Keep the exact tiny identity separate from the general kernel's stack
// and register state. Axis values retain their original scalar paths.
template <mathDetails::Float T> [[nodiscard]] ComplexValue<T> hyperbolicTangent(ComplexValue<T> input) noexcept
{
    constexpr Bits<T> kTinyLimit =
        std::same_as<T, float> ? static_cast<Bits<T>>(0x38800000U) : static_cast<Bits<T>>(0x3e30000000000000ULL);
    const auto x = magnitude(input.real);
    const auto y = magnitude(input.imaginary);
    if (x != 0 && y != 0 && x <= kTinyLimit && y <= kTinyLimit)
    {
        return input;
    }
    return generalHyperbolicTangent(input);
}

struct InverseParts
{
    Double angle;
    Double height;
};

// The caller admits 2^-26 < x < 1 and 0 < y <= 2^-100.
// Keep the corrected height's temporary storage off the other inverse paths.
[[nodiscard]] inline InverseParts belowCutInverseParts(double x, double y, bool complementary) noexcept
{
    const auto radical = mathDetails::composedSquareRoot(boundedArithmetic::multiply(
        boundedArithmetic::subtract(Double{1, 0}, {x, 0}), boundedArithmetic::add(Double{1, 0}, {x, 0})));
    const auto denominator = normalized(radical);
    const auto numerator = normalized(Double{y, 0});
    const auto quotient = boundedArithmetic::divideReduced(numerator.value, denominator.value);
    const auto height = value<double>(finishBits<double>(quotient, numerator.exponent - denominator.exponent));
    return {argument(complementary ? x : radical.high, complementary ? radical.high : x), {height, 0}};
}

// The caller admits 1 < x <= 2^500 and 0 < y <= 2^-100.
// Share the corrected root between the bounded logarithm and small complement.
// Normalize before quotient evaluation and finish its binary scale only once.
[[nodiscard]] inline InverseParts aboveCutInverseParts(double x, double y, bool complementary) noexcept
{
    const auto below = boundedArithmetic::subtract(Double{x, 0}, {1, 0});
    const auto above = boundedArithmetic::add(Double{x, 0}, {1, 0});
    const auto squared = boundedArithmetic::multiply(below, above);
    const auto root = mathDetails::composedSquareRoot(squared);
    const auto height = boundedArithmetic::composedLogarithm(boundedArithmetic::add(Double{x, 0}, root));
    if (!complementary)
    {
        return {mathDetails::kHalfPi, height};
    }
    const auto denominator = normalized(root);
    const auto numerator = normalized(Double{y, 0});
    const auto quotient = boundedArithmetic::divideReduced(numerator.value, denominator.value);
    const auto complement = value<double>(finishBits<double>(quotient, numerator.exponent - denominator.exponent));
    return {{complement, 0}, height};
}

// The middle graph supplies positive normalized DD radicands with normal high.
// Even scaling puts the radicand high in [1,4) and the divisor in [2,4].
// Low-word scaling can underflow; the middle proof retains that absolute loss.
[[nodiscard]] inline Double middleSquareRoot(Double input) noexcept
{
    if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
    {
        if (input.high >= 0x1p-201 && input.high < 0x1p1004)
        {
            const auto exponent = Arithmetic::decode(bits(input.high)).exponent;
            const auto halfExponent = exponent >= 0 ? exponent / 2 : -((-exponent + 1) / 2);
            const auto reduced = scale(input, -2 * halfExponent);
            const auto root = std::bit_cast<double>(mathDetails::squareRoot<double>(bits(reduced.high)));
            const auto residual =
                boundedArithmetic::subtract(reduced, boundedArithmetic::multiply(Double{root, 0}, {root, 0}));
            const auto correction = boundedArithmetic::divideReduced(
                residual, {boundedArithmetic::calculateBounded<FloatingOperation::Add>(root, root), 0});
            return scale(boundedArithmetic::add(Double{root, 0}, correction), halfExponent);
        }
    }
    return mathDetails::composedSquareRoot(input);
}

// Remaining finite inputs satisfy 0 <= x <= 2^500 and 2^-100 < y <= 2^500.
// Positive rationalized DD corrections avoid subtraction of nearly equal distances.
// Keep the middle graph's temporaries off already qualified tiny and axis paths.
[[nodiscard]] inline InverseParts middleInverseParts(double x, double y, bool complementary) noexcept
{
    const auto xp = boundedArithmetic::add(Double{x, 0}, {1, 0});
    const auto xm = boundedArithmetic::subtract(Double{x, 0}, {1, 0});
    const auto squaredY = boundedArithmetic::multiply(Double{y, 0}, {y, 0});
    const auto r = middleSquareRoot(boundedArithmetic::add(boundedArithmetic::multiply(xp, xp), squaredY));
    const auto s = middleSquareRoot(boundedArithmetic::add(boundedArithmetic::multiply(xm, xm), squaredY));
    const auto a = scale(boundedArithmetic::add(r, s), -1);
    const auto numerator = normalized(scale(squaredY, -1));
    const auto quotient = [&](Double denominator) noexcept
    {
        const auto divisor = normalized(denominator);
        return scale(boundedArithmetic::divideReduced(numerator.value, divisor.value),
                     numerator.exponent - divisor.exponent);
    };
    const auto dr = boundedArithmetic::add(r, xp);
    const auto ds = boundedArithmetic::add(s, x < 1 ? negate(xm) : xm);
    const auto correction = boundedArithmetic::add(quotient(dr), quotient(ds));
    const auto below = boundedArithmetic::add(x > 1 ? xm : Double{}, correction);
    const auto across = boundedArithmetic::add(x < 1 ? negate(xm) : Double{}, correction);
    const auto radial = middleSquareRoot(boundedArithmetic::multiply(across, boundedArithmetic::add(a, {x, 0})));
    const auto heightInput = boundedArithmetic::add(
        below, middleSquareRoot(boundedArithmetic::multiply(below, boundedArithmetic::add(a, {1, 0}))));
    const auto height = boundedArithmetic::composedLogarithm(boundedArithmetic::add(Double{1, 0}, heightInput));
    return {argument(complementary ? x : radial.high, complementary ? radial.high : x), height};
}

// For x,y >= 0, asin(x+iy) = angle+i*height. Rationalized distances
// preserve the small components at x=1 and for subnormal y. In particular,
// y*y and A-1 are never rounded before their square roots are recovered.
// Select the required angle before evaluation: each public inverse uses only
// one of atan2(x, radial) and atan2(radial, x). Keep one shared kernel body.
[[nodiscard]] inline InverseParts inverseParts(double x, double y, bool complementary) noexcept
{
    if (std::max(x, y) > 0x1p500)
    {
        return {argument(complementary ? x : y, complementary ? y : x),
                boundedArithmetic::add(logMagnitude(x, y), mathDetails::kLn2)};
    }
    if (x <= 0x1p-26 && y <= 0x1p-26)
    {
        return {complementary ? boundedArithmetic::subtract(mathDetails::kHalfPi, {x, 0}) : Double{x, 0}, {y, 0}};
    }
    if (y == 0)
    {
        if (x == 1)
        {
            return {complementary ? Double{} : mathDetails::kHalfPi, {0, 0}};
        }
        if (x <= 1)
        {
            const auto radical = mathDetails::composedSquareRoot(boundedArithmetic::multiply(
                boundedArithmetic::subtract(Double{1, 0}, {x, 0}), boundedArithmetic::add(Double{1, 0}, {x, 0})));
            return {argument(complementary ? x : radical.high, complementary ? radical.high : x), {0, 0}};
        }
        return {complementary ? Double{} : mathDetails::kHalfPi, {real<MathFunction::Acosh>(x), 0}};
    }
    if (y <= 0x1p-52)
    {
        if (x == 1)
        {
            const auto root = real<MathFunction::Sqrt>(y);
            return {complementary ? Double{root, 0} : boundedArithmetic::subtract(mathDetails::kHalfPi, {root, 0}),
                    {root, 0}};
        }
        if (y <= 0x1p-100)
        {
            if (x < 1)
            {
                return belowCutInverseParts(x, y, complementary);
            }
            return aboveCutInverseParts(x, y, complementary);
        }
    }
    return middleInverseParts(x, y, complementary);
}

template <ComplexFunction Operation, mathDetails::Float T>
[[nodiscard]] ComplexValue<T> inverseSine(ComplexValue<T> input) noexcept
{
    const auto x = magnitude(input.real);
    const auto y = magnitude(input.imaginary);
    const auto sx = bits(input.real) & Binary<T>::kSign;
    const auto sy = bits(input.imaginary) & Binary<T>::kSign;
    Double angle;
    Double complement;
    Double height;
    if (x >= Binary<T>::kInfinity || y >= Binary<T>::kInfinity)
    {
        if (x == Binary<T>::kInfinity && y == Binary<T>::kInfinity)
        {
            angle = complement = mathDetails::kQuarterPi;
        }
        else if (y == Binary<T>::kInfinity)
        {
            angle = x > Binary<T>::kInfinity ? Double{value<double>(Arithmetic::kNan), 0} : Double{};
            complement = x > Binary<T>::kInfinity ? angle : mathDetails::kHalfPi;
        }
        else if (x == Binary<T>::kInfinity)
        {
            angle = y > Binary<T>::kInfinity ? Double{value<double>(Arithmetic::kNan), 0} : mathDetails::kHalfPi;
            complement = y > Binary<T>::kInfinity ? angle : Double{};
        }
        else
        {
            angle = x == 0 ? Double{} : Double{value<double>(Arithmetic::kNan), 0};
            complement = x == 0 ? mathDetails::kHalfPi : Double{value<double>(Arithmetic::kNan), 0};
        }
        height = {value<double>(x == Binary<T>::kInfinity || y == Binary<T>::kInfinity ? Arithmetic::kInfinity
                                                                                       : Arithmetic::kNan),
                  0};
    }
    else
    {
        const auto result =
            inverseParts(mathDetails::widen<T>(x), mathDetails::widen<T>(y), Operation != ComplexFunction::Asin);
        angle = result.angle;
        complement = result.angle;
        height = result.height;
    }
    if constexpr (Operation == ComplexFunction::Asin)
    {
        return finish<T>(sx != 0 ? negate(angle) : angle, sy != 0 ? negate(height) : height);
    }
    else
    {
        const auto complete = sx != 0 ? subtract(mathDetails::kPi, complement) : complement;
        if constexpr (Operation == ComplexFunction::Acos)
        {
            return finish<T>(complete, sy == 0 ? negate(height) : height);
        }
        else
        {
            static_assert(Operation == ComplexFunction::Acosh);
            return finish<T>(height, sy != 0 ? negate(complete) : complete);
        }
    }
}

template <mathDetails::Float T> [[nodiscard]] ComplexValue<T> inverseTangentHyperbolic(ComplexValue<T> input) noexcept
{
    const auto x = magnitude(input.real);
    const auto y = magnitude(input.imaginary);
    const auto sx = bits(input.real) & Binary<T>::kSign;
    const auto sy = bits(input.imaginary) & Binary<T>::kSign;
    if (x == Binary<T>::kInfinity || y == Binary<T>::kInfinity)
    {
        return pair<T>(sx, y > Binary<T>::kInfinity ? Binary<T>::kNan : finishBits<T>(mathDetails::kHalfPi) | sy);
    }
    if (x > Binary<T>::kInfinity || y > Binary<T>::kInfinity)
    {
        return pair<T>(x == 0 ? sx : Binary<T>::kNan, Binary<T>::kNan);
    }
    const auto ax = mathDetails::widen<T>(x);
    const auto ay = mathDetails::widen<T>(y);
    if (ax == 1 && ay == 0)
    {
        return pair<T>(Binary<T>::kInfinity | sx, sy);
    }
    if (std::max(ax, ay) > 0x1p500)
    {
        const auto exponent = Arithmetic::decode(magnitude(std::max(ax, ay))).exponent;
        const auto xx = scale(ax, -exponent);
        const auto yy = scale(ay, -exponent);
        const auto denominator = boundedArithmetic::add(boundedArithmetic::multiply(Double{xx, 0}, {xx, 0}),
                                                        boundedArithmetic::multiply(Double{yy, 0}, {yy, 0}));
        return pair<T>(finishBits<T>(boundedArithmetic::divideReduced(Double{xx, 0}, denominator), -exponent) | sx,
                       finishBits<T>(mathDetails::kHalfPi) | sy);
    }
    // The preceding gate leaves ax, ay <= 2^500. Squares are <= 2^1000;
    // DD sums/differences and their elementary operations remain < 2^1005.
    // The residual's existing extreme/underflow fallback remains active.
    Double component;
    const auto below = boundedArithmetic::calculateBounded<FloatingOperation::Subtract>(1.0, ax);
    // For binary64 ax != 1, |RN(1-ax)| >= 2^-53. For ax == 1,
    // hypot(0, ay) is exactly ay, so the old 2^-250 radius gate is exact.
    if (ax == 1 && ay < 0x1p-250)
    {
        component = boundedArithmetic::multiply(
            boundedArithmetic::subtract(logMagnitude(ax + 1, ay), logMagnitude(ax - 1, ay)), {0.5, 0});
    }
    else
    {
        const auto denominator = boundedArithmetic::add(boundedArithmetic::multiply(Double{below, 0}, {below, 0}),
                                                        boundedArithmetic::multiply(Double{ay, 0}, {ay, 0}));
        // denominator < 2^62 implies ax < 2^32, hence numerator < 2^34.
        // Both preconditions of the reduced divider hold inside this gate.
        const auto ratio = denominator.high >= 0.5 && denominator.high < 0x1p62
                               ? boundedArithmetic::divideReduced(Double{4 * ax, 0}, denominator)
                               : divide(Double{4 * ax, 0}, denominator);
        component = boundedArithmetic::multiply(
            boundedArithmetic::composedLogarithm(boundedArithmetic::add(Double{1, 0}, ratio)), {0.25, 0});
    }
    const auto horizontal = boundedArithmetic::subtract(
        boundedArithmetic::subtract(Double{1, 0}, boundedArithmetic::multiply(Double{ax, 0}, {ax, 0})),
        boundedArithmetic::multiply(Double{ay, 0}, {ay, 0}));
    const auto angle = boundedArithmetic::multiply(argument(horizontal.high, 2 * ay), {0.5, 0});
    return pair<T>(finishBits<T>(component) | sx, finishBits<T>(angle) | sy);
}

// The real axis shares real pow's special-value precedence, but never calls
// its adaptive PMR classifier from this allocation-free noexcept kernel.
template <mathDetails::Float T> [[nodiscard]] T scalarPower(T base, T exponent) noexcept
{
    const auto a = magnitude(base);
    const auto b = magnitude(exponent);
    constexpr auto kOne = static_cast<Bits<T>>(Binary<T>::kBias) << Binary<T>::kFractionBits;
    const bool negative = (bits(exponent) & Binary<T>::kSign) != 0;
    if (b == 0 || a == kOne)
    {
        return T{1};
    }
    if (b == Binary<T>::kInfinity)
    {
        return value<T>((a < kOne) == negative ? Binary<T>::kInfinity : Bits<T>{0});
    }
    if (a == 0)
    {
        return value<T>(negative ? Binary<T>::kInfinity : Bits<T>{0});
    }
    if (a == Binary<T>::kInfinity)
    {
        return value<T>(negative ? Bits<T>{0} : Binary<T>::kInfinity);
    }
    const auto log = mathDetails::logarithm(mathDetails::widen<T>(a), true);
    const auto wideExponent = static_cast<double>(exponent);
    const auto estimate = mathDetails::calculate<FloatingOperation::Multiply>(log.high, wideExponent);
    if (estimate > 750)
    {
        return value<T>(Binary<T>::kInfinity);
    }
    if (estimate < -750)
    {
        return T{0};
    }
    auto product = multiply(log, {wideExponent, 0});
    constexpr auto kBoundary = std::same_as<T, double> ? Double{0x1.62e42fefa39efp+9, 0x1.aac9e3b39803fp-46}
                                                       : Double{0x1.62e42feda39efp+6, 0x1.6bc9e39e42ae9p-49};
    bool overflow = product.high > kBoundary.high;
    if (product.high == kBoundary.high)
    {
        const auto difference = mathDetails::calculate<FloatingOperation::Subtract>(product.low, kBoundary.low);
        if (absolute(difference) > 0x1p-50)
        {
            overflow = difference > 0;
        }
        else
        {
            const auto precise = complexPowerPrecision::scalarPower<T>(static_cast<double>(base), wideExponent);
            product = scale(precise.exponent.value, precise.exponent.exponent);
            overflow = precise.overflow;
        }
    }
    if (overflow)
    {
        return value<T>(Binary<T>::kInfinity);
    }
    return value<T>(std::min(scaledExponentialProduct<T>(product, {1, 0}), Binary<T>::kInfinity - Bits<T>{1}));
}

// At a unit semiaxis, a tiny residual can round around (1, a*epsilon).
// For saturating radii, bound its sign against the nearest axial anchor.
template <mathDetails::Float T>
[[nodiscard]] std::optional<ComplexValue<T>> nearAxisPower(ComplexValue<T> base, ComplexValue<T> exponent) noexcept
{
    using Format = Binary<T>;
    const auto x = magnitude(base.real);
    const auto y = magnitude(base.imaginary);
    const auto a = magnitude(exponent.real);
    const auto b = magnitude(exponent.imaginary);
    if (a <= bits(static_cast<T>(0x1p32)) || b > bits(static_cast<T>(0x1p-12)) || x == 0 || x >= Format::kInfinity ||
        y == 0 || y >= Format::kInfinity || a >= Format::kInfinity)
    {
        return std::nullopt;
    }
    const bool vertical = y > x;
    const auto major = vertical ? y : x;
    const auto minor = vertical ? x : y;
    const bool small = major < bits(T{1});
    const int realExponent = Format::decode(a).exponent;
    const auto decodedMinor = Format::decode(minor);
    const int ratioExponent = realExponent + decodedMinor.exponent - Format::decode(major).exponent;
    if (ratioExponent > -4)
    {
        return std::nullopt;
    }
    auto residualSign = (bits(exponent.real) ^ bits(base.real) ^ bits(base.imaginary)) & Format::kSign;
    if (vertical)
    {
        residualSign ^= Format::kSign;
    }
    int logScale = 0;
    int angleDominanceMargin = 14;
    if (major > bits(T{0.5}) && major < bits(T{2}))
    {
        if (major == bits(T{1}))
        {
            constexpr auto phaseBin = std::same_as<T, double> ? -30 : -15;
            constexpr T imaginaryLimit = std::same_as<T, double> ? static_cast<T>(0x1p-64) : static_cast<T>(0x1p-35);
            if ((a & Format::kFractionMask) != 0 || ratioExponent > phaseBin || b > bits(imaginaryLimit))
            {
                return std::nullopt;
            }
            // A power-of-two real exponent removes the axial turn exactly.
            // Scaling the minor coordinate upward preserves its significand, including subnormals.
            return pair<T>(bits(T{1}), Format::round(residualSign, ratioExponent, decodedMinor.significand << 3));
        }
        // The gap is exact by Sterbenz. Here gap/2 < |log(radius)| < 2*gap.
        logScale = Format::decode(magnitude(value<T>(major) - T{1})).exponent;
        if (realExponent + logScale < 14)
        {
            return std::nullopt;
        }
        angleDominanceMargin = 6;
    }
    bool resolveLogTerm = b != 0;
    unsigned quadrant = 0;
    if ((vertical || base.real < 0) && a < bits(static_cast<T>(0x1p55)))
    {
        // Beyond this range every binary32/64 significand represents a multiple of four.
        const double turns = static_cast<double>(exponent.real) * (vertical ? 1.0 : 2.0);
        const auto whole = static_cast<std::int64_t>(turns);
        if constexpr (std::same_as<T, double>)
        {
            const double fraction = absolute(turns - static_cast<double>(whole));
            if (fraction != 0)
            {
                const double distance = std::min(fraction, 1.0 - fraction);
                const int gapExponent = Format::decode(magnitude(distance)).exponent;
                // In radians, |a*epsilon| < distance/2 and |b*log(radius)| < 3*distance/4.
                if (ratioExponent > gapExponent - 3 || (b != 0 && Format::decode(b).exponent > gapExponent - 11))
                {
                    return std::nullopt;
                }
                residualSign = (bits(exponent.real) ^ bits(base.imaginary)) & Format::kSign;
                resolveLogTerm = false;
            }
        }
        quadrant = static_cast<unsigned>(whole) & 3U;
        if (base.imaginary < 0)
        {
            quadrant = (0U - quadrant) & 3U;
        }
    }
    if (resolveLogTerm)
    {
        const auto logSign = (bits(exponent.imaginary) & Format::kSign) ^ (small ? Format::kSign : Bits<T>{0});
        if (residualSign != logSign)
        {
            const int logExponent = Format::decode(b).exponent + logScale;
            if (logExponent >= ratioExponent + 4)
            {
                residualSign = logSign;
            }
            else if (ratioExponent < logExponent + angleDominanceMargin)
            {
                return std::nullopt;
            }
        }
    }
    const bool grows = ((bits(exponent.real) & Format::kSign) == 0) != small;
    const auto absolute = grows ? Format::kInfinity : Bits<T>{0};
    auto cosineSign = (quadrant & 1U) ? residualSign : Bits<T>{0};
    auto sineSign = (quadrant & 1U) ? Bits<T>{0} : residualSign;
    if (quadrant == 1U || quadrant == 2U)
    {
        cosineSign ^= Format::kSign;
    }
    if (quadrant >= 2U)
    {
        sineSign ^= Format::kSign;
    }
    return pair<T>(absolute | cosineSign, absolute | sineSign);
}

template <mathDetails::Float T>
[[nodiscard]] std::optional<Bits<T>> fixedPowerBoundaryComponent(const complexPowerPrecision::FixedEvaluation& fixed,
                                                                 const complexPowerPrecision::Natural& amplitude,
                                                                 bool imaginary,
                                                                 unsigned precision) noexcept
{
    using namespace complexPowerPrecision;
    const bool sine = imaginary != ((fixed.quadrant & 1U) != 0);
    const auto factor = boundaryTrig(fixed.angle.magnitude, sine, precision);
    auto product = boundaryProduct(amplitude, factor, precision);
    if (product.width() != precision && product.width() != precision + 1)
    {
        return std::nullopt;
    }
    Natural midpoint;
    midpoint.setBit(precision);
    Natural gap;
    gap.setBit(precision - (Binary<T>::kFractionBits + 2));
    midpoint.subtract(gap);
    const bool overflow = product.compare(midpoint) >= 0;
    auto distance = overflow ? product : midpoint;
    distance.subtract(overflow ? midpoint : product);
    // In units of 2^(bias+1), both argument errors and all fixed operations
    // contribute less than 2^(80-precision). Refine only an overlapping cell.
    if (distance.width() <= 80)
    {
        return std::nullopt;
    }
    bool negative = sine && fixed.angle.negative;
    if (imaginary)
    {
        negative = negative != (fixed.quadrant >= 2);
        negative = negative != fixed.negativePhase;
    }
    else
    {
        negative = negative != (fixed.quadrant == 1 || fixed.quadrant == 2);
    }
    const auto sign = negative ? Binary<T>::kSign : Bits<T>{0};
    if (overflow)
    {
        return sign | Binary<T>::kInfinity;
    }
    product.shiftLeft(kFraction - precision);
    const auto finite = narrow(product, false);
    return sign | std::min(finishBits<T>(finite.value, finite.exponent + Binary<T>::kBias + 1),
                           Binary<T>::kInfinity - Bits<T>{1});
}

template <mathDetails::Float T>
[[nodiscard]] ComplexValue<T> refineGridPowerBoundary(ComplexValue<T> base,
                                                      ComplexValue<T> exponent,
                                                      Bits<T> re,
                                                      Bits<T> im,
                                                      bool refineReal,
                                                      bool refineImaginary) noexcept
{
    using namespace complexPowerPrecision;
    const auto fixed =
        complexPowerPrecision::evaluate<true>(base.real, base.imaginary, exponent.real, exponent.imaginary, false);
    const auto center = Natural(kLn2).product(Natural(Binary<T>::kBias + 1));
    const auto delta = complexPowerPrecision::add(fixed.extent, {center, true});
    if (delta.magnitude.width() <= kFraction + 5)
    {
        for (const unsigned precision : {192U, 384U, 768U})
        {
            const auto amplitude = boundaryExponential(delta, precision);
            const auto refine = [&](bool imaginary, bool& pending, Bits<T>& result)
            {
                if (pending)
                {
                    if (const auto value = fixedPowerBoundaryComponent<T>(fixed, amplitude, imaginary, precision))
                    {
                        result = *value;
                        pending = false;
                    }
                }
            };
            refine(false, refineReal, re);
            refine(true, refineImaginary, im);
            if (!refineReal && !refineImaginary)
            {
                break;
            }
        }
    }
    return pair<T>(re, im);
}

template <mathDetails::Float T>
[[nodiscard]] ComplexValue<T>
powerExponentialPair(ComplexValue<T> base, ComplexValue<T> exponent, Double extent, const SinCos& angles) noexcept
{
    constexpr double lower = std::same_as<T, double> ? 708 : 87;
    constexpr double upper = std::same_as<T, double> ? 743 : 122;
    if (extent.high < lower || extent.high > upper)
    {
        return scaledExponentialPair<T>(extent, angles);
    }
    const auto evaluated = boundedArithmetic::composedExponential(extent);
    const auto initial = [&](Double factor, int scale, bool& refine)
    {
        if (factor.high == 0)
        {
            return scaledExponentialProduct<T>(extent, factor, scale);
        }
        const auto candidate = exponentialBoundaryProduct(evaluated, factor, scale);
        refine = nearExponentialBoundary<T>(candidate);
        return finishBits<T>(candidate.value, candidate.exponent);
    };
    bool refineReal = false;
    bool refineImaginary = false;
    auto re = initial(angles.cosine, angles.cosineExponent, refineReal);
    auto im = initial(angles.sine, angles.sineExponent, refineImaginary);
    if (refineReal || refineImaginary)
    {
        return refineGridPowerBoundary(base, exponent, re, im, refineReal, refineImaginary);
    }
    return pair<T>(re, im);
}

template <mathDetails::Float T>
[[nodiscard]] ComplexValue<T> highPrecisionPower(ComplexValue<T> base, ComplexValue<T> exponent) noexcept
{
    const auto x = static_cast<double>(base.real);
    const auto y = static_cast<double>(base.imaginary);
    const auto ax = absolute(x);
    const auto ay = absolute(y);
    if (x == 1 && ay != 0 && ay <= 0x1p-500 && exponent.imaginary != 0)
    {
        const auto s = normalized({y, 0});
        const auto by = scaledMultiply(normalized({static_cast<double>(exponent.imaginary), 0}), s);
        // For (1+i*y)^(a+i*b), form y*(a+b*y/2) before approximating either logarithm.
        // The normalized b*y retains both halves of the exact binary64 product.
        const auto leading =
            scaledAdd(normalized({static_cast<double>(exponent.real), 0}), {by.value, by.exponent - 1});
        auto phase = scaledMultiply(s, leading);
        if (phase.value.high == 0 || phase.exponent < -64)
        {
            if (leading.value.high == 0)
            {
                // Exact cancellation exposes -b*y^4/12. Its scale can be below the fixed-point grid.
                phase = scaledMultiply(scaledMultiply(by, s), scaledMultiply(s, s));
                phase.value = negate(mathDetails::divide(phase.value, {12, 0}));
            }
            const auto extent = scale(negate(by.value), by.exponent);
            return powerExponentialPair(base, exponent, extent, {phase.value, {1, 0}, phase.exponent, 0});
        }
    }
    // Keep exact rational zeros only when the logarithmic phase is zero.
    // Otherwise combine both phase terms at 2304-bit precision before the
    // final trigonometric approximation, avoiding cancellation after it.
    const bool unitAxis = (ax == 1 && ay == 0) || (ax == 0 && ay == 1);
    const bool rational = (ax == 0 || ay == 0 || ax == ay) && (magnitude(exponent.imaginary) == 0 || unitAxis);
    const auto precise = complexPowerPrecision::evaluate(
        x, y, static_cast<double>(exponent.real), static_cast<double>(exponent.imaginary), rational);
    auto angles = scaledSinCos(precise.angle.value, precise.angle.exponent);
    if ((precise.quadrant & 1) != 0)
    {
        std::swap(angles.sine, angles.cosine);
        std::swap(angles.sineExponent, angles.cosineExponent);
    }
    if (precise.quadrant >= 2)
    {
        angles.sine = negate(angles.sine);
    }
    if (precise.quadrant == 1 || precise.quadrant == 2)
    {
        angles.cosine = negate(angles.cosine);
    }
    if (precise.negativePhase)
    {
        angles.sine = negate(angles.sine);
    }
    if (rational)
    {
        const bool negativeReal = (bits(x) & Arithmetic::kSign) != 0;
        const auto turns = ax == 0 ? 2 : ay == 0 ? (negativeReal ? 4 : 0) : negativeReal ? 3 : 1;
        angles = rationalSinCos(static_cast<double>(exponent.real), turns, (bits(y) & Arithmetic::kSign) != 0);
    }
    const auto extent = precise.extent.exponent > 12
                            ? Double{static_cast<double>(precise.extent.value.high < 0 ? -8192.0 : 8192.0), 0}
                            : scale(precise.extent.value, precise.extent.exponent);
    return powerExponentialPair(base, exponent, extent, angles);
}

// Each admitted nonzero component is in [2^-200,2^200]. Exact products
// have quantum >= 2^-504; the largest partial remains below 2^403.
// Both direct and normalized evaluation therefore retain every binary64
// rounding point without intermediate overflow or gradual underflow.
[[nodiscard]] inline bool directPowerComponent(double input) noexcept
{
    const auto absoluteBits = magnitude(input);
    return absoluteBits == 0 || (absoluteBits >= bits(0x1p-200) && absoluteBits <= bits(0x1p200));
}

template <mathDetails::Float T> [[nodiscard]] inline bool directPowerExponentAdmitted(ComplexValue<T> exponent) noexcept
{
    if constexpr (std::same_as<T, float>)
    {
        // Every finite nonzero binary32 value is in [2^-149,2^128), a
        // subset of the original [2^-200,2^200] component admission.
        // Keep rejecting infinity and NaN even for direct helper callers.
        return magnitude(exponent.real) < Binary<T>::kInfinity && magnitude(exponent.imaginary) < Binary<T>::kInfinity;
    }
    else
    {
        return directPowerComponent(static_cast<double>(exponent.real)) &&
               directPowerComponent(static_cast<double>(exponent.imaginary));
    }
}

template <mathDetails::Float T>
[[nodiscard]] inline bool
directPowerComponentsAdmitted(Double logarithmic, const PowerAngle& theta, ComplexValue<T> exponent) noexcept
{
    return directPowerComponent(logarithmic.high) && directPowerComponent(logarithmic.low) &&
           directPowerComponent(theta.principal.high) && directPowerComponent(theta.principal.low) &&
           directPowerExponentAdmitted(exponent);
}

template <mathDetails::Float T>
[[nodiscard]] inline bool
directPowerAdmitted(Double logarithmic, const PowerAngle& theta, ComplexValue<T> exponent) noexcept
{
    return theta.tail.value.high == 0 && theta.tail.value.low == 0 &&
           directPowerComponentsAdmitted(logarithmic, theta, exponent);
}

[[nodiscard]] inline Double directPowerAdd(Double first, Double second) noexcept
{
    // Keep scaledAdd's zero transport and signed-zero behavior.
    if (first.high == 0)
    {
        return second;
    }
    if (second.high == 0)
    {
        return first;
    }
    return boundedArithmetic::add(first, second);
}

// Never let restoration erase a nonzero low component before admission.
// A restored nonzero component admitted below is normal and scales exactly.
[[nodiscard]] inline bool restoreDirectLogarithm(Scaled logarithmic, Double& result) noexcept
{
    if (logarithmic.exponent < -200 || logarithmic.exponent > 200)
    {
        return false;
    }
    const auto restored = scale(logarithmic.value, logarithmic.exponent);
    if (restored.low == 0 && logarithmic.value.low != 0)
    {
        return false;
    }
    result = restored;
    return true;
}

[[nodiscard]] inline Double addPowerOffset(Double offset, Double reduced) noexcept
{
    // Each nonzero table center dominates its reduced term. The same holds
    // for k*ln(2) and the quadrant offsets. FastTwoSum keeps the addition
    // residual; the final dot products consume both parts directly.
    const double high = offset.high + reduced.high;
    return {high, ((offset.high - high) + reduced.high) + (offset.low + reduced.low)};
}

[[nodiscard]] inline Double boundedPowerLog(double x, double y, bool exactGrid) noexcept
{
    const auto norm = exactGrid ? Double{x * x + y * y, 0} : boundedSquaredNorm(x, y);
    auto exponent = static_cast<std::int32_t>(bits(norm.high) >> 52) - Arithmetic::kBias;
    auto m = value<double>((bits(norm.high) & Arithmetic::kFractionMask) | bits(1.0));
    if (m > 0x1.6a09e667f3bcdp+0)
    {
        m *= 0.5;
        ++exponent;
    }
    // m is in [1/sqrt(2), sqrt(2)], so the rounded index is in [362, 724].
    const auto index = static_cast<std::uint32_t>(m * 512.0 + 0.5);
    const double center = index * 0x1p-9;
    const double delta = m - center;
    const auto inverse = 1.0 / center;
    const auto r = delta * inverse;
    const auto scaleFactor = value<double>(static_cast<std::uint64_t>(Arithmetic::kBias - exponent) << 52);
    const double low = (std::fma(-r, center, delta) + norm.low * scaleFactor) * inverse;
    const auto square = r * r;
    // Put the quadratic term in the head, then recover both its product
    // rounding and the addition residual with one FMA.
    const auto half = -0.5 * r;
    const auto high = r + half * r;
    const auto residual = std::fma(half, r, r - high);
    constexpr std::array coefficients{1.0 / 3, -0.25, 0.2, -1.0 / 6, 1.0 / 7, -0.125, 1.0 / 9};
    const auto higherTerms = coefficients[3] + r * (coefficients[4] + r * (coefficients[5] + r * coefficients[6]));
    const auto cubicFactor = coefficients[0] + r * (coefficients[1] + r * (coefficients[2] + r * higherTerms));
    const auto tail = (r * square) * cubicFactor;
    const auto correction = low * ((1.0 - r) * (1.0 + square) + square * square);
    const auto logarithm = addPowerOffset(kPowerLogarithmCenters[index - 362], {high, residual + (tail + correction)});
    const auto k = static_cast<double>(exponent);
    // The exponent is in [-5,7]. Its product with this head is exact.
    constexpr auto kLogTwoHigh = 0x1.62e42fefa39e8p-1;
    constexpr auto kLogTwoLow = (mathDetails::kLn2.high - kLogTwoHigh) + mathDetails::kLn2.low;
    const Double multiple{k * kLogTwoHigh, k * kLogTwoLow};
    const auto total = addPowerOffset(multiple, logarithm);
    return {0.5 * total.high, 0.5 * total.low};
}

[[nodiscard]] inline Double boundedPowerAngle(double x, double y, bool exactGrid) noexcept
{
    const auto a = std::min(absolute(x), absolute(y));
    const auto b = std::max(absolute(x), absolute(y));
    const auto index = static_cast<std::uint32_t>(512.0 * a / b + 0.5);
    const double center = index * 0x1p-9;
    // The nearest dyadic center leaves a numerator below one grid unit.
    // In this rectangle it fits exactly in binary64 even for full-width inputs.
    const double num = exactGrid ? a - center * b : std::fma(-center, b, a);
    const double den = exactGrid ? b + center * a : std::fma(center, a, b);
    const double inverse = 1.0 / den;
    const double r = num * inverse;
    auto residual = std::fma(-r, den, num);
    if (!exactGrid)
    {
        residual -= r * std::fma(center, a, b - den);
    }
    const double low = residual * inverse;
    const double square = r * r;
    constexpr auto& coefficients = mathDetails::kArctangentSeries;
    const auto p = coefficients[1].high +
                   square * (coefficients[2].high + square * (coefficients[3].high + square * coefficients[4].high));
    const Double reduced{r, (square * r) * p + low * (1.0 - square + square * square)};
    auto angle = addPowerOffset(kPowerArctangentCenters[index], reduced);
    if (absolute(y) > absolute(x))
    {
        angle = addPowerOffset(mathDetails::kHalfPi, negate(angle));
    }
    if (x < 0)
    {
        angle = addPowerOffset(mathDetails::kPi, negate(angle));
    }
    return y < 0 ? negate(angle) : angle;
}

template <mathDetails::Float T>
[[nodiscard]] inline ComplexValue<T> finishPowerPolar(double s, double c, double phaseLow, Double extent) noexcept
{
    const auto radius = std::exp(extent.high);
    // For |phase|,|extent| <= 48 the quadratic terms in the low parts
    // are below 2^-86. Preserve the linear rotation and radius corrections.
    return {static_cast<T>(radius * (c + (extent.low * c - phaseLow * s))),
            static_cast<T>(radius * (s + (extent.low * s + phaseLow * c)))};
}

[[nodiscard]] inline ComplexValue<double> boundedPowerPolar(double s, double c, Double extent) noexcept
{
    // Factor the radius into an exact power of two, a table value and
    // exp(r). The nearest center leaves |r| < 0.00542 including extent.low.
    const auto index = static_cast<std::int32_t>(extent.high * 0x1.71547652b82fep+6 + std::copysign(0.5, extent.high));
    const auto k = static_cast<double>(index);
    constexpr double kHead = 0x1.62e42fefa2000p-7;
    constexpr double kTail = (mathDetails::kLn2.high * 0x1p-6 - kHead) + mathDetails::kLn2.low * 0x1p-6;
    const auto r = (extent.high - k * kHead) + (extent.low - k * kTail);
    const auto square = r * r;
    constexpr auto& coefficients = mathDetails::kExponentialSeries;
    const auto p = (coefficients[2].high + r * coefficients[3].high) +
                   square * ((coefficients[4].high + r * coefficients[5].high) + square * coefficients[6].high);
    const auto delta = r + square * p;
    const auto position = static_cast<std::uint32_t>(index) & 63U;
    const auto exponent = (index - static_cast<std::int32_t>(position)) / 64;
    const auto& center = boundedArithmetic::kExponentialCenters[position];
    const auto scale = value<double>(static_cast<std::uint64_t>(Arithmetic::kBias + exponent) << 52);
    const auto radius = scale * (center.high + (center.low + center.high * delta));
    return {radius * c, radius * s};
}

[[nodiscard]] inline std::optional<ComplexValue<double>> boundedPower(ComplexValue<double> base,
                                                                      ComplexValue<double> exponent) noexcept
{
    const auto inside = [](double v)
    {
        return magnitude(v) - bits(0.125) <= bits(8.0) - bits(0.125);
    };
    if (!inside(base.real) || !inside(base.imaginary) || !inside(exponent.real) || !inside(exponent.imaginary) ||
        magnitude(base.real) == magnitude(base.imaginary))
    {
        return std::nullopt;
    }
    const standardMath::SavedErrno saved;
    // With the bottom 32 fraction bits clear, components in [1/8, 8] in
    // magnitude are multiples of 2^-23. Their squared norm fits in 2^53
    // such squared units. Products with a j/512 center and their sums fit too.
    const bool exactGrid = ((bits(base.real) | bits(base.imaginary)) & 0xffffffffULL) == 0;
    const auto logarithm = boundedPowerLog(base.real, base.imaginary, exactGrid);
    const auto angle = boundedPowerAngle(base.real, base.imaginary, exactGrid);
    const auto dot = [](double x, Double u, double y, Double v)
    {
        const auto p = x * u.high;
        const auto q = y * v.high;
        const auto sum = boundedArithmetic::twoSum(p, q);
        const auto errors = std::fma(x, u.high, -p) + std::fma(y, v.high, -q);
        return Double{sum.high, sum.low + (errors + (x * u.low + y * v.low))};
    };
    const auto phase = dot(exponent.real, angle, exponent.imaginary, logarithm);
    const auto extent = dot(exponent.real, logarithm, -exponent.imaginary, angle);
    if (magnitude(phase.high) <= bits(0x1p-14))
    {
        const auto tiny = phase.high + phase.low;
        if (magnitude(tiny) < bits(0x1p-26))
        {
            return std::nullopt;
        }
        // Here the first omitted terms are at most |phase|^5/120 for
        // sine and |phase|^4/24 for cosine, using the combined phase.
        const auto square = tiny * tiny;
        const auto sine = std::fma(mathDetails::kSineSeries[1].high * square, tiny, tiny);
        const auto cosine = std::fma(-0.5, square, 1.0);
        return boundedPowerPolar(sine, cosine, extent);
    }
    // Splitting the angle step keeps its product with the bounded integer
    // turn count exact in the head, including next to a quadrant boundary.
    const auto turns = static_cast<std::int32_t>(phase.high * 0x1.45f306dc9c883p+2 + std::copysign(0.5, phase.high));
    const auto k = static_cast<double>(turns);
    constexpr double kHead = 0x1.921fb54442d00p-3;
    constexpr double kTail = (mathDetails::kHalfPi.high * 0.125 - kHead) + mathDetails::kHalfPi.low * 0.125;
    const auto r = (phase.high - k * kHead) + (phase.low - k * kTail);
    const auto index = static_cast<std::uint32_t>(turns) & 31U;
    if ((index & 7U) == 0 && absolute(r) < 0x1p-26)
    {
        return std::nullopt;
    }
    // sin(j*pi/16). Exact axis entries keep a small component proportional
    // to the reduced angle when recombining the two factors.
    static constexpr auto kSine = []
    {
        constexpr std::array quarter{0.0,
                                     0x1.8f8b83c69a60bp-3,
                                     0x1.87de2a6aea963p-2,
                                     0x1.1c73b39ae68c8p-1,
                                     0x1.6a09e667f3bcdp-1,
                                     0x1.a9b66290ea1a3p-1,
                                     0x1.d906bcf328d46p-1,
                                     0x1.f6297cff75cb0p-1,
                                     1.0};
        std::array<double, 32> table{};
        for (std::size_t i = 0; i < 16; ++i)
        {
            table[i] = quarter[std::min(i, 16 - i)];
            table[16 + i] = -table[i];
        }
        return table;
    }();
    const auto square = r * r;
    const auto fourth = square * square;
    constexpr auto& sinCoefficients = mathDetails::kSineSeries;
    constexpr auto& cosCoefficients = mathDetails::kCosineSeries;
    const auto sineTail = (sinCoefficients[1].high + square * sinCoefficients[2].high) +
                          fourth * (sinCoefficients[3].high + square * sinCoefficients[4].high);
    const auto cosineTail =
        (cosCoefficients[3].high + square * cosCoefficients[4].high) + fourth * cosCoefficients[5].high;
    const auto reducedSine = r + (r * square) * sineTail;
    const auto cosineMinusOne =
        square * ((cosCoefficients[1].high + square * cosCoefficients[2].high) + fourth * cosineTail);
    const auto centerSine = kSine[index];
    const auto centerCosine = kSine[(index + 8U) & 31U];
    const auto sine = centerSine + (centerCosine * reducedSine + centerSine * cosineMinusOne);
    const auto cosine = centerCosine + (centerCosine * cosineMinusOne - centerSine * reducedSine);
    return boundedPowerPolar(sine, cosine, extent);
}

template <mathDetails::Float T>
[[nodiscard]] inline ComplexValue<T>
directPower(ComplexValue<T> base, ComplexValue<T> exponent, Double logarithmic, const PowerAngle& theta) noexcept
{
    const Double x{static_cast<double>(exponent.real), 0};
    const Double y{static_cast<double>(exponent.imaginary), 0};
    const auto imaginaryAngle = directPowerAdd(boundedArithmetic::multiply(y, theta.principal),
                                               boundedArithmetic::multiply(y, theta.tail.value));
    const auto extent = directPowerAdd(boundedArithmetic::multiply(x, logarithmic), negate(imaginaryAngle));
    const auto imaginaryLog = boundedArithmetic::multiply(y, logarithmic);
    Double realAngle;
    SinCos angles;
    if (theta.eighthTurns >= 0 && imaginaryLog.high == 0 && imaginaryLog.low == 0)
    {
        angles = rationalSinCos(
            static_cast<double>(exponent.real), theta.eighthTurns, (bits(base.imaginary) & Binary<T>::kSign) != 0);
    }
    else
    {
        // Combine the DD phase before trigonometric evaluation. This avoids
        // cancellation between separately approximated sine/cosine values.
        // Exact rational angles with zero logarithmic phase retain their
        // integer reduction; amplified cancellation keeps the guard below.
        realAngle = boundedArithmetic::multiply(x, theta.principal);
        const auto phase = directPowerAdd(realAngle, imaginaryLog);
        if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
        {
            // The full precision logarithm and angle above retain the bits
            // needed closer to an axis. Keep rational-phase and severe
            // cancellation handling in the existing reducers.
            if (theta.eighthTurns < 0 && magnitude(x.high) <= bits(8.0) && magnitude(y.high) <= bits(8.0) &&
                magnitude(phase.high) <= bits(48.0) && magnitude(extent.high) <= bits(48.0))
            {
                const standardMath::SavedErrno saved;
                const auto s = std::sin(phase.high);
                const auto c = std::cos(phase.high);
                if (std::min(absolute(s), absolute(c)) >= 0x1p-30)
                {
                    return finishPowerPolar<T>(s, c, phase.low, extent);
                }
            }
        }
        angles = scaledSinCos(phase, 0);
    }
    const auto effectiveExponent = [](Scaled term)
    {
        return term.value.high == 0 ? -10000 : term.exponent + Arithmetic::decode(magnitude(term.value.high)).exponent;
    };
    const auto phaseExponent = std::max(effectiveExponent({realAngle, 0}), effectiveExponent({imaginaryLog, 0}));
    const bool refine =
        phaseExponent != -10000 && (phaseExponent - effectiveExponent({angles.sine, angles.sineExponent}) > 40 ||
                                    phaseExponent - effectiveExponent({angles.cosine, angles.cosineExponent}) > 40);
    return refine ? highPrecisionPower(base, exponent) : powerExponentialPair(base, exponent, extent, angles);
}

// Enclose z^(2+ib) about the exact dyadic square. The correction is kept in
// units of 2^(2e+eb) so even a subnormal b separates a destination midpoint.
template <mathDetails::Float T>
[[nodiscard]] std::optional<ComplexValue<T>> enclosePerturbedSquare(ComplexValue<T> base, T b, int e) noexcept
{
    using Format = Binary<T>;
    const int eb = Format::decode(magnitude(b)).exponent;
    const int shift = 2 * e + eb - 10;
    // addValue decodes a nonzero integer offset with exponent at least zero.
    constexpr int minimumShift = 2 - 2 * Format::kBias - 3 * static_cast<int>(Format::kFractionBits);
    if (shift < minimumShift)
    {
        return std::nullopt;
    }
    const double x = scale(static_cast<double>(base.real), -e);
    const double y = scale(static_cast<double>(base.imaginary), -e);
    const double weight = scale(static_cast<double>(b), -eb);
    const double p = x * x - y * y;
    const double q = 2 * x * y;
    const double log = powerLogMagnitudeFor(base.real, base.imaginary).high;
    const double theta = powerAngleFor(base.real, base.imaginary).principal.high;
    const auto real = bits(base.real);
    const auto imaginary = bits(base.imaginary);
    const auto rounded = [&](bool transverse, double derivative) -> std::optional<Bits<T>>
    {
        const double correction = weight * derivative;
        // For small derivatives, a 2^-30 cell resolves the side of a square
        // midpoint. The derivative error is below 2^-32 and the Taylor tail
        // below 2^-90. Both grids leave room for two exact integer endpoints.
        const bool fine = absolute(correction) < 0x1p-8 && shift >= minimumShift + 20;
        const int cellShift = fine ? shift - 20 : shift;
        const int center = static_cast<int>(correction * (fine ? 0x1p30 : 0x1p10));
        const auto endpoint = [&](int offset)
        {
            mathDetails::ExactSum<T> sum;
            if (transverse)
            {
                sum.addProduct(real, imaginary);
                sum.addProduct(real, imaginary);
            }
            else
            {
                sum.addProduct(real, real);
                sum.addProduct(imaginary, imaginary, true);
            }
            sum.addValue(bits(static_cast<T>(offset)), cellShift);
            return sum.finish();
        };
        const auto lower = endpoint(center - 2);
        return lower == endpoint(center + 2) ? std::optional{lower} : std::nullopt;
    };
    const auto re = rounded(false, -theta * p - log * q);
    if (re)
    {
        if (const auto im = rounded(true, log * p - theta * q))
        {
            return pair<T>(*re, *im);
        }
    }
    return std::nullopt;
}

template <mathDetails::Float T>
[[nodiscard]] std::optional<ComplexValue<T>> squarePower(ComplexValue<T> base, T imaginaryExponent) noexcept
{
    using Arithmetic = Binary<T>;
    const auto x = bits(base.real);
    const auto y = bits(base.imaginary);
    const auto ax = magnitude(base.real);
    const auto ay = magnitude(base.imaginary);
    const auto b = magnitude(imaginaryExponent);
    constexpr int precision = Arithmetic::kFractionBits + 1;
    int displacement = 0;
    bool realDown = false;
    bool imaginaryDown = false;
    if (b != 0)
    {
        constexpr T limit = std::same_as<T, float> ? static_cast<T>(0x1p-120) : static_cast<T>(0x1p-200);
        if (b > bits(limit))
        {
            return std::nullopt;
        }
        const auto large = std::max(ax, ay);
        const auto e = Arithmetic::decode(large).exponent;
        constexpr int minimum = 1 - Arithmetic::kBias - static_cast<int>(Arithmetic::kFractionBits);
        if ((e > -32 && e < 32) || e < minimum / 2 - 4 || e > (Arithmetic::kBias + precision + 1) / 2 + 4)
        {
            return enclosePerturbedSquare(base, imaginaryExponent, e);
        }
        const double largest = value<T>(large);
        const double smallest = value<T>(std::min(ax, ay));
        if (smallest < largest * 0.125)
        {
            return enclosePerturbedSquare(base, imaginaryExponent, e);
        }
        // For P+iQ=z^2 the derivatives are -theta*P-L*Q and L*P-theta*Q, L=log|z|.
        // |P/Q| < 4 and |L| > 20 fix the real direction throughout this sector.
        const bool negativeB = (bits(imaginaryExponent) & Arithmetic::kSign) != 0;
        const bool reverse = negativeB != (e < 0);
        realDown = reverse != (((x ^ y) & Arithmetic::kSign) == 0);
        imaginaryDown = reverse != (ax < ay);
        const bool angleDown = negativeB != ((x & Arithmetic::kSign) == 0);
        if (smallest > largest * 0.5 && imaginaryDown != angleDown)
        {
            // Near the diagonal P is small and -theta*Q can determine the imaginary tie.
            const auto gap = largest - smallest;
            const auto scaledGap = gap * (static_cast<double>(e < 0 ? -e : e) + 2);
            if (scaledGap <= largest * 0.25)
            {
                imaginaryDown = angleDown;
            }
            else if (scaledGap < largest * 8)
            {
                const auto ratio = smallest / largest;
                const auto log = absolute(logMagnitudeFor(base.real, base.imaginary).high);
                const auto angle = absolute(powerAngleFor(base.real, base.imaginary).principal.high);
                const auto difference = log * (gap / largest) * (1 + ratio) - angle * (2 * ratio);
                if (absolute(difference) <= 0x1p-28)
                {
                    return enclosePerturbedSquare(base, imaginaryExponent, e);
                }
                if (difference < 0)
                {
                    imaginaryDown = angleDown;
                }
            }
        }
        displacement = 2 * e - (2 * precision + 24);
    }
    mathDetails::ExactSum<T> real;
    real.addProduct(x, x);
    real.addProduct(y, y, true);
    mathDetails::ExactSum<T> imaginary;
    imaginary.addProduct(x, y);
    imaginary.addProduct(x, y);
    if (b != 0)
    {
        real.addValue(bits(realDown ? T{-1} : T{1}), displacement);
        imaginary.addValue(bits(imaginaryDown ? T{-1} : T{1}), displacement);
    }
    return pair<T>(real.finish(), imaginary.finish());
}

template <mathDetails::Float T>
[[nodiscard]] ComplexValue<T> rotatePowerPair(Bits<T> primary, Bits<T> transverse, int quadrant) noexcept
{
    switch (static_cast<unsigned>(quadrant) & 3U)
    {
    case 0:
        return pair<T>(primary, transverse);
    case 1:
        return pair<T>(transverse ^ Binary<T>::kSign, primary);
    case 2:
        return pair<T>(primary ^ Binary<T>::kSign, transverse ^ Binary<T>::kSign);
    default:
        return pair<T>(transverse, primary ^ Binary<T>::kSign);
    }
}

// On the eight axis/diagonal rays, recognize exact half-subnormal radii
// before a tiny imaginary exponent is lost in the rounded log and angle.
template <mathDetails::Float T>
[[nodiscard]] std::optional<ComplexValue<T>> subnormalPowerMidpoint(ComplexValue<T> base,
                                                                    ComplexValue<T> exponent) noexcept
{
    using Format = Binary<T>;
    constexpr int target = 2 * (-Format::kBias - static_cast<int>(Format::kFractionBits));
    const auto x = magnitude(base.real);
    const auto y = magnitude(base.imaginary);
    const auto decoded = Format::decode(std::max(x, y));
    const auto zeros = std::countr_zero(decoded.significand);
    const int scale = 2 * (decoded.exponent - static_cast<int>(Format::kFractionBits) + zeros) + (x == y);
    if (absolute(static_cast<double>(exponent.real)) > -target || static_cast<double>(exponent.real) * scale != target)
    {
        return std::nullopt;
    }
    // Only powers of two can survive in the reduced denominator of a binary exponent.
    constexpr int targetTwos = std::countr_zero(static_cast<unsigned>(-target));
    const int shift = std::max(0, std::countr_zero(static_cast<unsigned>(scale)) - targetTwos);
    const int denominator = 1 << shift;
    const double scaled = static_cast<double>(exponent.real) * denominator;
    const int numerator = static_cast<int>(scaled);
    // For integral scaled, a*scale = numerator*scale/denominator is exactly
    // representable in binary64 (the integer product fits in 34 bits). Its
    // equality to target was already checked above.
    if (scaled != numerator)
    {
        return std::nullopt;
    }
    const bool negativeReal = (bits(base.real) & Format::kSign) != 0;
    int turns = x == 0 ? 2 : y == 0 ? (negativeReal ? 4 : 0) : (negativeReal ? 3 : 1);
    if ((bits(base.imaginary) & Format::kSign) != 0)
    {
        turns = -turns;
    }
    const int phase = turns * numerator;
    if (phase % (2 * denominator) != 0)
    {
        return std::nullopt;
    }
    std::uint64_t odd = decoded.significand >> zeros;
    std::uint64_t power = 1;
    if (odd != 1)
    {
        constexpr auto maximum = (std::uint64_t{1} << (Format::kFractionBits + 1)) - 1;
        if (numerator < 0 || numerator > static_cast<int>(Format::kFractionBits + 1))
        {
            return std::nullopt;
        }
        for (int root = denominator; root > 1; root /= 2)
        {
            const auto candidate = mathDetails::squareRootSignificand({odd, 0});
            if (candidate * candidate != odd)
            {
                return std::nullopt;
            }
            odd = candidate;
        }
        const auto limit = maximum / odd;
        for (int i = 0; i < numerator; ++i)
        {
            if (power > limit)
            {
                return std::nullopt;
            }
            power *= odd;
        }
    }
    const bool negativeB = (bits(exponent.imaginary) & Format::kSign) != 0;
    const bool grows = turns != 0 && negativeB != (turns < 0);
    const auto primary = static_cast<Bits<T>>((power >> 1) + static_cast<unsigned>(grows));
    const Bits<T> transverse = negativeB != (numerator > 0) ? Format::kSign : 0;
    return rotatePowerPair<T>(primary, transverse, phase / (2 * denominator));
}

// At radius 2^1024 compare the perturbation against the overflow midpoint
// before adding it to 1024*ln(2). The last accepted b changes with |log2(M)|.
[[nodiscard]] inline std::optional<ComplexValue<double>>
axisPowerOverflowBoundary(ComplexValue<double> base, ComplexValue<double> exponent) noexcept
{
    const auto x = magnitude(base.real);
    const auto y = magnitude(base.imaginary);
    const bool vertical = y > x;
    if (!vertical && base.real >= 0)
    {
        return std::nullopt;
    }
    const double weight = absolute(exponent.imaginary) * (vertical ? 0.5 : 1.0);
    if (weight < 0x1p-56 || weight >= 0x1p-55)
    {
        return std::nullopt;
    }
    const auto major = Arithmetic::decode(std::max(x, y));
    const auto minor = std::min(x, y);
    const auto scale = static_cast<unsigned>(std::abs(major.exponent));
    if (!std::has_single_bit(major.significand) || !std::has_single_bit(scale) ||
        exponent.real != 1024.0 / static_cast<double>(major.exponent) ||
        (minor != 0 && Arithmetic::decode(minor).exponent > major.exponent - 128))
    {
        return std::nullopt;
    }
    // Greatest binary64 weight t for which exp(-pi*t)*cos(2^j*ln(2)*t)
    // reaches 1-2^-54. The certified gap also covers the accepted off-axis tail.
    constexpr std::array kLastOverflow{0x1.45f306dc9c882p-56,
                                       0x1.45f306dc9c882p-56,
                                       0x1.45f306dc9c882p-56,
                                       0x1.45f306dc9c882p-56,
                                       0x1.45f306dc9c880p-56,
                                       0x1.45f306dc9c87ap-56,
                                       0x1.45f306dc9c863p-56,
                                       0x1.45f306dc9c803p-56,
                                       0x1.45f306dc9c687p-56,
                                       0x1.45f306dc9c093p-56,
                                       0x1.45f306dc9a8c6p-56,
                                       0x1.45f306dc94992p-56};
    const auto index = static_cast<unsigned>(std::countr_zero(scale)) + static_cast<unsigned>(vertical);
    const bool grows = ((bits(exponent.imaginary) ^ bits(base.imaginary)) & Arithmetic::kSign) != 0;
    const auto primary = grows || weight <= kLastOverflow[index] ? Arithmetic::kInfinity : Arithmetic::kInfinity - 1;
    const auto phase = boundedArithmetic::multiply(mathDetails::kLn2, {exponent.imaginary * major.exponent, 0});
    const auto transverse = finishBits<double>(phase, 1024);
    const int turns = static_cast<int>(exponent.real) * (vertical ? 1 : 2);
    const int quadrant = (bits(base.imaginary) & Arithmetic::kSign) != 0 ? -turns : turns;
    return rotatePowerPair<double>(primary, transverse, quadrant);
}

// At x^a = half the least subnormal, the first real displacement is quadratic.
// Normalize both perturbations together before comparing its sign and the phase.
template <mathDetails::Float T>
[[nodiscard]] std::optional<ComplexValue<T>> nearPositiveAxisHalfQuantum(ComplexValue<T> base,
                                                                         ComplexValue<T> exponent) noexcept
{
    using namespace complexPowerPrecision;
    using Format = Binary<T>;
    const auto x = Format::decode(magnitude(base.real));
    const int k = x.exponent;
    if (x.significand != Format::kHidden || k == 0)
    {
        return std::nullopt;
    }
    const int ratioExponent = Format::decode(magnitude(base.imaginary)).exponent - k;
    const auto b = magnitude(exponent.imaginary);
    const int scale = b == 0 ? ratioExponent : std::max(ratioExponent, Format::decode(b).exponent);
    if (scale > -16)
    {
        return std::nullopt;
    }
    constexpr int halfExponent = -Format::kBias - static_cast<int>(Format::kFractionBits);
    const auto twos = std::countr_zero(static_cast<unsigned>(std::abs(k)));
    const int odd = k / (1 << twos);
    if (halfExponent % odd != 0 || exponent.real != std::ldexp(static_cast<double>(halfExponent / odd), -twos))
    {
        return std::nullopt;
    }
    constexpr unsigned precision = 288;
    constexpr unsigned shift = kFraction - precision;
    auto ratio = fromDouble(base.imaginary, -k - scale);
    auto weight = fromDouble(exponent.imaginary, -scale);
    auto logTwo = Natural(complexPowerPrecision::kLn2);
    ratio.shiftRight(shift);
    weight.shiftRight(shift);
    logTwo.shiftRight(shift);
    const bool negativeY = (bits(base.imaginary) & Format::kSign) != 0;
    const bool negativeWeight = negativeY != ((bits(exponent.imaginary) & Format::kSign) != 0);
    const auto logTerm = boundaryProduct(weight, logTwo, precision).product(Natural(std::abs(k)));
    const auto phase =
        complexPowerPrecision::add(timesDouble({ratio, false}, exponent.real), {logTerm, negativeWeight != (k < 0)});
    const auto ratioSquared = boundaryProduct(ratio, ratio, precision);
    auto cross = boundaryProduct(ratio, weight, precision);
    cross.shiftLeft(1);
    auto displacement =
        complexPowerPrecision::add(timesDouble({ratioSquared, false}, exponent.real), {cross, !negativeWeight});
    displacement =
        complexPowerPrecision::add(displacement, {boundaryProduct(phase.magnitude, phase.magnitude, precision), true});
    // Integer-grid error is below 2^-240. The normalized Taylor remainder
    // is below 2^(55+2*scale). Reject overlap before deciding either sign.
    Natural uncertainty;
    uncertainty.setBit(static_cast<unsigned>(static_cast<int>(precision) + std::max(-239, 56 + 2 * scale)));
    if (phase.magnitude.compare(uncertainty) > 0 && displacement.magnitude.compare(uncertainty) > 0)
    {
        return pair<T>(displacement.negative ? 0 : 1, phase.negative != negativeY ? Format::kSign : 0);
    }

    // A larger perturbation can need its fourth-order term. Restore the
    // radius relative to the exact midpoint before comparing with one.
    const auto fixed =
        complexPowerPrecision::evaluate<true>(base.real, base.imaginary, exponent.real, exponent.imaginary, false);
    if (fixed.angle.magnitude.width() <= kFraction - 1260)
    {
        return std::nullopt;
    }
    const auto correction = Natural(complexPowerPrecision::kLn2).product(Natural(-halfExponent));
    const auto delta = complexPowerPrecision::add(fixed.extent, {correction, false});
    const auto radial = boundaryExponential(delta, precision);
    const auto cosine = boundaryTrig(fixed.angle.magnitude, false, precision);
    const auto product = boundaryProduct(radial, cosine, precision);
    Natural unit;
    unit.setBit(precision);
    const auto gap = complexPowerPrecision::add({product, false}, {unit, true});
    if (gap.magnitude.width() <= 80)
    {
        return std::nullopt;
    }
    return pair<T>(gap.negative ? 0 : 1, fixed.negativePhase ? Format::kSign : 0);
}

template <mathDetails::Float T>
[[nodiscard]] ComplexValue<T> power(ComplexValue<T> base, ComplexValue<T> exponent) noexcept
{
    if constexpr (std::same_as<T, double> && (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1))
    {
        if (const auto result = boundedPower(base, exponent))
        {
            return *result;
        }
    }
    const auto ar = magnitude(base.real);
    const auto ai = magnitude(base.imaginary);
    const auto br = magnitude(exponent.real);
    const auto bi = magnitude(exponent.imaginary);
    if ((br == 0 && bi == 0) || (bits(base.real) == bits(T{1}) && ai == 0))
    {
        return {T{1}, T{0}};
    }
    if (ar > Binary<T>::kInfinity || ai > Binary<T>::kInfinity || br > Binary<T>::kInfinity ||
        bi > Binary<T>::kInfinity)
    {
        return pair<T>(Binary<T>::kNan, Binary<T>::kNan);
    }
    if (ar == 0 && ai == 0 && bi == 0 && br == Binary<T>::kInfinity)
    {
        return pair<T>((bits(exponent.real) & Binary<T>::kSign) != 0 ? Binary<T>::kInfinity : Bits<T>{0}, 0);
    }
    if (ai == 0 && bi == 0 && (bits(base.real) & Binary<T>::kSign) == 0)
    {
        return {scalarPower(base.real, exponent.real),
                value<T>((bits(base.imaginary) ^ bits(exponent.real)) & Binary<T>::kSign)};
    }
    if (bi == 0 && br < Binary<T>::kInfinity && ai == 0 && (bits(base.real) & Binary<T>::kSign) != 0)
    {
        const auto decoded = Binary<T>::decode(magnitude(exponent.real));
        const auto distance = static_cast<std::int32_t>(Binary<T>::kFractionBits) - decoded.exponent;
        const bool integer = distance <= 0 || (distance <= static_cast<std::int32_t>(Binary<T>::kFractionBits) &&
                                               (decoded.significand & ((std::uint64_t{1} << distance) - 1)) == 0);
        if (integer)
        {
            const bool odd = distance >= 0 && ((decoded.significand >> distance) & 1) != 0;
            const auto result = scalarPower(value<T>(ar), exponent.real);
            const auto imaginarySign = ((bits(base.imaginary) ^ bits(exponent.real)) & Binary<T>::kSign) ^
                                       (odd ? Bits<T>{0} : Binary<T>::kSign);
            return pair<T>(bits(result) ^ (odd ? Binary<T>::kSign : Bits<T>{0}), imaginarySign);
        }
    }
    if (br >= Binary<T>::kInfinity || bi >= Binary<T>::kInfinity || ((ar == 0 && ai == 0) && bi != 0) ||
        ((ar == Binary<T>::kInfinity || ai == Binary<T>::kInfinity) && bi != 0))
    {
        return pair<T>(Binary<T>::kNan, Binary<T>::kNan);
    }
    if ((ar == 0 && ai == 0) || ar == Binary<T>::kInfinity || ai == Binary<T>::kInfinity)
    {
        const bool negativeReal = (bits(base.real) & Binary<T>::kSign) != 0;
        const auto turns = ar == Binary<T>::kInfinity && ai == Binary<T>::kInfinity ? (negativeReal ? 3 : 1)
                           : ai == Binary<T>::kInfinity                             ? 2
                           : negativeReal                                           ? 4
                                                                                    : 0;
        const auto angles =
            rationalSinCos(static_cast<double>(exponent.real), turns, (bits(base.imaginary) & Binary<T>::kSign) != 0);
        const bool grows = ((ar == 0 && ai == 0) == ((bits(exponent.real) & Binary<T>::kSign) != 0));
        const Double extent{static_cast<double>(grows ? 8192.0 : -8192.0), 0};
        return pair<T>(scaledExponentialProduct<T>(extent, angles.cosine),
                       scaledExponentialProduct<T>(extent, angles.sine));
    }
    if (bits(base.real) == ar && ar != 0 && ai != 0 && bi < bits(static_cast<T>(0x1p-15)))
    {
        if (const auto result = nearPositiveAxisHalfQuantum(base, exponent))
        {
            return *result;
        }
    }
    if constexpr (std::same_as<T, double>)
    {
        if (bi >= bits(0x1p-56) && bi < bits(0x1p-54))
        {
            if (const auto result = axisPowerOverflowBoundary(base, exponent))
            {
                return *result;
            }
        }
    }
    constexpr T perturbationLimit = std::same_as<T, float> ? static_cast<T>(0x1p-36) : static_cast<T>(0x1p-65);
    if (bi != 0 && bi <= bits(perturbationLimit) && (ar == 0 || ai == 0 || ar == ai))
    {
        if (const auto result = subnormalPowerMidpoint(base, exponent))
        {
            return *result;
        }
    }
    if (bits(exponent.real) == bits(T{2}) && ar != 0 && ai != 0 && ar != ai)
    {
        if (const auto result = squarePower(base, exponent.imaginary))
        {
            return *result;
        }
    }
    if (bi == 0 && ar == ai)
    {
        const auto diagonal = Binary<T>::decode(ar);
        bool integral = false;
        const bool odd = mathDetails::oddInteger<T>(br, integral);
        if (diagonal.significand == Binary<T>::kHidden && integral)
        {
            // Nonzero components have magnitude 2^(((2k+1)n-odd)/2).
            // Beyond these parity-preserving limits even |2k+1|=1 saturates either width.
            const T limit = odd ? T{4095} : T{4096};
            const auto limited = static_cast<std::int32_t>(std::clamp(exponent.real, -limit, limit));
            const auto powerOfTwo = ((2 * diagonal.exponent + 1) * limited - static_cast<std::int32_t>(odd)) / 2;
            const auto component = Binary<T>::round(0, powerOfTwo, std::uint64_t{Binary<T>::kHidden} << 3);
            // At and above 2^55 every representable integer is a multiple of eight in both widths.
            const auto n = br < bits(T{0x1p55}) ? static_cast<std::int64_t>(exponent.real) : std::int64_t{0};
            const auto turns = (bits(base.real) & Binary<T>::kSign) != 0 ? 3U : 1U;
            const auto octant = (static_cast<std::uint32_t>(n) * turns) & 7U;
            const auto real = (octant & 3U) == 2U ? Bits<T>{0} : component;
            const auto imaginary = (octant & 3U) == 0U ? Bits<T>{0} : component;
            // Match rationalSinCos at exact axes, including conjugation of a zero sine.
            const bool negativeSine = (octant > 4) != ((bits(base.imaginary) & Binary<T>::kSign) != 0);
            return pair<T>(real | (octant >= 3 && octant <= 5 ? Binary<T>::kSign : 0),
                           imaginary | (negativeSine ? Binary<T>::kSign : 0));
        }
    }
    // A 106-bit phase is adequate before this amplification threshold. Larger
    // finite exponents need more argument/logarithm bits before range reduction.
    if (std::max(absolute(static_cast<double>(exponent.real)), absolute(static_cast<double>(exponent.imaginary))) >
        0x1p32)
    {
        if (const auto classified = nearAxisPower(base, exponent))
        {
            return *classified;
        }
        return highPrecisionPower(base, exponent);
    }
    const auto rawLogarithmic = powerLogMagnitudeFor(base.real, base.imaginary);
    const auto theta = powerAngleFor(base.real, base.imaginary);
    // Each nonzero admitted component is within [2^-200,2^200]. The old
    // normalization/restoration is exact in this window, so defer it until
    // the scaled fallback is actually needed. Keep the zero-log path below:
    // log(1+i*tiny) can require a separately scaled squared component.
    if (rawLogarithmic.high != 0 && theta.tail.value.high == 0 && theta.tail.value.low == 0 &&
        directPowerComponentsAdmitted(rawLogarithmic, theta, exponent))
    {
        return directPower(base, exponent, rawLogarithmic, theta);
    }
    const auto logarithmic =
        powerLogMagnitude(static_cast<double>(base.real), static_cast<double>(base.imaginary), rawLogarithmic);
    Double directLog;
    if (theta.tail.value.high == 0 && theta.tail.value.low == 0 && restoreDirectLogarithm(logarithmic, directLog) &&
        directPowerComponentsAdmitted(directLog, theta, exponent))
    {
        return directPower(base, exponent, directLog, theta);
    }
    const auto x = normalized({static_cast<double>(exponent.real), 0});
    const auto y = normalized({static_cast<double>(exponent.imaginary), 0});
    const auto principal = normalized(theta.principal);
    auto negativeAngle = scaledAdd(scaledMultiply(y, principal), scaledMultiply(y, theta.tail));
    negativeAngle.value = negate(negativeAngle.value);
    const auto extentParts = scaledAdd(scaledMultiply(x, logarithmic), negativeAngle);
    Scaled realAngle;
    const auto imaginaryLog = scaledMultiply(y, logarithmic);
    const auto phaseTail = scaledMultiply(x, theta.tail);
    const bool rationalPhase = theta.eighthTurns >= 0 && imaginaryLog.value.high == 0 && imaginaryLog.value.low == 0;
    SinCos angles;
    if (rationalPhase)
    {
        angles = rationalSinCos(
            static_cast<double>(exponent.real), theta.eighthTurns, (bits(base.imaginary) & Binary<T>::kSign) != 0);
        if (phaseTail.value.high != 0)
        {
            angles = combine(angles, scaledSinCos(phaseTail.value, phaseTail.exponent));
        }
    }
    else
    {
        std::int32_t quadrant = 0;
        if (theta.eighthTurns >= 0 && absolute(static_cast<double>(exponent.real)) >= 0.25)
        {
            const auto reduced = reducedRationalPowerPhase(
                static_cast<double>(exponent.real), theta.eighthTurns, (bits(base.imaginary) & Binary<T>::kSign) != 0);
            realAngle = reduced.value;
            quadrant = reduced.quadrant;
        }
        else
        {
            realAngle = scaledMultiply(x, principal);
        }
        // Combine only the exactly reduced rational residual with the other
        // phase terms. Its integer quadrant contributes no approximation error.
        const auto phase = scaledAdd(scaledAdd(realAngle, imaginaryLog), phaseTail);
        angles = scaledSinCos(phase.value, phase.exponent);
        const auto residue = static_cast<std::uint32_t>((quadrant % 4 + 4) % 4);
        if ((residue & 1) != 0)
        {
            std::swap(angles.sine, angles.cosine);
            std::swap(angles.sineExponent, angles.cosineExponent);
        }
        if (residue >= 2)
        {
            angles.sine = negate(angles.sine);
        }
        if (residue == 1 || residue == 2)
        {
            angles.cosine = negate(angles.cosine);
        }
    }
    // A phase close to an axis amplifies its argument/logarithm error.
    // Compare the computed term scale with each output factor, retaining more
    // than thirteen bits beyond binary64 precision before using the DD path.
    // Exact rational reduction is excluded only when no logarithmic phase
    // is combined with it; every numerically combined principal is counted.
    const auto effectiveExponent = [](Scaled term)
    {
        return term.value.high == 0 ? -10000 : term.exponent + Arithmetic::decode(magnitude(term.value.high)).exponent;
    };
    const auto phaseExponent = std::max({rationalPhase ? -10000 : effectiveExponent(realAngle),
                                         effectiveExponent(imaginaryLog),
                                         effectiveExponent(phaseTail)});
    if (phaseExponent != -10000 && (phaseExponent - effectiveExponent({angles.sine, angles.sineExponent}) > 40 ||
                                    phaseExponent - effectiveExponent({angles.cosine, angles.cosineExponent}) > 40))
    {
        return highPrecisionPower(base, exponent);
    }
    Double extent;
    if (extentParts.value.high != 0 && extentParts.exponent > 12)
    {
        extent = {static_cast<double>((bits(extentParts.value.high) & Arithmetic::kSign) != 0 ? -8192.0 : 8192.0), 0};
    }
    else
    {
        extent = scale(extentParts.value, extentParts.exponent);
    }
    return powerExponentialPair(base, exponent, extent, angles);
}

template <ComplexFunction Operation, mathDetails::Float T>
[[nodiscard]] ComplexValue<T> evaluate(ComplexValue<T> first, ComplexValue<T> second = {}) noexcept
{
    if constexpr (std::same_as<T, double> && (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1) &&
                  (Operation == ComplexFunction::Log || Operation == ComplexFunction::Acos ||
                   Operation == ComplexFunction::Atanh))
    {
        if (const auto result = standardInverseOrLog<Operation>(first))
        {
            return *result;
        }
    }
    if constexpr (Operation == ComplexFunction::Exp)
    {
        return exponential(first);
    }
    else if constexpr (Operation == ComplexFunction::Log)
    {
        return logarithm(first);
    }
    else if constexpr (Operation == ComplexFunction::Pow)
    {
        return power(first, second);
    }
    else if constexpr (Operation == ComplexFunction::Sinh || Operation == ComplexFunction::Cosh)
    {
        return hyperbolic<Operation == ComplexFunction::Cosh>(first);
    }
    else if constexpr (Operation == ComplexFunction::Tanh)
    {
        return hyperbolicTangent(first);
    }
    else if constexpr (Operation == ComplexFunction::Sin || Operation == ComplexFunction::Cos ||
                       Operation == ComplexFunction::Tan)
    {
        const ComplexValue<T> rotated{flipped(first.imaginary), first.real};
        if constexpr (Operation == ComplexFunction::Cos)
        {
            return hyperbolic<true>(rotated);
        }
        else
        {
            const auto result =
                Operation == ComplexFunction::Sin ? hyperbolic<false>(rotated) : hyperbolicTangent(rotated);
            return {result.imaginary, flipped(result.real)};
        }
    }
    else if constexpr (Operation == ComplexFunction::Asin || Operation == ComplexFunction::Acos ||
                       Operation == ComplexFunction::Acosh)
    {
        return inverseSine<Operation>(first);
    }
    else if constexpr (Operation == ComplexFunction::Asinh)
    {
        const auto result = inverseSine<ComplexFunction::Asin>(ComplexValue<T>{flipped(first.imaginary), first.real});
        return {result.imaginary, flipped(result.real)};
    }
    else if constexpr (Operation == ComplexFunction::Atan)
    {
        const auto result = inverseTangentHyperbolic(ComplexValue<T>{flipped(first.imaginary), first.real});
        return {result.imaginary, flipped(result.real)};
    }
    else
    {
        static_assert(Operation == ComplexFunction::Atanh);
        return inverseTangentHyperbolic(first);
    }
}
} // namespace litrity::runtime::complexTranscendental
