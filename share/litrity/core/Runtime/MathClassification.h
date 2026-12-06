#pragma once

#include "Runtime/FloatingArithmetic.h"
#include "Runtime/MathEvaluation.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <new>
#include <utility>

namespace litrity::runtime::mathClassification
{
class EvaluationResource final : public std::pmr::memory_resource
{
public:
    explicit EvaluationResource(MathEvaluationContext context) noexcept
        : context_(context)
    {
    }

    void checkpoint(std::uint64_t work) const
    {
        if (context_.checkpoint != nullptr)
        {
            context_.checkpoint(context_.state, work);
        }
    }

private:
    MathEvaluationContext context_;
    std::pmr::memory_resource* upstream_ = nullptr;

    void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        if (upstream_ == nullptr && context_.acquireMemory != nullptr)
        {
            upstream_ = context_.acquireMemory(context_.state);
        }
        if (upstream_ == nullptr)
        {
            throw std::bad_alloc();
        }
        return upstream_->allocate(bytes, alignment);
    }

    void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override
    {
        upstream_->deallocate(pointer, bytes, alignment);
    }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
    {
        return this == &other;
    }
};

// Unsigned base-2^32 integers. The initial 256-bit interval calculation fits
// inline, including its full products. Only precision refinement spills.
class Natural
{
public:
    explicit Natural(EvaluationResource& resource, std::uint64_t value = 0) noexcept
        : resource_(&resource)
    {
        if (value != 0)
        {
            data_[0] = static_cast<std::uint32_t>(value);
            data_[1] = static_cast<std::uint32_t>(value >> 32);
            size_ = data_[1] == 0 ? 1 : 2;
        }
    }

    Natural(const Natural& other)
        : resource_(other.resource_)
    {
        ensure(other.size_);
        std::copy_n(other.data_, other.size_, data_);
        size_ = other.size_;
    }

    Natural(Natural&& other) noexcept
        : resource_(other.resource_)
    {
        take(other);
    }

    Natural& operator=(const Natural& other)
    {
        if (this != &other)
        {
            ensure(other.size_);
            std::copy_n(other.data_, other.size_, data_);
            size_ = other.size_;
        }
        return *this;
    }

    Natural& operator=(Natural&& other) noexcept
    {
        if (this != &other)
        {
            release();
            resource_ = other.resource_;
            take(other);
        }
        return *this;
    }

    ~Natural()
    {
        release();
    }

