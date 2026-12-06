#pragma once

#include "Runtime/ComplexBoundedArithmetic.h"
#include "Runtime/MathFunctions.h"
#include "Runtime/NegativeLogGammaTable.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <type_traits>

namespace litrity::runtime
{
template <mathDetails::Float T> [[nodiscard]] constexpr bool floatingIsNormal(T value) noexcept
{
    using Binary = detail::BinaryArithmetic<T>;
    const auto magnitude = std::bit_cast<typename Binary::Bits>(value) & ~Binary::kSign;
    return magnitude >= Binary::kHidden && magnitude < Binary::kInfinity;
}

namespace standardMath
{
// A native range error must not escape through a later C callback or export return.
class SavedErrno
{
public:
    explicit SavedErrno(int& slot = errno) noexcept
        : slot_(slot)
        , saved_(slot)
    {
    }

    ~SavedErrno()
    {
        slot_ = saved_;
    }

    SavedErrno(const SavedErrno&) = delete;
    SavedErrno& operator=(const SavedErrno&) = delete;

private:
    int& slot_;
    int saved_;
};

// A synchronous local loop can resolve this thread's errno address once.
// Each native evaluation still saves and restores the current value separately.
class PhaseEvaluation
{
public:
    template <mathDetails::Float T> [[nodiscard]] static T ordinary(T y, T x, int& slot = errno) noexcept
    {
        const SavedErrno saved(slot);
        return static_cast<T>(std::atan2(static_cast<double>(y), static_cast<double>(x)));
    }

    template <mathDetails::Float T> [[nodiscard]] T operator()(T y, T x) const noexcept
    {
        if (floatingIsNormal(y) && floatingIsNormal(x))
        {
            return ordinary(y, x, slot_);
        }
        return mathFunctionValue<MathFunction::Atan2>(y, x);
    }

private:
    int& slot_ = errno;
};

template <std::size_t Size>
[[nodiscard]] inline double logGammaPolynomial(double h, const std::array<double, Size>& coefficients) noexcept
{
    static_assert(Size == 13 || Size == 21);
    const double square = h * h;
    const double fourth = square * square;
    const double eighth = fourth * fourth;
    const auto cubic = [&](std::size_t i)
    {
        return (coefficients[i] + h * coefficients[i + 1]) + square * (coefficients[i + 2] + h * coefficients[i + 3]);
    };
    double higher = cubic(9);
    if constexpr (Size == 21)
    {
        higher += fourth * cubic(13) + eighth * cubic(17);
    }
    return coefficients[0] + h * (cubic(1) + (fourth * cubic(5) + eighth * higher));
}

[[nodiscard]] constexpr double poleLogMantissa(double m) noexcept
{
    const double q = (m - 1.0) / (m + 1.0);
    const double z = q * q;
    const double z2 = z * z;
    const double z4 = z2 * z2;
    const double low = (1.0 + z * (1.0 / 3.0)) + z2 * (1.0 / 5.0 + z * (1.0 / 7.0));
    const double high = (1.0 / 9.0 + z * (1.0 / 11.0)) + z2 * (1.0 / 13.0 + z * (1.0 / 15.0));
    return (2.0 * q) * (low + z4 * (high + z4 * (1.0 / 17.0)));
}

// The pole grid and the negative and central cell coefficients share one read-only object.
class LogGammaCellTables
{
public:
    class Pole
    {
    public:
        double factorial;
        double slope;
    };

