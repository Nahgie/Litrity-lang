#pragma once

#include "Runtime/ComplexBoundedArithmetic.h"

namespace litrity::runtime::complexTranscendental::smallTangentDetails
{
struct Pair
{
    double real;
    double imaginary;
};

[[nodiscard]] inline double add(double first, double second) noexcept
{
    return boundedArithmetic::calculateBounded<FloatingOperation::Add>(first, second);
}

[[nodiscard]] inline double subtract(double first, double second) noexcept
{
    return boundedArithmetic::calculateBounded<FloatingOperation::Subtract>(first, second);
}

[[nodiscard]] inline double multiply(double first, double second) noexcept
{
    return boundedArithmetic::calculateBounded<FloatingOperation::Multiply>(first, second);
}

[[nodiscard]] inline double quotient(double numerator, double denominator) noexcept
{
    if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
    {
        return boundedArithmetic::represented(numerator / denominator);
    }
    else
    {
        return mathDetails::calculate<FloatingOperation::Divide>(numerator, denominator);
    }
}

// Private binary32-only input contract: x and y are exact positive widened
// binary32 magnitudes in [2^-149, 2^-6]. Axis cases remain with the caller.
// Every intermediate is normal binary64 or exact zero. The denominator is above 0.999.
// This path targets <=1 binary32 ULP; it does not claim DD bit identity.
[[nodiscard]] inline Pair evaluate(double x, double y) noexcept
{
    constexpr double kTwoThirds = 0x1.5555555555555p-1;
    constexpr double kTwoFifteenths = 0x1.1111111111111p-3;
    constexpr double kFourOver315 = 0x1.a01a01a01a01ap-7;
    constexpr double kOneThird = 0x1.5555555555555p-2;
    constexpr double kTwoOver45 = 0x1.6c16c16c16c17p-5;
    constexpr double kOneOver315 = 0x1.a01a01a01a01ap-9;
    const auto xx = multiply(x, x);
    const auto yy = multiply(y, y);
    const auto realNumerator = multiply(
        x, add(1, multiply(xx, add(kTwoThirds, multiply(xx, add(kTwoFifteenths, multiply(xx, kFourOver315)))))));
    const auto imaginaryNumerator = multiply(
        y,
        subtract(
            1, multiply(yy, subtract(kTwoThirds, multiply(yy, subtract(kTwoFifteenths, multiply(yy, kFourOver315)))))));
    const auto hyperbolicSquare =
        multiply(xx, add(1, multiply(xx, add(kOneThird, multiply(xx, add(kTwoOver45, multiply(xx, kOneOver315)))))));
    const auto circularSquare = multiply(
        yy,
        subtract(1, multiply(yy, subtract(kOneThird, multiply(yy, subtract(kTwoOver45, multiply(yy, kOneOver315)))))));
    const auto denominator = add(1, subtract(hyperbolicSquare, circularSquare));
    return {quotient(realNumerator, denominator), quotient(imaginaryNumerator, denominator)};
}

// Private binary64 input contract: positive x,y in [2^-200,2^-6].
// Evaluate only the O(x*x+y*y) correction before one final binary64 sum.
// Every intermediate is normal binary64 or zero; axes stay with the caller.
// The rational certificate bounds pre-final-add relative error by 2^-56.
[[nodiscard]] inline Pair evaluate64(double x, double y) noexcept
{
    constexpr double kTwoThirds = 0x1.5555555555555p-1;
    constexpr double kTwoFifteenths = 0x1.1111111111111p-3;
    constexpr double kFourOver315 = 0x1.a01a01a01a01ap-7;
    constexpr double kOneThird = 0x1.5555555555555p-2;
    constexpr double kTwoOver45 = 0x1.6c16c16c16c17p-5;
    constexpr double kOneOver315 = 0x1.a01a01a01a01ap-9;
    const auto xx = multiply(x, x);
    const auto yy = multiply(y, y);
    const auto realCorrection =
        multiply(xx, add(kTwoThirds, multiply(xx, add(kTwoFifteenths, multiply(xx, kFourOver315)))));
    const auto imaginaryCorrection =
        multiply(yy, subtract(kTwoThirds, multiply(yy, subtract(kTwoFifteenths, multiply(yy, kFourOver315)))));
    const auto hyperbolicSquare =
        multiply(xx, add(1, multiply(xx, add(kOneThird, multiply(xx, add(kTwoOver45, multiply(xx, kOneOver315)))))));
    const auto circularSquare = multiply(
        yy,
        subtract(1, multiply(yy, subtract(kOneThird, multiply(yy, subtract(kTwoOver45, multiply(yy, kOneOver315)))))));
    const auto delta = subtract(hyperbolicSquare, circularSquare);
    const auto denominator = add(1, delta);
    const auto realTail = quotient(subtract(realCorrection, delta), denominator);
    const auto imaginaryTail = quotient(subtract(-imaginaryCorrection, delta), denominator);
    return {add(x, multiply(x, realTail)), add(y, multiply(y, imaginaryTail))};
}
} // namespace litrity::runtime::complexTranscendental::smallTangentDetails
