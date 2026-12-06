#pragma once
#include "Runtime/ComplexBoundedArithmetic.h"

namespace litrity::runtime::complexTranscendental::hyperbolicDetails
{
using mathDetails::Double;
using mathDetails::Binary;
namespace bounded = boundedArithmetic;

// Finite 0 <= input <= 20. The small branch uses a 24-term
// six-compensated-stage series; input >= 0.5 uses the checked 64-center exponential table.
// Preserve the separate high/low scaling and compensated subtraction. Each DD component
// is below 2^30; the original residual's underflow fallback stays in place.
[[nodiscard]] inline Double expm1(double input) noexcept
{
    if (input < 0.5)
    {
        // This approximation feeds the separately rounded binary64 pair
        // only. It is not a binary106 logarithm/power intermediate.
        // Evaluate x * (1 + x/2! + ... + x^23/24!), retaining six
        // compensated leading stages. See the rational error certificate.
        double high = mathDetails::kExponentialSeries[24].high;
        for (std::size_t index = 24; index > 7; --index)
        {
            high = bounded::calculateBounded<FloatingOperation::Add>(
                bounded::calculateBounded<FloatingOperation::Multiply>(high, input),
                mathDetails::kExponentialSeries[index - 1].high);
        }
        Double result{high, 0};
        for (std::size_t index = 7; index > 1; --index)
        {
            result = bounded::add(bounded::multiply(result, {input, 0}), mathDetails::kExponentialSeries[index - 1]);
        }
        return bounded::multiply(result, {input, 0});
    }
    const auto exponential = bounded::composedExponential({input, 0});
    const auto high =
        std::bit_cast<double>(bounded::finishBinary64({exponential.significand.high, 0}, exponential.exponent));
    const auto low =
        std::bit_cast<double>(bounded::finishBinary64({exponential.significand.low, 0}, exponential.exponent));
    return bounded::subtract(Double{high, low}, {1, 0});
}

struct Pair
{
    double sine;
    double cosine;
};

// Finite |input| <= 20; each rounded output magnitude is below 2^28.
// Sharing tail/denominator removes duplicate work only. Both scalar results
// still round to binary64 before the complex operation multiplies them.
[[nodiscard]] inline Pair pair(double input) noexcept
{
    const auto raw = std::bit_cast<std::uint64_t>(input);
    const auto sign = raw & Binary<double>::kSign;
    const auto x = std::bit_cast<double>(raw & ~Binary<double>::kSign);
    if (x < 0x1p-27)
    {
        return {input, 1};
    }
    const auto tail = expm1(x);
    const auto denominator = bounded::add(tail, {1, 0});
    const auto sine = bounded::multiply(bounded::add(tail, bounded::divideReduced(tail, denominator)), {0.5, 0});
    const auto cosine = bounded::add(
        Double{1, 0}, bounded::divideReduced(bounded::multiply(tail, tail), bounded::multiply(denominator, {2, 0})));
    return {std::bit_cast<double>(bounded::finishBinary64(sine) | sign),
            std::bit_cast<double>(bounded::finishBinary64(cosine))};
}
}