    std::array<Pole, 8> poles{{
        {1.0, 0x1.b0ee6072093cep-2},
        {2.0, 0x1.d8773039049e7p-1},
        {6.0, 0x1.4190ed71d7a49p+0},
        {24.0, 0x1.8190ed71d7a49p+0},
        {120.0, 0x1.b4c420a50ad7cp+0},
        {720.0, 0x1.df6ecb4fb5827p+0},
        {5040.0, 0x1.02008a3a23e5dp+1},
        {40320.0, 0x1.12008a3a23e5dp+1},
    }};
    static constexpr unsigned kGridBits = 6;
    std::array<double, 1U << kGridBits> poleLogMantissas = []
    {
        std::array<double, 1U << kGridBits> values{};
        for (std::size_t i = 0; i < values.size(); ++i)
        {
            double mantissa = 1.0 + static_cast<double>(i) / static_cast<double>(values.size());
            if (mantissa > 0x1.6a09e667f3bcdp+0)
            {
                mantissa *= 0.5;
            }
            values[i] = poleLogMantissa(mantissa);
        }
        return values;
    }();
    std::array<NegativeLogGammaCell, 16> negative = kNegativeLogGammaCells;
    std::array<double, 4> centers{1.1875, 1.3125, 1.4375, 1.5625};
    std::array<std::array<double, 13>, 4> middle{{
        {-0x1.4e7c62f3e8947p-4,
         -0x1.385190ecfb6a0p-2,
         0x1.493e798974dbep-1,
         -0x1.03500a219d307p-2,
         0x1.2014cdb676738p-3,
         -0x1.6ecdc6472921bp-4,
         0x1.f506ed7f8ab86p-5,
         -0x1.64bef6344b998p-5,
         0x1.05058aaa481c1p-5,
         -0x1.8553de5f7c6f0p-6,
         0x1.267dad6f0713cp-6,
         -0x1.c26c1d87a5461p-7,
         0x1.5b7f99c8784eep-7},
        {-0x1.c3629dca09d9fp-4,
         -0x1.3da7fe09fcec9p-3,
         0x1.1e94ccc16391cp-1,
         -0x1.8f033f6b50addp-3,
         0x1.8b56931967c52p-4,
         -0x1.c35f0cd02ea2ep-5,
         0x1.155ade2d296f2p-5,
         -0x1.641b6de112dd9p-6,
         0x1.d67463dab90a2p-7,
         -0x1.3d02fdd505ec7p-7,
         0x1.b18bd19e8b74bp-8,
         -0x1.2bd2f11b4d78cp-8,
         0x1.a26f8ad22906ep-9},
        {-0x1.f071f4d03ffe2p-4,
         -0x1.82e261cfb4d1bp-6,
         0x1.faa0205f510bap-2,
         -0x1.3b6fe2f923e37p-3,
         0x1.1992b6aaf1aedp-4,
         -0x1.22fe569c1c3cep-5,
         0x1.44ae82e0c338cp-6,
         -0x1.7b3b00e1bcd3bp-7,
         0x1.c85aa2b651b56p-8,
         -0x1.18575fff59e1cp-8,
         0x1.5db6c63f17467p-9,
         -0x1.b95c68ea2fa6ap-10,
         0x1.19170d55a0712p-10},
        {-0x1.de09eca482f71p-4,
         0x1.7e5e39fac1c1bp-4,
         0x1.c56ff90b35b22p-2,
         -0x1.fe0317bd62741p-4,
         0x1.9db2d7b284ba4p-5,
         -0x1.8613cc641ece6p-6,
         0x1.8e2dfe0c02542p-7,
         -0x1.aa430aedc2028p-8,
         0x1.d6b9aa8d5da77p-9,
         -0x1.0996ca233a1acp-9,
         0x1.30775e721a82dp-10,
         -0x1.61413331f4f76p-11,
         0x1.9dc2f59ae778bp-12},
    }};
};

inline constexpr LogGammaCellTables kLogGammaCellTables{};

[[nodiscard]] inline double boundedLogGamma(double input) noexcept
{
    // On this bounded input the cell index and the offset from its center are exact.
    // The certificate covers all four local series and this grouped evaluation.
    // All inputs here have the same exponent. Each width-1/8 cell spans
    // the same number of binary64 words, including the final right endpoint by clamping.
    using Bits = mathDetails::Bits<double>;
    constexpr Bits kStart = std::bit_cast<Bits>(1.125);
    constexpr Bits kStep = std::bit_cast<Bits>(1.25) - kStart;
    const auto cell = static_cast<std::size_t>(std::min<Bits>((std::bit_cast<Bits>(input) - kStart) / kStep, 3));
    return logGammaPolynomial(input - kLogGammaCellTables.centers[cell], kLogGammaCellTables.middle[cell]);
}

[[nodiscard]] inline double boundedFloatLogGamma(double input) noexcept
{
    // G(x) has a zero at one. A single translated series for G(x)/(x-1)
    // covers [1.125, 1.625] without selecting a row of coefficients.
    static constexpr std::array kGammaQuotient{
        -0x1.418ce68827c18p-2,
        0x1.357efcbcdd35fp-1,
        -0x1.b04565f951707p-3,
        0x1.a31d62d358c66p-4,
        -0x1.cf5c4a9bb3d32p-5,
        0x1.124a748ba60d2p-5,
        -0x1.5254dfb57b295p-6,
        0x1.acb4773164cf6p-7,
        -0x1.14c996fc76ed5p-7,
        0x1.6a6fe9ecde6b4p-8,
        -0x1.dfbc2b09c5e38p-9,
        0x1.403db0b5e0d6cp-9,
        -0x1.ae928b1fb7663p-10,
        0x1.232c97326a29cp-10,
        -0x1.8bcd7e67ce92ap-11,
        0x1.0e307b9544585p-11,
        -0x1.724ae10b3ef7cp-12,
        0x1.fd326c2daec81p-13,
        -0x1.5f2828e0260e8p-13,
        0x1.e5a482fcb8ce9p-14,
        -0x1.50a270189869ap-14,
    };
    return (input - 1.0) * logGammaPolynomial(input - 1.375, kGammaQuotient);
}

[[nodiscard]] inline double logGammaAtRoot(double x) noexcept
{
    // G(1+z)/z starts at -gamma. For G(2+z)/z the recurrence adds log1p(z)/z.
    // Its n-th coefficient (n >= 2, for z^(n-1)) uses zeta(n)-1 instead of zeta(n).
    static constexpr std::array kAtTwo{0x1.b0ee6072093cep-2,
                                       0x1.4a34cc4a60fa6p-2,
                                       -0x1.13e001a557607p-4,
                                       0x1.51322ac7d8483p-6,
                                       -0x1.e404fc218f5f2p-8,
                                       0x1.7add6eadb6c30p-9,
                                       -0x1.38ac5c2bf8e08p-10,
                                       0x1.0b36af86396e9p-11,
                                       -0x1.d3fd4c76d2fc8p-13,
                                       0x1.a127b0f17d65ap-14,
                                       -0x1.78de5bd7c81efp-15,
                                       0x1.580dcee66eb02p-16,
                                       -0x1.3cbc963ce2243p-17,
                                       0x1.2597a39f34aacp-18,
                                       -0x1.11b2eb7679541p-19,
                                       0x1.0064cdeb22f0fp-20,
                                       -0x1.e2600d93cfd2fp-22,
                                       0x1.c76bbb3f07a4dp-23,
                                       -0x1.af5a6cbbf8a97p-24,
                                       0x1.99b93c2070b0fp-25,
                                       -0x1.862c734df3eacp-26};
    static constexpr auto kAtOne = []
    {
        std::array<double, kAtTwo.size()> coefficients{};
        for (std::size_t i = 0; i < coefficients.size(); ++i)
        {
            coefficients[i] = mathDetails::kLogGammaTaylor[i].high;
        }
        return coefficients;
    }();
    const bool nearTwo = x > 1.625;
    const double z = x - (nearTwo ? 2.0 : 1.0);
    if (z == 0.0)
    {
        return 0.0;
    }
    const auto& coefficients = nearTwo ? kAtTwo : kAtOne;
    return z * logGammaPolynomial(z, coefficients);
}

[[nodiscard]] inline double refinedNegativeLogGamma(double x, double gamma, bool refineGamma) noexcept
{
    namespace bounded = complexTranscendental::boundedArithmetic;
    // When cancellation exposes the error in gamma, move into [0.5, 1.5)
    // so that the entire numerator is given by the Taylor series at one.
    const double limit = refineGamma ? 0.5 : 1.0;
    mathDetails::Double product{x, 0};
    double reduced = x + 1.0;
    while (reduced < limit)
    {
        product = bounded::multiply(product, {reduced, 0});
        reduced += 1.0;
    }
    if (product.high < 0.0)
    {
        product = mathDetails::negate(product);
    }
    mathDetails::Double numerator{gamma, 0};
    if (refineGamma)
    {
        const mathDetails::Double z{reduced - 1.0, 0};
        numerator = bounded::multiply(z, bounded::polynomial<24, 76>(z, mathDetails::kLogGammaTaylor));
    }
    const auto difference = bounded::subtract(numerator, bounded::composedLogarithm(product));
    return std::bit_cast<double>(bounded::finishBinary64(difference));
}

// Four Taylor expansions of log(Gamma(1-t)) - log(t), with t = -x.
[[nodiscard]] inline double smallNegativeLogGamma(double t) noexcept
{
    static constexpr std::array<std::array<double, 21>, 4> kSmallNegativeGamma{{
        {0x1.f7e12c8ffd196p+0,
         -0x1.6205093aff289p+2,
         0x1.58a2978815036p+4,
         -0x1.5af9ff33f4523p+6,
         0x1.a3f385f841814p+8,
         -0x1.0c6029f0796f2p+11,
         0x1.65edb38d29258p+13,
         -0x1.ead98771b9342p+15,
         0x1.57990d57dccedp+18,
         -0x1.e8abf523e2a6cp+20,
         0x1.5fd7ff2faf47ap+23,
         -0x1.ffc5ce6283b07p+25,
         0x1.774ccace119c6p+28,
         -0x1.152504016cc3ep+31,
         0x1.9bc1f7550a560p+33,
         -0x1.33721ba8f8194p+36,
         0x1.cd2b297d8c65cp+38,
         -0x1.5b3b9ab8deccep+41,
         0x1.065a8ba820472p+44,
         -0x1.8dac47905be8dp+46,
         0x1.2e3b40a0e9b5bp+49},
        {0x1.b0bd4ce7296aap+0,
         -0x1.c8004a42c8e47p+1,
         0x1.7488553dcaa29p+3,
         -0x1.f0e4bf5b77446p+4,
         0x1.b788bca38d5eep+6,
         -0x1.8e9758f917110p+8,
         0x1.7c7642a1c7abcp+10,
         -0x1.74775240ae33ap+12,
         0x1.7487d6c2a53d6p+14,
         -0x1.7a6cec66e40ccp+16,
         0x1.853e2f7deaa5cp+18,
         -0x1.94681ca0f6bf3p+20,
         0x1.a7aa2316bf7c6p+22,
         -0x1.bef157630fe75p+24,
         0x1.da4e7eabd4be3p+26,
         -0x1.f9ed5324aed5cp+28,
         0x1.0f084815e4b51p+31,
         -0x1.2387d50828cefp+33,
         0x1.3aaafe54a686bp+35,
         -0x1.54b16fc0d914dp+37,
         0x1.71e537812b679p+39},
        {0x1.81ca61f441e05p+0,
         -0x1.319bcb742feb1p+1,
         0x1.eb832edae907ap+2,
         -0x1.bf98c0478f23cp+3,
         0x1.476b054afce87p+5,
         -0x1.c25de205e0882p+6,
         0x1.51f477be7e767p+8,
         -0x1.0033ae690b8bbp+10,
         0x1.8f515b3b85e84p+11,
         -0x1.3b44dd388e17fp+13,
         0x1.f894d95721b1dp+14,
         -0x1.97b1e044c73fap+16,
         0x1.4c3604ba077ffp+18,
         -0x1.109418e49313bp+20,
         0x1.c1f9598723c43p+21,
         -0x1.754f8dbdc4b40p+23,
         0x1.3717b6b01717ap+25,
         -0x1.0442a9175f822p+27,
         0x1.b4fb01032fec6p+28,
         -0x1.6ffbc967cdd90p+30,
         0x1.36bdddc9e82d2p+32},
        {0x1.6288291eab3edp+0,
         -0x1.8efc1d91fca11p+0,
         0x1.735efe7b2bed2p+2,
         -0x1.bad841d714243p+2,
         0x1.34b213cf36eb5p+4,
         -0x1.4010a40782d56p+5,
         0x1.9c72708cc1107p+6,
         -0x1.f24fbd76358dep+7,
         0x1.4266419e0d9d7p+9,
         -0x1.9d4222da39d54p+10,
         0x1.0fb950d47d310p+12,
         -0x1.66744599b6481p+13,
         0x1.de885a7260372p+14,
         -0x1.410b3d076edd7p+16,
         0x1.b1c3f3c8630bdp+17,
         -0x1.2661d83486a37p+19,
         0x1.9177c133df403p+20,
         -0x1.12c9bc90a5687p+22,
         0x1.797f0b8551676p+23,
         -0x1.0416f2096b23ep+25,
         0x1.67662bfd52a53p+26},
    }};
    const auto cell = std::min(static_cast<unsigned>(t * 16.0) - 2U, 3U);
    const double center = 0.15625 + static_cast<double>(cell) * 0.0625;
    return logGammaPolynomial(t - center, kSmallNegativeGamma[cell]);
}

template <mathDetails::Float T> [[nodiscard]] inline double reducedLogGamma(double reduced) noexcept
{
    if constexpr (std::same_as<T, float>)
    {
        const bool atTwo = reduced > 1.5;
        const double h = reduced - (atTwo ? 2.0 : 1.0);
        if (std::abs(h) <= 0x1p-15)
        {
            const double slope = mathDetails::kLogGammaTaylor[0].high + (atTwo ? 1.0 : 0.0);
            const double quadratic = mathDetails::kLogGammaTaylor[1].high - (atTwo ? 0.5 : 0.0);
            return h * (slope + h * quadratic);
        }
        return reduced >= 1.125 && reduced <= 1.625 ? boundedFloatLogGamma(reduced) : logGammaAtRoot(reduced);
    }
    return reduced >= 1.125 && reduced <= 1.625 ? boundedLogGamma(reduced) : logGammaAtRoot(reduced);
}

[[nodiscard]] inline double floatLogMantissa(double m) noexcept
{
    // m lies between 1/sqrt(2) and sqrt(2). No log-center table is needed at binary32 precision.
    const double q = (m - 1.0) / (m + 1.0);
    const double z = q * q;
    const double z2 = z * z;
    const double z4 = z2 * z2;
    const double low = (1.0 + z * (1.0 / 3.0)) + z2 * (1.0 / 5.0 + z * (1.0 / 7.0));
    const double high = (1.0 / 9.0 + z * (1.0 / 11.0)) + z2 * (1.0 / 13.0);
    return (2.0 * q) * (low + z4 * high);
}

// For x = -n + h, the regular part starts with (H_n - EulerGamma) * h.
[[nodiscard]] inline double logGammaNearPole(unsigned n, double h) noexcept
{
    const auto& pole = kLogGammaCellTables.poles[n - 1];
    using Binary = mathDetails::Binary<double>;
    using Bits = mathDetails::Bits<double>;
    const Bits word = std::bit_cast<Bits>(pole.factorial * std::abs(h));
    const Bits fraction = word & Binary::kFractionMask;
    // Carry through the exponent at the first binary64 mantissa above sqrt(2).
    constexpr Bits kLower = std::bit_cast<Bits>(0x1.6a09e667f3bcdp-1) + 1;
    const Bits shifted = word + (std::bit_cast<Bits>(1.0) - kLower);
    const int exponent = static_cast<int>(shifted >> Binary::kFractionBits) - Binary::kBias;
    const double m = std::bit_cast<double>(kLower + (shifted & Binary::kFractionMask));
    // A short significand has no discarded bits. Its entry uses the same reduced logarithm.
    constexpr unsigned kTailBits = Binary::kFractionBits - LogGammaCellTables::kGridBits;
    constexpr Bits kTailMask = (Bits{1} << kTailBits) - 1;
    const double logMantissa =
        (fraction & kTailMask) == 0 ? kLogGammaCellTables.poleLogMantissas[fraction >> kTailBits] : poleLogMantissa(m);
    constexpr double kLogTwoHead = 0x1.62e42fefa39c0p-1;
    constexpr double kLogTwoTail = (mathDetails::kLn2.high - kLogTwoHead) + mathDetails::kLn2.low;
    return ((h * pole.slope - logMantissa) - exponent * kLogTwoTail) - exponent * kLogTwoHead;
}

// For -8 <= x <= -1, recurrence moves a noninteger exactly into (1, 2).
// Near a pole this avoids a reflected sine, three compensated logs and a long gamma series.
template <mathDetails::Float T> [[nodiscard]] inline std::optional<T> negativeLogGamma(double x) noexcept
{
    double product = x;
    double reduced = x + 1.0;
    while (reduced < 1.0)
    {
        product *= reduced;
        reduced += 1.0;
    }
    if (product == 0.0)
    {
        return std::nullopt;
    }

    using Binary = mathDetails::Binary<double>;
    const auto word = std::bit_cast<mathDetails::Bits<double>>(std::abs(product));
    int exponent = static_cast<int>(word >> Binary::kFractionBits) - Binary::kBias;
    double m = std::bit_cast<double>((word & Binary::kFractionMask) | std::bit_cast<mathDetails::Bits<double>>(1.0));
    if (m > 0x1.6a09e667f3bcdp+0)
    {
        m *= 0.5;
        ++exponent;
    }
    double logMantissa;
    if constexpr (std::same_as<T, float>)
    {
        logMantissa = floatLogMantissa(m);
    }
    else
    {
        const auto index = static_cast<std::size_t>(m * 128.0 + 0.5);
        const double center = static_cast<double>(index) * 0x1p-7;
        const double q = (m - center) / (m + center);
        const double square = q * q;
        const auto& series = mathDetails::kLogarithmSeries;
        const double local = (2.0 * q) * (1.0 + square * (series[1].high + square * series[2].high));
        const auto& centers = complexTranscendental::boundedArithmetic::kLogarithmCenters;
        logMantissa = centers[index - 91].high + local;
    }
    const double gamma = reducedLogGamma<T>(reduced);

    // The exponent times the truncated head is exact over this domain.
    constexpr double kLogTwoHead = 0x1.62e42fefa39c0p-1;
    constexpr double kLogTwoTail = (mathDetails::kLn2.high - kLogTwoHead) + mathDetails::kLn2.low;
    const double result = (gamma - logMantissa - exponent * kLogTwoTail) - exponent * kLogTwoHead;
    if constexpr (std::same_as<T, float>)
    {
        constexpr double kRadius = 0x1p-39;
        const auto lower = static_cast<float>(result - kRadius);
        if (lower == static_cast<float>(result + kRadius))
        {
            return lower;
        }
    }
    else
    {
        const double magnitude = std::abs(result);
        if (magnitude >= 2.5)
        {
            return result;
        }
        if (magnitude >= 0x1p-20)
        {
            return refinedNegativeLogGamma(x, gamma, magnitude < 2.0 * std::abs(gamma));
        }
    }
    return std::nullopt;
}

// Split the logarithm so its exponent contribution stays exact through the final sum.
[[nodiscard]] inline mathDetails::Double positiveGammaLog(double x) noexcept
{
    using Binary = mathDetails::Binary<double>;
    using Bits = mathDetails::Bits<double>;
    Bits word = std::bit_cast<Bits>(x);
    int adjustment = 0;
    if (word < Binary::kHidden)
    {
        // Shift the nonzero binary64 fraction to its implicit leading bit exactly.
        const int shift = Binary::kFractionBits + 1 - static_cast<int>(std::bit_width(word));
        word <<= shift;
        adjustment = -shift;
    }
    constexpr Bits kLower = std::bit_cast<Bits>(0x1.6a09e667f3bcdp-1) + 1;
    const Bits shifted = word + (std::bit_cast<Bits>(1.0) - kLower);
    const int exponent = static_cast<int>(shifted >> Binary::kFractionBits) - Binary::kBias + adjustment;
    const double m = std::bit_cast<double>(kLower + (shifted & Binary::kFractionMask));
    const auto index = static_cast<unsigned>(m * 128.0 + 0.5);
    const double center = static_cast<double>(index) * 0x1p-7;
    const double q = (m - center) / (m + center);
    const double square = q * q;
    const double local = (2.0 * q) * (1.0 + square * (1.0 / 3.0 + square * (1.0 / 5.0)));
    const double logMantissa = complexTranscendental::boundedArithmetic::kLogarithmCenters[index - 91].high + local;
    constexpr double kHead = 0x1.62e42fee00000p-1;
    constexpr double kTail = (mathDetails::kLn2.high - kHead) + mathDetails::kLn2.low;
    return {exponent * kHead, exponent * kTail + logMantissa};
}

[[nodiscard]] inline std::optional<double> boundedPositiveLogGamma(double x) noexcept
{
    using Bits = mathDetails::Bits<double>;
    enum class Region : std::int32_t
    {
        Tiny,
        Small,
        Recurrence,
        Stirling
    };
    const Bits word = std::bit_cast<Bits>(x);
    constexpr Bits kTinyEnd = std::bit_cast<Bits>(0x1p-126);
    constexpr Bits kSmallStart = std::bit_cast<Bits>(0.125);
    constexpr Bits kSmallEnd = std::bit_cast<Bits>(0.375);
    constexpr Bits kSix = std::bit_cast<Bits>(6.0);
    constexpr Bits kSixteen = std::bit_cast<Bits>(16.0);
    constexpr Bits kLimit = std::bit_cast<Bits>(0x1p64);
    Region region;
    double reduced = x;
    double argument = x;
    if (word - 1 < kTinyEnd - 1)
    {
        region = Region::Tiny;
    }
    else if (word - kSmallStart <= kSmallEnd - kSmallStart)
    {
        region = Region::Small;
    }
    else if (word - kSix < kSixteen - kSix)
    {
        region = Region::Recurrence;
        argument = 1.0;
        // Each subtraction by one is exact on [6, 16).
        while (reduced >= 2.0)
        {
            reduced -= 1.0;
            argument *= reduced;
        }
    }
    else if (word - kSixteen <= kLimit - kSixteen)
    {
        region = Region::Stirling;
    }
    else
    {
        return std::nullopt;
    }

    const auto log = positiveGammaLog(argument);
    switch (region)
    {
    case Region::Tiny:
        // The regular part log(Gamma(1+x)) is below the logarithm error budget.
        return -log.high - log.low;
    case Region::Small:
        return (boundedLogGamma(1.0 + x) - log.low) - log.high;
    case Region::Recurrence:
        return log.high + (log.low + reducedLogGamma<double>(reduced));
    case Region::Stirling:
    {
        // Stirling through x^-9. On x >= 16 the next term bounds the truncation.
        const double reciprocal = 1.0 / x;
        const double z = reciprocal * reciprocal;
        const double correction =
            reciprocal * (1.0 / 12.0 + z * (-1.0 / 360.0 + z * (1.0 / 1260.0 + z * (-1.0 / 1680.0 + z / 1188.0))));
        const double offset = (mathDetails::kHalfLogTwoPi.high - 0.5 * (log.high + log.low)) + correction;
        return std::fma(x, log.high - 1.0, std::fma(x, log.low, offset));
    }
    default:
        return std::nullopt;
    }
}

template <mathDetails::Float T>
[[nodiscard]] inline std::expected<T, MathError> checkedPositiveGammaTail(T first) noexcept
{
    const auto candidate = boundedPositiveLogGamma(first);
    if (!candidate)
    {
        return mathFunction<MathFunction::Lgamma>(first);
    }
    const double result = *candidate;
    if constexpr (std::same_as<T, float>)
    {
        // Return a binary32 result only when the entire error enclosure rounds alike.
        const double radius = result * 0x1p-40;
        const float lower = static_cast<float>(result - radius);
        if (lower != static_cast<float>(result + radius))
        {
            return mathFunction<MathFunction::Lgamma>(first);
        }
        return lower;
    }
    return result;
}

template <mathDetails::Float T>
[[nodiscard]] inline std::expected<T, MathError> checkedAtRootOrGeneral(T first) noexcept
{
    // Positive binary encodings are ordered. Special values go directly to the general provider.
    using Bits = mathDetails::Bits<T>;
    constexpr Bits kStart = std::bit_cast<Bits>(T{0.875});
    constexpr Bits kEnd = std::bit_cast<Bits>(T{2.375});
    const Bits word = std::bit_cast<Bits>(first);
    const Bits offset = static_cast<Bits>(word - kStart);
    if (offset <= kEnd - kStart)
    {
        return static_cast<T>(logGammaAtRoot(first));
    }
    if (static_cast<Bits>(word - 1) < mathDetails::Binary<T>::kInfinity - 1)
    {
        return checkedPositiveGammaTail(first);
    }
    return mathFunction<MathFunction::Lgamma>(first);
}

[[nodiscard]] inline double negativeLogGammaCell(double x, unsigned bin) noexcept
{
    const double t = -x;
    // The first pair of eighths starts at bin 8, and each strip contains four cells.
    const auto& series = kLogGammaCellTables.negative[bin / 2 - 4];
    const auto& c = series.coefficients;
    const double h = t - series.center;
    const double square = h * h;
    const double fourth = square * square;
    const double eighth = fourth * fourth;
    const auto block = [&](std::size_t i)
    {
        return (c[i] + h * c[i + 1]) + square * (c[i + 2] + h * c[i + 3]);
    };
    const double end = c[21] + h * c[22];
    const double high = block(13) + fourth * (block(17) + fourth * end);
    const double middle = block(5) + fourth * block(9);
    const double tail = block(1) + fourth * (middle + eighth * high);
    const double displacement = t - series.anchor;
    const double q = std::fma(h, tail, c[0]);
    const double inner = std::fma(t - series.secondAnchor, q, series.secondConstant);
    return std::fma(displacement, inner, series.constant);
}

[[nodiscard]] inline bool tryNegativeStrip(double x, double& output) noexcept
{
    // Scaling by eight is exact here. Eighths one through six cover the four interior cells.
    const auto bin = static_cast<unsigned>(static_cast<int>(-x * 8.0));
    // Bits 9..14, 17..22, 25..30 and 33..38 admit the certified cells. Bin 64 tests the clear bit 0.
    constexpr std::uint64_t kInteriorBins = 0x7e7e7e7e00ULL;
    if ((std::rotr(kInteriorBins, static_cast<int>(bin)) & 1U) != 0) [[likely]]
    {
        const double interior = negativeLogGammaCell(x, bin);
        if (std::abs(interior) >= 0x1p-9) [[likely]]
        {
            output = interior;
            return true;
        }
    }
    else
    {
        const unsigned pole = (bin + 4) / 8;
        const double h = x + static_cast<double>(pole);
        // Positive distance encodings through the cutoff are consecutive; zero wraps past it.
        using Bits = mathDetails::Bits<double>;
        constexpr Bits kMaxDistance = std::bit_cast<Bits>(0x1p-26);
        const Bits distance = std::bit_cast<Bits>(std::abs(h));
        if (static_cast<Bits>(distance - 1) < kMaxDistance)
        {
            output = logGammaNearPole(pole, h);
            return true;
        }
    }
    if (const auto result = negativeLogGamma<double>(x))
    {
        output = *result;
        return true;
    }
    return false;
}

template <mathDetails::Float T>
[[nodiscard]] inline std::expected<T, MathError> checkedLogGammaOutsideMiddle(T first) noexcept
{
    // The encodings of negative normal values increase from -1 through -8.
    using Bits = mathDetails::Bits<T>;
    const Bits word = std::bit_cast<Bits>(first);
    constexpr Bits kMinusOne = std::bit_cast<Bits>(T{-1});
    constexpr Bits kMinusEight = std::bit_cast<Bits>(T{-8});
    const Bits offset = static_cast<Bits>(word - kMinusOne);
    if (offset <= kMinusEight - kMinusOne)
    {
        if constexpr (std::same_as<T, double>)
        {
            double result{};
            if (tryNegativeStrip(first, result))
            {
                return result;
            }
        }
        else if (const auto result = negativeLogGamma<T>(first))
        {
            return *result;
        }
    }
    constexpr Bits kSmallStart = std::bit_cast<Bits>(T{-0.125});
    constexpr Bits kSmallEnd = std::bit_cast<Bits>(T{-0.375});
    if (static_cast<Bits>(word - kSmallStart) <= kSmallEnd - kSmallStart)
    {
        return static_cast<T>(smallNegativeLogGamma(-static_cast<double>(first)));
    }
    if constexpr (std::same_as<T, double>)
    {
        constexpr Bits kTinyEnd = std::bit_cast<Bits>(0x1p-126);
        if (static_cast<Bits>(word - 1) < kTinyEnd - 1)
        {
            const auto log = positiveGammaLog(first);
            return -log.high - log.low;
        }
    }
    return checkedAtRootOrGeneral(first);
}

template <mathDetails::Float T>
[[nodiscard]] inline std::expected<T, MathError> checkedLogGamma(T first) noexcept
{
    if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
    {
        using Bits = mathDetails::Bits<T>;
        const Bits word = std::bit_cast<Bits>(first);
        constexpr Bits kMiddleStart = std::bit_cast<Bits>(T{1.125});
        constexpr Bits kMiddleEnd = std::bit_cast<Bits>(T{1.625});
        if (static_cast<Bits>(word - kMiddleStart) <= kMiddleEnd - kMiddleStart)
        {
            if constexpr (std::same_as<T, float>)
            {
                return static_cast<T>(boundedFloatLogGamma(first));
            }
            return static_cast<T>(boundedLogGamma(first));
        }
        return checkedLogGammaOutsideMiddle(first);
    }
    return mathFunction<MathFunction::Lgamma>(first);
}

// Finite ordinary operands only. The caller's checked kernel handles special values,
// exact overflow classification, and arguments outside the admitted ranges.
template <mathDetails::Float T>
[[nodiscard]] inline std::optional<T> evaluate(auto operation, T first, T second) noexcept
{
    if (!floatingIsNormal(first))
    {
        return std::nullopt;
    }
    const double x = first;
    const double ax = std::abs(x);
    switch (operation)
    {
    case MathFunction::Atan2:
        if (!floatingIsNormal(second))
        {
            return std::nullopt;
        }
        return PhaseEvaluation::ordinary(first, second);
    case MathFunction::Pow:
        if (!(x >= 0.5 && x <= 2 && floatingIsNormal(second) && std::abs(second) <= T{16}))
        {
            return std::nullopt;
        }
        break;
    case MathFunction::Exp:
    case MathFunction::Exp2:
    case MathFunction::Expm1:
    case MathFunction::Sinh:
    case MathFunction::Cosh:
        if (ax > 64)
        {
            return std::nullopt;
        }
        break;
    case MathFunction::Log:
    case MathFunction::Log2:
    case MathFunction::Log10:
        if (x <= 0)
        {
            return std::nullopt;
        }
        break;
    case MathFunction::Log1p:
        if (x <= -1)
        {
            return std::nullopt;
        }
        break;
    case MathFunction::Sin:
    case MathFunction::Cos:
    case MathFunction::Tan:
        if (ax > 0x1p10)
        {
            return std::nullopt;
        }
        break;
    case MathFunction::Asin:
    case MathFunction::Acos:
    case MathFunction::Atanh:
        if (ax >= 1)
        {
            return std::nullopt;
        }
        break;
    case MathFunction::Acosh:
        if (x <= 1)
        {
            return std::nullopt;
        }
        break;
    case MathFunction::Erf:
    case MathFunction::Erfc:
        if (ax > 1)
        {
            return std::nullopt;
        }
        break;
    case MathFunction::Tgamma:
        if (x == 1 || x == 2)
        {
            return T{1};
        }
        if (x < 1 || x > 8)
        {
            return std::nullopt;
        }
        break;
    case MathFunction::Atan:
    case MathFunction::Tanh:
    case MathFunction::Asinh:
        break;
    default:
        return std::nullopt;
    }
    const SavedErrno saved;
    switch (operation)
    {
    case MathFunction::Pow:
        return static_cast<T>(std::pow(x, static_cast<double>(second)));
    case MathFunction::Exp:
        return static_cast<T>(std::exp(x));
    case MathFunction::Exp2:
        return static_cast<T>(std::exp2(x));
    case MathFunction::Expm1:
        return static_cast<T>(std::expm1(x));
    case MathFunction::Log:
        return static_cast<T>(std::log(x));
    case MathFunction::Log2:
        return static_cast<T>(std::log2(x));
    case MathFunction::Log10:
        return static_cast<T>(std::log10(x));
    case MathFunction::Log1p:
        return static_cast<T>(std::log1p(x));
    case MathFunction::Sin:
        return static_cast<T>(std::sin(x));
    case MathFunction::Cos:
        return static_cast<T>(std::cos(x));
    case MathFunction::Tan:
        return static_cast<T>(std::tan(x));
    case MathFunction::Asin:
        return static_cast<T>(std::asin(x));
    case MathFunction::Acos:
        return static_cast<T>(std::acos(x));
    case MathFunction::Atan:
        return static_cast<T>(std::atan(x));
    case MathFunction::Sinh:
        return static_cast<T>(std::sinh(x));
    case MathFunction::Cosh:
        return static_cast<T>(std::cosh(x));
    case MathFunction::Tanh:
        return static_cast<T>(std::tanh(x));
    case MathFunction::Asinh:
        return static_cast<T>(std::asinh(x));
    case MathFunction::Acosh:
        return static_cast<T>(std::acosh(x));
    case MathFunction::Atanh:
        return static_cast<T>(std::atanh(x));
    case MathFunction::Erf:
        return static_cast<T>(std::erf(x));
    case MathFunction::Erfc:
        return static_cast<T>(std::erfc(x));
    case MathFunction::Tgamma:
        return static_cast<T>(std::tgamma(x));
    default:
        return std::nullopt;
    }
}

// All public entry points choose the same provider. The compensated complex
// kernels continue to use the reviewed real kernels directly.
template <MathFunction Op, mathDetails::Float T>
    requires(totalFloatingMath(Op))
[[nodiscard]] inline T value(T first, T second = {}, T third = {}) noexcept
{
    if constexpr (Op >= MathFunction::Exp && Op <= MathFunction::Tgamma)
    {
        if (auto result = evaluate(std::integral_constant<MathFunction, Op>{}, first, second))
        {
            return *result;
        }
    }
    return mathFunctionValue<Op>(first, second, third);
}

template <MathFunction Op, class T>
[[nodiscard]] constexpr std::expected<T, MathError> call(T first, T second = {}, T third = {}, bool wrapping = false)
{
    if constexpr (mathDetails::Float<T> && Op == MathFunction::Lgamma)
    {
        return checkedLogGamma(first);
    }
    else if constexpr (mathDetails::Float<T> && Op >= MathFunction::Exp && Op <= MathFunction::Tgamma)
    {
        if (auto result = evaluate(std::integral_constant<MathFunction, Op>{}, first, second))
        {
            return *result;
        }
    }
    return mathFunction<Op>(first, second, third, wrapping);
}

template <class T>
[[nodiscard]] constexpr std::expected<T, MathError> call(MathFunction operation,
                                                         T first,
                                                         T second = {},
                                                         T third = {},
                                                         bool wrapping = false,
                                                         MathEvaluationContext evaluation = {})
{
    if constexpr (mathDetails::Float<T>)
    {
        if (operation == MathFunction::Lgamma)
        {
            return checkedLogGamma(first);
        }
        if (operation >= MathFunction::Exp && operation <= MathFunction::Tgamma)
        {
            if (auto result = evaluate(operation, first, second))
            {
                return *result;
            }
        }
        return mathFunction(operation, first, second, third, wrapping, evaluation);
    }
    else
    {
        return mathFunction(operation, first, second, third, wrapping);
    }
}
} // namespace standardMath
} // namespace litrity::runtime
