#pragma once

#include "Runtime/LibraryOperation.h"

#include <cstdint>

namespace litrity::runtime
{
// The source borrow stays exclusive even when this receiver is too short to write.
// Zero identifies a read-only operation.
[[nodiscard]] constexpr std::uint32_t arrayAlgorithmMutationMinimum(LibraryOperation operation) noexcept
{
    switch (operation)
    {
    case LibraryOperation::ArrayFill:
    case LibraryOperation::ArrayIota:
        return 1;
    case LibraryOperation::ArrayReverse:
    case LibraryOperation::ArraySort:
    case LibraryOperation::ArraySortDescending:
    case LibraryOperation::ArrayStableSort:
    case LibraryOperation::ArrayStableSortDescending:
    case LibraryOperation::ArrayUniqueAdjacent:
        return 2;
    default:
        return 0;
    }
}

[[nodiscard]] constexpr bool arrayAlgorithmMutates(LibraryOperation operation) noexcept
{
    return arrayAlgorithmMutationMinimum(operation) != 0;
}

[[nodiscard]] constexpr bool arrayAlgorithmNumeric(LibraryOperation operation) noexcept
{
    switch (operation)
    {
    case LibraryOperation::ArraySum:
    case LibraryOperation::ArrayProduct:
    case LibraryOperation::ArrayPrefixSum:
    case LibraryOperation::ArrayDot:
    case LibraryOperation::ArrayIota:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] constexpr bool arrayAlgorithmOrdered(LibraryOperation operation) noexcept
{
    switch (operation)
    {
    case LibraryOperation::ArraySort:
    case LibraryOperation::ArraySortDescending:
    case LibraryOperation::ArrayStableSort:
    case LibraryOperation::ArrayStableSortDescending:
    case LibraryOperation::ArrayIsSorted:
    case LibraryOperation::ArrayIsSortedDescending:
    case LibraryOperation::ArrayLowerBound:
    case LibraryOperation::ArrayUpperBound:
    case LibraryOperation::ArrayTryBinarySearch:
    case LibraryOperation::ArrayTryMin:
    case LibraryOperation::ArrayTryMax:
        return true;
    default:
        return false;
    }
}

// Zero means there is no output-reference argument; argument zero is receiver.
[[nodiscard]] constexpr std::uint32_t arrayAlgorithmOutput(LibraryOperation operation) noexcept
{
    switch (operation)
    {
    case LibraryOperation::ArrayTryIndexOf:
    case LibraryOperation::ArrayTryBinarySearch:
        return 2;
    case LibraryOperation::ArrayTryMin:
    case LibraryOperation::ArrayTryMax:
        return 1;
    default:
        return 0;
    }
}
}
