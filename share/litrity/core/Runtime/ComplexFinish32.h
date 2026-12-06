#pragma once

#include "Runtime/MathFunctions.h"

#include <bit>
#include <cstdint>

namespace litrity::runtime::complexTranscendental
{
// Only non-midpoint, finite normal results use this integer shortcut. The
// public finishBits wrapper still handles high NaN/Inf and signed zero first.
[[nodiscard]] inline std::uint32_t finishBinary32(mathDetails::Double input, std::int32_t exponent = 0) noexcept
{
    const auto high = std::bit_cast<std::uint64_t>(input.high);
    const auto magnitude = high & 0x7fffffffffffffffULL;
    const auto sourceExponent = magnitude >> 52;
    auto targetExponent = static_cast<std::int64_t>(sourceExponent) - 1023 + static_cast<std::int64_t>(exponent);
    if (sourceExponent >= 54 && sourceExponent < 2047 && targetExponent >= -125 && targetExponent <= 126)
    {
        const auto lowMagnitude = std::bit_cast<std::uint64_t>(input.low) & 0x7fffffffffffffffULL;
        const auto halfUlp = (sourceExponent - 53) << 52;
        constexpr std::uint64_t kRemainderMask = (std::uint64_t{1} << 29) - 1;
        constexpr std::uint64_t kMidpoint = std::uint64_t{1} << 28;
        const auto remainder = magnitude & kRemainderMask;
        if (lowMagnitude <= halfUlp && remainder != kMidpoint)
        {
            // A non-midpoint high is >= one binary64 ulp from the nearest
            // binary32 midpoint; low moves it by at most half of that ulp.
            const auto significand = (std::uint64_t{1} << 52) | (magnitude & 0x000fffffffffffffULL);
            auto rounded = static_cast<std::uint32_t>(significand >> 29) + (remainder > kMidpoint ? 1U : 0U);
            if (rounded == (std::uint32_t{1} << 24))
            {
                rounded >>= 1;
                ++targetExponent;
            }
            const auto sign = static_cast<std::uint32_t>(high >> 32) & 0x80000000U;
            return sign | (static_cast<std::uint32_t>(targetExponent + 127) << 23) | (rounded & 0x007fffffU);
        }
    }
    return mathDetails::finishDouble<float>(input, exponent);
}
} // namespace litrity::runtime::complexTranscendental
