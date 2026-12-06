#pragma once

#include "Runtime/ComplexTypes.h"

#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstdint>

namespace litrity::runtime::standardComplexLogDetails
{
inline constexpr std::array<double, 9> kAtanCenters{0x0p+0,
                                                    0x1.fd5ba9aac2f6ep-4,
                                                    0x1.f5b75f92c80ddp-3,
                                                    0x1.6f61941e4def1p-2,
                                                    0x1.dac670561bb4fp-2,
                                                    0x1.1e00babdefeb4p-1,
                                                    0x1.4978fa3269ee1p-1,
                                                    0x1.700a7c5784634p-1,
                                                    0x1.921fb54442d18p-1};

inline constexpr std::array<double, 13> kLogSeries{0x1p+0,
                                                   0x1.5555555555555p-2,
                                                   0x1.999999999999ap-3,
                                                   0x1.2492492492492p-3,
                                                   0x1.c71c71c71c71cp-4,
                                                   0x1.745d1745d1746p-4,
                                                   0x1.3b13b13b13b14p-4,
                                                   0x1.1111111111111p-4,
                                                   0x1.e1e1e1e1e1e1ep-5,
                                                   0x1.af286bca1af28p-5,
                                                   0x1.8618618618618p-5,
                                                   0x1.642c8590b2164p-5,
                                                   0x1.47ae147ae147bp-5};

// This only certifies a candidate. It never uses the host implementation's
// unspecified transcendental accuracy as an error bound.
[[nodiscard]] inline bool certify(double candidate, double center, float& output) noexcept
{
    constexpr double kRadius = 0x1p-38;
    const auto bits = std::bit_cast<std::uint64_t>(candidate);
    if ((bits & 0x7fffffffffffffffULL) > 0x4060000000000000ULL)
    {
        return false;
    }
    const auto lower = narrowFloating(center - kRadius);
    const auto upper = narrowFloating(center + kRadius);
    const auto expected = std::bit_cast<std::uint32_t>(lower);
    if (expected != std::bit_cast<std::uint32_t>(upper))
    {
        return false;
    }
    const auto rounded = narrowFloating(candidate);
    if (std::bit_cast<std::uint32_t>(rounded) != expected)
    {
        return false;
    }
    output = rounded;
    return true;
}

[[nodiscard]] inline double logMagnitude(double x, double y) noexcept
{
    const auto squared = x * x + y * y;
    int exponent = 0;
    const auto fraction = std::frexp(squared, &exponent);
    const auto q = (fraction - 1) / (fraction + 1);
    const auto t = q * q;
    double series = kLogSeries.back();
    for (std::uint32_t index = 12; index != 0; --index)
    {
        series = series * t + kLogSeries[index - 1];
    }
    return q * series + static_cast<double>(exponent) * 0x1.62e42fefa39efp-2;
}

[[nodiscard]] inline double argument(double x, double y, bool negativeReal, bool negativeImaginary) noexcept
{
    const bool reflect = y > x;
    const auto ratio = reflect ? x / y : y / x;
    const auto index = static_cast<std::uint32_t>(ratio * 8 + 0.5);
    const auto center = static_cast<double>(index) * 0.125;
    const auto reduced = (ratio - center) / (1 + ratio * center);
    const auto squared = reduced * reduced;
    const auto series =
        1 + squared *
                (-0x1.5555555555555p-2 +
                 squared * (0x1.999999999999ap-3 + squared * (-0x1.2492492492492p-3 + squared * 0x1.c71c71c71c71cp-4)));
    auto result = kAtanCenters[index] + reduced * series;
    if (reflect)
    {
        result = 0x1.921fb54442d18p+0 - result;
    }
    if (negativeReal)
    {
        result = 0x1.921fb54442d18p+1 - result;
    }
    return negativeImaginary ? -result : result;
}
} // namespace litrity::runtime::standardComplexLogDetails

namespace litrity::runtime::complexTranscendental
{
[[nodiscard]] inline bool standardLog32(ComplexValue<float> input, ComplexValue<float>& output) noexcept
{
    if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
    {
        const auto realBits = std::bit_cast<std::uint32_t>(input.real);
        const auto imaginaryBits = std::bit_cast<std::uint32_t>(input.imaginary);
        const auto realMagnitude = realBits & 0x7fffffffU;
        const auto imaginaryMagnitude = imaginaryBits & 0x7fffffffU;
        if (realMagnitude == 0 || realMagnitude >= 0x7f800000U || imaginaryMagnitude == 0 ||
            imaginaryMagnitude >= 0x7f800000U)
        {
            return false;
        }
        const auto x = static_cast<double>(std::bit_cast<float>(realMagnitude));
        const auto y = static_cast<double>(std::bit_cast<float>(imaginaryMagnitude));
        // Here the independent angle enclosure spans multiple binary32
        // rounding cells, so the certificate cannot accept this near-axis
        // result. Reject before doing either logarithm calculation.
        if ((realBits >> 31) == 0 && y <= x * 0x1p-15)
        {
            return false;
        }
        const auto centerReal = standardComplexLogDetails::logMagnitude(x, y);
        const auto centerImaginary =
            standardComplexLogDetails::argument(x, y, (realBits >> 31) != 0, (imaginaryBits >> 31) != 0);
        const auto candidate =
            std::log(std::complex<double>{static_cast<double>(input.real), static_cast<double>(input.imaginary)});
        ComplexValue<float> result;
        if (!standardComplexLogDetails::certify(candidate.real(), centerReal, result.real) ||
            !standardComplexLogDetails::certify(candidate.imag(), centerImaginary, result.imaginary))
        {
            return false;
        }
        output = result;
        return true;
    }
    return false;
}
} // namespace litrity::runtime::complexTranscendental
