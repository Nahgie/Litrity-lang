#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <limits>

namespace litrity::runtime
{
enum class StorageProjectionKind : std::uint8_t
{
    Field,
    Element,
    MatrixRow,
    MatrixColumn,
};

struct StorageProjection
{
    StorageProjectionKind kind = StorageProjectionKind::Field;
    std::uint64_t index = std::numeric_limits<std::uint64_t>::max();
};

template <class Cancellation>
[[nodiscard]] bool storagePathsDisjoint(std::span<const StorageProjection> left,
                                        std::span<const StorageProjection> right,
                                        Cancellation& cancellation)
{
    const auto count = std::min(left.size(), right.size());
    for (std::size_t index = 0; index < count; ++index)
    {
        if (cancellation.poll())
        {
            return false;
        }
        if (left[index].kind != right[index].kind)
        {
            return false;
        }
        if (left[index].kind == StorageProjectionKind::MatrixRow)
        {
            // A coordinate pair identifies one cell. Either unequal known axis
            // proves disjointness even when the other axis is dynamic.
            if (index + 1 >= count || left[index + 1].kind != StorageProjectionKind::MatrixColumn ||
                right[index + 1].kind != StorageProjectionKind::MatrixColumn || cancellation.poll())
            {
                return false;
            }
            const auto leftRow = left[index].index;
            const auto rightRow = right[index].index;
            const auto leftColumn = left[index + 1].index;
            const auto rightColumn = right[index + 1].index;
            if ((leftRow != std::numeric_limits<std::uint64_t>::max() &&
                 rightRow != std::numeric_limits<std::uint64_t>::max() && leftRow != rightRow) ||
                (leftColumn != std::numeric_limits<std::uint64_t>::max() &&
                 rightColumn != std::numeric_limits<std::uint64_t>::max() && leftColumn != rightColumn))
            {
                return true;
            }
            if (leftRow == std::numeric_limits<std::uint64_t>::max() ||
                rightRow == std::numeric_limits<std::uint64_t>::max() ||
                leftColumn == std::numeric_limits<std::uint64_t>::max() ||
                rightColumn == std::numeric_limits<std::uint64_t>::max())
            {
                return false;
            }
            ++index;
            continue;
        }
        if ((left[index].kind != StorageProjectionKind::Field && left[index].kind != StorageProjectionKind::Element) ||
            left[index].index == std::numeric_limits<std::uint64_t>::max() ||
            right[index].index == std::numeric_limits<std::uint64_t>::max())
        {
            return false;
        }
        if (left[index].index != right[index].index)
        {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline bool storagePathsDisjoint(std::span<const StorageProjection> left,
                                               std::span<const StorageProjection> right) noexcept
{
    struct Uncancelled
    {
        [[nodiscard]] static constexpr bool poll() noexcept
        {
            return false;
        }
    } cancellation;

    return storagePathsDisjoint(left, right, cancellation);
}
}
