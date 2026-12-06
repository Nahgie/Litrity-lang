#pragma once

#include <cstdint>
#include <limits>
#include <memory_resource>
#include <vector>

namespace litrity::runtime::stdlib
{
struct RegexMatch
{
    std::uint64_t start;
    std::uint64_t count;
};

namespace regex_detail
{
inline constexpr std::uint32_t kAbsent = std::numeric_limits<std::uint32_t>::max();
enum class Kind : std::uint8_t
{
    Empty,
    Character,
    Any,
    Begin,
    End,
    Class,
    Concat,
    Alternate,
    Repeat,
    Split,
    Accept
};

struct Range
{
    std::uint32_t first;
    std::uint32_t last;
};

struct State
{
    Kind kind = Kind::Accept;
    std::uint32_t first = kAbsent;
    std::uint32_t second = kAbsent;
    std::uint32_t scalar = 0;
    std::uint32_t count = 0;
    bool negative = false;
};

class Program
{
public:
    explicit Program(std::pmr::memory_resource* memory)
        : states(memory)
        , ranges(memory)
    {
    }

    std::pmr::vector<State> states;
    std::pmr::vector<Range> ranges;
    std::uint32_t entry = 0;
    std::uint32_t maximumMatchScalars = kAbsent;
    bool acceptsEveryPrefix = false;
};

[[nodiscard]] inline bool simpleCharacterMatches(const State& state, std::uint32_t scalar) noexcept
{
    return state.kind == Kind::Character ? scalar == state.scalar : state.kind == Kind::Any && scalar != '\n';
}

template <class Checkpoint>
[[nodiscard]] bool
characterMatches(const Program& program, const State& state, std::uint32_t scalar, Checkpoint checkpoint)
{
    if (state.kind == Kind::Class)
    {
        // Compilation merges sorted overlapping/adjacent intervals. There can
        // be fewer than 2^20 disjoint intervals in the fixed Unicode alphabet,
        // so membership needs at most 20 comparisons regardless of source size.
        std::uint32_t first = 0;
        auto count = state.count;
        while (count != 0)
        {
            checkpoint(1);
            const auto half = count / 2;
            const auto index = first + half;
            const auto& range = program.ranges[state.scalar + index];
            if (scalar < range.first)
            {
                count = half;
            }
            else if (scalar > range.last)
            {
                first = index + 1;
                count -= half + 1;
            }
            else
            {
                return !state.negative;
            }
        }
        return state.negative;
    }
    return simpleCharacterMatches(state, scalar);
}

}
}
