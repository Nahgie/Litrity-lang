#pragma once

#include "Runtime/NumericCore.h"

#include <cmath>
#include <concepts>
#include <limits>
#include <type_traits>
#include <utility>

namespace litrity::runtime
{
template <class Type>
concept ConversionInteger = std::integral<Type> && !std::same_as<Type, bool> && sizeof(Type) <= sizeof(std::uint64_t);

template <ConversionInteger To, class From>
    requires(ConversionInteger<From> || std::same_as<From, float> || std::same_as<From, double>)
[[nodiscard]] bool tryConvertIntegerExact(From value, To& output) noexcept
{
    if constexpr (ConversionInteger<From>)
    {
        if (!std::in_range<To>(value))
        {
            return false;
        }
        output = static_cast<To>(value);
    }
    else
    {
        constexpr auto kUpper = integerUpperExclusive(std::numeric_limits<To>::digits);
        // Both powers of two are exact in the source format, even when To::max is not.
        constexpr auto kLimit = static_cast<From>(kUpper);
        if (!(value >= (std::is_signed_v<To> ? -kLimit : From{0}) && value < kLimit))
        {
            return false;
        }
        if constexpr (std::is_signed_v<To>)
        {
            // The range check makes truncation representable. Its result is exact
            // in From: inputs with a fractional bit lie below From's precision limit.
            const auto integral = static_cast<To>(value);
            if (static_cast<From>(integral) != value)
            {
                return false;
            }
            output = integral;
        }
        else
        {
            const double widened = value;
            if (std::trunc(widened) != widened)
            {
                return false;
            }
            output = static_cast<To>(finiteIntegralToUnsigned(widened));
        }
    }
    return true;
}
} // namespace litrity::runtime