    [[nodiscard]] bool zero() const noexcept
    {
        return size_ == 0;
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
            if (data_[index] != other.data_[index])
            {
                return data_[index] < other.data_[index] ? -1 : 1;
            }
        }
        return 0;
    }

    void increment()
    {
        ensure(size_ + 1);
        std::size_t index = 0;
        while (index < size_ && ++data_[index] == 0)
        {
            ++index;
        }
        if (index == size_)
        {
            data_[size_++] = 1;
        }
    }

    void add(const Natural& other)
    {
        const auto count = std::max(size_, other.size_);
        ensure(count + 1);
        std::uint64_t carry = 0;
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto sum = carry + (index < size_ ? data_[index] : std::uint64_t{0}) +
                             (index < other.size_ ? other.data_[index] : std::uint64_t{0});
            data_[index] = static_cast<std::uint32_t>(sum);
            carry = sum >> 32;
        }
        size_ = count;
        if (carry != 0)
        {
            data_[size_++] = static_cast<std::uint32_t>(carry);
        }
    }

    void subtract(const Natural& other) noexcept
    {
        std::uint64_t borrow = 0;
        for (std::size_t index = 0; index < size_; ++index)
        {
            const auto subtrahend = borrow + (index < other.size_ ? other.data_[index] : std::uint64_t{0});
            const std::uint64_t previous = data_[index];
            data_[index] = static_cast<std::uint32_t>(previous - subtrahend);
            borrow = previous < subtrahend;
        }
        trim();
    }

    [[nodiscard]] Natural multiply(const Natural& other) const
    {
        Natural result(*resource_);
        if (zero() || other.zero())
        {
            return result;
        }
        if (other.size_ > std::numeric_limits<std::size_t>::max() - size_)
        {
            throw std::bad_alloc();
        }
        result.ensure(size_ + other.size_);
        result.size_ = size_ + other.size_;
        std::fill_n(result.data_, result.size_, std::uint32_t{0});
        for (std::size_t row = 0; row < size_; ++row)
        {
            resource_->checkpoint(static_cast<std::uint64_t>(other.size_));
            std::uint64_t carry = 0;
            for (std::size_t column = 0; column < other.size_; ++column)
            {
                const auto product =
                    std::uint64_t{data_[row]} * other.data_[column] + result.data_[row + column] + carry;
                result.data_[row + column] = static_cast<std::uint32_t>(product);
                carry = product >> 32;
            }
            result.data_[row + other.size_] = static_cast<std::uint32_t>(carry);
        }
        result.trim();
        return result;
    }

    void multiply(std::uint64_t value)
    {
        *this = multiply(Natural(*resource_, value));
    }

    void shiftLeft(std::size_t bits)
    {
        if (zero() || bits == 0)
        {
            return;
        }
        const auto words = bits / 32;
        const auto shift = static_cast<std::uint32_t>(bits % 32);
        if (words >= std::numeric_limits<std::size_t>::max() - size_)
        {
            throw std::bad_alloc();
        }
        const auto oldSize = size_;
        ensure(size_ + words + 1);
        if (words != 0)
        {
            // move_backward requires its destination end to lie outside (first, last].
            std::move_backward(data_, data_ + size_, data_ + size_ + words);
            std::fill_n(data_, words, std::uint32_t{0});
            size_ += words;
        }
        if (shift != 0)
        {
            std::uint64_t carry = 0;
            for (std::size_t index = words; index < words + oldSize; ++index)
            {
                const auto value = (std::uint64_t{data_[index]} << shift) | carry;
                data_[index] = static_cast<std::uint32_t>(value);
                carry = value >> 32;
            }
            if (carry != 0)
            {
                data_[size_++] = static_cast<std::uint32_t>(carry);
            }
        }
    }

    [[nodiscard]] bool shiftRight(std::size_t bits) noexcept
    {
        const auto words = bits / 32;
        const auto shift = static_cast<std::uint32_t>(bits % 32);
        if (words >= size_)
        {
            const bool discarded = !zero();
            size_ = 0;
            return discarded;
        }
        bool discarded = false;
        for (std::size_t index = 0; index < words; ++index)
        {
            discarded |= data_[index] != 0;
        }
        if (shift != 0)
        {
            const auto lowBits = std::numeric_limits<std::uint32_t>::max() >> (32 - shift);
            discarded |= (data_[words] & lowBits) != 0;
        }
        const auto count = size_ - words;
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto high = index + words + 1 < size_ ? data_[index + words + 1] : std::uint32_t{0};
            data_[index] = shift == 0 ? data_[index + words] : (data_[index + words] >> shift) | (high << (32 - shift));
        }
        size_ = count;
        trim();
        return discarded;
    }

    // The rational logarithm denominators have at most 55 bits. Bitwise
    // division keeps the doubled remainder within a standard uint64_t.
    [[nodiscard]] bool divide(std::uint64_t divisor)
    {
        std::uint64_t remainder = 0;
        for (auto index = size_; index != 0;)
        {
            --index;
            resource_->checkpoint(32);
            const auto input = data_[index];
            std::uint32_t quotient = 0;
            for (std::uint32_t bit = 32; bit != 0;)
            {
                --bit;
                remainder = (remainder << 1) | ((input >> bit) & 1);
                if (remainder >= divisor)
                {
                    remainder -= divisor;
                    quotient |= std::uint32_t{1} << bit;
                }
            }
            data_[index] = quotient;
        }
        trim();
        return remainder != 0;
    }

private:
    static constexpr std::size_t kInline = 16;
    std::array<std::uint32_t, kInline> inline_{};
    std::uint32_t* data_ = inline_.data();
    EvaluationResource* resource_;
    std::size_t size_ = 0;
    std::size_t capacity_ = kInline;

    void trim() noexcept
    {
        while (size_ != 0 && data_[size_ - 1] == 0)
        {
            --size_;
        }
    }

    void ensure(std::size_t count)
    {
        if (count <= capacity_)
        {
            return;
        }
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(std::uint32_t))
        {
            throw std::bad_alloc();
        }
        auto* allocated =
            static_cast<std::uint32_t*>(resource_->allocate(count * sizeof(std::uint32_t), alignof(std::uint32_t)));
        std::copy_n(data_, size_, allocated);
        release();
        data_ = allocated;
        capacity_ = count;
    }

    void release() noexcept
    {
        if (data_ != inline_.data())
        {
            resource_->deallocate(data_, capacity_ * sizeof(std::uint32_t), alignof(std::uint32_t));
        }
        data_ = inline_.data();
        capacity_ = kInline;
    }

    void take(Natural& other) noexcept
    {
        size_ = other.size_;
        if (other.data_ == other.inline_.data())
        {
            std::copy_n(other.data_, size_, data_);
        }
        else
        {
            data_ = std::exchange(other.data_, other.inline_.data());
            capacity_ = std::exchange(other.capacity_, kInline);
        }
        other.size_ = 0;
    }
};

struct Interval
{
    Natural lower;
    Natural upper;
};

[[nodiscard]] inline Interval multiply(const Interval& first, const Interval& second, std::size_t precision)
{
    auto lower = first.lower.multiply(second.lower);
    auto upper = first.upper.multiply(second.upper);
    static_cast<void>(lower.shiftRight(precision));
    if (upper.shiftRight(precision))
    {
        upper.increment();
    }
    return {std::move(lower), std::move(upper)};
}

