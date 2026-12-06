#pragma once

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

namespace litrity::runtime
{
enum class FloatingOperation : std::uint8_t
{
    Add,
    Subtract,
    Multiply,
    Divide
};

namespace detail
{
inline std::uint64_t shiftRightJam(std::uint64_t value, std::uint32_t distance) noexcept
{
    if (distance == 0)
    {
        return value;
    }
    if (distance >= 64)
    {
        return value != 0;
    }
    return (value >> distance) | ((value & ((std::uint64_t{1} << distance) - 1)) != 0);
}

struct WideProduct
{
    std::uint64_t low;
    std::uint64_t high;
};

inline WideProduct multiplySignificands(std::uint64_t left, std::uint64_t right) noexcept
{
    constexpr auto kMask = std::uint64_t{0xffffffff};
    const std::uint64_t low = (left & kMask) * (right & kMask);
    const std::uint64_t first = (left >> 32) * (right & kMask);
    const std::uint64_t second = (left & kMask) * (right >> 32);
    const std::uint64_t middle = (low >> 32) + (first & kMask) + (second & kMask);
    return {static_cast<std::uint64_t>((middle << 32) | (low & kMask)),
            static_cast<std::uint64_t>((left >> 32) * (right >> 32) + (first >> 32) + (second >> 32) + (middle >> 32))};
}

template <typename Float> struct BinaryArithmetic
{
    static_assert(std::is_same_v<Float, float> || std::is_same_v<Float, double>);
    static_assert(std::numeric_limits<Float>::is_iec559);
    static_assert(std::numeric_limits<Float>::radix == 2);
    static_assert((sizeof(Float) == 4 && std::numeric_limits<Float>::digits == 24) ||
                  (sizeof(Float) == 8 && std::numeric_limits<Float>::digits == 53));
    using Bits = std::conditional_t<sizeof(Float) == 4, std::uint32_t, std::uint64_t>;
    static constexpr std::uint32_t kFractionBits = std::numeric_limits<Float>::digits - 1;
    static constexpr std::int32_t kBias = std::numeric_limits<Float>::max_exponent - 1;
    static constexpr Bits kSign = Bits{1} << (sizeof(Bits) * 8 - 1);
    static constexpr Bits kHidden = Bits{1} << kFractionBits;
    static constexpr Bits kFractionMask = kHidden - 1;
    static constexpr Bits kInfinity = static_cast<Bits>(2 * kBias + 1) << kFractionBits;
    static constexpr Bits kNan = kInfinity | (kHidden >> 1);

    struct Normalized
    {
        std::uint64_t significand;
        std::int32_t exponent;
    };

    static Normalized decode(Bits magnitude) noexcept
    {
        const auto exponent = static_cast<std::int32_t>(magnitude >> kFractionBits);
        const Bits fraction = magnitude & kFractionMask;
        if (exponent != 0)
        {
            return {static_cast<std::uint64_t>(kHidden | fraction), static_cast<std::int32_t>(exponent - kBias)};
        }
        // Only nonzero finite values reach normalization.
        const std::uint32_t shift = kFractionBits + 1 - static_cast<std::uint32_t>(std::bit_width(fraction));
        const std::uint64_t significand = static_cast<std::uint64_t>(fraction) << shift;
        const std::int32_t normalizedExponent = 1 - kBias - static_cast<std::int32_t>(shift);
        return {significand, normalizedExponent};
    }

    static Bits round(Bits resultSign, std::int32_t exponent, std::uint64_t significand) noexcept
    {
        if (significand == 0)
        {
            return resultSign;
        }
        const std::int32_t normalization =
            static_cast<std::int32_t>(std::bit_width(significand)) - static_cast<std::int32_t>(kFractionBits + 4);
        if (normalization > 0)
        {
            significand = shiftRightJam(significand, static_cast<std::uint32_t>(normalization));
        }
        else
        {
            significand <<= static_cast<std::uint32_t>(-normalization);
        }
        exponent += normalization;
        constexpr std::int32_t minimum = 1 - kBias;
        if (exponent < minimum)
        {
            significand = shiftRightJam(significand, static_cast<std::uint32_t>(minimum - exponent));
            exponent = minimum;
        }
        const std::uint64_t remainder = significand & 7;
        std::uint64_t rounded = significand >> 3;
        if (remainder > 4 || (remainder == 4 && (rounded & 1) != 0))
        {
            ++rounded;
        }
        if (rounded >= (std::uint64_t{1} << (kFractionBits + 1)))
        {
            rounded >>= 1;
            ++exponent;
        }
        if (exponent > kBias)
        {
            return resultSign | kInfinity;
        }
        const auto field = rounded >= kHidden ? static_cast<Bits>(exponent + kBias) : Bits{0};
        return resultSign | (field << kFractionBits) | (static_cast<Bits>(rounded) & kFractionMask);
    }

    static Bits add(Bits left, Bits right) noexcept
    {
        Bits leftMagnitude = left & ~kSign;
        Bits rightMagnitude = right & ~kSign;
        if (leftMagnitude > kInfinity || rightMagnitude > kInfinity)
        {
            return kNan;
        }
        if (leftMagnitude == kInfinity)
        {
            return rightMagnitude == kInfinity && ((left ^ right) & kSign) != 0 ? kNan : left;
        }
        if (rightMagnitude == kInfinity)
        {
            return right;
        }
        if (leftMagnitude == 0 && rightMagnitude == 0)
        {
            return left & right & kSign;
        }
        if (leftMagnitude == 0)
        {
            return right;
        }
        if (rightMagnitude == 0)
        {
            return left;
        }
        if (leftMagnitude < rightMagnitude)
        {
            std::swap(left, right);
            std::swap(leftMagnitude, rightMagnitude);
        }
        const auto first = decode(leftMagnitude);
        const auto second = decode(rightMagnitude);
        const auto aligned =
            shiftRightJam(second.significand << 3, static_cast<std::uint32_t>(first.exponent - second.exponent));
        const std::uint64_t leading = first.significand << 3;
        const bool subtract = ((left ^ right) & kSign) != 0;
        const std::uint64_t result = subtract ? leading - aligned : leading + aligned;
        // Exact cancellation uses positive zero in nearest-even mode.
        return result == 0 ? Bits{0} : round(left & kSign, first.exponent, result);
    }

    static Bits multiply(Bits left, Bits right) noexcept
    {
        const Bits resultSign = (left ^ right) & kSign;
        const Bits leftMagnitude = left & ~kSign;
        const Bits rightMagnitude = right & ~kSign;
        if (leftMagnitude > kInfinity || rightMagnitude > kInfinity)
        {
            return kNan;
        }
        if (leftMagnitude == kInfinity || rightMagnitude == kInfinity)
        {
            return leftMagnitude == 0 || rightMagnitude == 0 ? kNan : resultSign | kInfinity;
        }
        if (leftMagnitude == 0 || rightMagnitude == 0)
        {
            return resultSign;
        }
        const auto first = decode(leftMagnitude);
        const auto second = decode(rightMagnitude);
        const auto product = multiplySignificands(first.significand, second.significand);
        const std::uint32_t width = product.high != 0 ? 64 + static_cast<std::uint32_t>(std::bit_width(product.high))
                                                      : static_cast<std::uint32_t>(std::bit_width(product.low));
        // Normalized binary32/64 products require only 20..50 discarded bits.
        const std::uint32_t shift = width - (kFractionBits + 4);
        const std::uint64_t significand = (product.high << (64 - shift)) | (product.low >> shift) |
                                          ((product.low & ((std::uint64_t{1} << shift) - 1)) != 0);
        const std::int32_t exponent = first.exponent + second.exponent + static_cast<std::int32_t>(width) -
                                      static_cast<std::int32_t>(2 * kFractionBits + 1);
        return round(resultSign, exponent, significand);
    }

    static Bits divide(Bits left, Bits right) noexcept
    {
        const Bits resultSign = (left ^ right) & kSign;
        const Bits leftMagnitude = left & ~kSign;
        const Bits rightMagnitude = right & ~kSign;
        if (leftMagnitude > kInfinity || rightMagnitude > kInfinity ||
            (leftMagnitude == kInfinity && rightMagnitude == kInfinity) || (leftMagnitude == 0 && rightMagnitude == 0))
        {
            return kNan;
        }
        if (leftMagnitude == kInfinity || rightMagnitude == 0)
        {
            return resultSign | kInfinity;
        }
        if (rightMagnitude == kInfinity || leftMagnitude == 0)
        {
            return resultSign;
        }
        const auto first = decode(leftMagnitude);
        const auto second = decode(rightMagnitude);
        std::int32_t exponent = first.exponent - second.exponent;
        auto numerator = first.significand;
        if (numerator < second.significand)
        {
            numerator <<= 1;
            --exponent;
        }
        std::uint64_t remainder = numerator - second.significand;
        std::uint64_t significand = 1;
        std::uint32_t remaining = kFractionBits + 3;
        while (remaining != 0)
        {
            if (remainder == 0)
            {
                significand <<= remaining;
                break;
            }
            // The remainder is below the normalized (fractionBits + 1)-bit
            // divisor. This chunk bound keeps the extended dividend in uint64_t.
            const std::uint32_t chunk = std::min<std::uint32_t>(remaining, 63 - kFractionBits);
            const std::uint64_t extended = remainder << chunk;
            const std::uint64_t digit = extended / second.significand;
            remainder = extended - digit * second.significand;
            significand = (significand << chunk) | digit;
            remaining -= chunk;
        }
        significand |= remainder != 0;
        return round(resultSign, exponent, significand);
    }

    static Bits calculate(FloatingOperation operation, Bits left, Bits right) noexcept
    {
        switch (operation)
        {
        case FloatingOperation::Add:
            return add(left, right);
        case FloatingOperation::Subtract:
            return add(left, right ^ kSign);
        case FloatingOperation::Multiply:
            return multiply(left, right);
        case FloatingOperation::Divide:
            return divide(left, right);
        default:
            return kNan;
        }
    }
};
} // namespace detail

// Binary64 -> binary32 rounded once, including subnormal and overflow edges.
// A built-in narrowing cast outside the finite destination range is not a
// portable operation. Integer guard/round/sticky bits avoid that undefined case
// and do not inherit the calling thread's rounding or flush-to-zero controls.
[[nodiscard]] inline float narrowFloating(double value) noexcept
{
    using Source = detail::BinaryArithmetic<double>;
    using Destination = detail::BinaryArithmetic<float>;
    const auto bits = std::bit_cast<std::uint64_t>(value);
    const std::uint64_t magnitude = bits & ~Source::kSign;
    const std::uint32_t sign = static_cast<std::uint32_t>(bits >> 32) & Destination::kSign;
    if (magnitude >= Source::kInfinity)
    {
        return std::bit_cast<float>(static_cast<std::uint32_t>(
            sign | (magnitude == Source::kInfinity ? Destination::kInfinity : Destination::kNan)));
    }
    constexpr std::int32_t kBiasDifference = Source::kBias - Destination::kBias;
    constexpr std::uint32_t kMinimumRoundingExponent = kBiasDifference - Destination::kFractionBits;
    constexpr std::uint32_t kMaximumFiniteExponent = kBiasDifference + 2 * Destination::kBias;
    constexpr std::uint32_t kPrecisionDifference = Source::kFractionBits - Destination::kFractionBits;
    const auto exponent = static_cast<std::uint32_t>(magnitude >> Source::kFractionBits);
    // Below half of the minimum binary32 subnormal, every binary64 value rounds
    // to zero. This also covers signed zero and binary64 subnormals.
    if (exponent < kMinimumRoundingExponent)
    {
        return std::bit_cast<float>(sign);
    }
    if (exponent > kMaximumFiniteExponent)
    {
        return std::bit_cast<float>(static_cast<std::uint32_t>(sign | Destination::kInfinity));
    }
    const std::int32_t destinationExponent = static_cast<std::int32_t>(exponent) - kBiasDifference;
    const std::uint32_t shift = destinationExponent <= 0
                                    ? kPrecisionDifference + static_cast<std::uint32_t>(1 - destinationExponent)
                                    : kPrecisionDifference;
    // The exponent bounds prove shift is 29..53; the implicit leading bit is
    // retained before rounding. A carry naturally enters the next exponent.
    const std::uint64_t significand = (magnitude & Source::kFractionMask) | Source::kHidden;
    const std::uint64_t unit = std::uint64_t{1} << shift;
    const std::uint64_t discarded = significand & (unit - 1);
    std::uint64_t rounded = significand >> shift;
    if (discarded > unit / 2 || (discarded == unit / 2 && (rounded & 1) != 0))
    {
        ++rounded;
    }
    const std::uint32_t prefix = destinationExponent > 0
                                     ? static_cast<std::uint32_t>(destinationExponent - 1) << Destination::kFractionBits
                                     : 0U;
    return std::bit_cast<float>(static_cast<std::uint32_t>(sign | (prefix + static_cast<std::uint32_t>(rounded))));
}

// The caller installs the canonical environment. A typed output prevents the
// return ABI from inserting another rounding step. Excess-precision targets
// round integer significands once, including the final subnormal shift.
template <FloatingOperation Operation, typename Float, typename Result>
void calculateFloating(Float left, Float right, Result& result) noexcept
{
    static_assert(std::is_same_v<Float, std::remove_cv_t<Result>>);
    static_assert(Operation == FloatingOperation::Add || Operation == FloatingOperation::Subtract ||
                  Operation == FloatingOperation::Multiply || Operation == FloatingOperation::Divide);
    using Binary = detail::BinaryArithmetic<Float>;
    using Bits = typename Binary::Bits;
    const auto leftBits = std::bit_cast<Bits>(left);
    const auto rightBits = std::bit_cast<Bits>(right);
    if constexpr (FLT_EVAL_METHOD == 0 || (FLT_EVAL_METHOD == 1 && std::is_same_v<Float, double>))
    {
        const Bits leftMagnitude = leftBits & ~Binary::kSign;
        const Bits rightMagnitude = rightBits & ~Binary::kSign;
        const auto leftExponent = static_cast<std::int32_t>(leftMagnitude >> Binary::kFractionBits);
        const auto rightExponent = static_cast<std::int32_t>(rightMagnitude >> Binary::kFractionBits);
        bool useIntegerArithmetic = leftMagnitude >= Binary::kInfinity || rightMagnitude >= Binary::kInfinity;
        // ISO C++ does not license evaluating native division by zero first and
        // inspecting the result afterwards. The bounded integer engine also
        // handles possible finite overflow, leaving only proven finite native
        // operations. Conservative exponent bounds avoid a floating precheck.
        switch (Operation)
        {
        case FloatingOperation::Add:
        case FloatingOperation::Subtract:
            // This threshold includes the top finite exponent and every
            // nonfinite value, so separate special-value tests are redundant.
            useIntegerArithmetic = std::max(leftMagnitude, rightMagnitude) >=
                                   (static_cast<Bits>(2 * Binary::kBias) << Binary::kFractionBits);
            break;
        case FloatingOperation::Multiply:
            useIntegerArithmetic |= leftExponent + rightExponent > 3 * Binary::kBias - 2;
            break;
        default: // Divide is the remaining admitted operation.
            useIntegerArithmetic |= rightExponent == 0 || leftExponent - rightExponent >= Binary::kBias;
            break;
        }
        if (useIntegerArithmetic)
        {
            result = std::bit_cast<Float>(Binary::calculate(Operation, leftBits, rightBits));
            return;
        }
        switch (Operation)
        {
        case FloatingOperation::Add:
            result = left + right;
            break;
        case FloatingOperation::Subtract:
            result = left - right;
            break;
        case FloatingOperation::Multiply:
            result = left * right;
            break;
        default: // Divide
            result = left / right;
            break;
        }
    }
    else
    {
        result = std::bit_cast<Float>(Binary::calculate(Operation, leftBits, rightBits));
    }
}
} // namespace litrity::runtime
