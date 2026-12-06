#pragma once

#include "Diagnostics/DiagnosticRegistry.h"

#include <algorithm>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <iterator>
#include <memory_resource>
#include <type_traits>
#include <utility>
#include <vector>

namespace litrity::runtime
{
// These are internal kernels. Callers enforce the approved element types, rooted
// exclusive borrows, COW, execution budgets and allocation-failure boundaries.
// Comparators/projectors are implementation adapters, never source callbacks.
class ArrayLess
{
public:
    template <typename T>
    [[nodiscard]] bool operator()(const T& left, const T& right) const noexcept(noexcept(left < right))
    {
        if constexpr (std::is_floating_point_v<T>)
        {
            if (std::isnan(left))
            {
                return false;
            }
            if (std::isnan(right))
            {
                return true;
            }
        }
        return left < right;
    }
};

template <typename Less = ArrayLess> class ArrayDescending
{
public:
    Less less;

    template <typename T> [[nodiscard]] bool operator()(const T& left, const T& right) const
    {
        return std::invoke(less, right, left);
    }
};

// Unlike sorting, extrema propagate NaN and select the specified signed zero.
// Nonzero ties retain the first value; an existing NaN remains selected.
template <bool Maximum> class ArrayPreferExtremum
{
public:
    template <typename T> [[nodiscard]] bool operator()(const T& candidate, const T& current) const
    {
        if constexpr (std::is_floating_point_v<T>)
        {
            if (std::isnan(current))
            {
                return false;
            }
            if (std::isnan(candidate))
            {
                return true;
            }
            if (candidate == T{0} && current == T{0})
            {
                return Maximum ? std::signbit(current) && !std::signbit(candidate)
                               : !std::signbit(current) && std::signbit(candidate);
            }
        }
        return Maximum ? current < candidate : candidate < current;
    }
};

template <std::input_iterator Iterator, typename T, typename Equal = std::equal_to<>>
[[nodiscard]] bool arrayContains(Iterator first, Iterator last, const T& value, Equal equal = {})
{
    return std::find_if(first,
                        last,
                        [&](const auto& element)
                        {
                            return std::invoke(equal, element, value);
                        }) != last;
}

template <std::input_iterator Iterator, typename T, typename Equal = std::equal_to<>>
[[nodiscard]] std::uint64_t arrayCount(Iterator first, Iterator last, const T& value, Equal equal = {})
{
    std::uint64_t count = 0;
    for (; first != last; ++first)
    {
        count += std::invoke(equal, *first, value);
    }
    return count;
}

template <std::input_iterator Iterator, typename T, typename Equal = std::equal_to<>>
[[nodiscard]] bool
arrayTryIndexOf(Iterator first, Iterator last, const T& value, std::uint64_t& output, Equal equal = {})
{
    std::uint64_t index = 0;
    for (; first != last; ++first, ++index)
    {
        if (std::invoke(equal, *first, value))
        {
            output = index;
            return true;
        }
    }
    return false;
}

template <typename Iterator>
concept ArrayMutableIterator = std::random_access_iterator<Iterator> &&
                               std::same_as<std::iter_reference_t<Iterator>, std::iter_value_t<Iterator>&>;

template <ArrayMutableIterator Iterator> void arrayReverse(Iterator first, Iterator last)
{
    std::reverse(first, last);
}

// Capture before the first write, including when the input aliases an element.
template <ArrayMutableIterator Iterator>
void arrayFill(Iterator first, Iterator last, std::iter_value_t<Iterator> value)
{
    std::fill(first, last, value);
}

template <ArrayMutableIterator Iterator, typename Less = ArrayLess>
void arraySort(Iterator first, Iterator last, Less less = {})
{
    if (first == last)
    {
        return;
    }
    std::sort(first, last, std::move(less));
}

// A required scratch allocation either succeeds or propagates to the caller.
// There is no allocation-free O(n log^2 n) fallback. Moves support private
// noncopyable values; fatal failures do not promise mutation rollback.
template <ArrayMutableIterator Iterator, typename Less = ArrayLess>
void arrayStableSort(Iterator first, Iterator last, std::pmr::memory_resource* resource, Less less = {})
{
    if (first == last)
    {
        return;
    }
    using Difference = std::iter_difference_t<Iterator>;
    const auto count = static_cast<std::size_t>(last - first);
    if (count < 2)
    {
        return;
    }
    std::pmr::vector<std::iter_value_t<Iterator>> scratch(resource);
    scratch.reserve(count);
    for (std::size_t width = 1; width < count;)
    {
        for (std::size_t start = 0; start < count;)
        {
            const std::size_t middle = start + std::min(width, count - start);
            const std::size_t end = middle + std::min(width, count - middle);
            // Standard merge retains the left run on ties. Move iterators
            // support noncopyable values; reserved scratch never overlaps input.
            const auto left = std::make_move_iterator(first + static_cast<Difference>(start));
            const auto middleIterator = std::make_move_iterator(first + static_cast<Difference>(middle));
            const auto right = std::make_move_iterator(first + static_cast<Difference>(end));
            std::merge(left, middleIterator, middleIterator, right, std::back_inserter(scratch), std::ref(less));
            start = end;
        }
        std::move(scratch.begin(), scratch.end(), first);
        scratch.clear();
        if (width >= count - width)
        {
            break;
        }
        width += width;
    }
}

template <std::forward_iterator Iterator, typename Less = ArrayLess>
[[nodiscard]] bool arrayIsSorted(Iterator first, Iterator last, Less less = {})
{
    return std::is_sorted(first, last, std::move(less));
}

template <std::forward_iterator Iterator, typename T, typename Less = ArrayLess>
[[nodiscard]] std::expected<std::uint64_t, DiagnosticCode>
arrayLowerBound(Iterator first, Iterator last, const T& value, Less less = {})
{
    if (!arrayIsSorted(first, last, std::ref(less)))
    {
        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
    }
    if (first == last)
    {
        return std::uint64_t{0};
    }
    return static_cast<std::uint64_t>(std::distance(first, std::lower_bound(first, last, value, std::ref(less))));
}

template <std::forward_iterator Iterator, typename T, typename Less = ArrayLess>
[[nodiscard]] std::expected<std::uint64_t, DiagnosticCode>
arrayUpperBound(Iterator first, Iterator last, const T& value, Less less = {})
{
    if (!arrayIsSorted(first, last, std::ref(less)))
    {
        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
    }
    if (first == last)
    {
        return std::uint64_t{0};
    }
    return static_cast<std::uint64_t>(std::distance(first, std::upper_bound(first, last, value, std::ref(less))));
}

template <std::forward_iterator Iterator, typename T, typename Less = ArrayLess>
[[nodiscard]] std::expected<bool, DiagnosticCode>
arrayTryBinarySearch(Iterator first, Iterator last, const T& value, std::uint64_t& output, Less less = {})
{
    if (!arrayIsSorted(first, last, std::ref(less)))
    {
        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
    }
    if (first == last)
    {
        return false;
    }
    const auto found = std::lower_bound(first, last, value, std::ref(less));
    if (found == last || std::invoke(less, value, *found))
    {
        return false;
    }
    output = static_cast<std::uint64_t>(std::distance(first, found));
    return true;
}

// Returns the retained end. The dynamic-array adapter removes the tail and
// returns oldLength-newLength; fixed arrays cannot expose this operation.
template <ArrayMutableIterator Iterator, typename Equal = std::equal_to<>>
[[nodiscard]] Iterator arrayUniqueAdjacent(Iterator first, Iterator last, Equal equal = {})
{
    return std::unique(first, last, std::move(equal));
}

template <std::forward_iterator Iterator, typename T, typename Prefer, typename Project = std::identity>
[[nodiscard]] bool arrayTryExtremum(Iterator first, Iterator last, T& output, Prefer prefer, Project project = {})
{
    if (first == last)
    {
        return false;
    }
    auto selected = first;
    for (++first; first != last; ++first)
    {
        if (std::invoke(prefer, std::invoke(project, *first), std::invoke(project, *selected)))
        {
            selected = first;
        }
    }
    output = *selected;
    return true;
}

template <std::forward_iterator Iterator, typename T, typename Project = std::identity>
[[nodiscard]] bool arrayTryMin(Iterator first, Iterator last, T& output, Project project = {})
{
    return arrayTryExtremum(first, last, output, ArrayPreferExtremum<false>{}, std::move(project));
}

template <std::forward_iterator Iterator, typename T, typename Project = std::identity>
[[nodiscard]] bool arrayTryMax(Iterator first, Iterator last, T& output, Project project = {})
{
    return arrayTryExtremum(first, last, output, ArrayPreferExtremum<true>{}, std::move(project));
}

// Arithmetic callbacks return expected<T, DiagnosticCode> and implement one
// exact-width operation. VM/Debug supply checked arithmetic, compiled Release
// supplies wrapping integers. Floating callbacks round each operation once.
template <std::input_iterator Iterator, typename T, typename Operation, typename Project = std::identity>
[[nodiscard]] std::expected<T, DiagnosticCode>
arrayAccumulate(Iterator first, Iterator last, T initial, Operation operation, Project project = {})
{
    for (; first != last; ++first)
    {
        const auto next = std::invoke(operation, initial, std::invoke(project, *first));
        if (!next)
        {
            return std::unexpected(next.error());
        }
        initial = *next;
    }
    return initial;
}

template <std::input_iterator Iterator, typename T, typename Add, typename Project = std::identity>
[[nodiscard]] std::expected<T, DiagnosticCode>
arraySum(Iterator first, Iterator last, T initial, Add add, Project project = {})
{
    return arrayAccumulate(first, last, initial, std::move(add), std::move(project));
}

template <std::input_iterator Iterator, typename T, typename Multiply, typename Project = std::identity>
[[nodiscard]] std::expected<T, DiagnosticCode>
arrayProduct(Iterator first, Iterator last, T initial, Multiply multiply, Project project = {})
{
    return arrayAccumulate(first, last, initial, std::move(multiply), std::move(project));
}

class ArrayStore
{
public:
    template <typename Destination, typename T> void operator()(Destination& destination, const T& value) const
    {
        destination = value;
    }
};

// The caller provides output storage for exactly distance(first,last) elements,
// independent of the source value. Store adapts private VM scalar slots.
template <std::input_iterator Iterator,
          typename Output,
          typename T,
          typename Add,
          typename Project = std::identity,
          typename Store = ArrayStore>
[[nodiscard]] std::expected<void, DiagnosticCode>
arrayPrefixSum(Iterator first, Iterator last, Output output, T initial, Add add, Project project = {}, Store store = {})
{
    for (; first != last; ++first, ++output)
    {
        const auto next = std::invoke(add, initial, std::invoke(project, *first));
        if (!next)
        {
            return std::unexpected(next.error());
        }
        initial = *next;
        std::invoke(store, *output, initial);
    }
    return {};
}

template <std::forward_iterator Left,
          std::forward_iterator Right,
          typename T,
          typename Add,
          typename Multiply,
          typename LeftProject = std::identity,
          typename RightProject = std::identity>
[[nodiscard]] std::expected<T, DiagnosticCode> arrayDot(Left first,
                                                        Left last,
                                                        Right other,
                                                        Right otherLast,
                                                        T initial,
                                                        Add add,
                                                        Multiply multiply,
                                                        LeftProject leftProject = {},
                                                        RightProject rightProject = {})
{
    const auto count = first == last ? std::iter_difference_t<Left>{0} : std::distance(first, last);
    const auto otherCount = other == otherLast ? std::iter_difference_t<Right>{0} : std::distance(other, otherLast);
    if (count != otherCount)
    {
        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
    }
    for (; first != last; ++first, ++other)
    {
        const auto product = std::invoke(multiply, std::invoke(leftProject, *first), std::invoke(rightProject, *other));
        if (!product)
        {
            return std::unexpected(product.error());
        }
        const auto next = std::invoke(add, initial, *product);
        if (!next)
        {
            return std::unexpected(next.error());
        }
        initial = *next;
    }
    return initial;
}

template <ArrayMutableIterator Iterator, typename T, typename Add, typename Store = ArrayStore>
[[nodiscard]] std::expected<void, DiagnosticCode>
arrayIota(Iterator first, Iterator last, T initial, Add add, Store store = {})
{
    while (first != last)
    {
        std::invoke(store, *first, initial);
        ++first;
        if (first == last)
        {
            break;
        }
        const auto next = std::invoke(add, initial, T{1});
        if (!next)
        {
            return std::unexpected(next.error());
        }
        initial = *next;
    }
    return {};
}
} // namespace litrity::runtime
