#pragma once

#include "Runtime/ComplexTypes.h"
#include "Runtime/ComplexPowerConstants.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace litrity::runtime::complexPowerPrecision
{
// Binary64 inputs require at most 2,098 bits to express their component ratio.
// 2,304 fractional bits retain guard bits after multiplication by a finite
// exponent. Products, division scratch and the unreduced phase fit in 6,912
// bits. Every loop is bounded by these format constants; nothing allocates.
inline constexpr std::uint32_t kFraction = 2304;
inline constexpr std::size_t kCapacity = 216;

class Natural
{
    std::array<std::uint32_t, kCapacity> words_{};
    std::size_t size_ = 0;

    void trim() noexcept
    {
        while (size_ != 0 && words_[size_ - 1] == 0)
        {
            --size_;
        }
    }

public:
    explicit Natural(std::uint64_t value = 0) noexcept
    {
        words_[0] = static_cast<std::uint32_t>(value);
        words_[1] = static_cast<std::uint32_t>(value >> 32);
        size_ = words_[1] != 0 ? 2 : words_[0] != 0 ? 1 : 0;
    }

    template <std::size_t Count>
    explicit Natural(const std::array<std::uint32_t, Count>& value) noexcept
        : size_(Count)
    {
        static_assert(Count <= kCapacity);
        std::copy(value.begin(), value.end(), words_.begin());
        trim();
    }

    [[nodiscard]] bool zero() const noexcept
    {
        return size_ == 0;
    }

    [[nodiscard]] std::uint32_t low() const noexcept
    {
        return size_ == 0 ? 0 : words_[0];
    }

    [[nodiscard]] std::uint32_t width() const noexcept
    {
        return size_ == 0 ? 0 : static_cast<std::uint32_t>((size_ - 1) * 32 + std::bit_width(words_[size_ - 1]));
    }

    [[nodiscard]] std::int32_t compare(const Natural& other) const noexcept
    {
        if (size_ != other.size_)
        {
            return size_ < other.size_ ? -1 : 1;
        }
        for (auto index = size_; index != 0;)
        {
            --index;
            if (words_[index] != other.words_[index])
            {
                return words_[index] < other.words_[index] ? -1 : 1;
            }
        }
        return 0;
    }

    void add(const Natural& other) noexcept
    {
        const auto count = std::max(size_, other.size_);
        std::uint64_t carry = 0;
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto sum = (index < size_ ? std::uint64_t{words_[index]} : 0) +
                             (index < other.size_ ? std::uint64_t{other.words_[index]} : 0) + carry;
            words_[index] = static_cast<std::uint32_t>(sum);
            carry = sum >> 32;
        }
        size_ = count;
        if (carry != 0)
        {
            words_[size_++] = static_cast<std::uint32_t>(carry);
        }
    }

    void subtract(const Natural& other) noexcept
    {
        std::uint64_t borrow = 0;
        for (std::size_t index = 0; index < size_; ++index)
        {
            const auto sub = (index < other.size_ ? std::uint64_t{other.words_[index]} : 0) + borrow;
            const auto previous = std::uint64_t{words_[index]};
            words_[index] = static_cast<std::uint32_t>(previous - sub);
            borrow = previous < sub;
        }
        trim();
    }

    void shiftLeft(std::uint32_t amount) noexcept
    {
        if (zero() || amount == 0)
        {
            return;
        }
        const auto whole = static_cast<std::size_t>(amount / 32);
        const auto part = amount % 32;
        const auto count = size_ + whole + (part != 0 ? 1U : 0U);
        for (auto index = count; index != 0;)
        {
            --index;
            const auto source = index >= whole ? index - whole : kCapacity;
            const auto low = source < size_ ? words_[source] << part : std::uint32_t{0};
            const auto high = part != 0 && source != 0 && source <= size_ ? words_[source - 1] >> (32 - part) : 0;
            words_[index] = low | high;
        }
        size_ = count;
        trim();
    }

    void shiftRight(std::uint32_t amount) noexcept
    {
        const auto whole = static_cast<std::size_t>(amount / 32);
        const auto part = amount % 32;
        if (whole >= size_)
        {
            size_ = 0;
            return;
        }
        const auto count = size_ - whole;
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto high = part != 0 && index + whole + 1 < size_ ? words_[index + whole + 1] << (32 - part) : 0;
            words_[index] = (words_[index + whole] >> part) | high;
        }
        size_ = count;
        trim();
    }

    void setBit(std::uint32_t index) noexcept
    {
        const auto word = static_cast<std::size_t>(index / 32);
        if (word >= size_)
        {
            std::fill(words_.begin() + static_cast<std::ptrdiff_t>(size_),
                      words_.begin() + static_cast<std::ptrdiff_t>(word + 1),
                      std::uint32_t{0});
            size_ = word + 1;
        }
        words_[word] |= std::uint32_t{1} << (index % 32);
    }

    [[nodiscard]] Natural product(const Natural& other) const noexcept
    {
        Natural result;
        if (zero() || other.zero())
        {
            return result;
        }
        result.size_ = size_ + other.size_;
        for (std::size_t row = 0; row < size_; ++row)
        {
            std::uint64_t carry = 0;
            for (std::size_t column = 0; column < other.size_; ++column)
            {
                const auto current =
                    std::uint64_t{words_[row]} * other.words_[column] + result.words_[row + column] + carry;
                result.words_[row + column] = static_cast<std::uint32_t>(current);
                carry = current >> 32;
            }
            result.words_[row + other.size_] = static_cast<std::uint32_t>(carry);
        }
        result.trim();
        return result;
    }

    void divideSmall(std::uint32_t divisor) noexcept
    {
        std::uint64_t remainder = 0;
        for (auto index = size_; index != 0;)
        {
            --index;
            const auto current = (remainder << 32) | words_[index];
            words_[index] = static_cast<std::uint32_t>(current / divisor);
            remainder = current % divisor;
        }
        trim();
    }

    // Consumes the numerator, retaining its exact remainder. Quotient size is
    // bounded by numerator.width(), and the caller proves divisor nonzero.
    [[nodiscard]] Natural quotient(const Natural& divisor) noexcept
    {
        Natural result;
        if (compare(divisor) < 0)
        {
            return result;
        }
        const auto distance = width() - divisor.width();
        auto aligned = divisor;
        aligned.shiftLeft(distance);
        for (auto position = distance + 1; position != 0;)
        {
            --position;
            if (compare(aligned) >= 0)
            {
                subtract(aligned);
                result.setBit(position);
            }
            aligned.shiftRight(1);
        }
        return result;
    }

    // Read the 53 bits ending at end (exclusive, 0 < end <= width()).
    // Align shorter significands by appending zeros at the low end.
    [[nodiscard]] std::uint64_t significandEndingAt(std::uint32_t end) const noexcept
    {
        const auto start = end > 53 ? end - 53 : 0U;
        const auto word = start / 32;
        const auto shift = start % 32;
        std::uint64_t window = words_[word];
        if (word + 1 < size_)
        {
            window |= std::uint64_t{words_[word + 1]} << 32;
        }
        window >>= shift;
        if (shift != 0 && word + 2 < size_)
        {
            window |= std::uint64_t{words_[word + 2]} << (64 - shift);
        }
        return (window << (end < 53 ? 53 - end : 0)) & ((std::uint64_t{1} << 53) - 1);
    }

    // Width of the residue after discarding every bit at or above end.
    [[nodiscard]] std::uint32_t widthBelow(std::uint32_t end) const noexcept
    {
        auto word = end / 32;
        const auto shift = end % 32;
        if (shift != 0)
        {
            const auto top = words_[word] & ((std::uint32_t{1} << shift) - 1);
            if (top != 0)
            {
                return word * 32 + std::bit_width(top);
            }
        }
        while (word != 0)
        {
            --word;
            if (words_[word] != 0)
            {
                return word * 32 + std::bit_width(words_[word]);
            }
        }
        return 0;
    }
};

