#pragma once

#include "Runtime/ComplexTranscendentals.h"
#include "Runtime/ComplexTypes.h"
#include "Runtime/StandardMath.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <type_traits>

namespace litrity::runtime
{
namespace complexDetails
{
template <mathDetails::Float T> using Binary = detail::BinaryArithmetic<T>;
template <mathDetails::Float T> using Bits = typename Binary<T>::Bits;

template <mathDetails::Float T> [[nodiscard]] constexpr Bits<T> magnitude(Bits<T> value) noexcept
{
    return value & ~Binary<T>::kSign;
}

template <mathDetails::Float T> [[nodiscard]] constexpr T value(Bits<T> bits) noexcept
{
    return std::bit_cast<T>(magnitude<T>(bits) > Binary<T>::kInfinity ? Binary<T>::kNan : bits);
}

template <mathDetails::Float T> [[nodiscard]] constexpr ComplexValue<T> pair(Bits<T> real, Bits<T> imaginary) noexcept
{
    return {value<T>(real), value<T>(imaginary)};
}

template <FloatingOperation Operation, mathDetails::Float T>
[[nodiscard]] Bits<T> arithmetic(Bits<T> first, Bits<T> second) noexcept
{
    T result{};
    calculateFloating<Operation>(std::bit_cast<T>(first), std::bit_cast<T>(second), result);
    return std::bit_cast<Bits<T>>(result);
}

template <mathDetails::Float T>
[[nodiscard]] constexpr Bits<T> zeroProductSum(Bits<T> a, Bits<T> b, Bits<T> c, Bits<T> d, bool subtract) noexcept
{
    // Exact cancellation of nonzero products is +0. If both products are
    // zero, ordinary nearest-even addition retains -0 only for two -0 terms.
    if ((magnitude<T>(a) == 0 || magnitude<T>(b) == 0) && (magnitude<T>(c) == 0 || magnitude<T>(d) == 0))
    {
        return (a ^ b) & (c ^ d ^ (subtract ? Binary<T>::kSign : Bits<T>{0})) & Binary<T>::kSign;
    }
    return 0;
}

template <mathDetails::Float T>
[[nodiscard]] Bits<T> roundProductSum(
    mathDetails::Wide first, mathDetails::Wide second, Bits<T> sign, Bits<T> otherSign, std::int32_t scale) noexcept
{
    if (sign == otherSign)
    {
        first = mathDetails::add(first, second);
    }
    else if (mathDetails::less(first, second))
    {
        first = mathDetails::subtract(second, first);
        sign = otherSign;
    }
    else
    {
        first = mathDetails::subtract(first, second);
    }
    if constexpr (std::same_as<T, double>)
    {
        if (first.high != 0)
        {
            const auto leading = static_cast<std::uint32_t>(std::countl_zero(first.high));
            const auto field =
                static_cast<std::uint32_t>(scale + 127 - static_cast<std::int32_t>(leading) + Binary<T>::kBias);
            if (field - 1U < 2046U)
            {
                // Pack a normal result directly. Eleven low bits of the top
                // word and the rest of the lower word decide the sole rounding.
                const auto top = (first.high << leading) | ((first.low >> 1) >> (63 - leading));
                const auto kept = top >> 11;
                const auto remainder = top & 2047;
                const auto up =
                    remainder > 1024 || (remainder == 1024 && ((first.low << leading) != 0 || (kept & 1) != 0));
                return sign | ((static_cast<std::uint64_t>(field - 1) << 52) + kept + up);
            }
        }
    }
    const auto width = static_cast<std::int32_t>(mathDetails::width(first));
    return width == 0 ? Bits<T>{0} : mathDetails::roundWide<T>(sign, scale + width - 1, first);
}

template <mathDetails::Float T>
[[nodiscard]] Bits<T> productSum(Bits<T> a, Bits<T> b, Bits<T> c, Bits<T> d, bool subtract = false) noexcept
{
    const auto firstZero = magnitude<T>(a) == 0 || magnitude<T>(b) == 0;
    const auto secondZero = magnitude<T>(c) == 0 || magnitude<T>(d) == 0;
    if (firstZero)
    {
        return secondZero
                   ? zeroProductSum<T>(a, b, c, d, subtract)
                   : arithmetic<FloatingOperation::Multiply, T>(c ^ (subtract ? Binary<T>::kSign : Bits<T>{0}), d);
    }
    if (secondZero)
    {
        return arithmetic<FloatingOperation::Multiply, T>(a, b);
    }
    const auto x = Binary<T>::decode(magnitude<T>(a));
    const auto y = Binary<T>::decode(magnitude<T>(b));
    const auto z = Binary<T>::decode(magnitude<T>(c));
    const auto w = Binary<T>::decode(magnitude<T>(d));
    const auto firstExponent = x.exponent + y.exponent;
    const auto secondExponent = z.exponent + w.exponent;
    const auto difference = firstExponent - secondExponent;
    // Each exact product uses at most 2*(F+1) bits. This guard leaves room
    // for exact alignment and the sum's carry in two unsigned limbs. No
    // rounded floating intermediate or approximate error bound is involved.
    constexpr auto kAlignment = 127 - 2 * static_cast<std::int32_t>(Binary<T>::kFractionBits + 1);
    if (difference >= -kAlignment && difference <= kAlignment)
    {
        const auto firstProduct = detail::multiplySignificands(x.significand, y.significand);
        const auto secondProduct = detail::multiplySignificands(z.significand, w.significand);
        auto first = mathDetails::Wide{firstProduct.low, firstProduct.high};
        auto second = mathDetails::Wide{secondProduct.low, secondProduct.high};
        if (difference >= 0)
        {
            first = mathDetails::left(first, static_cast<std::uint32_t>(difference));
        }
        else
        {
            second = mathDetails::left(second, static_cast<std::uint32_t>(-difference));
        }
        const auto sign = (a ^ b) & Binary<T>::kSign;
        const auto otherSign = (c ^ d ^ (subtract ? Binary<T>::kSign : Bits<T>{0})) & Binary<T>::kSign;
        const auto scale =
            std::min(firstExponent, secondExponent) - 2 * static_cast<std::int32_t>(Binary<T>::kFractionBits);
        return roundProductSum<T>(first, second, sign, otherSign, scale);
    }
    mathDetails::ExactSum<T> sum;
    sum.addProduct(a, b);
    sum.addProduct(c, d, subtract);
    return sum.finish() | zeroProductSum<T>(a, b, c, d, subtract);
}

// Fixed binary32/binary64 exponents bound the exact sum of two products.
// Two extra limbs allow quotient guard bits after alignment. This private
// integer scratch never allocates and reads only its initialized prefix.
template <mathDetails::Float T> class Natural
{
    static constexpr std::size_t kLimbs = (4 * Binary<T>::kBias + 4 * Binary<T>::kFractionBits + 64) / 64 + 2;
    std::array<std::uint64_t, kLimbs> limbs_{};
    std::size_t count_ = 0;

    void trim() noexcept
    {
        while (count_ != 0 && limbs_[count_ - 1] == 0)
        {
            --count_;
        }
    }

public:
    [[nodiscard]] std::size_t lowZeroLimbs() const noexcept
    {
        std::size_t count = 0;
        while (count < count_ && limbs_[count] == 0)
        {
            ++count;
        }
        return count;
    }

    void removeLowLimbs(std::size_t amount) noexcept
    {
        if (amount == 0)
        {
            return;
        }
        const auto remaining = count_ - amount;
        for (std::size_t index = 0; index < remaining; ++index)
        {
            limbs_[index] = limbs_[index + amount];
        }
        std::fill(limbs_.begin() + static_cast<std::ptrdiff_t>(remaining),
                  limbs_.begin() + static_cast<std::ptrdiff_t>(count_),
                  std::uint64_t{0});
        count_ = remaining;
    }

    void shiftRightOne() noexcept
    {
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto high = index + 1 < count_ ? limbs_[index + 1] << 63 : std::uint64_t{0};
            limbs_[index] = (limbs_[index] >> 1) | high;
        }
        trim();
    }

    void product(Bits<T> a, Bits<T> b) noexcept
    {
        a = magnitude<T>(a);
        b = magnitude<T>(b);
        if (a == 0 || b == 0)
        {
            return;
        }
        const auto x = Binary<T>::decode(a);
        const auto y = Binary<T>::decode(b);
        const auto product = detail::multiplySignificands(x.significand, y.significand);
        constexpr auto kBase = 2 - 2 * Binary<T>::kBias - 4 * static_cast<std::int32_t>(Binary<T>::kFractionBits);
        const auto shift = static_cast<std::uint32_t>(x.exponent + y.exponent -
                                                      2 * static_cast<std::int32_t>(Binary<T>::kFractionBits) - kBase);
        const auto index = static_cast<std::size_t>(shift / 64);
        const auto offset = shift % 64;
        limbs_[index] = product.low << offset;
        if (offset == 0)
        {
            limbs_[index + 1] = product.high;
            count_ = index + 2;
        }
        else
        {
            limbs_[index + 1] = (product.high << offset) | (product.low >> (64 - offset));
            limbs_[index + 2] = product.high >> (64 - offset);
            count_ = index + 3;
        }
        trim();
    }

    [[nodiscard]] std::uint32_t width() const noexcept
    {
        return count_ == 0 ? 0 : static_cast<std::uint32_t>((count_ - 1) * 64 + std::bit_width(limbs_[count_ - 1]));
    }

    [[nodiscard]] int compare(const Natural& other) const noexcept
    {
        if (count_ != other.count_)
        {
            return count_ < other.count_ ? -1 : 1;
        }
        for (auto index = count_; index != 0;)
        {
            --index;
            if (limbs_[index] != other.limbs_[index])
            {
                return limbs_[index] < other.limbs_[index] ? -1 : 1;
            }
        }
        return 0;
    }

