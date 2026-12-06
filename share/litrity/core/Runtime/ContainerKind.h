#pragma once

#include <cstdint>
#include <string_view>

namespace litrity
{
// Private type identity. Wire readers reject Invalid and unknown discriminants.
enum class ContainerKind : std::uint8_t
{
    Invalid = 0,
    List = 1,
    Queue = 2,
    Deque = 3,
    FlatMap = 4,
    FlatMultimap = 5,
    FlatSet = 6,
    FlatMultiset = 7,
    TreeMap = 8,
    TreeMultimap = 9,
    TreeSet = 10,
    TreeMultiset = 11,
    HashMap = 12,
    HashMultimap = 13,
    HashSet = 14,
    HashMultiset = 15,
    Matrix = 16,
};

[[nodiscard]] constexpr bool isValidContainerKind(ContainerKind kind) noexcept
{
    return kind >= ContainerKind::List && kind <= ContainerKind::Matrix;
}

[[nodiscard]] constexpr bool isMapContainerKind(ContainerKind kind) noexcept
{
    switch (kind)
    {
    case ContainerKind::FlatMap:
    case ContainerKind::FlatMultimap:
    case ContainerKind::TreeMap:
    case ContainerKind::TreeMultimap:
    case ContainerKind::HashMap:
    case ContainerKind::HashMultimap:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] constexpr bool isSetContainerKind(ContainerKind kind) noexcept
{
    switch (kind)
    {
    case ContainerKind::FlatSet:
    case ContainerKind::FlatMultiset:
    case ContainerKind::TreeSet:
    case ContainerKind::TreeMultiset:
    case ContainerKind::HashSet:
    case ContainerKind::HashMultiset:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] constexpr bool isMultiContainerKind(ContainerKind kind) noexcept
{
    switch (kind)
    {
    case ContainerKind::FlatMultimap:
    case ContainerKind::FlatMultiset:
    case ContainerKind::TreeMultimap:
    case ContainerKind::TreeMultiset:
    case ContainerKind::HashMultimap:
    case ContainerKind::HashMultiset:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] constexpr bool isSequenceContainerKind(ContainerKind kind) noexcept
{
    return kind == ContainerKind::List || kind == ContainerKind::Queue || kind == ContainerKind::Deque;
}

[[nodiscard]] constexpr std::string_view containerKindName(ContainerKind kind) noexcept
{
    switch (kind)
    {
    case ContainerKind::List:
        return "list";
    case ContainerKind::Queue:
        return "queue";
    case ContainerKind::Deque:
        return "deque";
    case ContainerKind::FlatMap:
        return "map";
    case ContainerKind::FlatMultimap:
        return "multimap";
    case ContainerKind::FlatSet:
        return "sortedset";
    case ContainerKind::FlatMultiset:
        return "sortedmultiset";
    case ContainerKind::TreeMap:
        return "treemap";
    case ContainerKind::TreeMultimap:
        return "treemultimap";
    case ContainerKind::TreeSet:
        return "treeset";
    case ContainerKind::TreeMultiset:
        return "treemultiset";
    case ContainerKind::HashMap:
        return "hashmap";
    case ContainerKind::HashMultimap:
        return "hashmultimap";
    case ContainerKind::HashSet:
        return "hashset";
    case ContainerKind::HashMultiset:
        return "hashmultiset";
    case ContainerKind::Matrix:
        return "matrix";
    default:
        return "<invalid container>";
    }
}
} // namespace litrity