[[nodiscard]] inline Natural one() noexcept
{
    Natural result(1);
    result.shiftLeft(kFraction);
    return result;
}

[[nodiscard]] inline Natural multiply(const Natural& first, const Natural& second) noexcept
{
    auto result = first.product(second);
    result.shiftRight(kFraction);
    return result;
}

[[nodiscard]] inline Natural divide(Natural first, const Natural& second) noexcept
{
    first.shiftLeft(kFraction);
    return first.quotient(second);
}

struct Signed
{
    Natural magnitude{};
    bool negative = false;
};

[[nodiscard]] inline Signed add(Signed first, const Signed& second) noexcept
{
    if (first.negative == second.negative)
    {
        first.magnitude.add(second.magnitude);
    }
    else if (first.magnitude.compare(second.magnitude) >= 0)
    {
        first.magnitude.subtract(second.magnitude);
    }
    else
    {
        auto result = second;
        result.magnitude.subtract(first.magnitude);
        return result;
    }
    return first;
}

[[nodiscard]] inline Natural fromDouble(double input, std::int32_t scale = 0) noexcept
{
    using Binary = mathDetails::Binary<double>;
    const auto bits = std::bit_cast<std::uint64_t>(input) & ~Binary::kSign;
    if (bits == 0)
    {
        return Natural{};
    }
    const auto decoded = Binary::decode(bits);
    Natural result(decoded.significand);
    const auto shift = static_cast<std::int32_t>(kFraction) + decoded.exponent - 52 + scale;
    if (shift >= 0)
    {
        result.shiftLeft(static_cast<std::uint32_t>(shift));
    }
    else
    {
        result.shiftRight(static_cast<std::uint32_t>(-shift));
    }
    return result;
}