    void add(const Natural& other) noexcept
    {
        const auto count = std::max(count_, other.count_);
        std::uint64_t carry = 0;
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto first = limbs_[index];
            const auto sum = first + other.limbs_[index];
            const auto result = sum + carry;
            carry = static_cast<std::uint64_t>(sum < first || result < sum);
            limbs_[index] = result;
        }
        count_ = count;
        if (carry != 0)
        {
            limbs_[count_++] = carry;
        }
    }

    void subtract(const Natural& other) noexcept
    {
        std::uint64_t borrow = 0;
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto first = limbs_[index];
            const auto second = other.limbs_[index];
            limbs_[index] = first - second - borrow;
            borrow = static_cast<std::uint64_t>(first < second || (borrow != 0 && first == second));
        }
        trim();
    }

    void shiftLeft(std::uint32_t amount) noexcept
    {
        if (count_ == 0 || amount == 0)
        {
            return;
        }
        const auto whole = static_cast<std::size_t>(amount / 64);
        const auto part = amount % 64;
        const auto count = count_ + whole + (part != 0 ? 1U : 0U);
        for (auto index = count; index != 0;)
        {
            --index;
            const auto source = index >= whole ? index - whole : kLimbs;
            const auto low = source < count_ ? limbs_[source] << part : std::uint64_t{0};
            const auto high =
                part != 0 && source != 0 && source <= count_ ? limbs_[source - 1] >> (64 - part) : std::uint64_t{0};
            limbs_[index] = low | high;
        }
        count_ = count;
        trim();
    }
};

template <mathDetails::Float T>
[[nodiscard]] Natural<T>
exactProducts(Bits<T> a, Bits<T> b, Bits<T> c, Bits<T> d, bool subtract, Bits<T>& sign) noexcept
{
    Natural<T> first;
    Natural<T> second;
    first.product(a, b);
    second.product(c, d);
    sign = (a ^ b) & Binary<T>::kSign;
    const auto otherSign = (c ^ d ^ (subtract ? Binary<T>::kSign : Bits<T>{0})) & Binary<T>::kSign;
    if (sign == otherSign)
    {
        first.add(second);
    }
    else if (first.compare(second) < 0)
    {
        second.subtract(first);
        first = second;
        sign = otherSign;
    }
    else
    {
        first.subtract(second);
    }
    if (first.width() == 0)
    {
        sign = zeroProductSum<T>(a, b, c, d, subtract);
    }
    return first;
}

template <mathDetails::Float T>
[[nodiscard]] Bits<T> quotient(Natural<T>& numerator, Natural<T> denominator, Bits<T> sign) noexcept
{
    if (numerator.width() == 0)
    {
        return sign;
    }
    // The common power of 2 cancels exactly. Ordinary values occupy only
    // two or three limbs after removing the absolute-exponent padding.
    const auto common = std::min(numerator.lowZeroLimbs(), denominator.lowZeroLimbs());
    numerator.removeLowLimbs(common);
    denominator.removeLowLimbs(common);
    auto exponent = static_cast<std::int32_t>(numerator.width()) - static_cast<std::int32_t>(denominator.width());
    auto comparison = exponent >= 0 ? denominator : numerator;
    comparison.shiftLeft(static_cast<std::uint32_t>(exponent >= 0 ? exponent : -exponent));
    const auto order = exponent >= 0 ? numerator.compare(comparison) : comparison.compare(denominator);
    if (order < 0)
    {
        --exponent;
    }
    if constexpr (std::is_same_v<T, double>)
    {
        // At half the least subnormal, nearest-even selects signed zero.
        // The initial width difference is exact for a power-of-two ratio,
        // so order == 0 identifies a tie even after exponent normalization.
        constexpr auto kHalfMinimum = -Binary<T>::kBias - static_cast<std::int32_t>(Binary<T>::kFractionBits);
        if (exponent <= kHalfMinimum)
        {
            return sign | static_cast<Bits<T>>(exponent == kHalfMinimum && order != 0);
        }
    }
    constexpr auto kTop = Binary<T>::kFractionBits + 3;
    const auto shift = static_cast<std::int32_t>(kTop) - exponent;
    if (shift >= 0)
    {
        numerator.shiftLeft(static_cast<std::uint32_t>(shift));
    }
    else
    {
        denominator.shiftLeft(static_cast<std::uint32_t>(-shift));
    }
    std::uint64_t significand = 0;
    denominator.shiftLeft(kTop);
    for (std::uint32_t position = kTop + 1; position != 0;)
    {
        --position;
        if (numerator.compare(denominator) >= 0)
        {
            numerator.subtract(denominator);
            significand |= std::uint64_t{1} << position;
        }
        // Until the final trial, the shifted denominator is divisible by
        // two. Reusing it avoids copying the entire scratch for every bit.
        denominator.shiftRightOne();
    }
    significand |= static_cast<std::uint64_t>(numerator.width() != 0);
    return Binary<T>::round(sign, exponent, significand);
}

// Express two nonzero normals in common units. Keeping each significand within
// 63 bits leaves space for the sum of two exact products in 127 bits.
struct AlignedDivisionPair
{
    std::uint64_t real;
    std::uint64_t imaginary;
    std::int32_t exponent;
};

[[nodiscard]] inline std::optional<AlignedDivisionPair> alignDivisionPair(std::uint64_t real,
                                                                          std::uint64_t imaginary) noexcept
{
    using Format = Binary<double>;
    const auto realExponent = static_cast<std::int32_t>(magnitude<double>(real) >> Format::kFractionBits);
    const auto imaginaryExponent = static_cast<std::int32_t>(magnitude<double>(imaginary) >> Format::kFractionBits);
    const auto exponent = std::min(realExponent, imaginaryExponent);
    if (exponent == 0 || std::max(realExponent, imaginaryExponent) - exponent > 10)
    {
        return std::nullopt;
    }
    return AlignedDivisionPair{((real & Format::kFractionMask) | Format::kHidden) << (realExponent - exponent),
                               ((imaginary & Format::kFractionMask) | Format::kHidden)
                                   << (imaginaryExponent - exponent),
                               exponent};
}

// With 2^126 <= divisor < 2^127 and remainder < divisor, truncating the
// divisor to its leading 32 bits overestimates the digit by at most one.
// The exact signed residual fits in 128 bits, even though its two terms do not.
template <unsigned Count>
[[nodiscard]] inline std::uint64_t quotientDigit(mathDetails::Wide& remainder, mathDetails::Wide divisor) noexcept
{
    static_assert(Count > 0 && Count <= 28);
    auto digit = (remainder.high >> (32 - Count)) / (divisor.high >> 32);
    const auto product = detail::multiplySignificands(divisor.low, digit);
    remainder =
        mathDetails::subtract(mathDetails::left(remainder, Count), {product.low, product.high + divisor.high * digit});
    if ((remainder.high >> 63) != 0)
    {
        --digit;
        remainder = mathDetails::add(remainder, divisor);
    }
    return digit;
}

// N and D are normalized integer centers, D <= N < 2D and 2^126 <= D < 2^127.
// Certify a normal result against its two rounding midpoints. Ambiguity uses
// an exact quotient or directed interval endpoints for ties and subnormal results.
[[nodiscard]] inline std::optional<std::uint64_t>
certifiedNormalQuotient(mathDetails::Wide numerator, mathDetails::Wide divisor, std::int32_t exponent) noexcept
{
    using Format = Binary<double>;
    if (exponent < 1 - Format::kBias || exponent > Format::kBias)
    {
        return std::nullopt;
    }
    // These leading integers convert exactly. Truncation changes the scaled
    // ratio by less than 3, even at the upper binade boundary.
    const auto leadingNumerator = static_cast<double>(static_cast<std::int64_t>(numerator.high >> 11));
    const auto leadingDivisor = static_cast<double>(static_cast<std::int64_t>(divisor.high >> 10));
    auto candidate = static_cast<std::int64_t>((leadingNumerator / leadingDivisor) * 0x1p53);

    // In units of 2^68, the truncated denominator has 59 bits. The estimate is
    // within six units, so the signed residual is recovered exactly modulo 2^64.
    const auto head = static_cast<std::int64_t>(divisor.high >> 4);
    const auto product = static_cast<std::uint64_t>(candidate) * static_cast<std::uint64_t>(head);
    auto residual = std::bit_cast<std::int64_t>(((numerator.high >> 4) << 52) - product);
    const auto midpoint = head / 2;
    if (residual > midpoint)
    {
        ++candidate;
        residual -= head;
    }
    else if (residual < -midpoint)
    {
        --candidate;
        residual += head;
    }
    // Each leading-word tail is below one unit and acts in the opposite direction
    // to the other. Allow for candidate error and the scaled sum's enclosure.
    constexpr auto kTailBound = (std::int64_t{1} << 53) + 16;
    if (std::abs(residual) >= midpoint - kTailBound)
    {
        // Incorporate eight more bits from each tail. The discarded numerator
        // contributes less than 2^44 and the divisor less than candidate/256 in
        // opposite directions. The padding covers truncation and a one-unit adjustment.
        const auto nTail = ((numerator.high & 15) << 4) | (numerator.low >> 60);
        const auto dTail = ((divisor.high & 15) << 4) | (divisor.low >> 60);
        residual += static_cast<std::int64_t>(nTail << 44) -
                    static_cast<std::int64_t>((static_cast<std::uint64_t>(candidate) * dTail) >> 8);
        if (residual > midpoint)
        {
            ++candidate;
            residual -= head;
        }
        else if (residual < -midpoint)
        {
            --candidate;
            residual += head;
        }
        if (std::abs(residual) >= midpoint - ((std::int64_t{1} << 45) + 8))
        {
            return std::nullopt;
        }
    }
    return (static_cast<std::uint64_t>(exponent + Format::kBias) << 52) + static_cast<std::uint64_t>(candidate) -
           Format::kHidden;
}

