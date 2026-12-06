#pragma once
#include "Runtime/FixedMathSignature.h"
#include "Runtime/NumericCore.h"
#include "Runtime/StandardMath.h"

#include <numbers>

namespace litrity::runtime
{
// Float words use the same exact widening as compiler constants and VM registers.
template <typename T> [[nodiscard]] constexpr std::uint64_t fixedMathWord(T value) noexcept
{
    if constexpr (std::is_floating_point_v<T>)
    {
        return std::bit_cast<std::uint64_t>(static_cast<double>(value));
    }
    else
    {
        return static_cast<std::uint64_t>(value);
    }
}

struct FixedMathResult
{
    std::uint64_t value{};
    std::uint64_t output{};
    bool publish{};
};

// A scalar call uses a temporary evaluator. A synchronous generated loop can
// retain one on its stack and resolve this thread's errno address only once.
class BetaEvaluation
{
public:
    BetaEvaluation() = default;
    BetaEvaluation(const BetaEvaluation&) = delete;
    BetaEvaluation& operator=(const BetaEvaluation&) = delete;

    [[nodiscard]] std::expected<double, MathError> operator()(double x, double y)
    {
        using Binary = detail::BinaryArithmetic<double>;
        const auto first = std::bit_cast<std::uint64_t>(x);
        const auto second = std::bit_cast<std::uint64_t>(y);
        // Positive finite encodings occupy [1, +infinity), including subnormals.
        if (first - 1 >= Binary::kInfinity - 1 || second - 1 >= Binary::kInfinity - 1)
        {
            if ((first & ~Binary::kSign) > Binary::kInfinity || (second & ~Binary::kSign) > Binary::kInfinity)
            {
                return std::bit_cast<double>(Binary::kNan);
            }
            if (first == 0 || second == 0 || ((first | second) & Binary::kSign) != 0)
            {
                return std::unexpected(MathError::Domain);
            }
            return 0.0;
        }
        if (slot_ == nullptr)
        {
            slot_ = &errno;
        }
        const standardMath::SavedErrno saved(*slot_);
        const double result = std::beta(x, y);
        if (std::isnan(result))
        {
            return std::unexpected(MathError::Domain);
        }
        return result;
    }

private:
    int* slot_ = nullptr;
};

namespace fixed_math_detail
{
template <mathDetails::Float T> [[nodiscard]] T nextToward(T x, double direction) noexcept
{
    if (std::isnan(x) || std::isnan(direction))
    {
        return std::bit_cast<T>(detail::BinaryArithmetic<T>::kNan);
    }
    if (static_cast<double>(x) == direction)
    {
        return static_cast<T>(direction);
    }
    const T infinity = std::numeric_limits<T>::infinity();
    return *mathFunction<MathFunction::NextAfter>(x, direction > static_cast<double>(x) ? infinity : -infinity);
}

// The first series terms suffice for x <= 2^-256. Evaluate log(x)-log(2)
// separately so the least subnormal is never halved before taking its log.
[[nodiscard]] inline double cylindricalTiny(LibraryOperation op, double order, double x)
{
    using enum LibraryOperation;
    const double scale = std::numbers::ln2 - std::log(x);
    if (op == MathCylBesselI || op == MathCylBesselJ)
    {
        if (order == 0)
        {
            return 1.0;
        }
        return std::exp(-order * scale - std::lgamma(1 + order));
    }
    if (order >= 0.125)
    {
        const double leading = std::lgamma(order) + order * scale;
        return op == MathCylBesselK ? std::exp(leading - std::numbers::ln2)
                                    : -std::exp(leading - std::log(std::numbers::pi));
    }
    if (order < 0x1p-55)
    {
        const double limit = scale - std::numbers::egamma;
        return op == MathCylBesselK ? limit : -2 * std::numbers::inv_pi * limit;
    }
    // log(Gamma(1+t))/t stays finite as the order approaches zero.
    const auto gammaQuotient = [](double t)
    {
        double value = mathDetails::kLogGammaTaylor[20].high;
        for (std::size_t i = 20; i != 0; --i)
        {
            value = std::fma(value, t, mathDetails::kLogGammaTaylor[i - 1].high);
        }
        return value;
    };
    const double positive = order * (scale + gammaQuotient(order));
    const double negative = order * (scale + gammaQuotient(-order));
    if (op == MathCylBesselK)
    {
        return (std::expm1(positive) - std::expm1(-negative)) / (2 * order);
    }
    const double angle = std::numbers::pi * order;
    const double halfSine = std::sin(0.5 * angle);
    return (std::expm1(-positive) - std::expm1(negative) - 2 * halfSine * halfSine * std::exp(-positive)) /
           std::sin(angle);
}

// Upward recurrence for the dominant solution is stable when the argument
// is below one and the order exceeds one. Start with low-order STL values
// so a companion solution underflow cannot turn a representable pole-side
// value (including overflow) into a spurious domain error.
[[nodiscard]] inline double cylindricalDominant(bool neumann, double order, double x)
{
    const auto steps = static_cast<std::uint32_t>(order);
    const double fraction = order - steps;
    double previous = neumann ? std::cyl_neumann(fraction, x) : std::cyl_bessel_k(fraction, x);
    double current = neumann ? std::cyl_neumann(fraction + 1, x) : std::cyl_bessel_k(fraction + 1, x);
    for (std::uint32_t i = 1; i < steps && std::isfinite(current); ++i)
    {
        const double next = std::fma(2 * (fraction + i) / x, current, neumann ? -previous : previous);
        previous = current;
        current = next;
    }
    return current;
}

[[nodiscard]] inline double cylindricalLarge(bool neumann, double order, double x) noexcept
{
    // DLMF 10.17.3/4. Keep the order-dependent phase out of the large
    // argument so rounding x - phase cannot discard a quadrant.
    const auto integer = static_cast<std::uint32_t>(order);
    const double offset = ((order - integer) - 0.5) * (std::numbers::pi / 2);
    const double cosOffset = std::cos(offset);
    const double sinOffset = std::sin(offset);
    const double sine = std::sin(x);
    const double cosine = std::cos(x);
    const double a = std::fma(cosine, cosOffset, sine * sinOffset);
    const double b = std::fma(sine, cosOffset, -cosine * sinOffset);
    const std::array<double, 4> quadrants{a, b, -a, -b};
    const auto q = (integer + 1) & 3U;
    const double c = quadrants[q];
    const double s = quadrants[(q + 1) & 3U];
    const double mu = 4 * order * order;
    const double factor = 0.125 / x;
    double term = 1.0;
    double even = 1.0;
    double odd = 0.0;
    for (std::uint32_t k = 1; k <= 6; ++k)
    {
        const double j = 2 * k - 1;
        term *= (mu - j * j) * factor / k;
        const double signedTerm = (k & 2U) ? -term : term;
        if (k & 1U)
        {
            odd += signedTerm;
        }
        else
        {
            even += signedTerm;
        }
    }
    const double amplitude = std::sqrt(2 * std::numbers::inv_pi) / std::sqrt(x);
    return amplitude * (neumann ? std::fma(even, s, odd * c) : std::fma(even, c, -odd * s));
}

[[nodiscard]] inline double sphericalLarge(bool neumann, std::uint32_t degree, double x) noexcept
{
    // DLMF 10.49 and 10.51. Recur on x times the value, then scale once.
    const double sine = std::sin(x);
    const double cosine = std::cos(x);
    double previous = neumann ? -cosine : sine;
    if (degree == 0)
    {
        return previous / x;
    }
    double current = previous / x - (neumann ? sine : cosine);
    for (std::uint32_t i = 1; i < degree && std::isfinite(current); ++i)
    {
        const double next = std::fma((2 * i + 1) / x, current, -previous);
        previous = current;
        current = next;
    }
    return current / x;
}

[[nodiscard]] inline double sphericalTiny(bool neumann, std::uint32_t degree, double x) noexcept
{
    // At x <= 2^-28 the first omitted relative term is at most x^2/2.
    double result = neumann ? -1.0 / x : 1.0;
    for (std::uint32_t i = 1; i <= degree; ++i)
    {
        if (neumann)
        {
            result = (result * (2 * i - 1)) / x;
        }
        else
        {
            result = (result * x) / (2 * i + 1);
        }
    }
    return result;
}

[[nodiscard]] inline std::expected<double, MathError> special(LibraryOperation op,
                                                              const std::array<std::uint64_t, 3>& words)
{
    using enum LibraryOperation;
    const unsigned orders = specialMathOrders(op);
    const unsigned count = librarySignature(static_cast<std::uint32_t>(op))->argumentCount;
    std::array<double, 3> values{};
    for (unsigned i = orders; i < count; ++i)
    {
        values[i - orders] = std::bit_cast<double>(words[i]);
        if (std::isnan(values[i - orders]))
        {
            return std::bit_cast<double>(detail::BinaryArithmetic<double>::kNan);
        }
    }
    const auto [x, y, z] = values;
    const double infinity = std::numeric_limits<double>::infinity();
    const auto n = static_cast<unsigned>(words[0]);
    const auto m = static_cast<unsigned>(words[1]);
    const auto domain = std::unexpected(MathError::Domain);
    const auto pole = std::unexpected(MathError::Pole);
    // Orders >= 128 have implementation-defined behavior in the standard library.
    if ((orders >= 1 && n >= 128) || (orders == 2 && m >= 128))
    {
        return domain;
    }
    const standardMath::SavedErrno saved;
    switch (op)
    {
    case MathAssocLaguerre:
    case MathLaguerre:
    case MathSphBessel:
    case MathSphNeumann:
        if (x < 0)
        {
            return domain;
        }
        if (op == MathSphNeumann && x == 0)
        {
            return pole;
        }
        if (x == infinity)
        {
            if (op == MathSphBessel || op == MathSphNeumann)
            {
                return 0.0;
            }
            if (n == 0)
            {
                return 1.0;
            }
            return (n & 1U) ? -infinity : infinity;
        }
        if (op == MathSphBessel || op == MathSphNeumann)
        {
            if (x <= 0x1p-28)
            {
                return sphericalTiny(op == MathSphNeumann, n, x);
            }
            if (op == MathSphBessel && x <= 1)
            {
                // The regular solution decreases at the origin. Evaluating its
                // series avoids overflowing the companion Neumann recurrence.
                double sum = 1.0;
                double term = 1.0;
                for (std::uint32_t k = 1; k <= 12; ++k)
                {
                    term *= (-0.5 * x * x) / (k * (2 * n + 2 * k + 1));
                    const double next = sum + term;
                    if (next == sum)
                    {
                        break;
                    }
                    sum = next;
                }
                return sphericalTiny(false, n, x) * sum;
            }
            if (x >= 1024 || (op == MathSphNeumann && x <= 1))
            {
                return sphericalLarge(op == MathSphNeumann, n, x);
            }
        }
        break;
    case MathAssocLegendre:
    case MathLegendre:
        if (std::abs(x) > 1)
        {
            return domain;
        }
        if (op == MathAssocLegendre && m > n)
        {
            return 0.0;
        }
        break;
    case MathSphLegendre:
        if (!std::isfinite(x))
        {
            return domain;
        }
        if (m > n)
        {
            return 0.0;
        }
        break;
    case MathHermite:
        if (std::isinf(x))
        {
            if (n == 0)
            {
                return 1.0;
            }
            return (n & 1U) ? x : infinity;
        }
        break;
    case MathCompEllint1:
    case MathCompEllint2:
    case MathCompEllint3:
    case MathEllint1:
    case MathEllint2:
    case MathEllint3:
        if (std::abs(x) > 1)
        {
            return domain;
        }
        if (op == MathCompEllint1 && std::abs(x) == 1)
        {
            return pole;
        }
        if (op == MathCompEllint3 && (std::abs(x) == 1 || y == 1))
        {
            return pole;
        }
        if (op == MathCompEllint3 && y > 1)
        {
            return domain;
        }
        if (op == MathCompEllint2 && std::abs(x) == 1)
        {
            return 1.0;
        }
        if (op == MathCompEllint3 && y == -infinity)
        {
            return 0.0;
        }
        if (op == MathEllint1 || op == MathEllint2 || op == MathEllint3)
        {
            const double phi = op == MathEllint3 ? z : y;
            if (phi == 0)
            {
                return phi;
            }
            constexpr double halfPi = std::numbers::pi / 2;
            if (op != MathEllint2 && std::abs(x) == 1 && std::abs(phi) >= halfPi)
            {
                return pole;
            }
            if (op == MathEllint3 && y >= 1 && std::abs(phi) >= std::asin(1 / std::sqrt(y)))
            {
                return pole;
            }
            if (op == MathEllint3 && y == -infinity)
            {
                return std::copysign(0.0, phi);
            }
            if (!std::isfinite(phi))
            {
                return phi;
            }
            // Avoid sending an unbounded half-period count to an STL range reducer.
            if (std::abs(phi) > halfPi)
            {
                const double local = std::remainder(phi, std::numbers::pi);
                const double periods = (phi - local) / std::numbers::pi;
                auto reduced = words;
                reduced[count - 1] = fixedMathWord(local);
                const auto part = special(op, reduced);
                if (!part)
                {
                    return part;
                }
                const auto complete = op == MathEllint1   ? MathCompEllint1
                                      : op == MathEllint2 ? MathCompEllint2
                                                          : MathCompEllint3;
                const auto quarter = special(complete, words);
                if (!quarter)
                {
                    return quarter;
                }
                return std::fma(periods, 2 * *quarter, *part);
            }
            if (op == MathEllint1 && std::abs(x) == 1)
            {
                return std::asinh(std::tan(phi));
            }
            if (op == MathEllint2 && std::abs(x) == 1)
            {
                return std::sin(phi);
            }
        }
        break;
    case MathCylBesselI:
    case MathCylBesselJ:
    case MathCylBesselK:
    case MathCylNeumann:
        if (x < 0 || x >= 128 || y < 0)
        {
            return domain;
        }
        if ((op == MathCylBesselK || op == MathCylNeumann) && y == 0)
        {
            return pole;
        }
        if (y == infinity)
        {
            return op == MathCylBesselI ? infinity : 0.0;
        }
        if (y == 0)
        {
            return x == 0 ? 1.0 : 0.0;
        }
        if (y <= 0x1p-256 || (y <= 0x1p-28 && x >= 2))
        {
            return cylindricalTiny(op, x, y);
        }
        if (y <= 1 && x >= 2 && (op == MathCylNeumann || op == MathCylBesselK))
        {
            return cylindricalDominant(op == MathCylNeumann, x, y);
        }
        if (y >= 0x1p32 && (op == MathCylBesselJ || op == MathCylNeumann))
        {
            return cylindricalLarge(op == MathCylNeumann, x, y);
        }
        // With 0 <= order < 128 and x >= 4096, I already overflows binary64
        // and K is below half its least subnormal. Some STL recurrences throw
        // before they reach those representable answers.
        if (y >= 4096 && (op == MathCylBesselI || op == MathCylBesselK))
        {
            return op == MathCylBesselI ? infinity : 0.0;
        }
        break;
    case MathExpint:
        if (x == 0)
        {
            return pole;
        }
        if (std::isinf(x))
        {
            return x > 0 ? infinity : -0.0;
        }
        break;
    case MathRiemannZeta:
        if (x == 1)
        {
            return pole;
        }
        if (x == infinity)
        {
            return 1.0;
        }
        if (x == -infinity)
        {
            return domain;
        }
        if (x < 0 && std::fmod(x, 2.0) == 0.0)
        {
            return 0.0;
        }
        break;
    default:
        break;
    }
    double result{};
    switch (op)
    {
    case MathAssocLaguerre:
        result = std::assoc_laguerre(n, m, x);
        break;
    case MathAssocLegendre:
        result = std::assoc_legendre(n, m, x);
        break;
    case MathCompEllint1:
        result = std::comp_ellint_1(x);
        break;
    case MathCompEllint2:
        result = std::comp_ellint_2(x);
        break;
    case MathCompEllint3:
        result = std::comp_ellint_3(x, y);
        break;
    case MathCylBesselI:
        result = std::cyl_bessel_i(x, y);
        break;
    case MathCylBesselJ:
        result = std::cyl_bessel_j(x, y);
        break;
    case MathCylBesselK:
        result = std::cyl_bessel_k(x, y);
        break;
    case MathCylNeumann:
        result = std::cyl_neumann(x, y);
        break;
    case MathEllint1:
        result = std::ellint_1(x, y);
        break;
    case MathEllint2:
        result = std::ellint_2(x, y);
        break;
    case MathEllint3:
        result = std::ellint_3(x, y, z);
        break;
    case MathExpint:
        result = std::expint(x);
        break;
    case MathHermite:
        result = std::hermite(n, x);
        break;
    case MathLaguerre:
        result = std::laguerre(n, x);
        break;
    case MathLegendre:
        result = std::legendre(n, x);
        break;
    case MathRiemannZeta:
        result = std::riemann_zeta(x);
        break;
    case MathSphBessel:
        result = std::sph_bessel(n, x);
        break;
    case MathSphLegendre:
        result = std::sph_legendre(n, m, x);
        break;
    case MathSphNeumann:
        result = std::sph_neumann(n, x);
        break;
    default:
        return std::unexpected(MathError::InvalidOperation);
    }
    if (std::isnan(result))
    {
        return domain;
    }
    return result;
}
} // namespace fixed_math_detail

template <mathDetails::Float T>
[[nodiscard]] inline std::expected<FixedMathResult, MathError>
evaluateFixedMath(LibraryOperation op, const std::array<std::uint64_t, 3>& words)
{
    using enum LibraryOperation;
    if (op >= MathAssocLaguerre && op <= MathTrySphNeumann)
    {
        const auto base = specialMathBase(op);
        const auto value = base == MathBeta
                               ? BetaEvaluation{}(std::bit_cast<double>(words[0]), std::bit_cast<double>(words[1]))
                               : fixed_math_detail::special(base, words);
        if (!value)
        {
            if (specialMathTry(op))
            {
                return FixedMathResult{};
            }
            return std::unexpected(value.error());
        }
        std::uint64_t word{};
        if constexpr (std::is_same_v<T, float>)
        {
            word = fixedMathWord(narrowFloating(*value));
        }
        else
        {
            word = fixedMathWord(*value);
        }
        return specialMathTry(op) ? FixedMathResult{1, word, true} : FixedMathResult{word};
    }
    if (op >= MathNanBits32 && op <= MathTryNanPayload64)
    {
        const bool narrow = op == MathNanBits32 || op == MathTryNanPayload32;
        const std::uint64_t quiet = narrow ? 0x7fc00000U : 0x7ff8000000000000ULL;
        const std::uint64_t mask = narrow ? 0x003fffffU : 0x0007ffffffffffffULL;
        if (op == MathNanBits32 || op == MathNanBits64)
        {
            if (words[0] > mask)
            {
                return std::unexpected(MathError::InvalidArgument);
            }
            return FixedMathResult{quiet | words[0]};
        }
        const std::uint64_t exponent = narrow ? 0x7f800000U : 0x7ff0000000000000ULL;
        const std::uint64_t fraction = (quiet ^ exponent) | mask;
        if ((words[0] & exponent) != exponent || (words[0] & fraction) == 0)
        {
            return FixedMathResult{};
        }
        return FixedMathResult{1, words[0] & mask, true};
    }
    const T x = static_cast<T>(std::bit_cast<double>(words[0]));
    if (op == MathNextToward)
    {
        return FixedMathResult{fixedMathWord(fixed_math_detail::nextToward(x, std::bit_cast<double>(words[1])))};
    }
    T result = x;
    if (std::isnan(x))
    {
        result = std::bit_cast<T>(detail::BinaryArithmetic<T>::kNan);
    }
    else
    {
        switch (op)
        {
        case MathRoundEvenWithStatus:
            result = roundTiesToEven(x);
            break;
        case MathRoundAwayWithStatus:
            result = std::round(x);
            break;
        case MathRoundDownWithStatus:
            result = std::floor(x);
            break;
        case MathRoundUpWithStatus:
            result = std::ceil(x);
            break;
        case MathRoundZeroWithStatus:
            result = std::trunc(x);
            break;
        default:
            return std::unexpected(MathError::InvalidOperation);
        }
    }
    return FixedMathResult{fixedMathWord(result), std::isfinite(x) && x != result, true};
}
} // namespace litrity::runtime