[[nodiscard]] inline Signed timesDouble(const Signed& input, double multiplier) noexcept
{
    using Binary = mathDetails::Binary<double>;
    const auto bits = std::bit_cast<std::uint64_t>(multiplier);
    if ((bits & ~Binary::kSign) == 0 || input.magnitude.zero())
    {
        return {};
    }
    const auto decoded = Binary::decode(bits & ~Binary::kSign);
    const bool negative = input.negative != ((bits & Binary::kSign) != 0);
    Signed result{input.magnitude.product(Natural(decoded.significand)), negative};
    const auto shift = decoded.exponent - 52;
    if (shift >= 0)
    {
        result.magnitude.shiftLeft(static_cast<std::uint32_t>(shift));
    }
    else
    {
        result.magnitude.shiftRight(static_cast<std::uint32_t>(-shift));
    }
    return result;
}

[[nodiscard]] inline Natural arctangent(const Natural& input) noexcept
{
    const auto squared = multiply(input, input);
    auto power = input;
    auto sum = input;
    for (std::uint32_t index = 1; index < 1200; ++index)
    {
        power = multiply(power, squared);
        auto term = power;
        term.divideSmall(2 * index + 1);
        if (term.zero())
        {
            break;
        }
        if ((index & 1) != 0)
        {
            sum.subtract(term);
        }
        else
        {
            sum.add(term);
        }
    }
    return sum;
}

[[nodiscard]] inline Signed argument(double x, double y) noexcept
{
    using Binary = mathDetails::Binary<double>;
    const auto xb = std::bit_cast<std::uint64_t>(x);
    const auto yb = std::bit_cast<std::uint64_t>(y);
    const auto ax = xb & ~Binary::kSign;
    const auto ay = yb & ~Binary::kSign;
    Natural result;
    if (ax == 0)
    {
        result = Natural(kPi);
        result.shiftRight(1);
    }
    else if (ay != 0)
    {
        const auto largest = std::max(ax, ay);
        const auto exponent = Binary::decode(largest).exponent;
        const auto first = fromDouble(std::bit_cast<double>(std::min(ax, ay)), -exponent);
        const auto second = fromDouble(std::bit_cast<double>(largest), -exponent);
        const auto ratio = divide(first, second);
        auto half = one();
        half.shiftRight(1);
        if (ratio.compare(half) <= 0)
        {
            result = arctangent(ratio);
        }
        else
        {
            auto numerator = one();
            numerator.subtract(ratio);
            auto denominator = one();
            denominator.add(ratio);
            const auto correction = arctangent(divide(numerator, denominator));
            result = Natural(kPi);
            result.shiftRight(2);
            result.subtract(correction);
        }
        if (ay > ax)
        {
            auto complement = Natural(kPi);
            complement.shiftRight(1);
            complement.subtract(result);
            result = complement;
        }
    }
    if ((xb & Binary::kSign) != 0)
    {
        auto complement = Natural(kPi);
        complement.subtract(result);
        result = complement;
    }
    return {result, (yb & Binary::kSign) != 0};
}