struct NormalizedDivision
{
    mathDetails::Wide numerator;
    std::int32_t exponent;
};

[[nodiscard]] inline NormalizedDivision normalizeDivision(mathDetails::Wide numerator,
                                                          std::uint32_t width,
                                                          mathDetails::Wide divisor,
                                                          std::int32_t scale) noexcept
{
    numerator = mathDetails::left(numerator, 127 - width);
    auto exponent = scale + static_cast<std::int32_t>(width);
    if (mathDetails::less(numerator, divisor))
    {
        --exponent;
        numerator = mathDetails::left(numerator, 1);
    }
    return {numerator, exponent};
}

[[nodiscard]] inline std::uint64_t roundedDivisionMagnitude(mathDetails::Wide magnitude,
                                                            std::uint64_t sign,
                                                            mathDetails::Wide divisor,
                                                            std::int32_t scale) noexcept
{
    const auto width = mathDetails::width(magnitude);
    if (width == 0)
    {
        return 0; // Exact cancellation of two nonzero products.
    }
    const auto [numerator, exponent] = normalizeDivision(magnitude, width, divisor, scale);
    if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
    {
        if (const auto rounded = certifiedNormalQuotient(numerator, divisor, exponent))
        {
            return sign | *rounded;
        }
    }
    auto remainder = mathDetails::subtract(numerator, divisor);
    const auto upper = quotientDigit<28>(remainder, divisor);
    const auto lower = quotientDigit<27>(remainder, divisor);
    const auto significand = (std::uint64_t{1} << 55) | (upper << 27) | lower |
                             static_cast<std::uint64_t>((remainder.low | remainder.high) != 0);
    return Binary<double>::round(sign, exponent, significand);
}

[[nodiscard]] inline std::uint64_t boundedQuotient(mathDetails::Wide first,
                                                   mathDetails::Wide second,
                                                   std::uint64_t firstSign,
                                                   std::uint64_t secondSign,
                                                   mathDetails::Wide divisor,
                                                   std::int32_t scale) noexcept
{
    const bool addMagnitudes = firstSign == secondSign;
    if (!addMagnitudes && mathDetails::less(first, second))
    {
        std::swap(first, second);
        firstSign = secondSign;
    }
    auto numerator = addMagnitudes ? mathDetails::add(first, second) : mathDetails::subtract(first, second);
    return roundedDivisionMagnitude(numerator, firstSign, divisor, scale);
}

// The high 32-bit halves sum to less than 2^32. Thus both cross products
// and the carry from the low product fit in one unsigned word together.
[[nodiscard]] inline mathDetails::Wide divisionProduct(std::uint64_t x, std::uint64_t y) noexcept
{
    const auto xl = static_cast<std::uint32_t>(x);
    const auto yl = static_cast<std::uint32_t>(y);
    const auto xh = x >> 32;
    const auto yh = y >> 32;
    const auto lowProduct = static_cast<std::uint64_t>(xl) * yl;
    const auto middle = xl * yh + xh * yl + (lowProduct >> 32);
    return {(middle << 32) | static_cast<std::uint32_t>(lowProduct), xh * yh + (middle >> 32)};
}

[[nodiscard]] inline mathDetails::Wide squaredDivisionMagnitude(const AlignedDivisionPair& pair) noexcept
{
    return mathDetails::add(divisionProduct(pair.real, pair.real), divisionProduct(pair.imaginary, pair.imaginary));
}

struct DivisionDenominator
{
    mathDetails::Wide value;
    std::int32_t scale;
};

[[nodiscard]] inline DivisionDenominator normalizeDivisionDenominator(mathDetails::Wide sum,
                                                                      std::int32_t exponent) noexcept
{
    // Each aligned denominator contains a 53-bit normal significand, so the sum spans both words.
    const auto width = 64U + static_cast<unsigned>(std::bit_width(sum.high));
    return {mathDetails::left(sum, 127 - width), exponent - static_cast<std::int32_t>(width)};
}

// Short dyadic components give exact products and sums in binary64.
inline constexpr std::uint64_t kCentralProductMask = (2044ULL << 52) | 0xffffffffULL;

[[nodiscard]] inline constexpr std::uint64_t centralProductBin(double value) noexcept
{
    // Map biased exponents 1022..1025 to four adjacent bins. Each operand
    // has at most 21 significant bits and alignment adds at most three.
    return (std::bit_cast<std::uint64_t>(value) + (2ULL << 52)) ^ (1024ULL << 52);
}

[[nodiscard]] inline bool
exactComplexProducts(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) noexcept
{
    if (((a | b | c | d) & 0xffffffffULL) != 0)
    {
        return false;
    }
    const auto exponent = [](std::uint64_t bits)
    {
        return static_cast<int>(magnitude<double>(bits) >> Binary<double>::kFractionBits);
    };
    const auto ar = exponent(a);
    const auto ai = exponent(b);
    const auto br = exponent(c);
    const auto bi = exponent(d);
    // Each aligned component has at most 21 + 5 bits. Adding two products
    // needs at most 53. The central exponents keep all nonzero results normal.
    constexpr int kLimit = 256;
    return std::abs(ar - Binary<double>::kBias) <= kLimit && std::abs(br - Binary<double>::kBias) <= kLimit &&
           std::abs(ar - ai) <= 5 && std::abs(br - bi) <= 5;
}

// For two nearby magnitudes in the same bin, write |d| = |c| + delta.
// Short a and c make 2|ac| exact, with at least eleven trailing zero bits.
// Round its small offset in integer units of the output spacing, independent
// of the caller's rounding mode. The other component is an exact product.
[[nodiscard]] inline std::optional<ComplexValue<double>>
nearbyProduct(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) noexcept
{
    using Format = Binary<double>;
    const auto x = magnitude<double>(a);
    const auto y = magnitude<double>(c);
    const auto z = magnitude<double>(d);
    const auto gap = z < y ? y - z : z - y;
    constexpr auto kLow = std::bit_cast<std::uint64_t>(0x1p-64);
    constexpr auto kSpan = std::bit_cast<std::uint64_t>(0x1p64) - kLow;
    if (((x | y) & 0xffffffffULL) != 0 || gap > 16 || ((y ^ z) >> 52) != 0 || x - kLow > kSpan || y - kLow > kSpan)
    {
        return std::nullopt;
    }
    const auto factor = std::bit_cast<double>(x);
    const auto middle = factor * std::bit_cast<double>(y);
    const auto center = std::bit_cast<std::uint64_t>(middle + middle);
    const auto shift = static_cast<std::uint32_t>((center >> 52) + Format::kBias + 20 - (x >> 52) - (y >> 52));
    const auto offset = (((x & Format::kFractionMask) | Format::kHidden) >> 32) * gap;
    const auto steps = (offset + (std::uint64_t{1} << (shift - 1)) - 1 + ((offset >> shift) & 1)) >> shift;
    // If center is a power of two, both factors are powers of two. The
    // same-bin admission then allows only an upward offset.
    const auto sum = z < y ? center - steps : center + steps;
    const auto difference = factor * std::abs(std::bit_cast<double>(y) - std::bit_cast<double>(z));
    const bool realAdds = ((a ^ b ^ c ^ d) & Format::kSign) != 0;
    const auto sumSign = (realAdds ? (a ^ c) : (b ^ c)) & Format::kSign;
    const auto diffSign = ((realAdds ? (b ^ c) : (a ^ c)) & Format::kSign) ^ (z > y ? Format::kSign : 0);
    const auto diff = difference == 0 ? 0 : std::bit_cast<std::uint64_t>(difference) | diffSign;
    return realAdds ? pair<double>(sum | sumSign, diff) : pair<double>(diff, sum | sumSign);
}

// For |a| == |b|, factor that common magnitude before multiplying. The
// aligned c,d have at most 63 bits each, with one at most 53 bits.
[[nodiscard]] inline ComplexValue<double> equalMagnitudeProduct(
    std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d, const AlignedDivisionPair& aligned) noexcept
{
    using Format = Binary<double>;
    const auto significand = (a & Format::kFractionMask) | Format::kHidden;
    const auto scale = static_cast<std::int32_t>(magnitude<double>(a) >> Format::kFractionBits) + aligned.exponent -
                       2 * (Format::kBias + static_cast<std::int32_t>(Format::kFractionBits));
    const auto rounded = [&](std::uint64_t factor, std::uint64_t sign)
    {
        const auto product = divisionProduct(significand, factor);
        const auto width = static_cast<std::int32_t>(mathDetails::width(product));
        return width == 0 ? std::uint64_t{0} : mathDetails::roundWide<double>(sign, scale + width - 1, product);
    };
    const bool realAdds = ((a ^ b ^ c ^ d) & Format::kSign) != 0;
    const auto sumSign = (realAdds ? (a ^ c) : (b ^ c)) & Format::kSign;
    const auto diffSign = (realAdds ? (b ^ c) : (a ^ c)) & Format::kSign;
    const auto sum = rounded(aligned.real + aligned.imaginary, sumSign);
    const bool reverse = aligned.real < aligned.imaginary;
    const auto difference = reverse ? aligned.imaginary - aligned.real : aligned.real - aligned.imaginary;
    const auto diff = rounded(difference, diffSign ^ (reverse ? Format::kSign : 0));
    return realAdds ? pair<double>(sum, diff) : pair<double>(diff, sum);
}

