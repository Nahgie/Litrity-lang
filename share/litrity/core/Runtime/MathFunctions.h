#pragma once

#include "Runtime/FloatingArithmetic.h"
#include "Runtime/MathClassification.h"

#include <array>
#include <bit>
#include <concepts>
#include <cmath>
#include <cstdint>
#include <expected>
#include <limits>
#include <numeric>
#include <type_traits>

namespace litrity::runtime
{
enum class MathFunction : std::uint8_t
{
    Abs,
    Min,
    Max,
    Clamp,
    Gcd,
    Lcm,
    Midpoint,
    Sqrt,
    CopySign,
    NextAfter,
    Fmod,
    Remainder,
    Fma,
    Lerp,
    Hypot,
    Cbrt,
    Exp,
    Exp2,
    Expm1,
    Log,
    Log2,
    Log10,
    Log1p,
    Pow,
    Sin,
    Cos,
    Tan,
    Asin,
    Acos,
    Atan,
    Atan2,
    Sinh,
    Cosh,
    Tanh,
    Asinh,
    Acosh,
    Atanh,
    Erf,
    Erfc,
    Tgamma,
    Lgamma,
    Logb,
    Fdim,
    Fmin,
    Fmax,
};

enum class MathError : std::uint8_t
{
    InvalidOperation,
    InvalidArgument,
    IntegerOverflow,
    Domain,
    Pole,
};

namespace mathDetails
{
template <typename T>
concept Integer = std::integral<T> && !std::same_as<T, bool> && sizeof(T) <= sizeof(std::uint64_t);

template <typename T>
concept Float = std::same_as<T, float> || std::same_as<T, double>;

template <Integer T> [[nodiscard]] constexpr std::uint64_t magnitude(T value) noexcept
{
    const auto bits = static_cast<std::uint64_t>(value);
    if constexpr (std::is_signed_v<T>)
    {
        return value < 0 ? std::uint64_t{0} - bits : bits;
    }
    else
    {
        return bits;
    }
}

template <Integer T> [[nodiscard]] constexpr T fromBits(std::uint64_t value) noexcept
{
    using Unsigned = std::make_unsigned_t<T>;
    return std::bit_cast<T>(static_cast<Unsigned>(value));
}

template <Integer T>
[[nodiscard]] constexpr std::expected<T, MathError> integerMagnitude(std::uint64_t value, bool wrapping) noexcept
{
    if (!wrapping && value > static_cast<std::uint64_t>(std::numeric_limits<T>::max()))
    {
        return std::unexpected(MathError::IntegerOverflow);
    }
    return fromBits<T>(value);
}

// Exact bounded integer scratch; no allocation, extended integer or host FP mode.
struct Wide
{
    std::uint64_t low = 0;
    std::uint64_t high = 0;
};

[[nodiscard]] inline std::uint32_t width(Wide value) noexcept
{
    return value.high == 0 ? static_cast<std::uint32_t>(std::bit_width(value.low))
                           : 64 + static_cast<std::uint32_t>(std::bit_width(value.high));
}

[[nodiscard]] inline Wide left(Wide value, std::uint32_t count) noexcept
{
    if (count == 0)
    {
        return value;
    }
    if (count >= 64)
    {
        return {0, value.low << (count - 64)};
    }
    return {value.low << count, (value.high << count) | (value.low >> (64 - count))};
}

[[nodiscard]] inline Wide rightJam(Wide value, std::uint32_t count) noexcept
{
    if (count == 0)
    {
        return value;
    }
    if (count >= 128)
    {
        return {static_cast<std::uint64_t>(value.low != 0 || value.high != 0), 0};
    }
    if (count >= 64)
    {
        const auto remaining = count - 64;
        const bool sticky = value.low != 0 || (remaining != 0 && (value.high << (64 - remaining)) != 0);
        return {(value.high >> remaining) | static_cast<std::uint64_t>(sticky), 0};
    }
    const bool sticky = (value.low << (64 - count)) != 0;
    return {(value.low >> count) | (value.high << (64 - count)) | static_cast<std::uint64_t>(sticky),
            value.high >> count};
}

[[nodiscard]] inline bool less(Wide first, Wide second) noexcept
{
    return first.high < second.high || (first.high == second.high && first.low < second.low);
}

[[nodiscard]] inline Wide add(Wide first, Wide second) noexcept
{
    const std::uint64_t low = first.low + second.low;
    return {low, first.high + second.high + static_cast<std::uint64_t>(low < first.low)};
}

[[nodiscard]] inline Wide subtract(Wide first, Wide second) noexcept
{
    return {first.low - second.low, first.high - second.high - static_cast<std::uint64_t>(first.low < second.low)};
}

template <Float T> using Binary = detail::BinaryArithmetic<T>;
template <Float T> using Bits = typename Binary<T>::Bits;

template <Float T> [[nodiscard]] constexpr bool isNan(Bits<T> value) noexcept
{
    return (value & ~Binary<T>::kSign) > Binary<T>::kInfinity;
}

template <Float T> [[nodiscard]] constexpr bool less(Bits<T> first, Bits<T> second) noexcept
{
    constexpr auto kSign = Binary<T>::kSign;
    if ((first & ~kSign) == 0 && (second & ~kSign) == 0)
    {
        return false;
    }
    if (((first ^ second) & kSign) != 0)
    {
        return (first & kSign) != 0;
    }
    return (first & kSign) != 0 ? first > second : first < second;
}

template <Float T> [[nodiscard]] inline Bits<T> roundWide(Bits<T> sign, std::int32_t exponent, Wide value) noexcept
{
    const auto count = width(value);
    if (count == 0)
    {
        return sign;
    }
    constexpr auto kTarget = Binary<T>::kFractionBits + 4;
    const auto significand = count > kTarget ? rightJam(value, count - kTarget).low : value.low << (kTarget - count);
    return Binary<T>::round(sign, exponent, significand);
}

template <Float T> [[nodiscard]] inline Bits<T> midpoint(Bits<T> first, Bits<T> second) noexcept
{
    using Arithmetic = Binary<T>;
    auto firstMagnitude = first & ~Arithmetic::kSign;
    auto secondMagnitude = second & ~Arithmetic::kSign;
    if (firstMagnitude == 0 && secondMagnitude == 0)
    {
        return first & second & Arithmetic::kSign;
    }
    if (firstMagnitude < secondMagnitude)
    {
        std::swap(first, second);
        std::swap(firstMagnitude, secondMagnitude);
    }
    const auto larger = Arithmetic::decode(firstMagnitude);
    std::uint64_t significand = larger.significand << 3;
    if (secondMagnitude != 0)
    {
        const auto smaller = Arithmetic::decode(secondMagnitude);
        const auto aligned = detail::shiftRightJam(smaller.significand << 3,
                                                   static_cast<std::uint32_t>(larger.exponent - smaller.exponent));
        significand = ((first ^ second) & Arithmetic::kSign) != 0 ? significand - aligned : significand + aligned;
    }
    // Halve the exact sum's exponent before rounding, including subnormal ties.
    return significand == 0 ? Bits<T>{0}
                            : Arithmetic::round(first & Arithmetic::kSign, larger.exponent - 1, significand);
}

[[nodiscard]] inline std::uint64_t squareRootSignificand(Wide radicand) noexcept
{
    std::uint32_t pairs = (width(radicand) + 1) / 2;
    std::uint64_t root = 0;
    std::uint64_t remainder = 0;
    while (pairs != 0)
    {
        --pairs;
        const auto shift = pairs * 2;
        const auto digit = shift >= 64 ? (radicand.high >> (shift - 64)) & 3 : (radicand.low >> shift) & 3;
        remainder = (remainder << 2) | digit;
        const auto trial = (root << 2) | 1;
        root <<= 1;
        if (remainder >= trial)
        {
            remainder -= trial;
            root |= 1;
        }
    }
    root |= static_cast<std::uint64_t>(remainder != 0);
    return root;
}

[[nodiscard]] inline bool
nearestSquareRoot(Wide scaledRadicand, std::uint64_t candidate, bool discarded = false) noexcept
{
    // Compare 4*x with the squares of the two adjacent half-integer
    // boundaries. Integer parity gives nearest-even at an exact boundary.
    const auto lower = detail::multiplySignificands(2 * candidate - 1, 2 * candidate - 1);
    const auto upper = detail::multiplySignificands(2 * candidate + 1, 2 * candidate + 1);
    const Wide lowerWide{lower.low, lower.high};
    const Wide upperWide{upper.low, upper.high};
    const bool even = (candidate & 1) == 0;
    return (less(lowerWide, scaledRadicand) || ((even || discarded) && !less(scaledRadicand, lowerWide))) &&
           (less(scaledRadicand, upperWide) || (even && !discarded && !less(upperWide, scaledRadicand)));
}

template <Float T> [[nodiscard]] inline Bits<T> squareRoot(Bits<T> magnitudeBits) noexcept
{
    using Arithmetic = Binary<T>;
    if (magnitudeBits == 0 || magnitudeBits == Arithmetic::kInfinity)
    {
        return magnitudeBits;
    }
    const auto decoded = Arithmetic::decode(magnitudeBits);
    const bool odd = decoded.exponent % 2 != 0;
    const auto exponent = decoded.exponent / 2 - (decoded.exponent < 0 && odd ? 1 : 0);
    const auto normalized = std::bit_cast<T>(Arithmetic::round(0, odd ? 1 : 0, decoded.significand << 3));
    const T approximation = std::sqrt(normalized);
    const auto seed = std::bit_cast<Bits<T>>(approximation);
    constexpr auto kOne = static_cast<Bits<T>>(Arithmetic::kBias) << Arithmetic::kFractionBits;
    constexpr auto kTwo = static_cast<Bits<T>>(Arithmetic::kBias + 1) << Arithmetic::kFractionBits;
    if (seed >= kOne && seed <= kTwo)
    {
        const auto decodedSeed = Arithmetic::decode(seed);
        const auto candidate = decodedSeed.significand << static_cast<std::uint32_t>(decodedSeed.exponent);
        const auto scaled = left({decoded.significand, 0}, Arithmetic::kFractionBits + 2 + (odd ? 1U : 0U));
        if (nearestSquareRoot(scaled, candidate))
        {
            return Arithmetic::round(0, exponent, candidate << 3);
        }
    }
    // The host result is only a candidate. Any inaccurate result, unsupported
    // host rounding behavior or failed certificate takes the exact fallback.
    const auto radicand = left({decoded.significand, 0}, Arithmetic::kFractionBits + 6 + (odd ? 1U : 0U));
    return Arithmetic::round(0, exponent, squareRootSignificand(radicand));
}

// Three binary32/64 products fit a bounded exact accumulator. Lerp needs the
// complete exponent span: a tiny third term can survive cancellation of two
// enormous terms. A fixed precision shared-exponent accumulator would lose it.
template <Float T> class ExactSum
{
    using Arithmetic = Binary<T>;
    static constexpr std::int32_t kBaseExponent =
        2 - 2 * Arithmetic::kBias - 4 * static_cast<std::int32_t>(Arithmetic::kFractionBits);
    static constexpr auto kLimbCount = (4 * Arithmetic::kBias + 4 * Arithmetic::kFractionBits + 64) / 64;
    using Limbs = std::array<std::uint64_t, kLimbCount>;

public:
    ExactSum() noexcept
    {
    }

    ExactSum(const ExactSum&) = delete;
    ExactSum& operator=(const ExactSum&) = delete;

    void addValue(Bits<T> value, std::int32_t exponentAdjustment = 0) noexcept
    {
        const auto magnitudeBits = value & ~Arithmetic::kSign;
        if (magnitudeBits != 0)
        {
            const auto decoded = Arithmetic::decode(magnitudeBits);
            addTerm({decoded.significand, 0},
                    decoded.exponent + exponentAdjustment - static_cast<std::int32_t>(Arithmetic::kFractionBits),
                    (value & Arithmetic::kSign) != 0);
        }
    }

    void addProduct(Bits<T> first, Bits<T> second, bool negate = false) noexcept
    {
        const auto firstMagnitude = first & ~Arithmetic::kSign;
        const auto secondMagnitude = second & ~Arithmetic::kSign;
        if (firstMagnitude == 0 || secondMagnitude == 0)
        {
            return;
        }
        const auto a = Arithmetic::decode(firstMagnitude);
        const auto b = Arithmetic::decode(secondMagnitude);
        const auto product = detail::multiplySignificands(a.significand, b.significand);
        const bool negative = (((first ^ second) & Arithmetic::kSign) != 0) != negate;
        addTerm({product.low, product.high},
                a.exponent + b.exponent - 2 * static_cast<std::int32_t>(Arithmetic::kFractionBits),
                negative);
    }

    template <Float Result = T> [[nodiscard]] Bits<Result> finish(bool squareRoot = false) noexcept
    {
        using Output = Binary<Result>;
        if (last_ == 0)
        {
            return 0;
        }
        bool negative = false;
        for (std::size_t index = last_; index != first_;)
        {
            --index;
            if (positive_[index] != negative_[index])
            {
                negative = positive_[index] < negative_[index];
                break;
            }
        }
        auto& total = negative ? negative_ : positive_;
        const auto& subtrahend = negative ? positive_ : negative_;
        std::uint64_t borrow = 0;
        for (std::size_t index = first_; index < last_; ++index)
        {
            const auto previous = total[index];
            total[index] -= subtrahend[index] + borrow;
            borrow = static_cast<std::uint64_t>(previous < subtrahend[index] ||
                                                (borrow != 0 && previous == subtrahend[index]));
        }
        std::size_t last = last_;
        while (last != first_ && total[last - 1] == 0)
        {
            --last;
        }
        if (last == first_)
        {
            return Bits<Result>{0};
        }
        const auto totalWidth = static_cast<std::uint32_t>((last - 1) * 64 + std::bit_width(total[last - 1]));
        const auto exponent = static_cast<std::int32_t>(totalWidth - 1) + kBaseExponent;
        if (squareRoot)
        {
            const bool odd = exponent % 2 != 0;
            const auto rootExponent = exponent / 2 - (exponent < 0 && odd ? 1 : 0);
            const auto leading = extract(total, totalWidth, Output::kFractionBits + 4);
            const auto normalized = std::bit_cast<Result>(Output::round(0, odd ? 1 : 0, leading.low));
            const Result approximation = std::sqrt(normalized);
            const auto seed = std::bit_cast<Bits<Result>>(approximation);
            constexpr auto kOne = static_cast<Bits<Result>>(Output::kBias) << Output::kFractionBits;
            constexpr auto kTwo = static_cast<Bits<Result>>(Output::kBias + 1) << Output::kFractionBits;
            if (seed >= kOne && seed <= kTwo)
            {
                const auto decodedSeed = Output::decode(seed);
                const auto candidate = decodedSeed.significand << static_cast<std::uint32_t>(decodedSeed.exponent);
                bool discarded = false;
                const auto scaled =
                    extract(total, totalWidth, 2 * Output::kFractionBits + 3 + (odd ? 1U : 0U), &discarded);
                if (nearestSquareRoot(scaled, candidate, discarded))
                {
                    return Output::round(0, rootExponent, candidate << 3);
                }
            }
            const auto radicand = extract(total, totalWidth, 2 * Output::kFractionBits + 7 + (odd ? 1U : 0U));
            return Output::round(0, rootExponent, squareRootSignificand(radicand));
        }
        const auto significand = extract(total, totalWidth, Output::kFractionBits + 4);
        return Output::round(negative ? Output::kSign : Bits<Result>{0}, exponent, significand.low);
    }

private:
    // Only [first_, last_) is initialized. Most calls touch two or three
    // limbs, while cancellation across the full exponent span remains exact.
    Limbs positive_;
    Limbs negative_;
    std::size_t first_ = kLimbCount;
    std::size_t last_ = 0;

    void addLimb(Limbs& destination, std::size_t index, std::uint64_t value) noexcept
    {
        while (value != 0)
        {
            if (last_ == 0)
            {
                first_ = index;
                last_ = index + 1;
                positive_[index] = 0;
                negative_[index] = 0;
            }
            else
            {
                while (index < first_)
                {
                    --first_;
                    positive_[first_] = 0;
                    negative_[first_] = 0;
                }
                while (index >= last_)
                {
                    positive_[last_] = 0;
                    negative_[last_] = 0;
                    ++last_;
                }
            }
            const auto previous = destination[index];
            destination[index] += value;
            value = static_cast<std::uint64_t>(destination[index] < previous);
            ++index;
        }
    }

    void addTerm(Wide value, std::int32_t exponent, bool negative) noexcept
    {
        auto& destination = negative ? negative_ : positive_;
        const auto position = static_cast<std::uint32_t>(exponent - kBaseExponent);
        const auto index = static_cast<std::size_t>(position / 64);
        const auto offset = position % 64;
        if (offset == 0)
        {
            addLimb(destination, index, value.low);
            addLimb(destination, index + 1, value.high);
        }
        else
        {
            addLimb(destination, index, value.low << offset);
            addLimb(destination, index + 1, (value.high << offset) | (value.low >> (64 - offset)));
            addLimb(destination, index + 2, value.high >> (64 - offset));
        }
    }

    [[nodiscard]] Wide extract(const Limbs& value,
                               std::uint32_t totalWidth,
                               std::uint32_t wantedWidth,
                               bool* discarded = nullptr) const noexcept
    {
        const auto limb = [&](std::size_t position)
        {
            return position >= first_ && position < last_ ? value[position] : std::uint64_t{0};
        };
        if (totalWidth <= wantedWidth)
        {
            if (discarded != nullptr)
            {
                *discarded = false;
            }
            return left({limb(0), limb(1)}, wantedWidth - totalWidth);
        }
        const auto distance = totalWidth - wantedWidth;
        const auto index = static_cast<std::size_t>(distance / 64);
        const auto offset = distance % 64;
        Wide result{limb(index), limb(index + 1)};
        if (offset != 0)
        {
            result.low = (result.low >> offset) | (result.high << (64 - offset));
            result.high = (result.high >> offset) | (limb(index + 2) << (64 - offset));
        }
        bool sticky = offset != 0 && (limb(index) << (64 - offset)) != 0;
        for (std::size_t lower = first_; lower < index && !sticky; ++lower)
        {
            sticky = value[lower] != 0;
        }
        if (discarded != nullptr)
        {
            *discarded = sticky;
        }
        else
        {
            result.low |= static_cast<std::uint64_t>(sticky);
        }
        return result;
    }
};

template <FloatingOperation Operation> [[nodiscard]] inline double calculate(double first, double second) noexcept
{
    // Compiler and execution entry points install ScopedFloatingEnvironment.
    // A typed volatile destination enforces the existing binary arithmetic
    // contract while retaining its integer fallback for unsafe native cases.
    volatile double result;
    calculateFloating<Operation>(first, second, result);
    return result;
}

template <FloatingOperation Operation>
[[nodiscard]] inline double calculateBounded(double first, double second) noexcept
{
    // Internal callers prove finite operands and no overflowing result.
    // Keep an actual binary64 rounding point; excess-precision targets use
    // the same integer fallback as ordinary language arithmetic.
    if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
    {
        volatile double result;
        if constexpr (Operation == FloatingOperation::Add)
        {
            result = first + second;
        }
        else if constexpr (Operation == FloatingOperation::Subtract)
        {
            result = first - second;
        }
        else if constexpr (Operation == FloatingOperation::Multiply)
        {
            result = first * second;
        }
        else
        {
            result = first / second;
        }
        return result;
    }
    else
    {
        return calculate<Operation>(first, second);
    }
}

template <Float T> [[nodiscard]] inline Bits<T> remainder(Bits<T> first, Bits<T> second, bool nearest) noexcept
{
    using Arithmetic = Binary<T>;
    auto sign = first & Arithmetic::kSign;
    const auto firstMagnitude = first & ~Arithmetic::kSign;
    const auto secondMagnitude = second & ~Arithmetic::kSign;
    if (firstMagnitude == 0 || secondMagnitude == Arithmetic::kInfinity)
    {
        return first;
    }
    const auto numerator = Arithmetic::decode(firstMagnitude);
    const auto denominator = Arithmetic::decode(secondMagnitude);
    auto distance = numerator.exponent - denominator.exponent;
    if (distance < 0)
    {
        if (!nearest || distance < -1 || numerator.significand <= denominator.significand)
        {
            return first;
        }
        const auto residual = (denominator.significand << 1) - numerator.significand;
        return Arithmetic::round(sign ^ Arithmetic::kSign, numerator.exponent, residual << 3);
    }
    auto quotientOdd = (numerator.significand / denominator.significand) & 1;
    auto residual = numerator.significand % denominator.significand;
    while (distance != 0)
    {
        if (residual == 0)
        {
            quotientOdd = 0;
            break;
        }
        const auto chunk =
            std::min<std::uint32_t>(static_cast<std::uint32_t>(distance), 63 - Arithmetic::kFractionBits);
        const auto extended = residual << chunk;
        quotientOdd = (extended / denominator.significand) & 1;
        residual = extended % denominator.significand;
        distance -= static_cast<std::int32_t>(chunk);
    }
    if (nearest &&
        ((residual << 1) > denominator.significand || ((residual << 1) == denominator.significand && quotientOdd != 0)))
    {
        residual = denominator.significand - residual;
        sign ^= Arithmetic::kSign;
    }
    return Arithmetic::round(sign, denominator.exponent, residual << 3);
}

template <Float T>
[[nodiscard]] inline std::expected<Bits<T>, MathError> fused(Bits<T> first, Bits<T> second, Bits<T> third) noexcept
{
    using Arithmetic = Binary<T>;
    const auto firstMagnitude = first & ~Arithmetic::kSign;
    const auto secondMagnitude = second & ~Arithmetic::kSign;
    const auto thirdMagnitude = third & ~Arithmetic::kSign;
    const auto productSign = (first ^ second) & Arithmetic::kSign;
    const auto thirdSign = third & Arithmetic::kSign;
    if (isNan<T>(first) || isNan<T>(second) || isNan<T>(third))
    {
        return Arithmetic::kNan;
    }
    if (firstMagnitude == Arithmetic::kInfinity || secondMagnitude == Arithmetic::kInfinity)
    {
        if (firstMagnitude == 0 || secondMagnitude == 0 ||
            (thirdMagnitude == Arithmetic::kInfinity && productSign != thirdSign))
        {
            return std::unexpected(MathError::Domain);
        }
        return productSign | Arithmetic::kInfinity;
    }
    if (thirdMagnitude == Arithmetic::kInfinity)
    {
        return third;
    }
    if (firstMagnitude == 0 || secondMagnitude == 0)
    {
        return thirdMagnitude == 0 ? productSign & thirdSign : third;
    }
    // The standard operation has a single result-format rounding.
    return std::bit_cast<Bits<T>>(std::fma(std::bit_cast<T>(first), std::bit_cast<T>(second), std::bit_cast<T>(third)));
}

inline constexpr std::array<std::uint16_t, 24> kCubeRootSeeds{
    1045,
    1084,
    1121,
    1155,
    1188,
    1219,
    1248,
    1276,
    1316,
    1366,
    1412,
    1456,
    1497,
    1536,
    1573,
    1608,
    1658,
    1721,
    1779,
    1834,
    1886,
    1935,
    1982,
    2026,
};

template <Float T> [[nodiscard]] inline Bits<T> cubeRoot(Bits<T> value) noexcept
{
    using Arithmetic = Binary<T>;
    using Working = Binary<double>;
    const auto sign = value & Arithmetic::kSign;
    const auto magnitudeBits = value & ~Arithmetic::kSign;
    if (magnitudeBits == 0 || magnitudeBits == Arithmetic::kInfinity)
    {
        return value;
    }
    const auto decoded = Arithmetic::decode(magnitudeBits);
    auto exponent = decoded.exponent / 3;
    auto remainder = decoded.exponent % 3;
    if (remainder < 0)
    {
        remainder += 3;
        --exponent;
    }
    const auto fraction = (decoded.significand & Arithmetic::kFractionMask)
                          << (Working::kFractionBits - Arithmetic::kFractionBits);
    const auto normalized =
        (static_cast<std::uint64_t>(Working::kBias + remainder) << Working::kFractionBits) | fraction;
    const double input = std::bit_cast<double>(normalized);
    const auto cell = static_cast<std::size_t>((fraction >> (Working::kFractionBits - 3)) & 7);
    // Each dyadic seed is within 1/40 of the root throughout its entire interval.
    double root = static_cast<double>(kCubeRootSeeds[static_cast<std::size_t>(remainder) * 8 + cell]) * 0x1p-10;
    constexpr std::uint32_t kIterations = std::same_as<T, float> ? 3 : 4;
    for (std::uint32_t iteration = 0; iteration < kIterations; ++iteration)
    {
        const auto square = calculateBounded<FloatingOperation::Multiply>(root, root);
        const auto quotient = calculateBounded<FloatingOperation::Divide>(input, square);
        root = calculateBounded<FloatingOperation::Divide>(
            calculateBounded<FloatingOperation::Add>(calculateBounded<FloatingOperation::Add>(root, root), quotient),
            3.0);
    }
    if constexpr (!std::same_as<T, float>)
    {
        const auto square = calculateBounded<FloatingOperation::Multiply>(root, root);
        const auto squareError = std::fma(root, root, -square);
        const auto leadingError = std::fma(square, root, -input);
        const auto residual = calculateBounded<FloatingOperation::Add>(
            leadingError, calculateBounded<FloatingOperation::Multiply>(squareError, root));
        const auto derivative = calculateBounded<FloatingOperation::Multiply>(3.0, square);
        const auto correction = calculateBounded<FloatingOperation::Divide>(residual, derivative);
        root = calculateBounded<FloatingOperation::Subtract>(root, correction);
    }
    const auto corrected = std::bit_cast<std::uint64_t>(root);
    // A nonzero finite input has a normal cube root even at the minimum input exponent.
    const auto scaledExponent = static_cast<std::int32_t>(corrected >> Working::kFractionBits) + exponent;
    const auto scaled =
        (static_cast<std::uint64_t>(scaledExponent) << Working::kFractionBits) | (corrected & Working::kFractionMask);
    if constexpr (std::same_as<T, float>)
    {
        return std::bit_cast<std::uint32_t>(narrowFloating(std::bit_cast<double>(scaled))) | sign;
    }
    else
    {
        return scaled | sign;
    }
}

// The approximation kernels use explicitly rounded binary64 operations and a
// residual component in the runtime's canonical floating environment. They use
// the explicitly rounded standard fma primitive and do not depend on excess precision.
// Local accuracy tests are evidence, not a proof of the full-domain error bound.
struct Double
{
    double high = 0;
    double low = 0;
};

inline constexpr Double kLn2{0x1.62e42fefa39efp-1, 0x1.abc9e3b39803fp-56};
inline constexpr Double kLn10{0x1.26bb1bbb55516p+1, -0x1.f48ad494ea3e9p-53};
inline constexpr Double kPi{0x1.921fb54442d18p+1, 0x1.1a62633145c07p-53};
inline constexpr Double kHalfPi{0x1.921fb54442d18p+0, 0x1.1a62633145c07p-54};
inline constexpr Double kQuarterPi{0x1.921fb54442d18p-1, 0x1.1a62633145c07p-55};

// Binary106 expansions of exact rational Taylor coefficients. Offline
// generation rounded the rational to binary64, then rounded its exact residual.
inline constexpr std::array<Double, 29> kExponentialSeries{{
    {0x1.0000000000000p+0, 0x0.0p+0},
    {0x1.0000000000000p+0, 0x0.0p+0},
    {0x1.0000000000000p-1, 0x0.0p+0},
    {0x1.5555555555555p-3, 0x1.5555555555555p-57},
    {0x1.5555555555555p-5, 0x1.5555555555555p-59},
    {0x1.1111111111111p-7, 0x1.1111111111111p-63},
    {0x1.6c16c16c16c17p-10, -0x1.f49f49f49f49fp-65},
    {0x1.a01a01a01a01ap-13, 0x1.a01a01a01a01ap-73},
    {0x1.a01a01a01a01ap-16, 0x1.a01a01a01a01ap-76},
    {0x1.71de3a556c734p-19, -0x1.c154f8ddc6c00p-73},
    {0x1.27e4fb7789f5cp-22, 0x1.cbbc05b4fa99ap-76},
    {0x1.ae64567f544e4p-26, -0x1.c062e06d1f209p-80},
    {0x1.1eed8eff8d898p-29, -0x1.2aec959e14c06p-83},
    {0x1.6124613a86d09p-33, 0x1.f28e0cc748ebep-87},
    {0x1.93974a8c07c9dp-37, 0x1.05d6f8a2efd1fp-92},
    {0x1.ae7f3e733b81fp-41, 0x1.1d8656b0ee8cbp-97},
    {0x1.ae7f3e733b81fp-45, 0x1.1d8656b0ee8cbp-101},
    {0x1.952c77030ad4ap-49, 0x1.ac981465ddc6cp-103},
    {0x1.6827863b97d97p-53, 0x1.eec01221a8b0bp-107},
    {0x1.2f49b46814157p-57, 0x1.2650f61dbdcb4p-112},
    {0x1.e542ba4020225p-62, 0x1.ea72b4afe3c2fp-120},
    {0x1.71b8ef6dcf572p-66, -0x1.d043ae40c4647p-120},
    {0x1.0ce396db7f853p-70, -0x1.aebcdbd20331cp-124},
    {0x1.761b41316381ap-75, -0x1.3423c7d91404fp-130},
    {0x1.f2cf01972f578p-80, -0x1.9ada5fcc1ab14p-135},
    {0x1.3f3ccdd165fa9p-84, -0x1.58ddadf344487p-139},
    {0x1.88e85fc6a4e5ap-89, -0x1.71c37ebd16540p-143},
    {0x1.d1ab1c2dccea3p-94, 0x1.054d0c78aea14p-149},
    {0x1.0a18a2635085dp-98, 0x1.b9e2e28e1aa54p-153},
}};

inline constexpr std::array<Double, 25> kLogarithmSeries{{
    {0x1.0000000000000p+0, 0x0.0p+0},
    {0x1.5555555555555p-2, 0x1.5555555555555p-56},
    {0x1.999999999999ap-3, -0x1.999999999999ap-57},
    {0x1.2492492492492p-3, 0x1.2492492492492p-57},
    {0x1.c71c71c71c71cp-4, 0x1.c71c71c71c71cp-58},
    {0x1.745d1745d1746p-4, -0x1.745d1745d1746p-59},
    {0x1.3b13b13b13b14p-4, -0x1.3b13b13b13b14p-58},
    {0x1.1111111111111p-4, 0x1.1111111111111p-60},
    {0x1.e1e1e1e1e1e1ep-5, 0x1.e1e1e1e1e1e1ep-61},
    {0x1.af286bca1af28p-5, 0x1.af286bca1af28p-59},
    {0x1.8618618618618p-5, 0x1.8618618618618p-59},
    {0x1.642c8590b2164p-5, 0x1.642c8590b2164p-60},
    {0x1.47ae147ae147bp-5, -0x1.eb851eb851eb8p-61},
    {0x1.2f684bda12f68p-5, 0x1.2f684bda12f68p-59},
    {0x1.1a7b9611a7b96p-5, 0x1.1a7b9611a7b96p-61},
    {0x1.0842108421084p-5, 0x1.0842108421084p-60},
    {0x1.f07c1f07c1f08p-6, -0x1.f07c1f07c1f08p-61},
    {0x1.d41d41d41d41dp-6, 0x1.0750750750750p-60},
    {0x1.bacf914c1bad0p-6, -0x1.bacf914c1bad0p-60},
    {0x1.a41a41a41a41ap-6, 0x1.0690690690690p-60},
    {0x1.8f9c18f9c18fap-6, -0x1.f3831f3831f38p-61},
    {0x1.7d05f417d05f4p-6, 0x1.7d05f417d05f4p-62},
    {0x1.6c16c16c16c17p-6, -0x1.f49f49f49f49fp-61},
    {0x1.5c9882b931057p-6, 0x1.310572620ae4cp-61},
    {0x1.4e5e0a72f0539p-6, 0x1.e0a72f0539783p-60},
}};

inline constexpr std::array<Double, 54> kArctangentSeries{{
    {0x1.0000000000000p+0, 0x0.0p+0},
    {-0x1.5555555555555p-2, -0x1.5555555555555p-56},
    {0x1.999999999999ap-3, -0x1.999999999999ap-57},
    {-0x1.2492492492492p-3, -0x1.2492492492492p-57},
    {0x1.c71c71c71c71cp-4, 0x1.c71c71c71c71cp-58},
    {-0x1.745d1745d1746p-4, 0x1.745d1745d1746p-59},
    {0x1.3b13b13b13b14p-4, -0x1.3b13b13b13b14p-58},
    {-0x1.1111111111111p-4, -0x1.1111111111111p-60},
    {0x1.e1e1e1e1e1e1ep-5, 0x1.e1e1e1e1e1e1ep-61},
    {-0x1.af286bca1af28p-5, -0x1.af286bca1af28p-59},
    {0x1.8618618618618p-5, 0x1.8618618618618p-59},
    {-0x1.642c8590b2164p-5, -0x1.642c8590b2164p-60},
    {0x1.47ae147ae147bp-5, -0x1.eb851eb851eb8p-61},
    {-0x1.2f684bda12f68p-5, -0x1.2f684bda12f68p-59},
    {0x1.1a7b9611a7b96p-5, 0x1.1a7b9611a7b96p-61},
    {-0x1.0842108421084p-5, -0x1.0842108421084p-60},
    {0x1.f07c1f07c1f08p-6, -0x1.f07c1f07c1f08p-61},
    {-0x1.d41d41d41d41dp-6, -0x1.0750750750750p-60},
    {0x1.bacf914c1bad0p-6, -0x1.bacf914c1bad0p-60},
    {-0x1.a41a41a41a41ap-6, -0x1.0690690690690p-60},
    {0x1.8f9c18f9c18fap-6, -0x1.f3831f3831f38p-61},
    {-0x1.7d05f417d05f4p-6, -0x1.7d05f417d05f4p-62},
    {0x1.6c16c16c16c17p-6, -0x1.f49f49f49f49fp-61},
    {-0x1.5c9882b931057p-6, -0x1.310572620ae4cp-61},
    {0x1.4e5e0a72f0539p-6, 0x1.e0a72f0539783p-60},
    {-0x1.4141414141414p-6, -0x1.4141414141414p-62},
    {0x1.3521cfb2b78c1p-6, 0x1.a90e7d95bc60ap-61},
    {-0x1.29e4129e4129ep-6, -0x1.04a7904a7904ap-60},
    {0x1.1f7047dc11f70p-6, 0x1.1f7047dc11f70p-60},
    {-0x1.15b1e5f75270dp-6, -0x1.15b1e5f75270dp-64},
    {0x1.0c9714fbcda3bp-6, -0x1.f79b47582192ep-61},
    {-0x1.0410410410410p-6, -0x1.0410410410410p-60},
    {0x1.f81f81f81f820p-7, -0x1.f81f81f81f820p-61},
    {-0x1.e9131abf0b767p-7, -0x1.503d226357e17p-62},
    {0x1.dae6076b981dbp-7, -0x1.9f89467e251a0p-63},
    {-0x1.cd85689039b0bp-7, 0x1.76fc64f52edf9p-62},
    {0x1.c0e070381c0e0p-7, 0x1.c0e070381c0e0p-61},
    {-0x1.b4e81b4e81b4fp-7, 0x1.f92c5f92c5f93p-61},
    {0x1.a98ef606a63bep-7, -0x1.f959c427e5671p-61},
    {-0x1.9ec8e951033d9p-7, -0x1.d2a2067b23a54p-63},
    {0x1.948b0fcd6e9e0p-7, 0x1.948b0fcd6e9e0p-61},
    {-0x1.8acb90f6bf3aap-7, 0x1.721ed7e75346fp-61},
    {0x1.8181818181818p-7, 0x1.8181818181818p-63},
    {-0x1.78a4c8178a4c8p-7, -0x1.78a4c8178a4c8p-63},
    {0x1.702e05c0b8170p-7, 0x1.702e05c0b8170p-62},
    {-0x1.6816816816817p-7, 0x1.fa5fa5fa5fa60p-61},
    {0x1.6058160581606p-7, -0x1.fa7e9fa7e9fa8p-61},
    {-0x1.58ed2308158edp-7, -0x1.1840ac7691841p-62},
    {0x1.51d07eae2f815p-7, 0x1.d07eae2f8151dp-63},
    {-0x1.4afd6a052bf5bp-7, 0x1.fad40a57eb503p-61},
    {0x1.446f86562d9fbp-7, -0x1.1be1958b67ebcp-63},
    {-0x1.3e22cbce4a902p-7, -0x1.f1165e7254814p-61},
    {0x1.3813813813814p-7, -0x1.fb1fb1fb1fb20p-61},
    {-0x1.323e34a2b10bfp-7, -0x1.9b8396ba9de81p-61},
}};

inline constexpr std::array<Double, 21> kSineSeries{{
    {0x1.0000000000000p+0, 0x0.0p+0},
    {-0x1.5555555555555p-3, -0x1.5555555555555p-57},
    {0x1.1111111111111p-7, 0x1.1111111111111p-63},
    {-0x1.a01a01a01a01ap-13, -0x1.a01a01a01a01ap-73},
    {0x1.71de3a556c734p-19, -0x1.c154f8ddc6c00p-73},
    {-0x1.ae64567f544e4p-26, 0x1.c062e06d1f209p-80},
    {0x1.6124613a86d09p-33, 0x1.f28e0cc748ebep-87},
    {-0x1.ae7f3e733b81fp-41, -0x1.1d8656b0ee8cbp-97},
    {0x1.952c77030ad4ap-49, 0x1.ac981465ddc6cp-103},
    {-0x1.2f49b46814157p-57, -0x1.2650f61dbdcb4p-112},
    {0x1.71b8ef6dcf572p-66, -0x1.d043ae40c4647p-120},
    {-0x1.761b41316381ap-75, 0x1.3423c7d91404fp-130},
    {0x1.3f3ccdd165fa9p-84, -0x1.58ddadf344487p-139},
    {-0x1.d1ab1c2dccea3p-94, -0x1.054d0c78aea14p-149},
    {0x1.259f98b4358adp-103, 0x1.eaf8c39dd9bc5p-157},
    {-0x1.434d2e783f5bcp-113, -0x1.0b87b91be9affp-167},
    {0x1.3981254dd0d52p-123, -0x1.2b1f4c8015a2fp-177},
    {-0x1.0dc59c716d91fp-133, -0x1.419e3fad3f031p-188},
    {0x1.9ec8d1c94e85bp-144, -0x1.670e9d4784ec6p-201},
    {-0x1.1e99449a4bacep-154, 0x1.fefbb89514b3cp-210},
    {0x1.65e61c39d0241p-165, -0x1.c0ed181727269p-220},
}};

inline constexpr std::array<Double, 21> kCosineSeries{{
    {0x1.0000000000000p+0, 0x0.0p+0},
    {-0x1.0000000000000p-1, 0x0.0p+0},
    {0x1.5555555555555p-5, 0x1.5555555555555p-59},
    {-0x1.6c16c16c16c17p-10, 0x1.f49f49f49f49fp-65},
    {0x1.a01a01a01a01ap-16, 0x1.a01a01a01a01ap-76},
    {-0x1.27e4fb7789f5cp-22, -0x1.cbbc05b4fa99ap-76},
    {0x1.1eed8eff8d898p-29, -0x1.2aec959e14c06p-83},
    {-0x1.93974a8c07c9dp-37, -0x1.05d6f8a2efd1fp-92},
    {0x1.ae7f3e733b81fp-45, 0x1.1d8656b0ee8cbp-101},
    {-0x1.6827863b97d97p-53, -0x1.eec01221a8b0bp-107},
    {0x1.e542ba4020225p-62, 0x1.ea72b4afe3c2fp-120},
    {-0x1.0ce396db7f853p-70, 0x1.aebcdbd20331cp-124},
    {0x1.f2cf01972f578p-80, -0x1.9ada5fcc1ab14p-135},
    {-0x1.88e85fc6a4e5ap-89, 0x1.71c37ebd16540p-143},
    {0x1.0a18a2635085dp-98, 0x1.b9e2e28e1aa54p-153},
    {-0x1.3932c5047d60ep-108, -0x1.832b7b530a627p-162},
    {0x1.434d2e783f5bcp-118, 0x1.0b87b91be9affp-172},
    {-0x1.2710231c0fd7ap-128, -0x1.3f8a2b4af9d6bp-184},
    {0x1.df983290c2ca9p-139, 0x1.5835c6895393bp-194},
    {-0x1.5d4acb9c0c3abp-149, 0x1.6ec2c8f5b13b2p-205},
    {0x1.ca8ed42a12ae3p-160, 0x1.a07244abad2abp-224},
}};

[[nodiscard]] inline Double twoSum(double first, double second) noexcept
{
    const auto high = calculate<FloatingOperation::Add>(first, second);
    const auto representedSecond = calculate<FloatingOperation::Subtract>(high, first);
    const auto low = calculate<FloatingOperation::Add>(
        calculate<FloatingOperation::Subtract>(first, calculate<FloatingOperation::Subtract>(high, representedSecond)),
        calculate<FloatingOperation::Subtract>(second, representedSecond));
    return {high, low};
}

[[nodiscard]] inline Double quickSum(double first, double second) noexcept
{
    // The caller establishes |first| >= |second|.
    const auto high = calculate<FloatingOperation::Add>(first, second);
    const auto low =
        calculate<FloatingOperation::Subtract>(second, calculate<FloatingOperation::Subtract>(high, first));
    return {high, low};
}

[[nodiscard]] inline Double negate(Double value) noexcept
{
    return {std::bit_cast<double>(std::bit_cast<std::uint64_t>(value.high) ^ Binary<double>::kSign),
            std::bit_cast<double>(std::bit_cast<std::uint64_t>(value.low) ^ Binary<double>::kSign)};
}

[[nodiscard]] inline Double add(Double first, Double second) noexcept
{
    const auto primary = twoSum(first.high, second.high);
    if (first.low == 0 && second.low == 0)
    {
        return primary;
    }
    const auto residual = calculate<FloatingOperation::Add>(first.low, second.low);
    const auto low = calculate<FloatingOperation::Add>(primary.low, residual);
    return (std::bit_cast<std::uint64_t>(primary.high) & ~Binary<double>::kSign) >=
                   (std::bit_cast<std::uint64_t>(low) & ~Binary<double>::kSign)
               ? quickSum(primary.high, low)
               : twoSum(primary.high, low);
}

[[nodiscard]] inline Double subtract(Double first, Double second) noexcept
{
    return add(first, negate(second));
}

[[nodiscard]] inline double productResidual(double first, double second, double rounded) noexcept
{
    // Standard fma rounds the exact product residual once, including
    // subnormal results. Keep the prior exceptional helper path below.
    if ((std::bit_cast<std::uint64_t>(rounded) & ~Binary<double>::kSign) < Binary<double>::kInfinity)
    {
        return std::fma(first, second, -rounded);
    }
    using Arithmetic = Binary<double>;
    const auto a = std::bit_cast<std::uint64_t>(first);
    const auto b = std::bit_cast<std::uint64_t>(second);
    const auto h = std::bit_cast<std::uint64_t>(rounded);
    const auto firstExponent = static_cast<std::int32_t>((a & ~Arithmetic::kSign) >> 52) - Arithmetic::kBias;
    const auto secondExponent = static_cast<std::int32_t>((b & ~Arithmetic::kSign) >> 52) - Arithmetic::kBias;
    const auto productExponent = firstExponent + secondExponent;
    if (firstExponent >= -900 && firstExponent <= 900 && secondExponent >= -900 && secondExponent <= 900 &&
        productExponent >= -900 && productExponent <= 900)
    {
        // Dekker's exact split: the leading part has 26 significant bits.
        // The exponent bounds keep all split products away from overflow
        // and underflow, including their 104-bit product tails.
        constexpr auto kLowMask = (std::uint64_t{1} << 27) - 1;
        constexpr auto kHalf = std::uint64_t{1} << 26;
        const auto firstHigh = std::bit_cast<double>((a + kHalf) & ~kLowMask);
        const auto secondHigh = std::bit_cast<double>((b + kHalf) & ~kLowMask);
        const auto firstLow = calculateBounded<FloatingOperation::Subtract>(first, firstHigh);
        const auto secondLow = calculateBounded<FloatingOperation::Subtract>(second, secondHigh);
        auto residual = calculateBounded<FloatingOperation::Subtract>(
            calculateBounded<FloatingOperation::Multiply>(firstHigh, secondHigh), rounded);
        residual = calculateBounded<FloatingOperation::Add>(
            residual, calculateBounded<FloatingOperation::Multiply>(firstHigh, secondLow));
        residual = calculateBounded<FloatingOperation::Add>(
            residual, calculateBounded<FloatingOperation::Multiply>(firstLow, secondHigh));
        return calculateBounded<FloatingOperation::Add>(
            residual, calculateBounded<FloatingOperation::Multiply>(firstLow, secondLow));
    }
    if ((a & ~Arithmetic::kSign) == 0 || (b & ~Arithmetic::kSign) == 0)
    {
        return 0;
    }
    if ((h & ~Arithmetic::kSign) == 0)
    {
        return rounded;
    }
    const auto da = Arithmetic::decode(a & ~Arithmetic::kSign);
    const auto db = Arithmetic::decode(b & ~Arithmetic::kSign);
    const auto dh = Arithmetic::decode(h & ~Arithmetic::kSign);
    const auto product = detail::multiplySignificands(da.significand, db.significand);
    const Wide exact{product.low, product.high};
    const auto baseExponent = da.exponent + db.exponent - 2 * static_cast<std::int32_t>(Arithmetic::kFractionBits);
    const auto high = left(
        Wide{dh.significand, 0},
        static_cast<std::uint32_t>(dh.exponent - static_cast<std::int32_t>(Arithmetic::kFractionBits) - baseExponent));
    const bool negative = less(exact, high);
    const auto residual = negative ? subtract(high, exact) : subtract(exact, high);
    const auto size = width(residual);
    if (size == 0)
    {
        return 0;
    }
    constexpr std::uint32_t kWanted = Arithmetic::kFractionBits + 4;
    const auto significand =
        size > kWanted ? rightJam(residual, size - kWanted).low : left(residual, kWanted - size).low;
    const auto sign = (a ^ b ^ (negative ? Arithmetic::kSign : 0)) & Arithmetic::kSign;
    return std::bit_cast<double>(
        Arithmetic::round(sign, baseExponent + static_cast<std::int32_t>(size) - 1, significand));
}

[[nodiscard]] inline Double multiply(Double first, Double second) noexcept
{
    const auto high = calculate<FloatingOperation::Multiply>(first.high, second.high);
    const auto productError = productResidual(first.high, second.high, high);
    if (first.low == 0)
    {
        if (second.low == 0)
        {
            return {high, productError};
        }
        const auto low = calculate<FloatingOperation::Add>(
            productError, calculate<FloatingOperation::Multiply>(first.high, second.low));
        return quickSum(high, low);
    }
    if (second.low == 0)
    {
        const auto low = calculate<FloatingOperation::Add>(
            productError, calculate<FloatingOperation::Multiply>(first.low, second.high));
        return quickSum(high, low);
    }
    const auto cross =
        calculate<FloatingOperation::Add>(calculate<FloatingOperation::Multiply>(first.high, second.low),
                                          calculate<FloatingOperation::Multiply>(first.low, second.high));
    const auto low = calculate<FloatingOperation::Add>(
        productError,
        calculate<FloatingOperation::Add>(cross, calculate<FloatingOperation::Multiply>(first.low, second.low)));
    return quickSum(high, low);
}

[[nodiscard]] inline Double divide(Double first, Double second) noexcept
{
    const auto high = calculate<FloatingOperation::Divide>(first.high, second.high);
    const auto residual = subtract(first, multiply(second, Double{high, 0}));
    const auto low = calculate<FloatingOperation::Divide>(residual.high, second.high);
    return twoSum(high, low);
}

template <std::size_t Compensated = 4, std::size_t Terms = 0, std::size_t Size>
[[nodiscard]] inline Double polynomial(Double input, const std::array<Double, Size>& coefficients) noexcept
{
    // Only the tail uses ordinary Horner arithmetic. Its errors are damped
    // by the remaining reduced-argument powers; sensitive pow logarithms
    // retain four compensated steps instead of the direct-function budget.
    constexpr auto kTerms = Terms == 0 ? Size : Terms;
    static_assert(kTerms <= Size && kTerms > Compensated);
    double high = coefficients[kTerms - 1].high;
    for (std::size_t index = kTerms - 1; index > Compensated; --index)
    {
        high = calculateBounded<FloatingOperation::Add>(calculateBounded<FloatingOperation::Multiply>(high, input.high),
                                                        coefficients[index - 1].high);
    }
    Double result{high, 0};
    for (std::size_t index = Compensated; index != 0; --index)
    {
        result = add(multiply(result, input), coefficients[index - 1]);
    }
    return result;
}

template <Float T> [[nodiscard]] inline double widen(Bits<T> value) noexcept
{
    if constexpr (std::same_as<T, double>)
    {
        return std::bit_cast<double>(value);
    }
    else
    {
        const auto magnitudeBits = value & ~Binary<T>::kSign;
        const auto sign = (value & Binary<T>::kSign) != 0 ? Binary<double>::kSign : std::uint64_t{0};
        if (magnitudeBits == 0)
        {
            return std::bit_cast<double>(sign);
        }
        if (magnitudeBits >= Binary<T>::kInfinity)
        {
            return std::bit_cast<double>(
                sign | (magnitudeBits == Binary<T>::kInfinity ? Binary<double>::kInfinity : Binary<double>::kNan));
        }
        const auto decoded = Binary<T>::decode(magnitudeBits);
        return std::bit_cast<double>(Binary<double>::round(sign, decoded.exponent, decoded.significand << 32));
    }
}

template <Float T> [[nodiscard]] inline Bits<T> finishDouble(Double value, std::int32_t exponent = 0) noexcept
{
    using Source = Binary<double>;
    auto first = std::bit_cast<std::uint64_t>(value.high);
    auto second = std::bit_cast<std::uint64_t>(value.low);
    if ((first & ~Source::kSign) < (second & ~Source::kSign))
    {
        std::swap(first, second);
    }
    if ((first & ~Source::kSign) == 0)
    {
        return 0;
    }
    const auto larger = Source::decode(first & ~Source::kSign);
    auto significand = larger.significand << 3;
    if ((second & ~Source::kSign) != 0)
    {
        const auto smaller = Source::decode(second & ~Source::kSign);
        const auto aligned = detail::shiftRightJam(smaller.significand << 3,
                                                   static_cast<std::uint32_t>(larger.exponent - smaller.exponent));
        significand = ((first ^ second) & Source::kSign) != 0 ? significand - aligned : significand + aligned;
    }
    if (significand == 0)
    {
        return 0;
    }
    // Three guard bits suffice for the exact sum of two binary64 values.
    // Deep cancellation has an exponent gap of at most one, so alignment
    // discards no bits in that case. Normalize before narrowing to binary32.
    const auto size = static_cast<std::uint32_t>(std::bit_width(significand));
    exponent += larger.exponent + static_cast<std::int32_t>(size) - 56;
    constexpr auto kWanted = Binary<T>::kFractionBits + 4;
    significand = size > kWanted ? detail::shiftRightJam(significand, size - kWanted) : significand << (kWanted - size);
    const auto sign = (first & Source::kSign) != 0 ? Binary<T>::kSign : Bits<T>{0};
    return Binary<T>::round(sign, exponent, significand);
}

[[nodiscard]] inline Double logarithm(double value, bool precise = false) noexcept
{
    const auto decoded = Binary<double>::decode(std::bit_cast<std::uint64_t>(value));
    auto exponent = decoded.exponent;
    double normalized = std::bit_cast<double>(Binary<double>::round(0, 0, decoded.significand << 3));
    if (normalized > 0x1.6a09e667f3bcdp+0)
    {
        normalized = std::bit_cast<double>(Binary<double>::round(0, -1, decoded.significand << 3));
        ++exponent;
    }
    const auto ratio = divide(subtract(Double{normalized, 0}, Double{1, 0}), add(Double{normalized, 0}, Double{1, 0}));
    const auto squared = multiply(ratio, ratio);
    // |ratio| <= (sqrt(2)-1)/(sqrt(2)+1). Fourteen terms leave
    // < 6e-24 absolute truncation error, including the outer 2*ratio.
    const auto series =
        precise ? polynomial<4, 14>(squared, kLogarithmSeries) : polynomial<1, 14>(squared, kLogarithmSeries);
    const auto sum = multiply(ratio, series);
    return add(multiply(sum, Double{2, 0}), multiply(kLn2, Double{static_cast<double>(exponent), 0}));
}

[[nodiscard]] inline Double logarithmOnePlus(double value) noexcept
{
    const auto exactInput = twoSum(1.0, value);
    const auto base = logarithm(exactInput.high);
    const auto ratio = divide(Double{exactInput.low, 0}, Double{exactInput.high, 0});
    const auto squared = multiply(ratio, ratio);
    const auto correction =
        add(subtract(ratio, multiply(squared, Double{0.5, 0})), divide(multiply(squared, ratio), Double{3, 0}));
    return add(base, correction);
}

// New composed kernels retain the compensated tail where cancellation can
// expose more than the direct elementary function's rounded-result accuracy.
template <std::size_t Size>
[[nodiscard]] inline Double compensatedPolynomial(Double input, const std::array<Double, Size>& coefficients) noexcept
{
    auto result = coefficients.back();
    for (std::size_t index = Size - 1; index != 0; --index)
    {
        result = add(multiply(result, input), coefficients[index - 1]);
    }
    return result;
}

[[nodiscard]] inline Double composedLogarithm(Double value) noexcept
{
    const auto decoded = Binary<double>::decode(std::bit_cast<std::uint64_t>(value.high));
    auto exponent = decoded.exponent;
    auto normalized = std::bit_cast<double>(Binary<double>::round(0, 0, decoded.significand << 3));
    if (normalized > 0x1.6a09e667f3bcdp+0)
    {
        normalized = std::bit_cast<double>(Binary<double>::round(0, -1, decoded.significand << 3));
        ++exponent;
    }
    const auto ratio = divide(subtract(Double{normalized, 0}, {1, 0}), add(Double{normalized, 0}, {1, 0}));
    const auto squared = multiply(ratio, ratio);
    auto result = add(multiply(multiply(ratio, compensatedPolynomial(squared, kLogarithmSeries)), {2, 0}),
                      multiply(kLn2, {static_cast<double>(exponent), 0}));
    if (value.low != 0)
    {
        const auto tail = divide({value.low, 0}, {value.high, 0});
        result = add(result, subtract(tail, multiply(multiply(tail, tail), {0.5, 0})));
    }
    return result;
}

[[nodiscard]] inline Double composedSquareRoot(Double value) noexcept
{
    const auto root = std::bit_cast<double>(squareRoot<double>(std::bit_cast<std::uint64_t>(value.high)));
    const auto residual = subtract(value, multiply({root, 0}, {root, 0}));
    return add(Double{root, 0}, divide(residual, {calculate<FloatingOperation::Add>(root, root), 0}));
}

struct Exponential
{
    Double significand;
    std::int32_t exponent;
};

[[nodiscard]] inline Exponential exponential(Double value, bool subtractOne = false) noexcept
{
    const auto approximate = calculate<FloatingOperation::Divide>(value.high, kLn2.high);
    const auto exponent =
        static_cast<std::int32_t>(calculate<FloatingOperation::Add>(approximate, approximate < 0 ? -0.5 : 0.5));
    const auto reduced = subtract(value, multiply(kLn2, Double{static_cast<double>(exponent), 0}));
    // For expm1 near the first positive scaling bin, subtracting one can
    // amplify the ordinary-tail error. One additional compensated step
    // keeps the composed bound below the public four-ulp limit.
    return {subtractOne && exponent == 1 ? polynomial<2, 18>(reduced, kExponentialSeries)
                                         : polynomial<1, 18>(reduced, kExponentialSeries),
            exponent};
}

[[nodiscard]] inline Exponential composedExponential(Double value) noexcept
{
    const auto approximate = calculate<FloatingOperation::Divide>(value.high, kLn2.high);
    const auto exponent =
        static_cast<std::int32_t>(calculate<FloatingOperation::Add>(approximate, approximate < 0 ? -0.5 : 0.5));
    const auto reduced = subtract(value, multiply(kLn2, {static_cast<double>(exponent), 0}));
    // Six compensated leading stages suppress the reduced polynomial tail's
    // rounding without paying for 29 double-double stages on every call.
    return {polynomial<6, 24>(reduced, kExponentialSeries), exponent};
}

[[nodiscard]] inline Double composedExpm1(double input) noexcept
{
    if (input < 0.5)
    {
        auto result = kExponentialSeries.back();
        for (std::size_t index = kExponentialSeries.size() - 1; index > 1; --index)
        {
            result = add(multiply(result, {input, 0}), kExponentialSeries[index - 1]);
        }
        return multiply(result, {input, 0});
    }
    const auto exponential = composedExponential({input, 0});
    const auto high =
        std::bit_cast<double>(finishDouble<double>({exponential.significand.high, 0}, exponential.exponent));
    const auto low =
        std::bit_cast<double>(finishDouble<double>({exponential.significand.low, 0}, exponential.exponent));
    return subtract(Double{high, low}, {1, 0});
}

template <Float T> [[nodiscard]] inline Bits<T> exponentialResult(Double input, bool subtractOne = false) noexcept
{
    if (input.high > 750)
    {
        return Binary<T>::kInfinity;
    }
    if (input.high < -750)
    {
        return subtractOne ? std::bit_cast<Bits<T>>(T{-1}) : Bits<T>{0};
    }
    const auto result = exponential(input, subtractOne);
    if (!subtractOne)
    {
        return finishDouble<T>(result.significand, result.exponent);
    }
    ExactSum<double> sum;
    sum.addValue(std::bit_cast<std::uint64_t>(result.significand.high), result.exponent);
    sum.addValue(std::bit_cast<std::uint64_t>(result.significand.low), result.exponent);
    if (subtractOne)
    {
        sum.addValue(std::bit_cast<std::uint64_t>(double{-1.0}));
    }
    return sum.template finish<T>();
}

// Checked-in binary106 source assets, generated offline at 110 decimal digits.
// Gamma coefficients are zeta(n)/n and Bernoulli(2n)/(2n(2n-1)); scaled-erfc
// tables approximate exp(x*x)*erfc(x) on the five explicit intervals below.
// No generator, Python package or nonstandard math API is needed by the product.
inline constexpr Double kTwoOverRootPi{0x1.20dd750429b6dp+0, 0x1.1ae3a914fed80p-56};
inline constexpr Double kHalfLogTwoPi{0x1.d67f1c864beb5p-1, -0x1.65b5a1b7ff5dfp-55};
inline constexpr Double kLogPi{0x1.250d048e7a1bdp+0, 0x1.7abf2ad8d5088p-57};

inline constexpr std::array<Double, 104> kLogGammaTaylor{{
    {-0x1.2788cfc6fb619p-1, 0x1.6cb90701fbfabp-58},
    {0x1.a51a6625307d3p-1, 0x1.1873d8912200cp-56},
    {-0x1.9a4d55beab2d7p-2, 0x1.4c26d1b465993p-59},
    {0x1.151322ac7d848p-2, 0x1.b5f91211196e5p-57},
    {-0x1.a8b9c17aa6149p-3, -0x1.2e826a4fdae1ap-58},
    {0x1.5b40cb100c306p-3, 0x1.4a79940f15696p-59},
    {-0x1.2703a1dcea3aep-3, -0x1.6307fd0794ac4p-57},
    {0x1.010b36af86397p-3, -0x1.741a635b224a6p-59},
    {-0x1.c806706d57db4p-4, -0x1.56aa806fdd3eep-58},
    {0x1.9a01e385d5f8fp-4, 0x1.813418f3768cdp-59},
    {-0x1.748c33114c6d6p-4, -0x1.ea57624080720p-61},
    {0x1.556ad63243bc4p-4, 0x1.5de8580fae81dp-62},
    {-0x1.3b1d971fc5985p-4, 0x1.e58607e493dfdp-59},
    {0x1.2496df8320c5fp-4, 0x1.cf4b4ae040be8p-58},
    {-0x1.11133476e7fe0p-4, -0x1.dc9a4ff396ee3p-59},
    {0x1.00010064cdeb2p-4, 0x1.7879d0156affep-59},
    {-0x1.e1e2d311e8abdp-5, 0x1.8d2a110ce956bp-59},
    {0x1.c71ce3a20b419p-5, -0x1.be9617d035b06p-59},
    {-0x1.af28a1b5688a0p-5, -0x1.74741e885fefbp-59},
    {0x1.9999b3352d5bap-5, 0x1.4951b4c6be56dp-62},
    {-0x1.86186db77bfbfp-5, -0x1.6dedef1f58778p-59},
    {0x1.745d1d1778df9p-5, 0x1.02b8fe0a898e7p-61},
    {-0x1.642c88591b66dp-5, 0x1.1074551cafc60p-59},
    {0x1.555556aaafdcdp-5, 0x1.54a05fce04ef6p-59},
    {-0x1.47ae151eb9fb7p-5, -0x1.d038d4d4653c2p-59},
    {0x1.3b13b189d925ep-5, 0x1.f4ad5a89f860cp-59},
    {-0x1.2f684c00002bcp-5, -0x1.055a3ba5e6a12p-59},
    {0x1.24924936db7bcp-5, 0x1.f2631c34f2cbcp-59},
    {-0x1.1a7b961a7b9aap-5, 0x1.e116d2f11b9bcp-59},
    {0x1.111111155556dp-5, -0x1.527ce242d7c8fp-59},
    {-0x1.08421086318cep-5, 0x1.1db4d8fcae8c6p-59},
    {0x1.0000000100002p-5, 0x1.b8fd913d3546ap-59},
    {-0x1.f07c1f08ba2eap-6, -0x1.31bb2e9036633p-60},
    {0x1.e1e1e1e25a5a6p-6, 0x1.3e46eaa03f9ccp-61},
    {-0x1.d41d41d457c58p-6, 0x1.0600661f0f0e3p-62},
    {0x1.c71c71c738e39p-6, -0x1.d93a55599cf57p-63},
    {-0x1.bacf914c29837p-6, -0x1.797fe7c73f29ap-60},
    {0x1.af286bca21af3p-6, -0x1.df4d835f028bdp-60},
    {-0x1.a41a41a41d89ep-6, 0x1.d6bf77cbc25c7p-60},
    {0x1.999999999b333p-6, 0x1.9ad0584412591p-61},
    {-0x1.8f9c18f9c2577p-6, 0x1.766fd061292d7p-60},
    {0x1.8618618618c31p-6, -0x1.e77d97e1c5a45p-61},
    {-0x1.7d05f417d08eep-6, -0x1.1dcf2bd1488c1p-61},
    {0x1.745d1745d18bap-6, 0x1.7460941753bf5p-61},
    {-0x1.6c16c16c16ccdp-6, 0x1.9998769b89af0p-61},
    {0x1.642c8590b21bdp-6, 0x1.bd3805d865a75p-61},
    {-0x1.5c9882b931083p-6, 0x1.1b3bdabc05a8dp-60},
    {0x1.555555555556bp-6, -0x1.555550480911cp-60},
    {-0x1.4e5e0a72f0544p-6, 0x1.4e5e03d9bbd88p-62},
    {0x1.47ae147ae1480p-6, 0x1.13e7474dcd9a5p-85},
    {-0x1.4141414141417p-6, 0x1.a5a5a57890971p-60},
    {0x1.3b13b13b13b15p-6, -0x1.3b13b1001f8aep-62},
    {-0x1.3521cfb2b78c2p-6, 0x1.826a4395c1891p-61},
    {0x1.2f684bda12f69p-6, -0x1.a12f684a465ffp-60},
    {-0x1.29e4129e4129ep-6, -0x1.9999999a1db84p-60},
    {0x1.2492492492492p-6, 0x1.6db6db6de21c5p-60},
    {-0x1.1f7047dc11f70p-6, -0x1.435e50d7a2602p-60},
    {0x1.1a7b9611a7b96p-6, 0x1.611a7b9624375p-62},
    {-0x1.15b1e5f75270dp-6, -0x1.a08ad8f313fd5p-64},
    {0x1.1111111111111p-6, 0x1.2222222224208p-62},
    {-0x1.0c9714fbcda3bp-6, 0x1.f368eb043208bp-61},
    {0x1.0842108421084p-6, 0x1.0a5294a52965cp-61},
    {-0x1.0410410410410p-6, -0x1.04924924924dap-60},
    {0x1.0000000000000p-6, 0x1.0000000005e83p-70},
    {-0x1.f81f81f81f820p-7, 0x1.f7e07e07e07d1p-61},
    {0x1.f07c1f07c1f08p-7, -0x1.f03e0f83e0f7ap-62},
    {-0x1.e9131abf0b767p-7, -0x1.505bb39503d26p-62},
    {0x1.e1e1e1e1e1e1ep-7, 0x1.e200000000002p-63},
    {-0x1.dae6076b981dbp-7, 0x1.9f7a6f4de9bd3p-63},
    {0x1.d41d41d41d41dp-7, 0x1.0752492492492p-61},
    {-0x1.cd85689039b0bp-7, 0x1.76fa976fc64f5p-62},
    {0x1.c71c71c71c71cp-7, 0x1.c71ce38e38e39p-61},
    {-0x1.c0e070381c0e0p-7, -0x1.c0e0a8542a151p-61},
    {0x1.bacf914c1bad0p-7, -0x1.bacf759f22983p-61},
    {-0x1.b4e81b4e81b4fp-7, 0x1.f92c51eb851ecp-61},
    {0x1.af286bca1af28p-7, 0x1.af287286bca1bp-61},
    {-0x1.a98ef606a63bep-7, 0x1.f959c0d4c77b0p-61},
    {0x1.a41a41a41a41ap-7, 0x1.06906aaaaaaabp-61},
    {-0x1.9ec8e951033d9p-7, -0x1.d2a209b8b577ep-63},
    {0x1.999999999999ap-7, -0x1.9999993333333p-61},
    {-0x1.948b0fcd6e9e0p-7, -0x1.948b100000000p-61},
    {0x1.8f9c18f9c18fap-7, -0x1.f3831f063e706p-62},
    {-0x1.8acb90f6bf3aap-7, 0x1.721ed7dafcea7p-61},
    {0x1.8618618618618p-7, 0x1.8618618c30c31p-61},
    {-0x1.8181818181818p-7, -0x1.8181818d8d8d9p-63},
    {0x1.7d05f417d05f4p-7, 0x1.7d05f41dc4771p-63},
    {-0x1.78a4c8178a4c8p-7, -0x1.78a4c81a7b961p-63},
    {0x1.745d1745d1746p-7, -0x1.745d17451745dp-62},
    {-0x1.702e05c0b8170p-7, -0x1.702e05c114228p-62},
    {0x1.6c16c16c16c17p-7, -0x1.f49f49f471c72p-62},
    {-0x1.6816816816817p-7, 0x1.fa5fa5fa54654p-61},
    {0x1.642c8590b2164p-7, 0x1.642c8590bd37ap-62},
    {-0x1.6058160581606p-7, 0x1.fa7e9fa7e739dp-61},
    {0x1.5c9882b931057p-7, 0x1.310572620d9dfp-62},
    {-0x1.58ed2308158edp-7, -0x1.1840ac7692dcfp-62},
    {0x1.5555555555555p-7, 0x1.5555555555aabp-61},
    {-0x1.51d07eae2f815p-7, -0x1.d07eae2f81facp-63},
    {0x1.4e5e0a72f0539p-7, 0x1.e0a72f05398d1p-61},
    {-0x1.4afd6a052bf5bp-7, 0x1.fad40a57eb45dp-61},
    {0x1.47ae147ae147bp-7, -0x1.eb851eb851d71p-63},
    {-0x1.446f86562d9fbp-7, 0x1.1be1958b67e19p-63},
    {0x1.4141414141414p-7, 0x1.4141414141464p-63},
    {-0x1.3e22cbce4a902p-7, -0x1.f1165e725481ep-61},
    {0x1.3b13b13b13b14p-7, -0x1.3b13b13b13b0fp-61},
}};

inline constexpr std::array<Double, 18> kLogGammaStirling{{
    {0x1.5555555555555p-4, 0x1.5555555555555p-58},
    {-0x1.6c16c16c16c17p-9, 0x1.f49f49f49f49fp-64},
    {0x1.a01a01a01a01ap-11, 0x1.a01a01a01a01ap-71},
    {-0x1.3813813813814p-11, 0x1.fb1fb1fb1fb20p-65},
    {0x1.b951e2b18ff23p-11, 0x1.5c3a9ce01b952p-65},
    {-0x1.f6ab0d9993c7dp-10, 0x1.f82553c999b0ep-64},
    {0x1.a41a41a41a41ap-8, 0x1.0690690690690p-62},
    {-0x1.e4286cb0f5398p-6, 0x1.1efcdab896745p-61},
    {0x1.6fe96381e0680p-3, -0x1.79e2405a71f88p-61},
    {-0x1.6476701181f3ap+0, 0x1.24246319da678p-56},
    {0x1.ace44322ce006p+3, -0x1.62c2b1bbcdd32p-51},
    {-0x1.39b2525cccc1bp+7, 0x1.52604768a30fcp-47},
    {0x1.12234e81b4e82p+11, -0x1.2c5f92c5f92c6p-43},
    {-0x1.1a198ae1c4ab8p+15, 0x1.4c012227b696ep-41},
    {0x1.51a2089a6e11ap+19, 0x1.c219ee4fdc447p-36},
    {-0x1.d1089b142d357p+23, -0x1.e2030b4d5de20p-31},
    {0x1.6d29a0f6433b8p+28, -0x1.9dbcc48676f31p-26},
    {-0x1.445119d9e466fp+33, 0x1.5159fdb2a3b69p-22},
}};

inline constexpr std::array<Double, 42> kErfcScaled0{{
    {0x1.b5d8780f956b2p-2, 0x1.825447f231a67p-58},
    {-0x1.17c4e3f17c050p-3, -0x1.66e6146f98132p-59},
    {0x1.3c27283c32cc4p-5, 0x1.b6e3382999356p-64},
    {-0x1.44837f8906fd0p-7, -0x1.b9f52be6a8aa5p-62},
    {0x1.33cad0ef5e9b8p-9, -0x1.8318c4e17583bp-64},
    {-0x1.10fcf1b559187p-11, 0x1.a7fb054ec1d90p-67},
    {0x1.c8cb958c857e1p-14, -0x1.0bc025e835e46p-71},
    {-0x1.6af2654e3638fp-16, -0x1.af6a487e05965p-71},
    {0x1.135262e56a619p-18, 0x1.72ad692377ddep-72},
    {-0x1.9082234d572afp-21, -0x1.4f88a9848a2b7p-76},
    {0x1.184fc35020f16p-23, -0x1.2539134828a5cp-77},
    {-0x1.7ab1d3d921035p-26, 0x1.84b7a79070445p-81},
    {0x1.ef08d0ef972c1p-29, 0x1.73a5046fb93d4p-83},
    {-0x1.39c475add2bb7p-31, 0x1.12cb2d6791a18p-85},
    {0x1.82753dd30fc75p-34, -0x1.ba3d058e82b73p-88},
    {-0x1.cf4273acec58cp-37, 0x1.353288ab62066p-93},
    {0x1.0ea4a0e7d4b12p-39, -0x1.a6e9dcd2d9fb1p-93},
    {-0x1.34a5c6cc3e1e5p-42, 0x1.5dd242d4c5476p-97},
    {0x1.57f7705dd049dp-45, 0x1.e95760b7b90d4p-101},
    {-0x1.76ffdc2303724p-48, -0x1.2ca3c6b16f5dfp-102},
    {0x1.9058c221b2486p-51, 0x1.e54dcc12ea12dp-105},
    {-0x1.a2ea2a1022dbbp-54, 0x1.0f58f8605604bp-110},
    {0x1.adfd682b2530bp-57, 0x1.bdd43a7684966p-112},
    {-0x1.b146b21db4422p-60, 0x1.e61c0d9d7972dp-114},
    {0x1.ace4fa2fa02b5p-63, -0x1.bd80947b79606p-117},
    {-0x1.a158e5d957517p-66, 0x1.fc840a30397e4p-120},
    {0x1.8f749e6de52a9p-69, 0x1.1006a71ec004ep-123},
    {-0x1.7846ce82365d3p-72, 0x1.9994b9c7b803ep-127},
    {0x1.5d03557d06773p-75, 0x1.311209f296facp-129},
    {-0x1.3eec1bbcb4edap-78, 0x1.acea056033ef0p-136},
    {0x1.1f3c0f81b4a12p-81, -0x1.f600f41b80536p-136},
    {-0x1.fe2b8c100df44p-85, 0x1.0f9c35acc84a1p-140},
    {0x1.beed3df8d130ap-88, -0x1.e024d1e3b7624p-143},
    {-0x1.825d54004b39dp-91, 0x1.2c3f7b2026885p-146},
    {0x1.49b9f154edd4ap-94, 0x1.16740eb03792cp-151},
    {-0x1.15e15c350050ep-97, -0x1.2e1bf8fd318a6p-151},
    {0x1.cec1a0b4511aap-101, -0x1.0713ac7faab16p-158},
    {-0x1.7cae013fe7662p-104, 0x1.550e5a5130babp-159},
    {0x1.33df65ce5e0b6p-107, -0x1.335ba2e7d41bap-166},
    {-0x1.ef244b8725724p-111, 0x1.ff05a23798192p-165},
    {0x1.b585902335978p-114, -0x1.35aef7149ea57p-168},
    {-0x1.5766fc58d192bp-117, -0x1.5491688756a21p-172},
}};

inline constexpr std::array<Double, 42> kErfcScaled1{{
    {0x1.d94446d627932p-3, -0x1.a8198a8216449p-58},
    {-0x1.0fd49e0c6970dp-4, 0x1.17fed149f850ap-58},
    {0x1.26d813efea5cap-6, 0x1.4f7d1a1d340c2p-61},
    {-0x1.302f5a92da03fp-8, 0x1.82d2627d86ff1p-62},
    {0x1.2c2c8807fed3ap-10, 0x1.8c5f87295cb80p-64},
    {-0x1.1c98a394ad9f7p-12, 0x1.4aa0ace4e1c1ep-72},
    {0x1.042e280975d43p-14, 0x1.b0be3b902217ep-68},
    {-0x1.cc15d36a6d4a9p-17, -0x1.ddaaac0d52d9dp-74},
    {0x1.8a6adf66f9cd2p-19, 0x1.da582ef727c74p-75},
    {-0x1.488b57ba63e17p-21, 0x1.d3b334cad19c5p-78},
    {0x1.0a6aa87dbacdbp-23, 0x1.e25bd8e2e3486p-78},
    {-0x1.a54ddea1c22ebp-26, -0x1.272ed7b8c68e8p-81},
    {0x1.45485f0335f49p-28, 0x1.5afed7fa26252p-83},
    {-0x1.eb19f1f45ae7dp-31, -0x1.82fcc97b27d63p-88},
    {0x1.6ae11425c55e8p-33, 0x1.1efb826df7439p-88},
    {-0x1.06baf69cd50dfp-35, 0x1.13e4dd87b5cc3p-89},
    {0x1.751eed2c548d2p-38, 0x1.d46dc6a9feea9p-92},
    {-0x1.04117b1252da9p-40, -0x1.e22ef0a2a2a93p-100},
    {0x1.6423a1bd2cd27p-43, 0x1.9d2d059d7b215p-97},
    {-0x1.df6dec89738a7p-46, 0x1.d84bdc4ec92b9p-101},
    {0x1.3d6f89de22b0ap-48, -0x1.9783dd819838cp-102},
    {-0x1.9dbf51f29977fp-51, -0x1.730b998274273p-105},
    {0x1.098cc0c52c0b7p-53, 0x1.ea7f52907a67ap-107},
    {-0x1.4fdf44ed4d335p-56, 0x1.991e40defe064p-110},
    {0x1.a2cb14c48d704p-59, -0x1.4e23c8939b0d5p-114},
    {-0x1.0181ec852d315p-61, 0x1.2214b17acb041p-115},
    {0x1.3874bad495b7dp-64, 0x1.315a3fba15651p-122},
    {-0x1.763b113926086p-67, -0x1.ddfed99071aeap-121},
    {0x1.ba97c6aeca77ep-70, 0x1.6c26fa57afa1bp-124},
    {-0x1.028715979da7ap-72, 0x1.44a866d73ed1dp-127},
    {0x1.2a6fc0eda6c3bp-75, -0x1.ab610ea04d915p-130},
    {-0x1.5485d39465d9dp-78, 0x1.f7559c50e30fbp-132},
    {0x1.802aa11a91a9dp-81, 0x1.632dd589ad916p-137},
    {-0x1.aca432824946fp-84, 0x1.671a1ac397cb4p-138},
    {0x1.d91ef6edd71ecp-87, 0x1.65aa124d5e7c5p-142},
    {-0x1.026259ceb0d92p-89, 0x1.3f4ce6f700710p-143},
    {0x1.17963f00b5a84p-92, -0x1.4829eec19f1ccp-146},
    {-0x1.2b381b0a45cd3p-95, 0x1.9b66c804e1fc9p-151},
    {0x1.37ba052f2718ep-98, 0x1.c9b54e0c82746p-152},
    {-0x1.47698b6aa1d48p-101, -0x1.17aa5c1207427p-159},
    {0x1.9b31a14a54392p-104, -0x1.604b56e58f8f4p-160},
    {-0x1.a65a218d7dea4p-107, -0x1.898bda3b84576p-163},
}};

inline constexpr std::array<Double, 42> kErfcScaled2{{
    {0x1.f5b2a049cf4c6p-4, -0x1.fc4bbbfb1695ap-58},
    {-0x1.3faf08fef539fp-5, 0x1.21573f88ac191p-59},
    {0x1.8f19524cb6426p-7, -0x1.391f843d6fdfap-61},
    {-0x1.e8a10e822cc3bp-9, 0x1.1bf6a87e44a0fp-63},
    {0x1.25a4c2c3ba2c7p-10, -0x1.0ab569a93f3a0p-65},
    {-0x1.5ac76434346ddp-12, 0x1.8f82b5c7ff0e2p-66},
    {0x1.92b69b56e2391p-14, -0x1.a540af7c3db27p-71},
    {-0x1.cc390f3193436p-16, 0x1.805f923524989p-71},
    {0x1.02f527bfa8fd7p-17, -0x1.64531bf87d34dp-71},
    {-0x1.1f254e48571cfp-19, -0x1.59338381cd9f2p-73},
    {0x1.39e87776ea510p-21, 0x1.18c69f4730c7ap-75},
    {-0x1.527efbc0478cfp-23, 0x1.49099b888ae5ep-77},
    {0x1.68375fe83bec0p-25, -0x1.a2a990cefd599p-79},
    {-0x1.7a76d03ce2249p-27, -0x1.3224b3981171fp-82},
    {0x1.88c037bf82c2dp-29, -0x1.c15051d745d0ep-85},
    {-0x1.92b9853f99f24p-31, 0x1.886ca502ce597p-87},
    {0x1.982ed92724db1p-33, 0x1.bbaa038633ea0p-91},
    {-0x1.9913829107e0cp-35, -0x1.59df8a862e691p-90},
    {0x1.9580dce97bc90p-37, 0x1.8442fafebd072p-95},
    {-0x1.8db3450744c42p-39, 0x1.99c55632ba782p-93},
    {0x1.82057a81b763ap-41, -0x1.3ee985084ec18p-100},
    {-0x1.72ead63914f7dp-43, -0x1.78f55d5a34670p-103},
    {0x1.60e8c8edd3fc0p-45, 0x1.aa1f40f66d56dp-100},
    {-0x1.4c9014c6f643fp-47, 0x1.bf1cee32cf3c9p-101},
    {0x1.36762c0b67174p-49, -0x1.1553d90b9dd66p-103},
    {-0x1.1f2f0feb943afp-51, -0x1.3687817f0cb45p-107},
    {0x1.0747f6430c17cp-53, -0x1.7cd4983337e26p-110},
    {-0x1.de85d030d2edbp-56, -0x1.e788cab2d035dp-110},
    {0x1.af26e951bb1fap-58, 0x1.a4b0fcda0fbdfp-112},
    {-0x1.8138d253fcdb5p-60, 0x1.b497f8bbbecdbp-117},
    {0x1.555cebc179efdp-62, 0x1.f7b3225066d32p-116},
    {-0x1.2c122e74a6bb0p-64, 0x1.72fab9728ee28p-118},
    {0x1.05ba959f1f2c8p-66, 0x1.39decba8a8a4ep-120},
    {-0x1.c4fce8fa921c9p-69, 0x1.3c8c0dbafdb52p-123},
    {0x1.845f0d7a9e7e6p-71, -0x1.325a4c41607a1p-126},
    {-0x1.4b17f22a0fdefp-73, -0x1.232f62fb596b4p-128},
    {0x1.1d52ede507d9ep-75, 0x1.4407d4150fca5p-131},
    {-0x1.df129f0deda4ep-78, -0x1.d90d103a4339fp-135},
    {0x1.58ca4cc01b408p-80, 0x1.7fc52186eec13p-134},
    {-0x1.1ed9caf41b3aep-82, -0x1.ce337e8e17a5fp-137},
    {0x1.a01dfc368ea90p-84, -0x1.f6b6cff7645c1p-138},
    {-0x1.5220bdeb0ee10p-86, 0x1.8060c55f47364p-141},
}};

inline constexpr std::array<Double, 42> kErfcScaled3{{
    {0x1.fe6cc4a0f9538p-5, 0x1.c95be62ca9a6dp-59},
    {-0x1.5034cf3619dfdp-6, -0x1.7ea99183622a7p-64},
    {0x1.b84fe27335122p-8, -0x1.751fd9a71fbbfp-62},
    {-0x1.1eab01f1636b6p-9, -0x1.e8eea0153829bp-64},
    {0x1.73296f487de4ap-11, -0x1.34afb7a8ee419p-70},
    {-0x1.dde275478661ep-13, -0x1.43f1a7e49345ep-68},
    {0x1.31f62fc45a8d1p-14, -0x1.2c0ac3e78e6bdp-70},
    {-0x1.85aa86147493ep-16, 0x1.f16516e2d9eecp-70},
    {0x1.eda29374703e4p-18, 0x1.e948e78348ed8p-72},
    {-0x1.370977d206522p-19, -0x1.fa486802f1a01p-73},
    {0x1.85f22f3a94924p-21, 0x1.9b893408e3ea3p-76},
    {-0x1.e664449f6ea35p-23, 0x1.7a111a52e5504p-77},
    {0x1.2dd3cd24131d9p-24, -0x1.f327cd767ad56p-79},
    {-0x1.74bee2b602122p-26, -0x1.87252b8631b0fp-81},
    {0x1.ca163fedfb90fp-28, 0x1.64df8fbdcc8cbp-83},
    {-0x1.1821e75500990p-29, 0x1.a0e85be2615c0p-84},
    {0x1.54fe8c6250118p-31, 0x1.62257eb4d7514p-85},
    {-0x1.9d23a2a0c6090p-33, 0x1.4df5df5c26ab9p-87},
    {0x1.f23d269bb57dcp-35, -0x1.c5e469d270646p-91},
    {-0x1.2b10ccaba6e5bp-36, -0x1.1dea10f329657p-90},
    {0x1.65694056d7507p-38, 0x1.bd1ef60c914e8p-93},
    {-0x1.a93e1802347a3p-40, -0x1.ed92353c1bf62p-94},
    {0x1.f7ba5e77db80fp-42, -0x1.897987611a438p-97},
    {-0x1.290e815306c01p-43, -0x1.3b48e404dd1b5p-97},
    {0x1.5cdbac2fe2e3fp-45, 0x1.327ee6815f62ep-100},
    {-0x1.97f57f1150b21p-47, -0x1.84a124af8f9fep-103},
    {0x1.db137c74705bdp-49, 0x1.01ba04ecdce16p-105},
    {-0x1.1379610750560p-50, 0x1.65bd25e59a605p-104},
    {0x1.3e2b4968ce3bfp-52, 0x1.35221c4f850b0p-106},
    {-0x1.6dfccedaa1fdap-54, -0x1.95dfcba29b4f1p-108},
    {0x1.a33144a327e12p-56, 0x1.531dc19d0c9a1p-111},
    {-0x1.de5f651ae551ep-58, -0x1.eba5abd706578p-116},
    {0x1.10b3169d30ea6p-59, -0x1.de772949621d6p-113},
    {-0x1.34bde72e0448bp-61, 0x1.217a9c86dae65p-115},
    {0x1.539ec7539769cp-63, 0x1.a8caf814da601p-119},
    {-0x1.7de9e05c324d5p-65, -0x1.92c9bf78ed496p-119},
    {0x1.ee2b5d7363b75p-67, 0x1.de0da95861187p-121},
    {-0x1.12bfa584d8011p-68, -0x1.e9a9108b70b93p-122},
    {0x1.ff3d564578abdp-72, 0x1.e766f3394d821p-126},
    {-0x1.20cca19932224p-73, -0x1.22bf4e41098adp-129},
    {0x1.7303a031410bbp-73, -0x1.b11937b6cfebcp-127},
    {-0x1.957b3afec6f23p-75, -0x1.768dff401e6a4p-129},
}};

inline constexpr std::array<Double, 42> kErfcScaled4{{
    {0x1.cd9bc89b73548p-6, -0x1.c826601a1ecc9p-65},
    {-0x1.705e8c0688050p-7, 0x1.795768f57b819p-61},
    {0x1.259993494e472p-8, 0x1.6c1032026a2bap-62},
    {-0x1.d36fe3dd900ebp-10, 0x1.e4df57023ab84p-64},
    {0x1.73a4ded43dfc7p-11, -0x1.c86ef7b9c43d2p-66},
    {-0x1.271eee8107a6cp-12, -0x1.46f359260e148p-69},
    {0x1.d42321f847fd1p-14, 0x1.cc18e71f8c151p-68},
    {-0x1.72d795a184e5dp-15, 0x1.0c7d6af8aa565p-69},
    {0x1.2569bb9877762p-16, -0x1.ebb6a76e4e35cp-71},
    {-0x1.cfbdd6a35d67ap-18, -0x1.2169abe56a1a7p-75},
    {0x1.6e0894253bbc7p-19, 0x1.2afe31701c7bbp-73},
    {-0x1.2090fdf7c50abp-20, 0x1.2baaabe1ec2b3p-75},
    {0x1.c6723a81cfceep-22, -0x1.2f7f67b85b08dp-76},
    {-0x1.656a46f725882p-23, -0x1.03d20e26ae0a0p-77},
    {0x1.18c4d4201ce5dp-24, 0x1.f157fd1ff40fdp-78},
    {-0x1.b89903ff2480bp-26, -0x1.26e1fc28cb39ap-82},
    {0x1.594c682a4b44ap-27, 0x1.5ea4cb84de4c7p-81},
    {-0x1.0e4b8151f848ep-28, 0x1.684fdc2f82865p-84},
    {0x1.a6ac1d2d28d04p-30, 0x1.679a1f97054cfp-85},
    {-0x1.4a175ef4a115dp-31, 0x1.2d39c91a856e3p-85},
    {0x1.017d748e40dc5p-32, -0x1.2c411327e6b8ap-86},
    {-0x1.913fe6baab439p-34, 0x1.b34fd6061c755p-91},
    {0x1.384670d44d6bap-35, -0x1.ad708c86a76aep-90},
    {-0x1.e580e36ee389dp-37, -0x1.e29c2c4b9ec78p-92},
    {0x1.78fe3f2c88ca2p-38, 0x1.e139bd66d39d4p-94},
    {-0x1.24645a0a81223p-39, -0x1.d588f1d6b528fp-95},
    {0x1.c4de26acf9ecfp-41, -0x1.5536814100394p-95},
    {-0x1.5e7222c332254p-42, -0x1.4d6298d423621p-100},
    {0x1.0fdb2dcc4a6bcp-43, 0x1.3db6a2c60cd08p-97},
    {-0x1.a3c4ba8469e95p-45, -0x1.a15e44728698fp-99},
    {0x1.3aef5c8be8029p-46, -0x1.4ab2ef7e88d9bp-102},
    {-0x1.e56c29cab677cp-48, -0x1.71e7ee24bef48p-102},
    {0x1.b2dcd00f299adp-49, 0x1.76c3c8cea10cap-103},
    {-0x1.4db092c8c805cp-50, -0x1.7c4e6f291b744p-108},
    {0x1.797e534799a77p-53, 0x1.af5484b23d785p-107},
    {-0x1.2648a8cee42c6p-54, 0x1.42a94add4e4bfp-108},
    {0x1.70ccbd561532dp-53, 0x1.4468bd866e492p-107},
    {-0x1.1882c48a25ce0p-54, 0x1.6d9034bd772bfp-110},
    {-0x1.93516c56fd44dp-56, -0x1.cc38e2b9cd9ebp-110},
    {0x1.30ee2c3fede7dp-57, -0x1.09b3c021c15f5p-112},
    {0x1.c263c4bb7ee5fp-58, 0x1.1299bcd10df05p-112},
    {-0x1.55ed48c8cd131p-59, -0x1.f4c882f6d76b4p-113},
}};

[[nodiscard]] inline Double logGammaNearOne(Double displacement, bool precise = true) noexcept
{
    // lgamma can lose its entire leading result near a negative real zero.
    // Gamma's final exponential needs small absolute logarithm error instead.
    return multiply(displacement,
                    precise ? compensatedPolynomial(displacement, kLogGammaTaylor)
                            : polynomial<10, 72>(displacement, kLogGammaTaylor));
}

[[nodiscard]] inline Double positiveLogGamma(double input, bool precise = true) noexcept
{
    if (input < 0.5)
    {
        return subtract(logGammaNearOne({input, 0}, precise), composedLogarithm({input, 0}));
    }
    if (input <= 1.5)
    {
        return logGammaNearOne(subtract(Double{input, 0}, {1, 0}), precise);
    }
    if (input <= 2.5)
    {
        const auto displacement = subtract(Double{input, 0}, {2, 0});
        return add(logGammaNearOne(displacement, precise), composedLogarithm(add(Double{1, 0}, displacement)));
    }
    if (input < 16)
    {
        Double product{1, 0};
        double reduced = input;
        while (reduced > 2.5)
        {
            reduced = calculate<FloatingOperation::Subtract>(reduced, 1);
            product = multiply(product, {reduced, 0});
        }
        return add(positiveLogGamma(reduced, precise), composedLogarithm(product));
    }
    const auto reciprocal = divide({1, 0}, {input, 0});
    const auto squared = multiply(reciprocal, reciprocal);
    const auto correction = multiply(reciprocal, compensatedPolynomial(squared, kLogGammaStirling));
    return add(add(subtract(multiply(subtract(Double{input, 0}, {0.5, 0}), composedLogarithm({input, 0})), {input, 0}),
                   kHalfLogTwoPi),
               correction);
}

[[nodiscard]] inline Double scaledErfc(double input) noexcept
{
    Double argument;
    if (input < 1.5)
    {
        argument = multiply(subtract(Double{input, 0}, {1, 0}), {2, 0});
        return polynomial<8>(argument, kErfcScaled0);
    }
    if (input < 3)
    {
        argument = divide(subtract(Double{input, 0}, {2.25, 0}), {0.75, 0});
        return polynomial<8>(argument, kErfcScaled1);
    }
    if (input < 6)
    {
        argument = divide(subtract(Double{input, 0}, {4.5, 0}), {1.5, 0});
        return polynomial<8>(argument, kErfcScaled2);
    }
    if (input < 12)
    {
        argument = divide(subtract(Double{input, 0}, {9, 0}), {3, 0});
        return polynomial<8>(argument, kErfcScaled3);
    }
    argument = multiply(subtract(Double{input, 0}, {20, 0}), {0.125, 0});
    return polynomial<8>(argument, kErfcScaled4);
}

[[nodiscard]] inline Double smallErf(double input) noexcept
{
    const auto squared = negate(multiply({input, 0}, {input, 0}));
    Double term{1, 0};
    Double sum{1, 0};
    for (std::uint32_t index = 1; index != 25; ++index)
    {
        term = divide(multiply(term, squared), {static_cast<double>(index), 0});
        sum = add(sum, divide(term, {static_cast<double>(2 * index + 1), 0}));
    }
    return multiply(multiply({input, 0}, kTwoOverRootPi), sum);
}

template <Float T> [[nodiscard]] inline Bits<T> exponentialProduct(Double exponent, Double factor = {1, 0}) noexcept
{
    if (exponent.high > 750)
    {
        return Binary<T>::kInfinity;
    }
    if (exponent.high < -750)
    {
        return 0;
    }
    const auto result = composedExponential(exponent);
    return finishDouble<T>(multiply(result.significand, factor), result.exponent);
}

template <Float T> [[nodiscard]] inline Bits<T> errorFunction(Bits<T> input, bool complement) noexcept
{
    const auto sign = input & Binary<T>::kSign;
    const auto magnitude = input & ~Binary<T>::kSign;
    const auto x = widen<T>(magnitude);
    if (x < 0.5)
    {
        const auto result = smallErf(x);
        return complement ? finishDouble<T>(subtract(Double{1, 0}, sign == 0 ? result : negate(result)))
                          : finishDouble<T>(result) | sign;
    }
    if (!complement && x >= 6)
    {
        return std::bit_cast<Bits<T>>(T{1}) | sign;
    }
    if (x >= 28)
    {
        return sign == 0 ? Bits<T>{0} : std::bit_cast<Bits<T>>(T{2});
    }
    const auto exponent = negate(multiply({x, 0}, {x, 0}));
    const auto result = composedExponential(exponent);
    const auto significand = multiply(result.significand, scaledErfc(x));
    if (complement && sign == 0)
    {
        return finishDouble<T>(significand, result.exponent);
    }
    ExactSum<double> sum;
    sum.addValue(std::bit_cast<std::uint64_t>(complement ? 2.0 : 1.0));
    sum.addValue(std::bit_cast<std::uint64_t>(significand.high) ^ Binary<double>::kSign, result.exponent);
    sum.addValue(std::bit_cast<std::uint64_t>(significand.low) ^ Binary<double>::kSign, result.exponent);
    return sum.template finish<T>() | (complement ? Bits<T>{0} : sign);
}

template <Float T> [[nodiscard]] inline bool oddInteger(Bits<T> value, bool& integer) noexcept
{
    using Arithmetic = Binary<T>;
    const auto magnitudeBits = value & ~Arithmetic::kSign;
    if (magnitudeBits == 0)
    {
        integer = true;
        return false;
    }
    const auto decoded = Arithmetic::decode(magnitudeBits);
    if (decoded.exponent < 0)
    {
        integer = false;
        return false;
    }
    if (decoded.exponent > static_cast<std::int32_t>(Arithmetic::kFractionBits))
    {
        integer = true;
        return false;
    }
    const auto shift = Arithmetic::kFractionBits - static_cast<std::uint32_t>(decoded.exponent);
    integer = (decoded.significand & ((std::uint64_t{1} << shift) - 1)) == 0;
    return integer && ((decoded.significand >> shift) & 1) != 0;
}

template <Float T>
[[nodiscard]] inline std::expected<Bits<T>, MathError>
power(Bits<T> first, Bits<T> second, MathEvaluationContext evaluation = {})
{
    using Arithmetic = Binary<T>;
    const auto a = first & ~Arithmetic::kSign;
    const auto b = second & ~Arithmetic::kSign;
    constexpr Bits<T> kOne = static_cast<Bits<T>>(Arithmetic::kBias) << Arithmetic::kFractionBits;
    if (b == 0 || first == kOne)
    {
        return kOne;
    }
    if (isNan<T>(first) || isNan<T>(second))
    {
        return Arithmetic::kNan;
    }
    const bool negativeExponent = (second & Arithmetic::kSign) != 0;
    if (b == Arithmetic::kInfinity)
    {
        return a == kOne ? kOne : ((a < kOne) == negativeExponent ? Arithmetic::kInfinity : Bits<T>{0});
    }
    bool integer = false;
    const bool odd = oddInteger<T>(second, integer);
    const auto sign = (first & Arithmetic::kSign) != 0 && odd ? Arithmetic::kSign : Bits<T>{0};
    if (a == 0)
    {
        return negativeExponent ? std::expected<Bits<T>, MathError>{std::unexpected(MathError::Pole)}
                                : std::expected<Bits<T>, MathError>{sign};
    }
    if (a == Arithmetic::kInfinity)
    {
        return sign | (negativeExponent ? Bits<T>{0} : Arithmetic::kInfinity);
    }
    if ((first & Arithmetic::kSign) != 0 && !integer)
    {
        return std::unexpected(MathError::Domain);
    }
    if (a == kOne)
    {
        return sign | kOne;
    }
    const auto logarithmic = logarithm(widen<T>(a), true);
    const auto exponent = widen<T>(second);
    const auto estimate = calculate<FloatingOperation::Multiply>(logarithmic.high, exponent);
    if (estimate > 750)
    {
        return sign | Arithmetic::kInfinity;
    }
    if (estimate < -750)
    {
        return sign;
    }
    const auto product = multiply(logarithmic, Double{exponent, 0});
    constexpr auto kBoundary = std::same_as<T, double> ? Double{0x1.62e42fefa39efp+9, 0x1.aac9e3b39803fp-46}
                                                       : Double{0x1.62e42feda39efp+6, 0x1.6bc9e39e42ae9p-49};
    bool overflow;
    if (product.high != kBoundary.high)
    {
        // Both boundary residuals are positive and below one quarter ulp.
        // A different leading binary64 value is separated by far more than
        // the conservative 2^-50 error envelope of y*log(x).
        overflow = product.high > kBoundary.high;
    }
    else
    {
        const auto difference = calculate<FloatingOperation::Subtract>(product.low, kBoundary.low);
        if (difference > 0x1p-50)
        {
            overflow = true;
        }
        else if (difference < -0x1p-50)
        {
            overflow = false;
        }
        else
        {
            overflow = mathClassification::powerOverflows<T>(a, second, evaluation);
        }
    }
    if (overflow)
    {
        return sign | Arithmetic::kInfinity;
    }
    const auto result = exponentialResult<T>(product);
    return sign | std::min(result, Arithmetic::kInfinity - Bits<T>{1});
}

[[nodiscard]] inline Double arctangent(Double value) noexcept
{
    if (value.high < 0x1p-27)
    {
        // atan(x) = x + O(x^3); this bound is below 1/6 binary64 u.
        // Keeping the input also avoids underflowing polynomial products.
        return value;
    }
    Double offset;
    Double reduced;
    if (value.high > 0x1p60)
    {
        return kHalfPi;
    }
    if (value.high > 0x1.3504f333f9de6p+1)
    {
        offset = kHalfPi;
        reduced = negate(divide(Double{1, 0}, value));
    }
    else if (value.high > 0x1.a827999fcef32p-2)
    {
        offset = kQuarterPi;
        reduced = divide(subtract(value, Double{1, 0}), add(value, Double{1, 0}));
    }
    else
    {
        reduced = value;
    }
    const auto squared = multiply(reduced, reduced);
    return add(offset, multiply(reduced, polynomial<1, 24>(squared, kArctangentSeries)));
}

[[nodiscard]] inline Double angleRatio(double numerator, double denominator) noexcept
{
    const auto ratio = calculate<FloatingOperation::Divide>(numerator, denominator);
    if (ratio < 0x1p-30)
    {
        return {ratio, 0};
    }
    if (ratio > 0x1p60)
    {
        return kHalfPi;
    }
    // Normalize both operands together before residual division: a rounded
    // quotient times a near-maximum denominator must not overflow internally.
    const auto numeratorParts = Binary<double>::decode(std::bit_cast<std::uint64_t>(numerator));
    const auto denominatorParts = Binary<double>::decode(std::bit_cast<std::uint64_t>(denominator));
    const auto normalizedNumerator = std::bit_cast<double>(
        Binary<double>::round(0, numeratorParts.exponent - denominatorParts.exponent, numeratorParts.significand << 3));
    const auto normalizedDenominator =
        std::bit_cast<double>(Binary<double>::round(0, 0, denominatorParts.significand << 3));
    return arctangent(divide(Double{normalizedNumerator, 0}, Double{normalizedDenominator, 0}));
}

// floor((2/pi)*2^2304), little-endian limbs. Generated from a 760-decimal-digit
// Chudnovsky evaluation; the leading hexadecimal digits match the familiar
// a2f9836e4e441529... expansion. No runtime table construction or OS dependency.
inline constexpr std::array<std::uint64_t, 36> kTwoOverPi{
    0xc4ad414d2c5d000cULL,
    0x15c614b59d19c3c2ULL,
    0xfa6ed5772d30433bULL,
    0x87f121907c7c246aULL,
    0x9f3a1f35caf27f1dULL,
    0xc33d26ef6b1e5ef8ULL,
    0x32c2de4f98327dbbULL,
    0xa5ff07053f7e33e8ULL,
    0xddaf44d15719053eULL,
    0x8359c4768b961ca6ULL,
    0x19c367cddce8092aULL,
    0x60e27bc08c6b47c4ULL,
    0x06061556ca73a8c9ULL,
    0x8dffd8804d732731ULL,
    0x6599855f14a06840ULL,
    0xa9e391615ee61b08ULL,
    0xf0cfbc209af4361dULL,
    0x56033046fc7b6babULL,
    0x6bfb5fb11f8d5d08ULL,
    0x3d0739f78a5292eaULL,
    0x7527bac7ebe5f17bULL,
    0x4f463f669e5fea2dULL,
    0x6d367ecf27cb09b7ULL,
    0xef2f118b5a0a6d1fULL,
    0x1ff897ffde05980fULL,
    0x9c845f8bbdf9283bULL,
    0x3991d639835339f4ULL,
    0xe99c7026b45f7e41ULL,
    0xe88235f52ebb4484ULL,
    0xfe1deb1cb129a73eULL,
    0x06492eea09d1921cULL,
    0xb7246e3a424dd2e0ULL,
    0xfe5163abdebbc561ULL,
    0xdb6295993c439041ULL,
    0xfc2757d1f534ddc0ULL,
    0xa2f9836e4e441529ULL,
};

struct ReducedAngle
{
    Double value;
    std::int32_t exponent = 0;
    std::uint32_t quadrant = 0;
};

template <Float T> [[nodiscard]] inline ReducedAngle reduceAngle(Bits<T> magnitudeBits) noexcept
{
    const auto original = widen<T>(magnitudeBits);
    if (original <= kQuarterPi.high)
    {
        return {Double{original, 0}, 0, 0};
    }
    if (original < 0x1p20)
    {
        const auto multiple = static_cast<std::uint32_t>(calculateBounded<FloatingOperation::Add>(
            calculateBounded<FloatingOperation::Multiply>(original, 0x1.45f306dc9c883p-1), 0.5));
        const auto reduced = subtract(Double{original, 0}, multiply(Double{static_cast<double>(multiple), 0}, kHalfPi));
        // The two-part constant and compensated product have < 2^-82
        // absolute error here. Near a multiple of pi/2 use full reduction,
        // keeping that bound below 2^-10 ulp of the retained remainder.
        if (std::bit_cast<std::uint64_t>(reduced.high) << 1 >= std::bit_cast<std::uint64_t>(0x1p-20) << 1)
        {
            return {reduced, 0, multiple & 3};
        }
    }
    const auto decoded = Binary<T>::decode(magnitudeBits);
    std::array<std::uint64_t, kTwoOverPi.size() + 1> product{};
    std::uint64_t carry = 0;
    for (std::size_t index = 0; index < kTwoOverPi.size(); ++index)
    {
        const auto term = detail::multiplySignificands(kTwoOverPi[index], decoded.significand);
        product[index] = term.low + carry;
        carry = term.high + static_cast<std::uint64_t>(product[index] < term.low);
    }
    product.back() = carry;
    const auto shift =
        static_cast<std::uint32_t>(2304 + static_cast<std::int32_t>(Binary<T>::kFractionBits) - decoded.exponent);
    const auto bit = [&](std::uint32_t position)
    {
        return (product[position / 64] >> (position % 64)) & 1;
    };
    auto quadrant = static_cast<std::uint32_t>(bit(shift) | (bit(shift + 1) << 1));
    const bool roundUp = bit(shift - 1) != 0;
    const auto full = shift / 64;
    const auto offset = shift % 64;
    for (std::size_t index = full; index < product.size(); ++index)
    {
        product[index] = index == full && offset != 0 ? product[index] & ((std::uint64_t{1} << offset) - 1) : 0;
    }
    if (roundUp)
    {
        quadrant = (quadrant + 1) % 4;
        for (std::size_t index = 0; index < full; ++index)
        {
            product[index] = ~product[index];
        }
        if (offset != 0)
        {
            product[full] = ~product[full] & ((std::uint64_t{1} << offset) - 1);
        }
        carry = 1;
        for (std::size_t index = 0; carry != 0; ++index)
        {
            product[index] += carry;
            carry = static_cast<std::uint64_t>(product[index] == 0);
        }
    }
    std::size_t last = product.size();
    while (last != 0 && product[last - 1] == 0)
    {
        --last;
    }
    if (last == 0)
    {
        return {Double{}, 0, quadrant};
    }
    const auto totalWidth = static_cast<std::uint32_t>((last - 1) * 64 + std::bit_width(product[last - 1]));
    const auto fractionExponent = static_cast<std::int32_t>(totalWidth) - 1 - static_cast<std::int32_t>(shift);
    const auto scaling = fractionExponent < -500 ? fractionExponent : 0;
    auto remaining = totalWidth;
    Double fraction;
    for (std::uint32_t part = 0; part < 3 && remaining != 0; ++part)
    {
        const auto count = std::min<std::uint32_t>(remaining, 53);
        const auto position = remaining - count;
        const auto index = position / 64;
        const auto distance = position % 64;
        auto chunk = product[index] >> distance;
        if (distance != 0 && index + 1 < product.size())
        {
            chunk |= product[index + 1] << (64 - distance);
        }
        chunk &= (std::uint64_t{1} << count) - 1;
        const auto exponent = static_cast<std::int32_t>(position) - static_cast<std::int32_t>(shift) - scaling + 52;
        const auto component = std::bit_cast<double>(Binary<double>::round(0, exponent, chunk << 3));
        fraction = add(fraction, Double{component, 0});
        remaining = position;
    }
    const auto angle = multiply(fraction, kHalfPi);
    return {roundUp ? negate(angle) : angle, scaling, quadrant};
}

struct SineCosine
{
    Double sine;
    Double cosine;
};

[[nodiscard]] inline SineCosine sineCosine(Double reduced) noexcept
{
    const auto squared = multiply(reduced, reduced);
    return {multiply(reduced, polynomial<1, 11>(squared, kSineSeries)), polynomial<1, 12>(squared, kCosineSeries)};
}

template <Float T> [[nodiscard]] inline Bits<T> trigonometric(MathFunction operation, Bits<T> input) noexcept
{
    using Arithmetic = Binary<T>;
    const auto magnitudeBits = input & ~Arithmetic::kSign;
    const auto originalSign = input & Arithmetic::kSign;
    constexpr Bits<T> kOne = static_cast<Bits<T>>(Arithmetic::kBias) << Arithmetic::kFractionBits;
    const auto tiny = static_cast<Bits<T>>(Arithmetic::kBias - 27) << Arithmetic::kFractionBits;
    if (magnitudeBits < tiny)
    {
        return operation == MathFunction::Cos ? kOne : input;
    }
    const auto reduced = reduceAngle<T>(magnitudeBits);
    if (reduced.exponent != 0)
    {
        if (operation == MathFunction::Tan)
        {
            const auto result = (reduced.quadrant & 1) == 0
                                    ? finishDouble<T>(reduced.value, reduced.exponent)
                                    : finishDouble<T>(negate(divide(Double{1, 0}, reduced.value)), -reduced.exponent);
            return result ^ originalSign;
        }
        const bool sine = operation == MathFunction::Sin;
        const bool useRemainder = ((reduced.quadrant & 1) == 0) == sine;
        const auto result = useRemainder ? finishDouble<T>(reduced.value, reduced.exponent) : kOne;
        const bool negative = sine ? reduced.quadrant >= 2 : reduced.quadrant == 1 || reduced.quadrant == 2;
        return result ^ (negative ? Arithmetic::kSign : Bits<T>{0}) ^ (sine ? originalSign : Bits<T>{0});
    }
    Double result;
    if (operation == MathFunction::Tan)
    {
        const auto pair = sineCosine(reduced.value);
        result = (reduced.quadrant & 1) == 0 ? divide(pair.sine, pair.cosine) : negate(divide(pair.cosine, pair.sine));
    }
    else
    {
        const bool sine = operation == MathFunction::Sin;
        const bool useSine = ((reduced.quadrant & 1) == 0) == sine;
        const auto squared = multiply(reduced.value, reduced.value);
        result = useSine ? multiply(reduced.value, polynomial<1, 11>(squared, kSineSeries))
                         : polynomial<1, 12>(squared, kCosineSeries);
        const bool negative = sine ? reduced.quadrant >= 2 : reduced.quadrant == 1 || reduced.quadrant == 2;
        if (negative)
        {
            result = negate(result);
        }
    }
    return finishDouble<T>(result) ^ (operation == MathFunction::Cos ? Bits<T>{0} : originalSign);
}

template <Float T> [[nodiscard]] inline Bits<T> arctangentTwo(Bits<T> first, Bits<T> second) noexcept
{
    using Arithmetic = Binary<T>;
    const auto a = first & ~Arithmetic::kSign;
    const auto b = second & ~Arithmetic::kSign;
    const auto sign = first & Arithmetic::kSign;
    const bool negativeX = (second & Arithmetic::kSign) != 0;
    if (a == 0)
    {
        return (negativeX ? finishDouble<T>(kPi) : Bits<T>{0}) | sign;
    }
    if (b == 0)
    {
        return finishDouble<T>(kHalfPi) | sign;
    }
    if (a == Arithmetic::kInfinity)
    {
        const auto angle =
            b == Arithmetic::kInfinity ? (negativeX ? multiply(kQuarterPi, Double{3, 0}) : kQuarterPi) : kHalfPi;
        return finishDouble<T>(angle) | sign;
    }
    if (b == Arithmetic::kInfinity)
    {
        return (negativeX ? finishDouble<T>(kPi) : Bits<T>{0}) | sign;
    }
    auto angle = angleRatio(widen<T>(a), widen<T>(b));
    if (negativeX)
    {
        angle = subtract(kPi, angle);
    }
    return finishDouble<T>(angle) | sign;
}

template <Float T>
[[nodiscard]] inline std::expected<T, MathError> powerValue(T first, T second, MathEvaluationContext evaluation = {})
{
    const auto result = power<T>(std::bit_cast<Bits<T>>(first), std::bit_cast<Bits<T>>(second), evaluation);
    if (!result)
    {
        return std::unexpected(result.error());
    }
    return std::bit_cast<T>(*result);
}
} // namespace mathDetails

template <mathDetails::Float T> [[nodiscard]] constexpr bool floatingSignBit(T value) noexcept
{
    return (std::bit_cast<mathDetails::Bits<T>>(value) & mathDetails::Binary<T>::kSign) != 0;
}

// These bodies return a value for every floating representation without
// resource work or failure; both dispatch and code generation use this fact.
[[nodiscard]] constexpr bool totalFloatingMath(MathFunction operation) noexcept
{
    switch (operation)
    {
    case MathFunction::Abs:
    case MathFunction::Min:
    case MathFunction::Max:
    case MathFunction::CopySign:
    case MathFunction::NextAfter:
    case MathFunction::Hypot:
    case MathFunction::Cbrt:
    case MathFunction::Exp:
    case MathFunction::Exp2:
    case MathFunction::Expm1:
    case MathFunction::Atan:
    case MathFunction::Atan2:
    case MathFunction::Sinh:
    case MathFunction::Cosh:
    case MathFunction::Tanh:
    case MathFunction::Asinh:
    case MathFunction::Erf:
    case MathFunction::Erfc:
    case MathFunction::Fdim:
    case MathFunction::Fmin:
    case MathFunction::Fmax:
        return true;
    default:
        return false;
    }
}

// Both dispatch forms share each operation body; generated calls discard other cases.
namespace mathDetails
{
template <MathFunction Operation, Integer T>
[[nodiscard]] constexpr std::expected<T, MathError> evaluateMath(T first, T second, T third, bool wrapping) noexcept
{
    if constexpr (Operation == MathFunction::Abs)
    {
        return mathDetails::integerMagnitude<T>(mathDetails::magnitude(first), wrapping);
    }
    else if constexpr (Operation == MathFunction::Min)
    {
        return second < first ? second : first;
    }
    else if constexpr (Operation == MathFunction::Max)
    {
        return first < second ? second : first;
    }
    else if constexpr (Operation == MathFunction::Clamp)
    {
        if (third < second)
        {
            return std::unexpected(MathError::InvalidArgument);
        }
        return first < second ? second : third < first ? third : first;
    }
    else if constexpr (Operation == MathFunction::Gcd)
    {
        return mathDetails::integerMagnitude<T>(std::gcd(mathDetails::magnitude(first), mathDetails::magnitude(second)),
                                                wrapping);
    }
    else if constexpr (Operation == MathFunction::Lcm)
    {
        const auto a = mathDetails::magnitude(first);
        const auto b = mathDetails::magnitude(second);
        if (a == 0 || b == 0)
        {
            return T{0};
        }
        const auto quotient = a / std::gcd(a, b);
        if (!wrapping && quotient > static_cast<std::uint64_t>(std::numeric_limits<T>::max()) / b)
        {
            return std::unexpected(MathError::IntegerOverflow);
        }
        return mathDetails::fromBits<T>(quotient * b);
    }
    else if constexpr (Operation == MathFunction::Midpoint)
    {
        return std::midpoint(first, second);
    }
    else
    {
        return std::unexpected(MathError::InvalidOperation);
    }
}

template <MathFunction Operation, Float T>
using FloatingMathResult = std::conditional_t<totalFloatingMath(Operation), T, std::expected<T, MathError>>;

template <MathFunction Operation, Float T>
[[nodiscard]] inline FloatingMathResult<Operation, T> evaluateMath(T first, T second, T third, bool wrapping)
{
    static_cast<void>(wrapping);
    using Arithmetic = mathDetails::Binary<T>;
    using Bits = mathDetails::Bits<T>;
    const auto a = std::bit_cast<Bits>(first);
    const auto b = std::bit_cast<Bits>(second);
    const auto c = std::bit_cast<Bits>(third);
    const auto aMagnitude = a & ~Arithmetic::kSign;
    const auto bMagnitude = b & ~Arithmetic::kSign;
    const auto value = [](Bits bits)
    {
        return std::bit_cast<T>(bits);
    };
    if constexpr (Operation == MathFunction::Abs)
    {
        return value(aMagnitude > Arithmetic::kInfinity ? Arithmetic::kNan : aMagnitude);
    }
    else if constexpr (Operation == MathFunction::Min || Operation == MathFunction::Max)
    {
        if (mathDetails::isNan<T>(a) || mathDetails::isNan<T>(b))
        {
            return value(Arithmetic::kNan);
        }
        if (aMagnitude == 0 && bMagnitude == 0)
        {
            return value(Operation == MathFunction::Min ? (a | b) & Arithmetic::kSign : (a & b) & Arithmetic::kSign);
        }
        return (Operation == MathFunction::Min ? mathDetails::less<T>(b, a) : mathDetails::less<T>(a, b)) ? second
                                                                                                          : first;
    }
    else if constexpr (Operation == MathFunction::Clamp)
    {
        if (mathDetails::isNan<T>(b) || mathDetails::isNan<T>(c) || mathDetails::less<T>(c, b))
        {
            return std::unexpected(MathError::InvalidArgument);
        }
        if (mathDetails::isNan<T>(a))
        {
            return value(Arithmetic::kNan);
        }
        return mathDetails::less<T>(a, b) ? second : mathDetails::less<T>(c, a) ? third : first;
    }
    else if constexpr (Operation == MathFunction::Midpoint)
    {
        if (mathDetails::isNan<T>(a) || mathDetails::isNan<T>(b))
        {
            return value(Arithmetic::kNan);
        }
        if (aMagnitude == Arithmetic::kInfinity || bMagnitude == Arithmetic::kInfinity)
        {
            return std::unexpected(MathError::InvalidArgument);
        }
        return value(mathDetails::midpoint<T>(a, b));
    }
    else if constexpr (Operation == MathFunction::Sqrt)
    {
        if (mathDetails::isNan<T>(a))
        {
            return value(Arithmetic::kNan);
        }
        if ((a & Arithmetic::kSign) != 0 && aMagnitude != 0)
        {
            return std::unexpected(MathError::Domain);
        }
        return aMagnitude == 0 ? first : value(mathDetails::squareRoot<T>(aMagnitude));
    }
    else if constexpr (Operation == MathFunction::CopySign)
    {
        return value(aMagnitude | (b & Arithmetic::kSign));
    }
    else if constexpr (Operation == MathFunction::NextAfter)
    {
        if (mathDetails::isNan<T>(a) || mathDetails::isNan<T>(b))
        {
            return value(Arithmetic::kNan);
        }
        if (a == b || (aMagnitude == 0 && bMagnitude == 0))
        {
            return second;
        }
        if (aMagnitude == 0)
        {
            return value((b & Arithmetic::kSign) | Bits{1});
        }
        return value(static_cast<Bits>(mathDetails::less<T>(a, b) != ((a & Arithmetic::kSign) != 0) ? a + 1 : a - 1));
    }
    else if constexpr (Operation == MathFunction::Fmod || Operation == MathFunction::Remainder)
    {
        if (mathDetails::isNan<T>(a) || mathDetails::isNan<T>(b))
        {
            return value(Arithmetic::kNan);
        }
        if (aMagnitude == Arithmetic::kInfinity || bMagnitude == 0)
        {
            return std::unexpected(MathError::Domain);
        }
        return value(mathDetails::remainder<T>(a, b, Operation == MathFunction::Remainder));
    }
    else if constexpr (Operation == MathFunction::Fma)
    {
        const auto result = mathDetails::fused<T>(a, b, c);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        return value(*result);
    }
    else if constexpr (Operation == MathFunction::Lerp)
    {
        if (mathDetails::isNan<T>(a) || mathDetails::isNan<T>(b) || mathDetails::isNan<T>(c))
        {
            return value(Arithmetic::kNan);
        }
        if (aMagnitude == Arithmetic::kInfinity || bMagnitude == Arithmetic::kInfinity ||
            (c & ~Arithmetic::kSign) == Arithmetic::kInfinity)
        {
            return std::unexpected(MathError::InvalidArgument);
        }
        if ((c & ~Arithmetic::kSign) == 0 || a == b)
        {
            return first;
        }
        constexpr Bits kOne = static_cast<Bits>(Arithmetic::kBias) << Arithmetic::kFractionBits;
        if (c == kOne)
        {
            return second;
        }
        mathDetails::ExactSum<T> sum;
        sum.addValue(a);
        sum.addProduct(c, b);
        sum.addProduct(c, a, true);
        return value(sum.finish());
    }
    else if constexpr (Operation == MathFunction::Hypot)
    {
        if (aMagnitude == Arithmetic::kInfinity || bMagnitude == Arithmetic::kInfinity ||
            (c & ~Arithmetic::kSign) == Arithmetic::kInfinity)
        {
            return value(Arithmetic::kInfinity);
        }
        if (mathDetails::isNan<T>(a) || mathDetails::isNan<T>(b) || mathDetails::isNan<T>(c))
        {
            return value(Arithmetic::kNan);
        }
        mathDetails::ExactSum<T> sum;
        sum.addProduct(a, a);
        sum.addProduct(b, b);
        sum.addProduct(c, c);
        return value(sum.finish(true));
    }
    else if constexpr (Operation == MathFunction::Cbrt)
    {
        return value(mathDetails::isNan<T>(a) ? Arithmetic::kNan : mathDetails::cubeRoot<T>(a));
    }
    else if constexpr (Operation == MathFunction::Exp || Operation == MathFunction::Exp2 ||
                       Operation == MathFunction::Expm1)
    {
        {
            if (mathDetails::isNan<T>(a))
            {
                return value(Arithmetic::kNan);
            }
            if (aMagnitude == Arithmetic::kInfinity)
            {
                return (a & Arithmetic::kSign) == 0 ? first : Operation == MathFunction::Expm1 ? T{-1} : T{0};
            }
            if (Operation == MathFunction::Expm1 && aMagnitude == 0)
            {
                return first;
            }
            const auto input = mathDetails::widen<T>(a);
            constexpr Bits kFirstExponentialOverflow =
                std::same_as<T, double> ? static_cast<Bits>(0x40862e42fefa39f0ULL) : static_cast<Bits>(0x42b17218U);
            if ((a & Arithmetic::kSign) == 0 && Operation != MathFunction::Exp2 && a >= kFirstExponentialOverflow)
            {
                // Exact integer Taylor certificates bracket the two adjacent
                // inputs around log(RN overflow midpoint), for exp and expm1.
                return value(Arithmetic::kInfinity);
            }
            if (Operation == MathFunction::Expm1 && mathDetails::widen<T>(aMagnitude) < 0x1p-54)
            {
                return first;
            }
            if (Operation == MathFunction::Exp2)
            {
                if (input >= static_cast<double>(Arithmetic::kBias + 1))
                {
                    return value(Arithmetic::kInfinity);
                }
                if (input < -1200)
                {
                    return T{0};
                }
                const auto result = mathDetails::exponentialResult<T>(
                    mathDetails::multiply(mathDetails::Double{input, 0}, mathDetails::kLn2));
                return value(std::min(result, Arithmetic::kInfinity - Bits{1}));
            }
            const auto result =
                mathDetails::exponentialResult<T>(mathDetails::Double{input, 0}, Operation == MathFunction::Expm1);
            return value((result & ~Arithmetic::kSign) == Arithmetic::kInfinity ? Arithmetic::kInfinity - Bits{1}
                                                                                : result);
        }
    }
    else if constexpr (Operation == MathFunction::Log || Operation == MathFunction::Log2 ||
                       Operation == MathFunction::Log10 || Operation == MathFunction::Log1p)
    {
        {
            if (mathDetails::isNan<T>(a))
            {
                return value(Arithmetic::kNan);
            }
            constexpr Bits kOne = static_cast<Bits>(Arithmetic::kBias) << Arithmetic::kFractionBits;
            if (Operation == MathFunction::Log1p)
            {
                if ((a & Arithmetic::kSign) != 0 && aMagnitude >= kOne)
                {
                    return std::unexpected(aMagnitude == kOne ? MathError::Pole : MathError::Domain);
                }
                if (aMagnitude == 0)
                {
                    return first;
                }
                if (mathDetails::widen<T>(aMagnitude) < 0x1p-54)
                {
                    return first;
                }
            }
            else
            {
                if (aMagnitude == 0)
                {
                    return std::unexpected(MathError::Pole);
                }
                if ((a & Arithmetic::kSign) != 0)
                {
                    return std::unexpected(MathError::Domain);
                }
            }
            if (aMagnitude == Arithmetic::kInfinity)
            {
                return first;
            }
            const auto input = mathDetails::widen<T>(a);
            auto result =
                Operation == MathFunction::Log1p ? mathDetails::logarithmOnePlus(input) : mathDetails::logarithm(input);
            if (Operation == MathFunction::Log2)
            {
                result = mathDetails::divide(result, mathDetails::kLn2);
            }
            else if (Operation == MathFunction::Log10)
            {
                result = mathDetails::divide(result, mathDetails::kLn10);
            }
            return value(mathDetails::finishDouble<T>(result));
        }
    }
    else if constexpr (Operation == MathFunction::Pow)
    {
        return mathDetails::powerValue(first, second);
    }
    else if constexpr (Operation == MathFunction::Sin || Operation == MathFunction::Cos ||
                       Operation == MathFunction::Tan)
    {
        if (mathDetails::isNan<T>(a))
        {
            return value(Arithmetic::kNan);
        }
        if (aMagnitude == Arithmetic::kInfinity)
        {
            return std::unexpected(MathError::Domain);
        }
        return value(mathDetails::trigonometric<T>(Operation, a));
    }
    else if constexpr (Operation == MathFunction::Atan)
    {
        if (mathDetails::isNan<T>(a))
        {
            return value(Arithmetic::kNan);
        }
        if (aMagnitude == 0)
        {
            return first;
        }
        return value(
            mathDetails::finishDouble<T>(aMagnitude == Arithmetic::kInfinity
                                             ? mathDetails::kHalfPi
                                             : mathDetails::arctangent({mathDetails::widen<T>(aMagnitude), 0})) |
            (a & Arithmetic::kSign));
    }
    else if constexpr (Operation == MathFunction::Atan2)
    {
        if (mathDetails::isNan<T>(a) || mathDetails::isNan<T>(b))
        {
            return value(Arithmetic::kNan);
        }
        return value(mathDetails::arctangentTwo<T>(a, b));
    }
    else if constexpr (Operation == MathFunction::Sinh || Operation == MathFunction::Cosh ||
                       Operation == MathFunction::Tanh || Operation == MathFunction::Asinh ||
                       Operation == MathFunction::Acosh || Operation == MathFunction::Atanh)
    {
        if (isNan<T>(a))
        {
            return value(Arithmetic::kNan);
        }
        constexpr Bits kOne = static_cast<Bits>(Arithmetic::kBias) << Arithmetic::kFractionBits;
        const auto sign = a & Arithmetic::kSign;
        if constexpr (Operation == MathFunction::Acosh)
        {
            if (sign != 0 || aMagnitude < kOne)
            {
                return std::unexpected(MathError::Domain);
            }
            if (aMagnitude == kOne)
            {
                return T{0};
            }
        }
        if constexpr (Operation == MathFunction::Atanh)
        {
            if (aMagnitude >= kOne)
            {
                return std::unexpected(aMagnitude == kOne ? MathError::Pole : MathError::Domain);
            }
        }
        if (aMagnitude == Arithmetic::kInfinity)
        {
            if constexpr (Operation == MathFunction::Cosh)
            {
                return value(Arithmetic::kInfinity);
            }
            else if constexpr (Operation == MathFunction::Tanh)
            {
                return value(kOne | sign);
            }
            else
            {
                return first;
            }
        }
        const auto x = widen<T>(aMagnitude);
        if constexpr (Operation == MathFunction::Cosh)
        {
            if (x < 0x1p-27)
            {
                return T{1};
            }
        }
        else if constexpr (Operation != MathFunction::Acosh)
        {
            if (x < 0x1p-27)
            {
                return first;
            }
        }
        if constexpr (Operation == MathFunction::Sinh || Operation == MathFunction::Cosh)
        {
            if (x > 20)
            {
                // Exact rational certificates bracket the neighboring IEEE
                // inputs for both sinh and cosh; approximation never chooses
                // the overflow category. The finite side may round up only
                // to maximum finite, retaining the existing ULP allowance.
                constexpr auto kFirstOverflow =
                    static_cast<Bits>(std::same_as<T, float> ? 0x42b2d4fdULL : 0x408633ce8fb9f87eULL);
                if (aMagnitude >= kFirstOverflow)
                {
                    return value(Arithmetic::kInfinity | (Operation == MathFunction::Sinh ? sign : Bits{0}));
                }
                const auto result = exponentialProduct<T>(subtract(Double{x, 0}, kLn2));
                return value(std::min<Bits>(result, Arithmetic::kInfinity - Bits{1}) |
                             (Operation == MathFunction::Sinh ? sign : Bits{0}));
            }
            const auto tail = composedExpm1(x);
            const auto denominator = add(tail, {1, 0});
            const auto result = Operation == MathFunction::Sinh
                                    ? multiply(add(tail, divide(tail, denominator)), {0.5, 0})
                                    : add(Double{1, 0}, divide(multiply(tail, tail), multiply(denominator, {2, 0})));
            return value(finishDouble<T>(result) | (Operation == MathFunction::Sinh ? sign : Bits{0}));
        }
        else if constexpr (Operation == MathFunction::Tanh)
        {
            if (x > 20)
            {
                return value(kOne | sign);
            }
            const auto tail = composedExpm1(calculate<FloatingOperation::Add>(x, x));
            return value(finishDouble<T>(divide(tail, add(tail, {2, 0}))) | sign);
        }
        else if constexpr (Operation == MathFunction::Atanh)
        {
            const auto ratio = divide({calculate<FloatingOperation::Add>(x, x), 0}, subtract(Double{1, 0}, {x, 0}));
            return value(finishDouble<T>(multiply(composedLogarithm(add(Double{1, 0}, ratio)), {0.5, 0})) | sign);
        }
        else
        {
            if (x >= 0x1p27)
            {
                return value(finishDouble<T>(add(composedLogarithm({x, 0}), kLn2)) |
                             (Operation == MathFunction::Asinh ? sign : Bits{0}));
            }
            if constexpr (Operation == MathFunction::Asinh)
            {
                const auto squared = multiply({x, 0}, {x, 0});
                const auto root = composedSquareRoot(add(Double{1, 0}, squared));
                const auto correction = divide(squared, add(Double{1, 0}, root));
                return value(finishDouble<T>(composedLogarithm(add(Double{1, 0}, add(Double{x, 0}, correction)))) |
                             sign);
            }
            else
            {
                const auto below = subtract(Double{x, 0}, {1, 0});
                const auto root = composedSquareRoot(multiply(below, add(Double{x, 0}, {1, 0})));
                return value(finishDouble<T>(composedLogarithm(add(Double{x, 0}, root))));
            }
        }
    }
    else if constexpr (Operation == MathFunction::Erf || Operation == MathFunction::Erfc)
    {
        if (isNan<T>(a))
        {
            return value(Arithmetic::kNan);
        }
        return value(errorFunction<T>(a, Operation == MathFunction::Erfc));
    }
    else if constexpr (Operation == MathFunction::Tgamma || Operation == MathFunction::Lgamma)
    {
        if (isNan<T>(a))
        {
            return value(Arithmetic::kNan);
        }
        if (aMagnitude == 0)
        {
            return std::unexpected(MathError::Pole);
        }
        if (aMagnitude == Arithmetic::kInfinity)
        {
            if constexpr (Operation == MathFunction::Tgamma)
            {
                if ((a & Arithmetic::kSign) != 0)
                {
                    return std::unexpected(MathError::Domain);
                }
            }
            return value(Arithmetic::kInfinity);
        }
        if constexpr (Operation == MathFunction::Tgamma)
        {
            constexpr auto kFirstOverflow =
                static_cast<Bits>(std::same_as<T, float> ? 0x420c2910ULL : 0x406573fae561f648ULL);
            constexpr auto kLastTinyOverflow =
                static_cast<Bits>(std::same_as<T, float> ? 0x00200000ULL : 0x0004000000000000ULL);
            if (aMagnitude <= kLastTinyOverflow || ((a & Arithmetic::kSign) == 0 && aMagnitude >= kFirstOverflow))
            {
                return value(Arithmetic::kInfinity | (a & Arithmetic::kSign));
            }
        }
        else
        {
            constexpr auto kFirstOverflow =
                static_cast<Bits>(std::same_as<T, float> ? 0x7c44af8eULL : 0x7f5754d9278b51a8ULL);
            if ((a & Arithmetic::kSign) == 0 && aMagnitude >= kFirstOverflow)
            {
                return value(Arithmetic::kInfinity);
            }
        }
        const auto x = widen<T>(aMagnitude);
        if ((a & Arithmetic::kSign) == 0 && (x == 1 || x == 2))
        {
            return Operation == MathFunction::Tgamma ? T{1} : T{0};
        }
        if ((a & Arithmetic::kSign) == 0 && x > 1e300)
        {
            if constexpr (Operation == MathFunction::Tgamma)
            {
                return value(Arithmetic::kInfinity);
            }
            const auto factor = subtract(composedLogarithm({x, 0}), {1, 0});
            const auto half = calculate<FloatingOperation::Multiply>(x, 0.5);
            // The certified input cut excludes overflow. Scale before the
            // product to keep its intermediate finite as well.
            return value(
                std::min<Bits>(finishDouble<T>(multiply({half, 0}, factor), 1), Arithmetic::kInfinity - Bits{1}));
        }
        Double logarithm;
        Bits sign = 0;
        if ((a & Arithmetic::kSign) == 0)
        {
            logarithm = positiveLogGamma(x, Operation == MathFunction::Lgamma);
        }
        else
        {
            bool integral = false;
            static_cast<void>(oddInteger<T>(aMagnitude, integral));
            if (integral)
            {
                return std::unexpected(Operation == MathFunction::Lgamma ? MathError::Pole : MathError::Domain);
            }
            if (x < 0.5)
            {
                logarithm =
                    subtract(logGammaNearOne({-x, 0}, Operation == MathFunction::Lgamma), composedLogarithm({x, 0}));
                sign = Arithmetic::kSign;
            }
            else
            {
                const auto modulo =
                    remainder<double>(std::bit_cast<std::uint64_t>(x), std::bit_cast<std::uint64_t>(2.0), false);
                const auto residue = std::bit_cast<double>(modulo);
                sign = residue < 1 ? Arithmetic::kSign : Bits{0};
                auto fractional = residue < 1 ? residue : calculate<FloatingOperation::Subtract>(residue, 1);
                if (fractional > 0.5)
                {
                    fractional = calculate<FloatingOperation::Subtract>(1, fractional);
                }
                const auto angle = multiply({fractional, 0}, kPi);
                const auto sine = multiply(angle, compensatedPolynomial(multiply(angle, angle), kSineSeries));
                // Rounding x+1 across a binade can discard an input bit that
                // dominates lgamma near a zero. Use Gamma(x+1)=x*Gamma(x).
                logarithm =
                    subtract(subtract(kLogPi, composedLogarithm(sine)),
                             add(positiveLogGamma(x, Operation == MathFunction::Lgamma), composedLogarithm({x, 0})));
            }
        }
        if constexpr (Operation == MathFunction::Lgamma)
        {
            const auto result = finishDouble<T>(logarithm);
            return value(result == Arithmetic::kInfinity ? Arithmetic::kInfinity - Bits{1} : result);
        }
        else
        {
            return value(std::min<Bits>(exponentialProduct<T>(logarithm), Arithmetic::kInfinity - Bits{1}) | sign);
        }
    }
    else if constexpr (Operation == MathFunction::Logb)
    {
        if (isNan<T>(a))
        {
            return value(Arithmetic::kNan);
        }
        if (aMagnitude == 0)
        {
            return std::unexpected(MathError::Pole);
        }
        if (aMagnitude == Arithmetic::kInfinity)
        {
            return value(Arithmetic::kInfinity);
        }
        return static_cast<T>(Arithmetic::decode(aMagnitude).exponent);
    }
    else if constexpr (Operation == MathFunction::Fdim)
    {
        if (isNan<T>(a) || isNan<T>(b))
        {
            return value(Arithmetic::kNan);
        }
        return less<T>(b, a) ? value(Arithmetic::add(a, b ^ Arithmetic::kSign)) : T{0};
    }
    else if constexpr (Operation == MathFunction::Fmin || Operation == MathFunction::Fmax)
    {
        if (isNan<T>(a))
        {
            return isNan<T>(b) ? value(Arithmetic::kNan) : second;
        }
        if (isNan<T>(b))
        {
            return first;
        }
        if (aMagnitude == 0 && bMagnitude == 0)
        {
            return value(Operation == MathFunction::Fmin ? (a | b) & Arithmetic::kSign : (a & b) & Arithmetic::kSign);
        }
        return (Operation == MathFunction::Fmin ? less<T>(b, a) : less<T>(a, b)) ? second : first;
    }
    else if constexpr (Operation == MathFunction::Asin || Operation == MathFunction::Acos)
    {
        if (mathDetails::isNan<T>(a))
        {
            return value(Arithmetic::kNan);
        }
        constexpr Bits kOne = static_cast<Bits>(Arithmetic::kBias) << Arithmetic::kFractionBits;
        if (aMagnitude > kOne)
        {
            return std::unexpected(MathError::Domain);
        }
        const bool arcsine = Operation == MathFunction::Asin;
        if (aMagnitude == 0)
        {
            return arcsine ? first : value(mathDetails::finishDouble<T>(mathDetails::kHalfPi));
        }
        if (aMagnitude == kOne)
        {
            return value(arcsine ? mathDetails::finishDouble<T>(mathDetails::kHalfPi) | (a & Arithmetic::kSign)
                         : (a & Arithmetic::kSign) == 0 ? Bits{0}
                                                        : mathDetails::finishDouble<T>(mathDetails::kPi));
        }
        using DoubleArithmetic = mathDetails::Binary<double>;
        const auto input = mathDetails::widen<T>(aMagnitude);
        const auto inputBits = std::bit_cast<std::uint64_t>(input);
        const auto radicand = *mathDetails::fused<double>(
            inputBits, inputBits | DoubleArithmetic::kSign, std::bit_cast<std::uint64_t>(1.0));
        const auto root = std::bit_cast<double>(mathDetails::squareRoot<double>(radicand));
        auto result = arcsine ? mathDetails::angleRatio(input, root) : mathDetails::angleRatio(root, input);
        if (!arcsine && (a & Arithmetic::kSign) != 0)
        {
            result = mathDetails::subtract(mathDetails::kPi, result);
        }
        return value(mathDetails::finishDouble<T>(result) | (arcsine ? a & Arithmetic::kSign : Bits{0}));
    }
    else
    {
        return std::unexpected(MathError::InvalidOperation);
    }
}

} // namespace mathDetails

template <MathFunction Operation, mathDetails::Float T>
    requires(totalFloatingMath(Operation))
[[nodiscard]] inline T mathFunctionValue(T first, T second = T{}, T third = T{}) noexcept
{
    return mathDetails::evaluateMath<Operation>(first, second, third, false);
}

template <MathFunction Operation, typename T>
    requires(mathDetails::Integer<T> || mathDetails::Float<T>)
[[nodiscard]] constexpr std::expected<T, MathError>
mathFunction(T first, T second = T{}, T third = T{}, bool wrapping = false) noexcept(mathDetails::Integer<T> ||
                                                                                     Operation != MathFunction::Pow)
{
    return mathDetails::evaluateMath<Operation>(first, second, third, wrapping);
}

template <typename T>
    requires(mathDetails::Integer<T> || mathDetails::Float<T>)
[[nodiscard]] constexpr std::expected<T, MathError>
mathFunction(MathFunction operation, T first, T second = T{}, T third = T{}, bool wrapping = false) noexcept(
    mathDetails::Integer<T>)
{
    switch (operation)
    {
    case MathFunction::Abs:
        return mathFunction<MathFunction::Abs>(first, second, third, wrapping);
    case MathFunction::Min:
        return mathFunction<MathFunction::Min>(first, second, third, wrapping);
    case MathFunction::Max:
        return mathFunction<MathFunction::Max>(first, second, third, wrapping);
    case MathFunction::Clamp:
        return mathFunction<MathFunction::Clamp>(first, second, third, wrapping);
    case MathFunction::Gcd:
        return mathFunction<MathFunction::Gcd>(first, second, third, wrapping);
    case MathFunction::Lcm:
        return mathFunction<MathFunction::Lcm>(first, second, third, wrapping);
    case MathFunction::Midpoint:
        return mathFunction<MathFunction::Midpoint>(first, second, third, wrapping);
    case MathFunction::Sqrt:
        return mathFunction<MathFunction::Sqrt>(first, second, third, wrapping);
    case MathFunction::CopySign:
        return mathFunction<MathFunction::CopySign>(first, second, third, wrapping);
    case MathFunction::NextAfter:
        return mathFunction<MathFunction::NextAfter>(first, second, third, wrapping);
    case MathFunction::Fmod:
        return mathFunction<MathFunction::Fmod>(first, second, third, wrapping);
    case MathFunction::Remainder:
        return mathFunction<MathFunction::Remainder>(first, second, third, wrapping);
    case MathFunction::Fma:
        return mathFunction<MathFunction::Fma>(first, second, third, wrapping);
    case MathFunction::Lerp:
        return mathFunction<MathFunction::Lerp>(first, second, third, wrapping);
    case MathFunction::Hypot:
        return mathFunction<MathFunction::Hypot>(first, second, third, wrapping);
    case MathFunction::Cbrt:
        return mathFunction<MathFunction::Cbrt>(first, second, third, wrapping);
    case MathFunction::Exp:
        return mathFunction<MathFunction::Exp>(first, second, third, wrapping);
    case MathFunction::Exp2:
        return mathFunction<MathFunction::Exp2>(first, second, third, wrapping);
    case MathFunction::Expm1:
        return mathFunction<MathFunction::Expm1>(first, second, third, wrapping);
    case MathFunction::Log:
        return mathFunction<MathFunction::Log>(first, second, third, wrapping);
    case MathFunction::Log2:
        return mathFunction<MathFunction::Log2>(first, second, third, wrapping);
    case MathFunction::Log10:
        return mathFunction<MathFunction::Log10>(first, second, third, wrapping);
    case MathFunction::Log1p:
        return mathFunction<MathFunction::Log1p>(first, second, third, wrapping);
    case MathFunction::Pow:
        return mathFunction<MathFunction::Pow>(first, second, third, wrapping);
    case MathFunction::Sin:
        return mathFunction<MathFunction::Sin>(first, second, third, wrapping);
    case MathFunction::Cos:
        return mathFunction<MathFunction::Cos>(first, second, third, wrapping);
    case MathFunction::Tan:
        return mathFunction<MathFunction::Tan>(first, second, third, wrapping);
    case MathFunction::Asin:
        return mathFunction<MathFunction::Asin>(first, second, third, wrapping);
    case MathFunction::Acos:
        return mathFunction<MathFunction::Acos>(first, second, third, wrapping);
    case MathFunction::Atan:
        return mathFunction<MathFunction::Atan>(first, second, third, wrapping);
    case MathFunction::Atan2:
        return mathFunction<MathFunction::Atan2>(first, second, third, wrapping);
    case MathFunction::Sinh:
        return mathFunction<MathFunction::Sinh>(first, second, third, wrapping);
    case MathFunction::Cosh:
        return mathFunction<MathFunction::Cosh>(first, second, third, wrapping);
    case MathFunction::Tanh:
        return mathFunction<MathFunction::Tanh>(first, second, third, wrapping);
    case MathFunction::Asinh:
        return mathFunction<MathFunction::Asinh>(first, second, third, wrapping);
    case MathFunction::Acosh:
        return mathFunction<MathFunction::Acosh>(first, second, third, wrapping);
    case MathFunction::Atanh:
        return mathFunction<MathFunction::Atanh>(first, second, third, wrapping);
    case MathFunction::Erf:
        return mathFunction<MathFunction::Erf>(first, second, third, wrapping);
    case MathFunction::Erfc:
        return mathFunction<MathFunction::Erfc>(first, second, third, wrapping);
    case MathFunction::Tgamma:
        return mathFunction<MathFunction::Tgamma>(first, second, third, wrapping);
    case MathFunction::Lgamma:
        return mathFunction<MathFunction::Lgamma>(first, second, third, wrapping);
    case MathFunction::Logb:
        return mathFunction<MathFunction::Logb>(first, second, third, wrapping);
    case MathFunction::Fdim:
        return mathFunction<MathFunction::Fdim>(first, second, third, wrapping);
    case MathFunction::Fmin:
        return mathFunction<MathFunction::Fmin>(first, second, third, wrapping);
    case MathFunction::Fmax:
        return mathFunction<MathFunction::Fmax>(first, second, third, wrapping);
    default:
        return std::unexpected(MathError::InvalidOperation);
    }
}

template <mathDetails::Float T>
[[nodiscard]] inline std::expected<T, MathError>
mathFunction(MathFunction operation, T first, T second, T third, bool wrapping, MathEvaluationContext evaluation)
{
    if (operation == MathFunction::Pow)
    {
        return mathDetails::powerValue(first, second, evaluation);
    }
    return mathFunction(operation, first, second, third, wrapping);
}
} // namespace litrity::runtime
