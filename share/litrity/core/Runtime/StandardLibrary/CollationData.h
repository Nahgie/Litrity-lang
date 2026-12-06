#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace litrity::runtime::stdlib::collation_detail
{
struct Node
{
    std::uint32_t edgeStart;
    std::uint32_t weightStart;
    std::uint16_t edgeCount;
    std::uint16_t weightCount;
};

struct Edge
{
    std::uint32_t scalar;
    std::uint32_t node;
};

struct Element
{
    std::uint16_t primary;
    std::uint16_t secondary;
    std::uint16_t tertiary;
};

struct ImplicitRange
{
    std::uint32_t first;
    std::uint32_t last;
    std::uint16_t weight;
    std::uint32_t base;
    bool han;
};

[[nodiscard]] std::span<const Node> nodes() noexcept;
[[nodiscard]] std::span<const Edge> edges() noexcept;
[[nodiscard]] std::span<const Element> elements() noexcept;
[[nodiscard]] std::span<const ImplicitRange> implicitRanges() noexcept;

inline constexpr std::size_t kAsciiElementCount = 0x80;
[[nodiscard]] std::span<const Element, kAsciiElementCount> asciiElements() noexcept;
}