// Align each input pair once. Each significand is below 2^63, so either
// exact sum of products fits in the two unsigned words before rounding.
[[nodiscard]] inline ComplexValue<double> alignedProduct(const AlignedDivisionPair& x,
                                                         const AlignedDivisionPair& y,
                                                         std::uint64_t a,
                                                         std::uint64_t b,
                                                         std::uint64_t c,
                                                         std::uint64_t d) noexcept
{
    using Format = Binary<double>;
    const auto scale = x.exponent + y.exponent - 2 * (Format::kBias + static_cast<std::int32_t>(Format::kFractionBits));
    const auto real = roundProductSum<double>(divisionProduct(x.real, y.real),
                                              divisionProduct(x.imaginary, y.imaginary),
                                              (a ^ c) & Format::kSign,
                                              (~(b ^ d)) & Format::kSign,
                                              scale);
    const auto imaginary = roundProductSum<double>(divisionProduct(x.real, y.imaginary),
                                                   divisionProduct(x.imaginary, y.real),
                                                   (a ^ d) & Format::kSign,
                                                   (b ^ c) & Format::kSign,
                                                   scale);
    return pair<double>(real, imaginary);
}

// The common unit is 2^(exponent - 2*52 - 20). A 106-bit product shifted
// by 20 leaves room for an exact sum. With a wider exponent gap the first
// product dominates even after subtraction; jamming the smaller term moves
// its magnitude by at most one unit and cannot change the sign.
struct DivisionSum
{
    static constexpr unsigned kHeadroom = 20;

    mathDetails::Wide magnitude;
    std::int32_t exponent;
    std::uint64_t sign;
    bool truncated;
};

[[nodiscard]] inline DivisionSum scaledDivisionSum(mathDetails::Wide first,
                                                   std::int32_t firstExponent,
                                                   std::uint64_t firstSign,
                                                   mathDetails::Wide second,
                                                   std::int32_t secondExponent,
                                                   std::uint64_t secondSign) noexcept
{
    if (firstExponent < secondExponent)
    {
        std::swap(first, second);
        std::swap(firstExponent, secondExponent);
        std::swap(firstSign, secondSign);
    }
    const auto gap = static_cast<unsigned>(firstExponent - secondExponent);
    first = mathDetails::left(first, DivisionSum::kHeadroom);
    second = gap > DivisionSum::kHeadroom ? mathDetails::rightJam(second, gap - DivisionSum::kHeadroom)
                                          : mathDetails::left(second, DivisionSum::kHeadroom - gap);
    const bool add = firstSign == secondSign;
    if (!add && mathDetails::less(first, second))
    {
        std::swap(first, second);
        firstSign = secondSign;
    }
    return {add ? mathDetails::add(first, second) : mathDetails::subtract(first, second),
            firstExponent,
            firstSign,
            gap > DivisionSum::kHeadroom};
}

[[nodiscard]] inline std::optional<std::uint64_t> enclosedDivision(const DivisionSum& numerator,
                                                                   const DivisionSum& denominator) noexcept
{
    const auto bound = [&](mathDetails::Wide n, mathDetails::Wide d)
    {
        const auto width = mathDetails::width(d);
        const auto scale = numerator.exponent - denominator.exponent - static_cast<std::int32_t>(width);
        return roundedDivisionMagnitude(n, numerator.sign, mathDetails::left(d, 127 - width), scale);
    };
    constexpr mathDetails::Wide kOne{1, 0};
    if (!numerator.truncated && !denominator.truncated)
    {
        return bound(numerator.magnitude, denominator.magnitude);
    }
    if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
    {
        const auto nWidth = mathDetails::width(numerator.magnitude);
        const auto dWidth = mathDetails::width(denominator.magnitude);
        if (nWidth == 0)
        {
            return 0;
        }
        const auto d = mathDetails::left(denominator.magnitude, 127 - dWidth);
        const auto scale = numerator.exponent - denominator.exponent - static_cast<std::int32_t>(dWidth);
        const auto [n, exponent] = normalizeDivision(numerator.magnitude, nWidth, d, scale);
        // The omitted fraction is at most one before normalization and at most
        // 16 afterwards. Its contribution to the residual in 2^68 units is
        // below one. Keep powers of two on the endpoint path for their asymmetric spacing.
        if (const auto rounded = certifiedNormalQuotient(n, d, exponent);
            rounded && (*rounded & Binary<double>::kFractionMask) != 0)
        {
            return *rounded | numerator.sign;
        }
    }
    const auto lower =
        bound(numerator.truncated ? mathDetails::subtract(numerator.magnitude, kOne) : numerator.magnitude,
              denominator.truncated ? mathDetails::add(denominator.magnitude, kOne) : denominator.magnitude);
    const auto upper =
        bound(numerator.truncated ? mathDetails::add(numerator.magnitude, kOne) : numerator.magnitude,
              denominator.truncated ? mathDetails::subtract(denominator.magnitude, kOne) : denominator.magnitude);
    return lower == upper ? std::optional{lower} : std::nullopt;
}

[[nodiscard]] inline DivisionSum scaledSquaredMagnitude(Binary<double>::Normalized real,
                                                        Binary<double>::Normalized imaginary) noexcept
{
    return scaledDivisionSum(divisionProduct(real.significand, real.significand),
                             real.exponent * 2,
                             0,
                             divisionProduct(imaginary.significand, imaginary.significand),
                             imaginary.exponent * 2,
                             0);
}

template <mathDetails::Float T>
[[nodiscard]] ComplexValue<T> fullRangeDivision(Bits<T> a, Bits<T> b, Bits<T> c, Bits<T> d) noexcept
{
    Bits<T> sign = 0;
    const auto denominator = exactProducts<T>(c, c, d, d, false, sign);
    auto real = exactProducts<T>(a, c, b, d, false, sign);
    const auto realResult = quotient<T>(real, denominator, sign);
    auto imaginary = exactProducts<T>(b, c, a, d, true, sign);
    return pair<T>(realResult, quotient<T>(imaginary, denominator, sign));
}

// Four nonzero normal binary32 inputs have exact products in binary64. Even after
// cancellation, a nonzero sum, its reciprocal (for the denominator) and the
// final products stay normal in binary64. Only the two sums, reciprocal and
// final multiply can round. In any IEEE rounding mode each contributes at most
// 2^-52 relative error, or less than 16 binary64 ulps in total.
[[nodiscard]] inline std::optional<std::uint32_t> roundDivision32(double estimate) noexcept
{
    const auto bits = std::bit_cast<std::uint64_t>(estimate);
    const auto absolute = magnitude<double>(bits);
    if (absolute == 0)
    {
        return 0; // Exact cancellation of two nonzero products.
    }
    constexpr auto kDiscard = Binary<double>::kFractionBits - Binary<float>::kFractionBits;
    constexpr auto kHalf = std::uint64_t{1} << (kDiscard - 1);
    constexpr auto kMask = 2 * kHalf - 1;
    constexpr std::uint64_t kGuard = 16;
    constexpr auto kBiasDifference = Binary<double>::kBias - Binary<float>::kBias;
    const auto exponent = static_cast<int>(absolute >> Binary<double>::kFractionBits) - kBiasDifference;
    if (exponent < 1 || exponent > 254 || ((absolute + kHalf + kGuard) & kMask) <= 2 * kGuard)
    {
        return std::nullopt;
    }
    const auto rounded = static_cast<std::uint32_t>((absolute + kHalf) >> kDiscard) -
                         (static_cast<std::uint32_t>(kBiasDifference) << Binary<float>::kFractionBits);
    return rounded | static_cast<std::uint32_t>((bits & Binary<double>::kSign) >> 32);
}

// For a scalar numerator each dot product has exactly one surviving term.
// A purely imaginary numerator exchanges the two denominator factors.
[[nodiscard]] inline ComplexValue<double>
scalarNumeratorDivision(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) noexcept
{
    using Format = Binary<double>;
    if ((magnitude<double>(a) | magnitude<double>(b)) == 0)
    {
        return pair<double>(zeroProductSum<double>(a, c, b, d, false), zeroProductSum<double>(b, c, a, d, true));
    }
    const bool realOnly = magnitude<double>(b) == 0;
    const auto input = realOnly ? a : b;
    const auto first = realOnly ? c : d;
    const auto second = realOnly ? d ^ Format::kSign : c;
    const auto realSign = (input ^ first) & Format::kSign;
    const auto imaginarySign = (input ^ second) & Format::kSign;
    const auto scalar = Format::decode(magnitude<double>(input));
    if (const auto y = alignDivisionPair(first, second))
    {
        const auto [divisor, scale] =
            normalizeDivisionDenominator(squaredDivisionMagnitude(*y), scalar.exponent + Format::kBias - y->exponent);
        return pair<double>(
            roundedDivisionMagnitude(divisionProduct(scalar.significand, y->real), realSign, divisor, scale),
            roundedDivisionMagnitude(divisionProduct(scalar.significand, y->imaginary), imaginarySign, divisor, scale));
    }
    const auto br = Format::decode(magnitude<double>(first));
    const auto bi = Format::decode(magnitude<double>(second));
    const auto den = scaledSquaredMagnitude(br, bi);
    const auto single = [&](Format::Normalized factor, std::uint64_t sign)
    {
        return enclosedDivision(
            {mathDetails::left(divisionProduct(scalar.significand, factor.significand), DivisionSum::kHeadroom),
             scalar.exponent + factor.exponent,
             sign,
             false},
            den);
    };
    if (const auto re = single(br, realSign))
    {
        if (const auto im = single(bi, imaginarySign))
        {
            return pair<double>(*re, *im);
        }
    }
    return fullRangeDivision<double>(a, b, c, d);
}

