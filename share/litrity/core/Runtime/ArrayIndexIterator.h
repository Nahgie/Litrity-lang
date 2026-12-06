#pragma once

#include <compare>
#include <cstddef>
#include <functional>
#include <iterator>
#include <type_traits>
#include <utility>

namespace litrity::runtime
{
// Index real objects through their owning layout. This deliberately avoids
// pointer arithmetic across T subobjects in wrapper or byte-array storage.
// Access also checks the invocation budget, bounding otherwise opaque STL loops.
template <typename Access> class ArrayIndexIterator
{
public:
    using difference_type = std::ptrdiff_t;
    using reference = std::invoke_result_t<Access&, difference_type>;
    using value_type = std::remove_cvref_t<reference>;
    using iterator_category = std::random_access_iterator_tag;
    using iterator_concept = std::random_access_iterator_tag;

    ArrayIndexIterator() = default;

    ArrayIndexIterator(Access& access, difference_type index) noexcept
        : access_(&access)
        , index_(index)
    {
    }

    [[nodiscard]] reference operator*() const
    {
        return std::invoke(*access_, index_);
    }

    [[nodiscard]] reference operator[](difference_type offset) const
    {
        return std::invoke(*access_, index_ + offset);
    }

    ArrayIndexIterator& operator++() noexcept
    {
        ++index_;
        return *this;
    }

    ArrayIndexIterator operator++(int) noexcept
    {
        auto copy = *this;
        ++*this;
        return copy;
    }

    ArrayIndexIterator& operator--() noexcept
    {
        --index_;
        return *this;
    }

    ArrayIndexIterator operator--(int) noexcept
    {
        auto copy = *this;
        --*this;
        return copy;
    }

    ArrayIndexIterator& operator+=(difference_type offset) noexcept
    {
        index_ += offset;
        return *this;
    }

    ArrayIndexIterator& operator-=(difference_type offset) noexcept
    {
        index_ -= offset;
        return *this;
    }

    [[nodiscard]] friend ArrayIndexIterator operator+(ArrayIndexIterator value, difference_type offset) noexcept
    {
        return value += offset;
    }

    [[nodiscard]] friend ArrayIndexIterator operator+(difference_type offset, ArrayIndexIterator value) noexcept
    {
        return value += offset;
    }

    [[nodiscard]] friend ArrayIndexIterator operator-(ArrayIndexIterator value, difference_type offset) noexcept
    {
        return value -= offset;
    }

    [[nodiscard]] friend difference_type operator-(ArrayIndexIterator left, ArrayIndexIterator right) noexcept
    {
        return left.index_ - right.index_;
    }

    [[nodiscard]] friend bool operator==(ArrayIndexIterator left, ArrayIndexIterator right) noexcept
    {
        return left.index_ == right.index_;
    }

    [[nodiscard]] friend auto operator<=>(ArrayIndexIterator left, ArrayIndexIterator right) noexcept
    {
        return left.index_ <=> right.index_;
    }

private:
    Access* access_ = nullptr;
    difference_type index_ = 0;
};
}
