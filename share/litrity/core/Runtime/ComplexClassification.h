#pragma once

#include "Runtime/ComplexTypes.h"

#include <bit>
#include <cstdint>

namespace litrity::runtime
{
enum class ComplexFailure : std::uint8_t
{
    None,
    Domain,
    Pole,
};

// Public mathematical failures remain distinct from the total internal numeric
// kernel. Input NaNs propagate successfully; a finite overflow is not a domain
// error. Only input bits are inspected, with no allocation or floating-state use.
template <ComplexFunction Operation, mathDetails::Float T>
[[nodiscard]] constexpr ComplexFailure complexFailure(ComplexValue<T> first, ComplexValue<T> second = {}) noexcept
{
    using Binary = detail::BinaryArithmetic<T>;
    using Bits = typename Binary::Bits;
    const auto a = std::bit_cast<Bits>(first.real);
    const auto b = std::bit_cast<Bits>(first.imaginary);
    const auto x = a & ~Binary::kSign;
    const auto y = b & ~Binary::kSign;
    constexpr auto kInfinity = Binary::kInfinity;
    constexpr auto kOne = static_cast<Bits>(Binary::kBias) << Binary::kFractionBits;
    if constexpr (Operation == ComplexFunction::Pow)
    {
        const auto c = std::bit_cast<Bits>(second.real);
        const auto d = std::bit_cast<Bits>(second.imaginary);
        const auto u = c & ~Binary::kSign;
        const auto v = d & ~Binary::kSign;
        if ((u == 0 && v == 0) || (a == kOne && y == 0))
        {
            return ComplexFailure::None;
        }
        if (x > kInfinity || y > kInfinity || u > kInfinity || v > kInfinity)
        {
            return ComplexFailure::None;
        }
        if (x == 0 && y == 0)
        {
            if (v != 0)
            {
                return ComplexFailure::Domain;
            }
            // The scalar rule distinguishes finite negative exponents (pole)
            // from -infinity (successful infinity); every zero sign follows it.
            return u < kInfinity && (c & Binary::kSign) != 0 ? ComplexFailure::Pole : ComplexFailure::None;
        }
        if (v == kInfinity || ((x == kInfinity || y == kInfinity) && v != 0))
        {
            return ComplexFailure::Domain;
        }
        if (u == kInfinity)
        {
            // An infinite exponent has a defined scalar-axis limit here. The
            // other cases require an undefined infinite complex phase.
            return y == 0 && (a & Binary::kSign) == 0 ? ComplexFailure::None : ComplexFailure::Domain;
        }
        return ComplexFailure::None;
    }
    if (x > kInfinity || y > kInfinity)
    {
        return ComplexFailure::None;
    }
    if constexpr (Operation == ComplexFunction::Log)
    {
        return x == 0 && y == 0 ? ComplexFailure::Pole : ComplexFailure::None;
    }
    else if constexpr (Operation == ComplexFunction::Atanh)
    {
        return x == kOne && y == 0 ? ComplexFailure::Pole : ComplexFailure::None;
    }
    else if constexpr (Operation == ComplexFunction::Atan)
    {
        return x == 0 && y == kOne ? ComplexFailure::Pole : ComplexFailure::None;
    }
    else if constexpr (Operation == ComplexFunction::Exp)
    {
        return y == kInfinity && a != (kInfinity | Binary::kSign) ? ComplexFailure::Domain : ComplexFailure::None;
    }
    else if constexpr (Operation == ComplexFunction::Sin || Operation == ComplexFunction::Cos)
    {
        return x == kInfinity ? ComplexFailure::Domain : ComplexFailure::None;
    }
    else if constexpr (Operation == ComplexFunction::Tan)
    {
        return x == kInfinity && y != kInfinity ? ComplexFailure::Domain : ComplexFailure::None;
    }
    else if constexpr (Operation == ComplexFunction::Sinh || Operation == ComplexFunction::Cosh)
    {
        return y == kInfinity ? ComplexFailure::Domain : ComplexFailure::None;
    }
    else if constexpr (Operation == ComplexFunction::Tanh)
    {
        return y == kInfinity && x != kInfinity ? ComplexFailure::Domain : ComplexFailure::None;
    }
    else
    {
        return ComplexFailure::None;
    }
}
} // namespace litrity::runtime