[[nodiscard]] inline ComplexValue<double>
scaledDivision(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) noexcept
{
    using Format = Binary<double>;
    if (magnitude<double>(a) == 0 || magnitude<double>(b) == 0)
    {
        return scalarNumeratorDivision(a, b, c, d);
    }
    const auto ar = Format::decode(magnitude<double>(a));
    const auto ai = Format::decode(magnitude<double>(b));
    const auto br = Format::decode(magnitude<double>(c));
    const auto bi = Format::decode(magnitude<double>(d));
    const auto product = [](Format::Normalized x, Format::Normalized y)
    {
        return divisionProduct(x.significand, y.significand);
    };
    const auto den = scaledSquaredMagnitude(br, bi);
    const auto real = scaledDivisionSum(product(ar, br),
                                        ar.exponent + br.exponent,
                                        (a ^ c) & Format::kSign,
                                        product(ai, bi),
                                        ai.exponent + bi.exponent,
                                        (b ^ d) & Format::kSign);
    const auto re = enclosedDivision(real, den);
    if (!re)
    {
        return fullRangeDivision<double>(a, b, c, d);
    }
    const auto imaginary = scaledDivisionSum(product(ai, br),
                                             ai.exponent + br.exponent,
                                             (b ^ c) & Format::kSign,
                                             product(ar, bi),
                                             ar.exponent + bi.exponent,
                                             (~(a ^ d)) & Format::kSign);
    if (const auto im = enclosedDivision(imaginary, den))
    {
        return pair<double>(*re, *im);
    }
    return fullRangeDivision<double>(a, b, c, d);
}

template <mathDetails::Float T> [[nodiscard]] Bits<T> boxed(Bits<T> input) noexcept
{
    constexpr auto kOne = static_cast<Bits<T>>(Binary<T>::kBias) << Binary<T>::kFractionBits;
    return (input & Binary<T>::kSign) | (magnitude<T>(input) == Binary<T>::kInfinity ? kOne : Bits<T>{0});
}

template <mathDetails::Float T> [[nodiscard]] Bits<T> nanToZero(Bits<T> input) noexcept
{
    return magnitude<T>(input) > Binary<T>::kInfinity ? input & Binary<T>::kSign : input;
}

// Both divisions share a nonzero finite denominator. One exponent bound proves
// both native divisions finite. A zero numerator component needs the original
// signed products to determine the sign of an exact zero.
template <mathDetails::Float T>
[[nodiscard]] inline std::optional<ComplexValue<T>>
nativeAxisDivision(Bits<T> real, Bits<T> imaginary, Bits<T> denominator) noexcept
{
    using Format = Binary<T>;
    const auto denExponent = static_cast<int>(magnitude<T>(denominator) >> Format::kFractionBits);
    const auto maxExponent =
        static_cast<int>(std::max(magnitude<T>(real), magnitude<T>(imaginary)) >> Format::kFractionBits);
    if (magnitude<T>(real) == 0 || magnitude<T>(imaginary) == 0 || denExponent == 0 ||
        maxExponent - denExponent >= Format::kBias)
    {
        return std::nullopt;
    }
    const std::complex<T> numerator{std::bit_cast<T>(real), std::bit_cast<T>(imaginary)};
    const auto result = numerator / std::bit_cast<T>(denominator);
    return ComplexValue<T>{result.real(), result.imag()};
}

template <bool Divide, mathDetails::Float T>
[[nodiscard]] ComplexValue<T> multiplyOrDivide(ComplexValue<T> first, ComplexValue<T> second) noexcept
{
    auto a = std::bit_cast<Bits<T>>(first.real);
    auto b = std::bit_cast<Bits<T>>(first.imaginary);
    auto c = std::bit_cast<Bits<T>>(second.real);
    auto d = std::bit_cast<Bits<T>>(second.imaginary);
    constexpr auto kInfinity = Binary<T>::kInfinity;
    constexpr auto kNan = Binary<T>::kNan;
    const bool finiteFirst = magnitude<T>(a) < kInfinity && magnitude<T>(b) < kInfinity;
    const bool finiteSecond = magnitude<T>(c) < kInfinity && magnitude<T>(d) < kInfinity;
    const bool infiniteFirst = magnitude<T>(a) == kInfinity || magnitude<T>(b) == kInfinity;
    const bool infiniteSecond = magnitude<T>(c) == kInfinity || magnitude<T>(d) == kInfinity;
    if constexpr (Divide)
    {
        if (magnitude<T>(c) == 0 && magnitude<T>(d) == 0)
        {
            const auto infinity = kInfinity | (c & Binary<T>::kSign);
            return pair<T>(Binary<T>::multiply(infinity, a), Binary<T>::multiply(infinity, b));
        }
    }
    if (finiteFirst && finiteSecond)
    {
        if constexpr (!Divide)
        {
            return pair<T>(productSum<T>(a, c, b, d, true), productSum<T>(a, d, b, c));
        }
        else
        {
            // A one-component denominator cancels exactly before rounding. An
            // exactly zero numerator component still uses the two signed product
            // terms; a nonzero value rounded to zero retains scalar division's sign.
            if (magnitude<T>(d) == 0)
            {
                const auto real = magnitude<T>(a) == 0 ? zeroProductSum<T>(a, c, b, d, false)
                                                       : arithmetic<FloatingOperation::Divide, T>(a, c);
                const auto imaginary = magnitude<T>(b) == 0 ? zeroProductSum<T>(b, c, a, d, true)
                                                            : arithmetic<FloatingOperation::Divide, T>(b, c);
                return pair<T>(real, imaginary);
            }
            if (magnitude<T>(c) == 0)
            {
                const auto real = magnitude<T>(b) == 0 ? zeroProductSum<T>(a, c, b, d, false)
                                                       : arithmetic<FloatingOperation::Divide, T>(b, d);
                const auto imaginary = magnitude<T>(a) == 0
                                           ? zeroProductSum<T>(b, c, a, d, true)
                                           : arithmetic<FloatingOperation::Divide, T>(a ^ Binary<T>::kSign, d);
                return pair<T>(real, imaginary);
            }
            return fullRangeDivision<T>(a, b, c, d);
        }
    }
    if constexpr (!Divide)
    {
        if (infiniteFirst || infiniteSecond)
        {
            a = infiniteFirst ? boxed<T>(a) : nanToZero<T>(a);
            b = infiniteFirst ? boxed<T>(b) : nanToZero<T>(b);
            c = infiniteSecond ? boxed<T>(c) : nanToZero<T>(c);
            d = infiniteSecond ? boxed<T>(d) : nanToZero<T>(d);
            return pair<T>(Binary<T>::multiply(kInfinity, productSum<T>(a, c, b, d, true)),
                           Binary<T>::multiply(kInfinity, productSum<T>(a, d, b, c)));
        }
    }
    else
    {
        if (infiniteFirst && finiteSecond)
        {
            a = boxed<T>(a);
            b = boxed<T>(b);
            return pair<T>(Binary<T>::multiply(kInfinity, productSum<T>(a, c, b, d)),
                           Binary<T>::multiply(kInfinity, productSum<T>(b, c, a, d, true)));
        }
        if (finiteFirst && infiniteSecond)
        {
            c = boxed<T>(c);
            d = boxed<T>(d);
            return pair<T>(productSum<T>(a, c, b, d) & Binary<T>::kSign,
                           productSum<T>(b, c, a, d, true) & Binary<T>::kSign);
        }
    }
    return pair<T>(kNan, kNan);
}

[[nodiscard]] inline ComplexValue<double> estimateDivision32(ComplexValue<float> first,
                                                             ComplexValue<float> second) noexcept
{
    const double ar = first.real;
    const double ai = first.imaginary;
    const double br = second.real;
    const double bi = second.imaginary;

    const double inverse = 1.0 / (br * br + bi * bi);
    return {(ar * br + ai * bi) * inverse, (ai * br - ar * bi) * inverse};
}

[[nodiscard]] inline ComplexValue<float>
finishDivision32(ComplexValue<float> first, ComplexValue<float> second, ComplexValue<double> estimates) noexcept
{
    const auto real = roundDivision32(estimates.real);
    const auto imaginary = roundDivision32(estimates.imaginary);
    if (real && imaginary)
    {
        return {std::bit_cast<float>(*real), std::bit_cast<float>(*imaginary)};
    }
    return multiplyOrDivide<true>(first, second);
}

// Rotate biased exponents [112,143] into a single bin. The high exponent bits select it.
[[nodiscard]] constexpr std::uint32_t divisionExponentBin32(float component) noexcept
{
    return (std::bit_cast<std::uint32_t>(component) + (16U << 23)) ^ (128U << 23);
}

inline constexpr std::uint32_t kDivisionBinMask32 = 224U << 23;

