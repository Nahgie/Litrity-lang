#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <type_traits>

namespace litrity::runtime
{
// Private common implementation for constant analysis, the VM and Native.
// Callers establish the language floating environment. -1 means invalid
// tolerance (a programmer trap), not an expected operational failure.
template <class Float>
[[nodiscard]] std::int32_t
approximateEquality(Float left, Float right, Float absoluteTolerance, Float relativeTolerance) noexcept
{
    static_assert(std::is_same_v<Float, float> || std::is_same_v<Float, double>);
    if (!std::isfinite(absoluteTolerance) || absoluteTolerance < Float{0} || !std::isfinite(relativeTolerance) ||
        relativeTolerance < Float{0})
    {
        return -1;
    }
    if (left == right)
    {
        return 1;
    }
    if (!std::isfinite(left) || !std::isfinite(right))
    {
        return 0;
    }

    const Float magnitude = (std::max)(std::fabs(left), std::fabs(right));
    const Float difference = std::fabs(left - right);
    if (std::isfinite(difference))
    {
        return difference <= (std::max)(absoluteTolerance, relativeTolerance * magnitude);
    }

    // Opposite large finite values can overflow the intermediate subtraction.
    // Compare at half scale instead; at these magnitudes halving is exact.
    // Relative tolerance >= 2 covers any pair of finite values. Handling it
    // first also bounds the remaining product, avoiding infinity <= infinity.
    if (relativeTolerance >= Float{2})
    {
        return 1;
    }
    const Float halfDifference = std::fabs(left * Float{0.5} - right * Float{0.5});
    return halfDifference <= (std::max)(absoluteTolerance * Float{0.5}, relativeTolerance * (magnitude * Float{0.5}));
}
}
