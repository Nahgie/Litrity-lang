#pragma once

#include "Runtime/MathFunctions.h"

namespace litrity::runtime
{
template <mathDetails::Float T> struct ComplexValue
{
    T real{};
    T imaginary{};
};

enum class ComplexFunction : std::uint8_t
{
    Add,
    Subtract,
    Multiply,
    Divide,
    Abs,
    Arg,
    Real,
    Imaginary,
    Conjugate,
    Project,
    Sqrt,
    Exp,
    Log,
    Pow,
    Sin,
    Cos,
    Tan,
    Sinh,
    Cosh,
    Tanh,
    Asin,
    Acos,
    Atan,
    Asinh,
    Acosh,
    Atanh,
};

} // namespace litrity::runtime