[[nodiscard]] inline Natural halfLogarithm(const Natural& input) noexcept
{
    auto numerator = input;
    numerator.subtract(one());
    auto denominator = input;
    denominator.add(one());
    const auto ratio = divide(numerator, denominator);
    const auto ratioSquared = multiply(ratio, ratio);
    auto power = ratio;
    auto sum = ratio;
    for (std::uint32_t index = 1; index < 1200; ++index)
    {
        power = multiply(power, ratioSquared);
        auto term = power;
        term.divideSmall(2 * index + 1);
        if (term.zero())
        {
            break;
        }
        sum.add(term);
    }
    return sum;
}

[[nodiscard]] inline Signed logarithm(double x, double y) noexcept
{
    using Binary = mathDetails::Binary<double>;
    const auto largest =
        std::max(std::bit_cast<std::uint64_t>(x) & ~Binary::kSign, std::bit_cast<std::uint64_t>(y) & ~Binary::kSign);
    const auto exponent = Binary::decode(largest).exponent;
    const auto sx = fromDouble(x, -exponent);
    const auto sy = fromDouble(y, -exponent);
    auto squared = multiply(sx, sx);
    squared.add(multiply(sy, sy));
    const auto shift = squared.width() - kFraction - 1;
    squared.shiftRight(shift);
    auto sum = halfLogarithm(squared);
    // Half of log(squared) cancels the atanh series' factor two.
    const auto scale = 2 * exponent + static_cast<std::int32_t>(shift);
    auto correction = Natural(kLn2).product(Natural(static_cast<std::uint64_t>(scale < 0 ? -scale : scale)));
    correction.shiftRight(1);
    return add({sum, false}, {correction, scale < 0});
}

struct ScaledDouble
{
    mathDetails::Double value;
    std::int32_t exponent = 0;
};

[[nodiscard]] inline ScaledDouble narrow(const Natural& magnitude, bool negative) noexcept
{
    const auto width = magnitude.width();
    if (width == 0)
    {
        return {};
    }
    // Two exact 53-bit chunks, scaled separately, retain 106 leading bits.
    const auto exponent = static_cast<std::int32_t>(width) - 1 - static_cast<std::int32_t>(kFraction);
    const auto highInteger = magnitude.significandEndingAt(width);
    mathDetails::Double result{static_cast<double>(highInteger) * 0x1p-52, 0};
    const auto lowWidth = width > 53 ? magnitude.widthBelow(width - 53) : 0;
    if (lowWidth != 0)
    {
        using Binary = mathDetails::Binary<double>;
        const auto lowExponent = static_cast<std::int32_t>(lowWidth) - static_cast<std::int32_t>(width);
        result.low = std::bit_cast<double>(Binary::round(0, lowExponent, magnitude.significandEndingAt(lowWidth) << 3));
    }
    result = mathDetails::add(mathDetails::Double{result.high, 0}, {result.low, 0});
    if (negative)
    {
        result = mathDetails::negate(result);
    }
    return {result, exponent};
}

[[nodiscard]] inline ScaledDouble narrow(const Signed& input) noexcept
{
    return narrow(input.magnitude, input.negative);
}

struct ScalarPower
{
    ScaledDouble exponent;
    bool overflow = false;
};

template <mathDetails::Float T> [[nodiscard]] ScalarPower scalarPower(double base, double exponent) noexcept
{
    using Binary = mathDetails::Binary<T>;
    const auto product = timesDouble(logarithm(base, 0), exponent);
    auto boundary = one();
    boundary.shiftLeft(1);
    auto displacement = one();
    displacement.shiftRight(Binary::kFractionBits + 1);
    boundary.subtract(displacement);
    boundary = halfLogarithm(boundary);
    boundary.shiftLeft(1);
    boundary.add(Natural(kLn2).product(Natural(Binary::kBias)));
    return {narrow(product), !product.negative && product.magnitude.compare(boundary) >= 0};
}