[[nodiscard]] inline Interval
logarithm(EvaluationResource& resource, std::uint64_t numerator, std::uint64_t denominator, std::size_t precision)
{
    Natural ratioLower(resource, numerator - denominator);
    ratioLower.shiftLeft(precision);
    const bool remainder = ratioLower.divide(numerator + denominator);
    auto ratioUpper = ratioLower;
    if (remainder)
    {
        ratioUpper.increment();
    }
    Interval ratio{std::move(ratioLower), std::move(ratioUpper)};
    const auto squared = multiply(ratio, ratio, precision);
    auto power = ratio;
    Interval sum{Natural(resource), Natural(resource)};
    const auto terms = precision / 3 + 1;
    for (std::size_t index = 0; index < terms; ++index)
    {
        resource.checkpoint(1);
        auto lower = power.lower;
        auto upper = power.upper;
        const auto divisor = static_cast<std::uint64_t>(2 * index + 1);
        static_cast<void>(lower.divide(divisor));
        if (upper.divide(divisor))
        {
            upper.increment();
        }
        sum.lower.add(lower);
        sum.upper.add(upper);
        if (index + 1 != terms)
        {
            power = multiply(power, squared, precision);
        }
    }
    sum.lower.shiftLeft(1);
    sum.upper.shiftLeft(1);
    // q <= 1/3. The omitted 2*atanh tail is < 9^-terms < 2^-precision.
    sum.upper.increment();
    return sum;
}

template <typename Float>
[[nodiscard]] bool powerOverflows(typename detail::BinaryArithmetic<Float>::Bits base,
                                  typename detail::BinaryArithmetic<Float>::Bits exponent,
                                  MathEvaluationContext context,
                                  std::size_t initialPrecision = 256)
{
    using Binary = detail::BinaryArithmetic<Float>;
    constexpr auto kOne = static_cast<typename Binary::Bits>(Binary::kBias) << Binary::kFractionBits;
    const auto baseMagnitude = base & ~Binary::kSign;
    if (baseMagnitude == kOne || (exponent & ~Binary::kSign) == 0 ||
        ((baseMagnitude < kOne) != ((exponent & Binary::kSign) != 0)))
    {
        return false;
    }
    EvaluationResource resource(context);
    const auto a = Binary::decode(base & ~Binary::kSign);
    const auto b = Binary::decode(exponent & ~Binary::kSign);
    const auto binaryScale = b.exponent - static_cast<std::int32_t>(Binary::kFractionBits);
    const auto denominator = std::uint64_t{1} << Binary::kFractionBits;
    const auto overflowDenominator = std::uint64_t{1} << (Binary::kFractionBits + 1);
    for (auto precision = initialPrecision;;)
    {
        if (precision < 2 || precision > std::numeric_limits<std::size_t>::max() / 4 ||
            precision > std::numeric_limits<std::uint64_t>::max() / 4)
        {
            throw std::bad_alloc();
        }
        resource.checkpoint(1);
        const auto ln2 = logarithm(resource, 2, 1, precision);
        auto magnitude = logarithm(resource, a.significand, denominator, precision);
        if (a.exponent >= 0)
        {
            auto lower = ln2.lower;
            auto upper = ln2.upper;
            lower.multiply(static_cast<std::uint64_t>(a.exponent));
            upper.multiply(static_cast<std::uint64_t>(a.exponent));
            magnitude.lower.add(lower);
            magnitude.upper.add(upper);
        }
        else
        {
            auto lower = ln2.lower;
            auto upper = ln2.upper;
            lower.multiply(static_cast<std::uint64_t>(-a.exponent));
            upper.multiply(static_cast<std::uint64_t>(-a.exponent));
            if (lower.compare(magnitude.upper) < 0)
            {
                lower = Natural(resource);
            }
            else
            {
                lower.subtract(magnitude.upper);
            }
            upper.subtract(magnitude.lower);
            magnitude = {std::move(lower), std::move(upper)};
        }
        auto boundary = logarithm(resource, 2 * overflowDenominator - 1, overflowDenominator, precision);
        auto lower = ln2.lower;
        auto upper = ln2.upper;
        lower.multiply(static_cast<std::uint64_t>(Binary::kBias));
        upper.multiply(static_cast<std::uint64_t>(Binary::kBias));
        boundary.lower.add(lower);
        boundary.upper.add(upper);
        magnitude.lower.multiply(b.significand);
        magnitude.upper.multiply(b.significand);
        if (binaryScale >= 0)
        {
            magnitude.lower.shiftLeft(static_cast<std::size_t>(binaryScale));
            magnitude.upper.shiftLeft(static_cast<std::size_t>(binaryScale));
        }
        else
        {
            boundary.lower.shiftLeft(static_cast<std::size_t>(-binaryScale));
            boundary.upper.shiftLeft(static_cast<std::size_t>(-binaryScale));
        }
        if (magnitude.lower.compare(boundary.upper) > 0)
        {
            return true;
        }
        if (magnitude.upper.compare(boundary.lower) < 0)
        {
            return false;
        }
        if (precision > std::numeric_limits<std::size_t>::max() / 2)
        {
            throw std::bad_alloc();
        }
        precision *= 2;
    }
}
} // namespace litrity::runtime::mathClassification