[[nodiscard]] inline ComplexValue<float> generalDivision32(ComplexValue<float> first,
                                                           ComplexValue<float> second) noexcept
{
    if constexpr (FLT_EVAL_METHOD == 0)
    {
        // Three bounded components prove that both scalar divisions are normal and finite.
        const auto numeratorBins = divisionExponentBin32(first.real) | divisionExponentBin32(first.imaginary);
        if (magnitude<float>(std::bit_cast<std::uint32_t>(second.imaginary)) == 0 &&
            ((numeratorBins | divisionExponentBin32(second.real)) & kDivisionBinMask32) == 0)
        {
            const auto result = std::complex<float>{first.real, first.imaginary} / second.real;
            return {result.real(), result.imag()};
        }
        if (magnitude<float>(std::bit_cast<std::uint32_t>(second.real)) == 0 &&
            ((numeratorBins | divisionExponentBin32(second.imaginary)) & kDivisionBinMask32) == 0)
        {
            const auto result = std::complex<float>{first.imaginary, -first.real} / second.imaginary;
            return {result.real(), result.imag()};
        }
    }
    if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
    {
        const auto normal = [](float component)
        {
            constexpr auto kMinNormal = std::uint32_t{1} << Binary<float>::kFractionBits;
            const auto absolute = magnitude<float>(std::bit_cast<std::uint32_t>(component));
            return absolute - kMinNormal < Binary<float>::kInfinity - kMinNormal;
        };
        if (normal(second.real) && normal(second.imaginary) && normal(first.real) && normal(first.imaginary))
        {
            return finishDivision32(first, second, estimateDivision32(first, second));
        }
        else if constexpr (FLT_EVAL_METHOD == 0)
        {
            const auto a = std::bit_cast<std::uint32_t>(first.real);
            const auto b = std::bit_cast<std::uint32_t>(first.imaginary);
            const auto c = std::bit_cast<std::uint32_t>(second.real);
            const auto d = std::bit_cast<std::uint32_t>(second.imaginary);
            const bool realAxis = magnitude<float>(d) == 0;
            const auto denominator = realAxis ? c : d;
            if ((realAxis || magnitude<float>(c) == 0) && magnitude<float>(denominator) < Binary<float>::kInfinity &&
                std::max(magnitude<float>(a), magnitude<float>(b)) < Binary<float>::kInfinity)
            {
                if (const auto result = nativeAxisDivision<float>(
                        realAxis ? a : b, realAxis ? b : a ^ Binary<float>::kSign, denominator))
                {
                    return *result;
                }
            }
        }
    }
    return multiplyOrDivide<true>(first, second);
}

template <bool CanonicalEnvironment>
[[nodiscard]] inline ComplexValue<float> divide32(ComplexValue<float> first, ComplexValue<float> second) noexcept
{
    if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
    {
        const auto bins = divisionExponentBin32(first.real) | divisionExponentBin32(first.imaginary) |
                          divisionExponentBin32(second.real) | divisionExponentBin32(second.imaginary);
        if ((bins & kDivisionBinMask32) == 0)
        {
            // Inputs lie on the 2^-38 lattice with magnitudes below 2^17. Every nonzero numerator
            // is at least 2^-76 and the squared denominator is below 2^35 and at least 2^-30.
            // Thus a nonzero quotient and its nearest binary32 value are both normal and finite.
            const auto estimates = estimateDivision32(first, second);
            constexpr std::uint64_t kHalf = std::uint64_t{1} << 28;
            constexpr auto kMask = 2 * kHalf - 1;
            constexpr std::uint64_t kGuard = 16;
            const auto real = std::bit_cast<std::uint64_t>(estimates.real) + kHalf + kGuard;
            const auto imaginary = std::bit_cast<std::uint64_t>(estimates.imaginary) + kHalf + kGuard;
            if constexpr (CanonicalEnvironment)
            {
                // Bits 6..28 certify each component separately outside the midpoint exclusion.
                // Nearest-even narrowing then rounds the exact quotient correctly. Equal nonzero
                // products cancel to positive zero in this environment.
                constexpr auto kAwayFromMidpoint = kMask & ~std::uint64_t{63};
                if ((real & kAwayFromMidpoint) != 0 && (imaginary & kAwayFromMidpoint) != 0)
                {
                    return {static_cast<float>(estimates.real), static_cast<float>(estimates.imaginary)};
                }
            }
            // The shared bit also excludes signed zero. Clearing the low 29 bits gives an
            // exactly representable result, so this narrowing works in any host rounding mode.
            else if ((real & imaginary & (kHalf - 64U)) != 0)
            {
                return {static_cast<float>(std::bit_cast<double>(real & ~kMask)),
                        static_cast<float>(std::bit_cast<double>(imaginary & ~kMask))};
            }
        }
    }
    return generalDivision32(first, second);
}

template <bool CanonicalEnvironment> [[nodiscard]] inline bool nearestDivisionEnvironment64() noexcept
{
    // Only nearest-even rounds both halfway values to two. nearbyint preserves the inexact flag.
    return CanonicalEnvironment || (std::nearbyint(1.5) == 2.0 && std::nearbyint(2.5) == 2.0);
}

[[nodiscard]] inline ComplexValue<double> exactProductQuotient64(ComplexValue<double> first,
                                                                 ComplexValue<double> second) noexcept
{
    const auto [a, b] = first;
    const auto [c, d] = second;
    const std::complex<double> numerator{a * c + b * d, b * c - a * d};
    const auto result = numerator / (c * c + d * d);
    return {result.real(), result.imag()};
}

// For the bounded inputs of closeDivision64 both the estimate and base are positive normal.
// In numerator units, base * halfUlp(estimate) is the distance to the rounding midpoint.
[[nodiscard]] inline std::uint64_t certifyCloseEstimate64(double estimate, double residual, double base) noexcept
{
    using Format = Binary<double>;
    const auto bits = std::bit_cast<std::uint64_t>(estimate);
    const auto residualBits = std::bit_cast<std::uint64_t>(residual);
    const auto distance = magnitude<double>(residualBits);
    constexpr auto kScale = std::uint64_t{Format::kBias + Format::kFractionBits + 1} << Format::kFractionBits;
    const auto midpoint = std::bit_cast<std::uint64_t>(base) + (bits & Format::kInfinity) - kScale;
    // The exclusion is at least 2^-32 of the midpoint, including at a power of two.
    // Require equal spacing on both sides and an error below one full ulp.
    constexpr std::uint64_t kGuard = 1ULL << 21;
    if (distance - midpoint + kGuard <= 2 * kGuard || distance >= midpoint + Format::kHidden ||
        ((bits + 2) & (Format::kHidden - 1)) < 4)
    {
        return 0;
    }
    if (distance > midpoint)
    {
        return (residualBits & Format::kSign) != 0 ? bits - 1 : bits + 1;
    }
    return bits;
}

[[nodiscard]] inline bool
closeDivisionInputs64(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) noexcept
{
    const auto xBits = magnitude<double>(a);
    const auto hBits = magnitude<double>(c);
    const auto eBits = magnitude<double>(d);
    // A 256-bin window centered on one bounds all intermediate exponents. At most eight
    // representable steps separate h and e, including when their exponents differ.
    const auto centralBin = [](std::uint64_t bits)
    {
        return (bits + (128ULL << 52)) ^ (1024ULL << 52);
    };
    return xBits == magnitude<double>(b) && ((centralBin(xBits) | centralBin(hBits)) & (1792ULL << 52)) == 0 &&
           eBits - hBits + 8 <= 16 && eBits != hBits;
}

[[nodiscard]] inline ComplexValue<double>
finiteDivision64(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) noexcept
{
    const auto y = alignDivisionPair(c, d);
    if (!y)
    {
        return scaledDivision(a, b, c, d);
    }
    constexpr auto kSign = Binary<double>::kSign;
    if (magnitude<double>(a) == magnitude<double>(b))
    {
        const auto exponent = static_cast<std::int32_t>(magnitude<double>(a) >> Binary<double>::kFractionBits);
        if (exponent == 0)
        {
            return scaledDivision(a, b, c, d);
        }
        const auto significand = (a & Binary<double>::kFractionMask) | Binary<double>::kHidden;
        // Factor |a| before multiplying the sum and difference of the two denominator
        // components. One denominator component is unshifted (53 bits), so total < 2^63 + 2^53.
        // |a| is unshifted here as well: divisionProduct's high-half bound still holds.
        const bool addReal = ((a ^ b ^ c ^ d) & kSign) == 0;
        const bool largerImaginary = y->real < y->imaginary;
        const auto total = y->real + y->imaginary;
        const auto difference = largerImaginary ? y->imaginary - y->real : y->real - y->imaginary;
        const auto sumSign = (addReal ? (a ^ c) : (b ^ c)) & kSign;
        const auto differenceSign = ((addReal ? (b ^ c) : (a ^ c)) & kSign) ^ (largerImaginary ? kSign : 0);
        // S = real + imaginary, T = |real - imaginary|. When T fits in 11 bits,
        // x*T fits in one word and S*S + T*T is twice the exact denominator.
        // At least one component is below 2^53, so here S < 2^54 + 2048.
        const bool shortDifference = difference < (std::uint64_t{1} << 11);
        const auto sum = shortDifference ? mathDetails::add(divisionProduct(total, total), {difference * difference, 0})
                                         : squaredDivisionMagnitude(*y);
        const auto [divisor, scale] =
            normalizeDivisionDenominator(sum, exponent - y->exponent + static_cast<int>(shortDifference));
        const auto differenceProduct =
            shortDifference ? mathDetails::Wide{significand * difference, 0} : divisionProduct(significand, difference);
        const auto sumBits = roundedDivisionMagnitude(divisionProduct(significand, total), sumSign, divisor, scale);
        const auto differenceBits = roundedDivisionMagnitude(differenceProduct, differenceSign, divisor, scale);
        return addReal ? pair<double>(sumBits, differenceBits) : pair<double>(differenceBits, sumBits);
    }
    const auto x = alignDivisionPair(a, b);
    if (!x)
    {
        return scaledDivision(a, b, c, d);
    }
    const auto [divisor, scale] = normalizeDivisionDenominator(squaredDivisionMagnitude(*y), x->exponent - y->exponent);
    return pair<double>(boundedQuotient(divisionProduct(x->real, y->real),
                                        divisionProduct(x->imaginary, y->imaginary),
                                        (a ^ c) & kSign,
                                        (b ^ d) & kSign,
                                        divisor,
                                        scale),
                        boundedQuotient(divisionProduct(x->imaginary, y->real),
                                        divisionProduct(x->real, y->imaginary),
                                        (b ^ c) & kSign,
                                        (~(a ^ d)) & kSign,
                                        divisor,
                                        scale));
}