struct Evaluation
{
    ScaledDouble extent;
    ScaledDouble angle;
    std::uint32_t quadrant = 0;
    bool negativePhase = false;
};

struct FixedEvaluation
{
    Signed extent;
    Signed angle;
    std::uint32_t quadrant;
    bool negativePhase;
};

template <bool KeepGrid = false>
[[nodiscard]] inline auto
evaluate(double x, double y, double realExponent, double imaginaryExponent, bool rationalAngle) noexcept
{
    const auto log = logarithm(x, y);
    const auto arg = argument(x, y);
    auto negativeAngle = timesDouble(arg, imaginaryExponent);
    negativeAngle.negative = !negativeAngle.negative;
    const auto extent = add(timesDouble(log, realExponent), negativeAngle);
    auto phase = timesDouble(log, imaginaryExponent);
    if (!rationalAngle)
    {
        phase = add(phase, timesDouble(arg, realExponent));
    }
    auto halfPi = Natural(kPi);
    halfPi.shiftRight(1);
    const auto quotient = phase.magnitude.quotient(halfPi);
    auto quadrant = quotient.low() & 3;
    auto quarterPi = halfPi;
    quarterPi.shiftRight(1);
    const bool reflect = phase.magnitude.compare(quarterPi) > 0;
    if (reflect)
    {
        halfPi.subtract(phase.magnitude);
        quadrant = (quadrant + 1) & 3;
    }
    if constexpr (KeepGrid)
    {
        return FixedEvaluation{extent, {reflect ? halfPi : phase.magnitude, reflect}, quadrant, phase.negative};
    }
    else
    {
        return Evaluation{
            narrow(extent), narrow(reflect ? halfPi : phase.magnitude, reflect), quadrant, phase.negative};
    }
}

[[nodiscard]] inline Natural boundaryProduct(const Natural& first, const Natural& second, unsigned precision) noexcept
{
    auto product = first.product(second);
    product.shiftRight(precision);
    return product;
}

// |delta| < 32. Reduce by 64 before the Taylor series, then square six times.
[[nodiscard]] inline Natural boundaryExponential(const Signed& delta, unsigned precision) noexcept
{
    auto reduced = delta.magnitude;
    reduced.shiftRight(kFraction - precision + 6);
    Natural term;
    term.setBit(precision);
    auto sum = term;
    for (unsigned i = 1; i <= 256; ++i)
    {
        term = boundaryProduct(term, reduced, precision);
        term.divideSmall(i);
        if (term.zero())
        {
            break;
        }
        if (delta.negative && (i & 1U) != 0)
        {
            sum.subtract(term);
        }
        else
        {
            sum.add(term);
        }
    }
    for (unsigned i = 0; i < 6; ++i)
    {
        sum = boundaryProduct(sum, sum, precision);
    }
    return sum;
}

[[nodiscard]] inline Natural
boundaryTrig(const Natural& angle, bool sine, unsigned precision, unsigned sineShift = 0) noexcept
{
    auto reduced = angle;
    reduced.shiftRight(kFraction - precision);
    const auto square = boundaryProduct(reduced, reduced, precision);
    Natural term;
    if (sine)
    {
        term = angle;
        term.shiftRight(kFraction - precision - sineShift);
    }
    else
    {
        term.setBit(precision);
    }
    auto sum = term;
    for (unsigned i = 1; i <= 256; ++i)
    {
        const auto degree = 2 * i + static_cast<unsigned>(sine);
        term = boundaryProduct(term, square, precision);
        term.divideSmall(degree * (degree - 1));
        if (term.zero())
        {
            break;
        }
        if ((i & 1U) != 0)
        {
            sum.subtract(term);
        }
        else
        {
            sum.add(term);
        }
    }
    return sum;
}
} // namespace litrity::runtime::complexPowerPrecision
