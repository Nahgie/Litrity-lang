#pragma once

#include "Runtime/ComplexTypes.h"

#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstdint>

namespace litrity::runtime::standardExponential
{
// A host transcendental is only a candidate. The independent enclosure must
// fit strictly inside its binary32 rounding cell before it can be published.
[[nodiscard]] inline bool certify(double candidate, double center, double radius, float& output) noexcept
{
    const auto candidateBits = std::bit_cast<std::uint64_t>(candidate);
    const auto centerBits = std::bit_cast<std::uint64_t>(center);
    constexpr std::uint64_t sign = std::uint64_t{1} << 63;
    if ((candidateBits & ~sign) > std::bit_cast<std::uint64_t>(8192.0) || ((candidateBits ^ centerBits) & sign) != 0)
    {
        return false;
    }
    const auto rounded = static_cast<float>(candidate);
    const auto bits = std::bit_cast<std::uint32_t>(rounded);
    const auto magnitude = bits & 0x7fffffffU;
    if (magnitude <= 0x00800000U || magnitude >= 0x7f7fffffU)
    {
        return false;
    }
    const double current = static_cast<double>(std::bit_cast<float>(magnitude));
    const double previous = static_cast<double>(std::bit_cast<float>(magnitude - 1));
    const double next = static_cast<double>(std::bit_cast<float>(magnitude + 1));
    const double lower = (previous + current) * 0.5;
    const double upper = (current + next) * 0.5;
    const double absoluteCenter = std::bit_cast<double>(centerBits & ~sign);
    // Doubling the radius covers rounding of the two interval endpoints.
    if (absoluteCenter - radius * 2 > lower && absoluteCenter + radius * 2 < upper)
    {
        output = rounded;
        return true;
    }
    return false;
}

template <std::size_t Size>
[[nodiscard]] inline double polynomial(double x, const std::array<double, Size>& coefficients) noexcept
{
    double result = coefficients.back();
    for (std::size_t i = Size - 1; i > 0; --i)
    {
        result = result * x + coefficients[i - 1];
    }
    return result;
}

[[nodiscard]] inline bool evaluate(ComplexValue<float> input, ComplexValue<float>& output) noexcept
{
    if constexpr (FLT_EVAL_METHOD != 0 && FLT_EVAL_METHOD != 1)
    {
        return false;
    }
    const auto ax = std::bit_cast<std::uint32_t>(input.real) & 0x7fffffffU;
    const auto ay = std::bit_cast<std::uint32_t>(input.imaginary) & 0x7fffffffU;
    // At |y| <= 2^-15 the imaginary enclosure is wider than any possible
    // binary32 rounding cell, so reject before either exponential calculation.
    if (ax > 0x41000000U || ay <= 0x38000000U || ay > 0x41000000U)
    {
        return false;
    }
    const double x = static_cast<double>(input.real);
    const double y = static_cast<double>(input.imaginary);
    // The quotient only chooses a bounded integer; its rounding is not part
    // of the output. Both reduced arguments retain the proved wider bound.
    const double multiple = x * 0x1.71547652b82fep+0;
    const auto exponent = static_cast<std::int32_t>(multiple + (multiple < 0 ? -0.5 : 0.5));
    const double r = x - static_cast<double>(exponent) * 0x1.62e42fefa39efp-1;
    constexpr std::array<double, 13> exponential = {0x1p+0,
                                                    0x1p+0,
                                                    0x1p-1,
                                                    0x1.5555555555555p-3,
                                                    0x1.5555555555555p-5,
                                                    0x1.1111111111111p-7,
                                                    0x1.6c16c16c16c17p-10,
                                                    0x1.a01a01a01a01ap-13,
                                                    0x1.a01a01a01a01ap-16,
                                                    0x1.71de3a556c734p-19,
                                                    0x1.27e4fb7789f5cp-22,
                                                    0x1.ae64567f544e4p-26,
                                                    0x1.1eed8eff8d898p-29};
    const double exponentialCenter = polynomial(r, exponential);
    const double turns = y * 0x1.45f306dc9c883p-1;
    const auto quadrant = static_cast<std::int32_t>(turns + (turns < 0 ? -0.5 : 0.5));
    const double angle = y - static_cast<double>(quadrant) * 0x1.921fb54442d18p+0;
    const double squared = angle * angle;
    constexpr std::array<double, 9> sine = {0x1p+0,
                                            -0x1.5555555555555p-3,
                                            0x1.1111111111111p-7,
                                            -0x1.a01a01a01a01ap-13,
                                            0x1.71de3a556c734p-19,
                                            -0x1.ae64567f544e4p-26,
                                            0x1.6124613a86d09p-33,
                                            -0x1.ae7f3e733b81fp-41,
                                            0x1.952c77030ad4ap-49};
    constexpr std::array<double, 9> cosine = {0x1p+0,
                                              -0x1p-1,
                                              0x1.5555555555555p-5,
                                              -0x1.6c16c16c16c17p-10,
                                              0x1.a01a01a01a01ap-16,
                                              -0x1.27e4fb7789f5cp-22,
                                              0x1.1eed8eff8d898p-29,
                                              -0x1.93974a8c07c9dp-37,
                                              0x1.ae7f3e733b81fp-45};
    const double s = angle * polynomial(squared, sine);
    const double c = polynomial(squared, cosine);
    double real = c;
    double imaginary = s;
    switch (static_cast<std::uint32_t>(quadrant) & 3U)
    {
    case 1:
        real = -s;
        imaginary = c;
        break;
    case 2:
        real = -c;
        imaginary = -s;
        break;
    case 3:
        real = s;
        imaginary = -c;
        break;
    default:
        break;
    }
    const double scale = std::bit_cast<double>(static_cast<std::uint64_t>(1023 + exponent) << 52);
    real = real * exponentialCenter * scale;
    imaginary = imaginary * exponentialCenter * scale;
    const double radius = 0x1p-39 * scale;
    const auto candidate = std::exp(std::complex<double>{x, y});
    ComplexValue<float> result;
    if (!certify(candidate.real(), real, radius, result.real) ||
        !certify(candidate.imag(), imaginary, radius, result.imaginary))
    {
        return false;
    }
    output = result;
    return true;
}
} // namespace litrity::runtime::standardExponential