[[nodiscard]] inline ComplexValue<double>
closeDivision64(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) noexcept
{
    using Format = Binary<double>;
    const auto xBits = magnitude<double>(a);
    const auto hBits = magnitude<double>(c);
    const auto eBits = magnitude<double>(d);
    const auto x = std::bit_cast<double>(xBits);
    const auto h = std::bit_cast<double>(hBits);
    const auto e = std::bit_cast<double>(eBits);
    const double t = e - h; // Exact subtraction, |t|/h <= 2^-48.
    const double norm = (2.0 * h) * h;
    const double minor = x * std::abs(t);
    const double large = x / (h + 0.5 * t);
    const double small = minor / ((2.0 * h) * e);
    // With m = h + t/2 the exact magnitudes are x/(m + t*t/(4*m)) and
    // x*|t|/(2*h*e + t*t). The omitted quadratic terms are below 2^-95 relative.
    const double largeResidual = std::fma(-large, h, x) - (large * 0.5) * t;
    double normTail = (2.0 * h) * t;
    double minorTail = 0;
    if (((xBits | hBits) & 0xffffffffULL) != 0)
    {
        normTail += 2.0 * std::fma(h, h, -0.5 * norm);
        minorTail = std::fma(x, std::abs(t), -minor);
    }
    const double smallResidual = (std::fma(-small, norm, minor) + minorTail) - small * normTail;
    const auto largeBits = certifyCloseEstimate64(large, largeResidual, h);
    const auto smallBits = certifyCloseEstimate64(small, smallResidual, norm);
    if (largeBits == 0 || smallBits == 0)
    {
        return finiteDivision64(a, b, c, d);
    }
    const bool addReal = ((a ^ b ^ c ^ d) & Format::kSign) == 0;
    const auto sum = largeBits | ((addReal ? a ^ c : b ^ c) & Format::kSign);
    const auto differenceSign = (addReal ? b ^ c : a ^ c) ^ (eBits > hBits ? Format::kSign : 0);
    const auto difference = smallBits | (differenceSign & Format::kSign);
    return addReal ? pair<double>(sum, difference) : pair<double>(difference, sum);
}

template <bool CanonicalEnvironment>
[[nodiscard]] inline ComplexValue<double> generalDivision64(ComplexValue<double> first,
                                                            ComplexValue<double> second) noexcept
{
    const auto a = std::bit_cast<std::uint64_t>(first.real);
    const auto b = std::bit_cast<std::uint64_t>(first.imaginary);
    const auto c = std::bit_cast<std::uint64_t>(second.real);
    const auto d = std::bit_cast<std::uint64_t>(second.imaginary);
    constexpr bool kNativeBinary64 = FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1;
    constexpr auto kInfinity = Binary<double>::kInfinity;
    const bool realAxis = magnitude<double>(d) == 0;
    if (!realAxis && magnitude<double>(c) != 0)
    {
        if constexpr (kNativeBinary64)
        {
            if (closeDivisionInputs64(a, b, c, d))
            {
                return closeDivision64(a, b, c, d);
            }
            if (exactComplexProducts(a, b, c, d) && nearestDivisionEnvironment64<CanonicalEnvironment>())
            {
                return exactProductQuotient64(first, second);
            }
        }
        if (magnitude<double>(a) < kInfinity && magnitude<double>(b) < kInfinity && magnitude<double>(c) < kInfinity &&
            magnitude<double>(d) < kInfinity)
        {
            return finiteDivision64(a, b, c, d);
        }
    }
    else if constexpr (kNativeBinary64)
    {
        const auto denominator = realAxis ? c : d;
        if (magnitude<double>(denominator) < kInfinity &&
            std::max(magnitude<double>(a), magnitude<double>(b)) < kInfinity)
        {
            if (const auto result =
                    nativeAxisDivision<double>(realAxis ? a : b, realAxis ? b : a ^ Binary<double>::kSign, denominator))
            {
                return *result;
            }
        }
    }
    return multiplyOrDivide<true>(first, second);
}

template <bool CanonicalEnvironment>
[[nodiscard]] inline ComplexValue<double> divide64(ComplexValue<double> first, ComplexValue<double> second) noexcept
{
    if constexpr (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1)
    {
        const auto bins = centralProductBin(first.real) | centralProductBin(first.imaginary) |
                          centralProductBin(second.real) | centralProductBin(second.imaginary);
        if ((bins & kCentralProductMask) == 0 && nearestDivisionEnvironment64<CanonicalEnvironment>())
        {
            return exactProductQuotient64(first, second);
        }
    }
    return generalDivision64<CanonicalEnvironment>(first, second);
}

template <mathDetails::Float T> [[nodiscard]] double normalized(Bits<T> input, std::int32_t adjustment) noexcept
{
    if (magnitude<T>(input) == 0)
    {
        return 0;
    }
    const auto decoded = Binary<T>::decode(magnitude<T>(input));
    return std::bit_cast<double>(Binary<double>::round(
        0, decoded.exponent + adjustment, decoded.significand << (55 - Binary<T>::kFractionBits)));
}

template <mathDetails::Float T> [[nodiscard]] ComplexValue<T> squareRoot(ComplexValue<T> input) noexcept
{
    const auto a = std::bit_cast<Bits<T>>(input.real);
    const auto b = std::bit_cast<Bits<T>>(input.imaginary);
    const auto x = magnitude<T>(a);
    const auto y = magnitude<T>(b);
    const auto sign = b & Binary<T>::kSign;
    constexpr auto kInfinity = Binary<T>::kInfinity;
    constexpr auto kNan = Binary<T>::kNan;
    if (y == kInfinity)
    {
        return pair<T>(kInfinity, kInfinity | sign);
    }
    if (x == kInfinity)
    {
        return (a & Binary<T>::kSign) == 0 ? pair<T>(kInfinity, y > kInfinity ? kNan : sign)
                                           : pair<T>(y > kInfinity ? kNan : Bits<T>{0}, kInfinity | sign);
    }
    if (x > kInfinity || y > kInfinity)
    {
        return pair<T>(kNan, kNan);
    }
    if (y == 0)
    {
        const auto root = x == 0 ? Bits<T>{0} : mathDetails::squareRoot<T>(x);
        return (a & Binary<T>::kSign) == 0 ? pair<T>(root, sign) : pair<T>(0, root | sign);
    }
    const auto exponent = Binary<T>::decode(std::max(x, y)).exponent;
    const auto halfExponent = exponent / 2 - (exponent < 0 && exponent % 2 != 0 ? 1 : 0);
    const auto scaledX = normalized<T>(x, -2 * halfExponent);
    const auto scaledY = normalized<T>(y, -2 * halfExponent);
    const auto radius = mathFunctionValue<MathFunction::Hypot>(scaledX, scaledY);
    const auto halfSum = mathDetails::calculate<FloatingOperation::Multiply>(
        mathDetails::calculate<FloatingOperation::Add>(radius, scaledX), 0.5);
    const auto rootBits = mathDetails::squareRoot<double>(std::bit_cast<std::uint64_t>(halfSum));
    const auto root = std::bit_cast<double>(rootBits);
    const auto large = mathDetails::finishDouble<T>({root, 0}, halfExponent);
    // Reconstruct the small component from the original y. Scaling y with x
    // may underflow harmlessly in the radius, but must not erase this component.
    const auto originalY = Binary<T>::decode(y);
    const auto rootDecoded = Binary<double>::decode(rootBits);
    const auto numerator = normalized<T>(y, -originalY.exponent);
    const auto denominator = normalized<double>(rootBits, -rootDecoded.exponent);
    const auto divided = mathDetails::divide({numerator, 0}, {denominator, 0});
    const auto small =
        mathDetails::finishDouble<T>(divided, originalY.exponent - rootDecoded.exponent - halfExponent - 1);
    return (a & Binary<T>::kSign) == 0 ? pair<T>(large, small | sign) : pair<T>(small, large | sign);
}

// Exclude the two trig zeros in [1/8,4.5] by more than 2^-12 radians.
// Both components then retain ample precision before narrowing to binary32.
template <ComplexFunction Operation>
[[nodiscard]] std::optional<ComplexValue<float>> standardDirect(ComplexValue<float> input) noexcept
{
    constexpr auto bits = [](float v)
    {
        return std::bit_cast<Bits<float>>(v);
    };
    constexpr bool circular = Operation == ComplexFunction::Sin || Operation == ComplexFunction::Cos;
    static_assert(circular || Operation == ComplexFunction::Sinh || Operation == ComplexFunction::Cosh);
    const auto x = magnitude<float>(std::bit_cast<Bits<float>>(input.real));
    const auto y = magnitude<float>(std::bit_cast<Bits<float>>(input.imaginary));
    const auto angle = circular ? x : y;
    const auto growth = circular ? y : x;
    if (angle - bits(0.125F) > bits(4.5F) - bits(0.125F) || growth - bits(0.125F) > bits(16.0F) - bits(0.125F) ||
        angle - bits(1.5703125F) <= bits(1.5712890625F) - bits(1.5703125F) ||
        angle - bits(3.140625F) <= bits(3.142578125F) - bits(3.140625F))
    {
        return std::nullopt;
    }
    const standardMath::SavedErrno saved;
    const double theta = circular ? input.real : input.imaginary;
    const double v = circular ? input.imaginary : input.real;
    const auto e = std::exp(std::abs(v));
    const auto inverse = 1.0 / e;
    const auto ch = 0.5 * (e + inverse);
    const auto sh = std::copysign(0.5 * (e - inverse), v);
    const auto s = std::sin(theta);
    const auto c = std::cos(theta);
    switch (Operation)
    {
    case ComplexFunction::Sin:
        return ComplexValue<float>{static_cast<float>(s * ch), static_cast<float>(c * sh)};
    case ComplexFunction::Cos:
        return ComplexValue<float>{static_cast<float>(c * ch), static_cast<float>(-s * sh)};
    case ComplexFunction::Sinh:
        return ComplexValue<float>{static_cast<float>(c * sh), static_cast<float>(s * ch)};
    default:
        return ComplexValue<float>{static_cast<float>(c * ch), static_cast<float>(s * sh)};
    }
}

