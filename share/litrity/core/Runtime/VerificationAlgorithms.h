#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <utility>

namespace litrity::runtime
{
struct UncancelledVerification
{
    [[nodiscard]] static constexpr bool poll() noexcept
    {
        return false;
    }

    [[nodiscard]] static constexpr bool pollBatch(std::uint32_t) noexcept
    {
        return false;
    }

    [[nodiscard]] static constexpr bool requested() noexcept
    {
        return false;
    }

    [[nodiscard]] static constexpr bool cancelled() noexcept
    {
        return false;
    }
};

// Verification charges comparisons. Standard algorithms leave their sequence
// unspecified, so use one allocation-free algorithm on every standard library.
// A cancelled sort leaves a permutation; callers must discard the partial proof.
template <class T, class Compare, class Cancellation>
[[nodiscard]] bool sortVerificationValues(std::span<T> values, Compare compare, Cancellation& cancellation)
{
    static_assert(std::is_nothrow_swappable_v<T>);
    if (cancellation.requested())
    {
        return false;
    }
    constexpr std::size_t kInsertionLimit = 16;
    if (values.size() <= kInsertionLimit)
    {
        for (std::size_t next = 1; next < values.size(); ++next)
        {
            if (cancellation.poll())
            {
                return false;
            }

            for (auto at = next; at != 0 && compare(values[at], values[at - 1]); --at)
            {
                std::swap(values[at], values[at - 1]);
            }
        }
        return !cancellation.requested();
    }

    bool ordered = true;
    for (std::size_t at = 1; at < values.size(); ++at)
    {
        if (cancellation.poll())
        {
            return false;
        }
        if (compare(values[at], values[at - 1]))
        {
            ordered = false;
            break;
        }
    }

    if (ordered)
    {
        return !cancellation.requested();
    }

    const auto siftDown = [&](std::size_t root, std::size_t count)
    {
        // root < count / 2 proves that both 2 * root + 1 and child + 1 fit.
        while (root < count / 2)
        {
            if (cancellation.poll())
            {
                return false;
            }
            auto child = root * 2 + 1;
            if (child + 1 < count && compare(values[child], values[child + 1]))
            {
                ++child;
            }
            if (!compare(values[root], values[child]))
            {
                break;
            }
            std::swap(values[root], values[child]);
            root = child;
        }
        return true;
    };

    for (auto parent = values.size() / 2; parent != 0;)
    {
        if (!siftDown(--parent, values.size()))
        {
            return false;
        }
    }

    for (auto count = values.size(); count > 1;)
    {
        if (cancellation.poll())
        {
            return false;
        }
        std::swap(values[0], values[--count]);
        if (!siftDown(0, count))
        {
            return false;
        }
    }

    return !cancellation.requested();
}

template <class T, class Compare> void sortVerificationValues(std::span<T> values, Compare compare)
{
    UncancelledVerification cancellation;
    static_cast<void>(sortVerificationValues(values, compare, cancellation));
}

template <class T, class Key, class Compare>
[[nodiscard]] std::size_t lowerBoundVerificationValue(std::span<T> values, const Key& key, Compare compare)
{
    std::size_t first = 0;
    std::size_t count = values.size();
    while (count != 0)
    {
        const auto half = count / 2;
        const auto middle = first + half;
        if (compare(values[middle], key))
        {
            first = middle + 1;
            count -= half + 1;
        }
        else
        {
            count = half;
        }
    }
    return first;
}

template <class T, class Key, class Compare>
[[nodiscard]] bool containsVerificationValue(std::span<T> values, const Key& key, Compare compare)
{
    const auto at = lowerBoundVerificationValue(values, key, compare);
    return at != values.size() && !compare(key, values[at]);
}
}
