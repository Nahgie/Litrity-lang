#pragma once

#include <cstdint>

namespace litrity
{
// Private, statically selected operations. Admission checks the complete family,
// argument and result contract before these values reach an execution backend.
enum class ContainerOperation : std::uint8_t
{
    Invalid = 0,
    Length,
    Rows,
    Columns,
    Read,
    Write,
    Clear,
    PushFront,
    PushBack,
    PopFront,
    PopBack,
    TryFront,
    TryBack,
    TryPopFront,
    TryPopBack,
    Peek,
    TryPeek,
    Contains,
    TryGet,
    TryAdd,
    Add,
    Remove,
    TryRemove,
    Count,
    GetFirst,
    TryGetFirst,
    GetAll,
    RemoveFirst,
    TryRemoveFirst,
    RemoveAll,
    Resize,
};

enum class ContainerProjection : std::uint8_t
{
    Index,
    Front,
    Back,
    Matrix,
    MappedOwner,
};

enum class ContainerIterationMode : std::uint8_t
{
    Snapshot,
    ConstBorrow,
    MutableBorrow,
};

[[nodiscard]] constexpr bool isValidContainerOperation(std::uint64_t operation) noexcept
{
    return operation >= static_cast<std::uint64_t>(ContainerOperation::Length) &&
           operation <= static_cast<std::uint64_t>(ContainerOperation::Resize);
}
} // namespace litrity