[[nodiscard]] inline std::optional<ComplexValue<float>> standardPower(ComplexValue<float> base,
                                                                      ComplexValue<float> exponent) noexcept
{
    const auto bounded = [](float component)
    {
        constexpr auto lo = std::bit_cast<Bits<float>>(0.125F);
        constexpr auto hi = std::bit_cast<Bits<float>>(8.0F);
        return magnitude<float>(std::bit_cast<Bits<float>>(component)) - lo <= hi - lo;
    };
    if (!bounded(base.real) || !bounded(base.imaginary) || !bounded(exponent.real) || !bounded(exponent.imaginary))
    {
        return std::nullopt;
    }
    // All four components are nonzero. The log-magnitude and argument
    // contributions are small and the radial factor stays normal in binary32.
    // A phase below 46 radians has binary64 spacing at most 2^-47.
    // The angular cutoff retains over 24 relative bits in its smaller factor.
    const standardMath::SavedErrno saved;
    const double x = base.real;
    const double y = base.imaginary;
    const auto logarithm = 0.5 * std::log(x * x + y * y);
    const auto angle = std::atan2(y, x);
    const auto phase = exponent.real * angle + exponent.imaginary * logarithm;
    const auto s = std::sin(phase);
    const auto c = std::cos(phase);
    if (std::min(std::abs(s), std::abs(c)) < 0x1p-18)
    {
        return std::nullopt;
    }
    const auto radius = std::exp(exponent.real * logarithm - exponent.imaginary * angle);
    return ComplexValue<float>{static_cast<float>(radius * c), static_cast<float>(radius * s)};
}
} // namespace complexDetails

template <ComplexFunction Operation, mathDetails::Float T>
using ComplexResult =
    std::conditional_t<Operation == ComplexFunction::Abs || Operation == ComplexFunction::Arg ||
                           Operation == ComplexFunction::Real || Operation == ComplexFunction::Imaginary,
                       T,
                       ComplexValue<T>>;

// Closed, total binary32/binary64 operations. No heap, callbacks or mutable
// state. Finite multiplication/division round each exact mathematical component
// once; zero signs and Annex G infinity recovery are explicit. Sqrt composes
// scaled real kernels: its sampled accuracy is evidence, not a full-domain proof.
template <ComplexFunction Operation, mathDetails::Float T, bool CanonicalEnvironment = false>
[[nodiscard]] ComplexResult<Operation, T> complexFunction(ComplexValue<T> first, ComplexValue<T> second = {}) noexcept
{
    using Binary = complexDetails::Binary<T>;
    using Bits = complexDetails::Bits<T>;
    const auto a = std::bit_cast<Bits>(first.real);
    const auto b = std::bit_cast<Bits>(first.imaginary);
    if constexpr (Operation == ComplexFunction::Add || Operation == ComplexFunction::Subtract)
    {
        constexpr auto arithmetic =
            Operation == ComplexFunction::Add ? FloatingOperation::Add : FloatingOperation::Subtract;
        return complexDetails::pair<T>(
            complexDetails::arithmetic<arithmetic, T>(a, std::bit_cast<Bits>(second.real)),
            complexDetails::arithmetic<arithmetic, T>(b, std::bit_cast<Bits>(second.imaginary)));
    }
    else if constexpr (Operation == ComplexFunction::Divide && std::is_same_v<T, double>)
    {
        return complexDetails::divide64<CanonicalEnvironment>(first, second);
    }
    else if constexpr (Operation == ComplexFunction::Divide)
    {
        return complexDetails::divide32<CanonicalEnvironment>(first, second);
    }
    else if constexpr (Operation == ComplexFunction::Multiply)
    {
        if constexpr (std::same_as<T, double>)
        {
            const auto c = std::bit_cast<Bits>(second.real);
            const auto d = std::bit_cast<Bits>(second.imaginary);
            // A zero fourth factor fits the same lattice as the third; both
            // dots still contain a nonzero product.
            const auto fourth = complexDetails::magnitude<T>(d) == 0 ? c : d;
            const auto bins = complexDetails::centralProductBin(first.real) |
                              complexDetails::centralProductBin(first.imaginary) |
                              complexDetails::centralProductBin(second.real) |
                              complexDetails::centralProductBin(std::bit_cast<T>(fourth));
            if ((bins & complexDetails::kCentralProductMask) == 0 ||
                complexDetails::exactComplexProducts(a, b, c, fourth))
            {
                // Both dots are exact even in directed modes. Only exact
                // cancellation can produce -0 here.
                const auto clearCancellationSign = [](double v)
                {
                    return std::bit_cast<Bits>(v) == Binary::kSign ? 0.0 : v;
                };
                return {clearCancellationSign(first.real * second.real - first.imaginary * second.imaginary),
                        clearCancellationSign(first.real * second.imaginary + first.imaginary * second.real)};
            }
            if (complexDetails::magnitude<T>(a) == complexDetails::magnitude<T>(b))
            {
                if (const auto nearby = complexDetails::nearbyProduct(a, b, c, d))
                {
                    return *nearby;
                }
            }
            if (std::max({complexDetails::magnitude<T>(a),
                          complexDetails::magnitude<T>(b),
                          complexDetails::magnitude<T>(c),
                          complexDetails::magnitude<T>(d)}) < Binary::kInfinity)
            {
                if (const auto y = complexDetails::alignDivisionPair(c, d))
                {
                    const auto magnitude = complexDetails::magnitude<T>(a);
                    if (magnitude == complexDetails::magnitude<T>(b) && magnitude >= Binary::kHidden)
                    {
                        return complexDetails::equalMagnitudeProduct(a, b, c, d, *y);
                    }
                    if (const auto x = complexDetails::alignDivisionPair(a, b))
                    {
                        return complexDetails::alignedProduct(*x, *y, a, b, c, d);
                    }
                }
            }
        }
        return complexDetails::multiplyOrDivide<false>(first, second);
    }
    else if constexpr (Operation == ComplexFunction::Abs)
    {
        return mathFunctionValue<MathFunction::Hypot>(first.real, first.imaginary);
    }
    else if constexpr (Operation == ComplexFunction::Arg)
    {
        return standardMath::value<MathFunction::Atan2>(first.imaginary, first.real);
    }
    else if constexpr (Operation == ComplexFunction::Real || Operation == ComplexFunction::Imaginary)
    {
        return complexDetails::value<T>(Operation == ComplexFunction::Real ? a : b);
    }
    else if constexpr (Operation == ComplexFunction::Conjugate)
    {
        return complexDetails::pair<T>(a, b ^ Binary::kSign);
    }
    else if constexpr (Operation == ComplexFunction::Project)
    {
        return complexDetails::magnitude<T>(a) == Binary::kInfinity ||
                       complexDetails::magnitude<T>(b) == Binary::kInfinity
                   ? complexDetails::pair<T>(Binary::kInfinity, b & Binary::kSign)
                   : complexDetails::pair<T>(a, b);
    }
    else if constexpr (Operation == ComplexFunction::Sqrt)
    {
        return complexDetails::squareRoot(first);
    }
    else
    {
        if constexpr (Operation == ComplexFunction::Pow)
        {
            const auto n = std::bit_cast<Bits>(second.real);
            if (complexDetails::magnitude<T>(std::bit_cast<Bits>(second.imaginary)) == 0 &&
                (n == std::bit_cast<Bits>(T{1}) || n == std::bit_cast<Bits>(T{2}) || n == std::bit_cast<Bits>(T{-1}) ||
                 n == std::bit_cast<Bits>(T{0.5})))
            {
                const auto x = complexDetails::magnitude<T>(a);
                const auto y = complexDetails::magnitude<T>(b);
                if (x != 0 && x < Binary::kInfinity && y != 0 && y < Binary::kInfinity)
                {
                    if (n == std::bit_cast<Bits>(T{1}))
                    {
                        return first;
                    }
                    if (n == std::bit_cast<Bits>(T{0.5}))
                    {
                        return complexDetails::squareRoot(first);
                    }
                    if (n == std::bit_cast<Bits>(T{-1}))
                    {
                        return complexFunction<ComplexFunction::Divide, T, CanonicalEnvironment>(
                            ComplexValue<T>{T{1}, T{0}}, first);
                    }
                    // Round x*x-y*y and 2*x*y once, even when the separate squares overflow.
                    return complexDetails::pair<T>(complexDetails::productSum<T>(a, a, b, b, true),
                                                   complexDetails::productSum<T>(a, b, a, b));
                }
            }
        }
        if constexpr (std::same_as<T, float> && Operation == ComplexFunction::Pow &&
                      (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1))
        {
            if (auto result = complexDetails::standardPower(first, second))
            {
                return *result;
            }
        }
        if constexpr (std::same_as<T, float> && (FLT_EVAL_METHOD == 0 || FLT_EVAL_METHOD == 1) &&
                      (Operation == ComplexFunction::Sin || Operation == ComplexFunction::Cos ||
                       Operation == ComplexFunction::Sinh || Operation == ComplexFunction::Cosh))
        {
            if (auto result = complexDetails::standardDirect<Operation>(first))
            {
                return *result;
            }
        }
        return complexTranscendental::evaluate<Operation>(first, second);
    }
}
} // namespace litrity::runtime
