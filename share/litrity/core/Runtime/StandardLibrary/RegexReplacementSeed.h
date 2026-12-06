#pragma once

#include "Runtime/StandardLibrary/RegexProgram.h"
#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory_resource>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace litrity::runtime::stdlib::regex_detail::replacement
{
// Construct the exact state at the first delivered leaf. Only the original
// reverse frontier is active during this prefix of the dyadic schedule.
template <class Checkpoint>
void seedWarmup(const regex_detail::Program& program,
                std::string_view text,
                std::size_t logicalBytes,
                std::uint64_t paddedLength,
                std::span<const std::uint64_t> boundary,
                bool startsAtAbsoluteBegin,
                std::span<const std::uint32_t> predicateOfState,
                std::span<const std::uint32_t> predicates,
                std::span<std::uint64_t> saved,
                std::span<std::uint64_t> working,
                std::pmr::memory_resource* memory,
                Checkpoint checkpoint)
{
    const auto count = program.states.size();
    if (logicalBytes > text.size() || logicalBytes > paddedLength || !std::has_single_bit(paddedLength) ||
        boundary.size() != count || predicateOfState.size() != count || saved.size() != count ||
        working.size() != count)
    {
        std::terminate();
    }
    const auto height = static_cast<std::uint32_t>(std::bit_width(paddedLength) - 1);
    const auto lowMask = [](std::uint32_t bits)
    {
        return bits >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1;
    };
    const auto laneMask = lowMask(height + 1);
    const auto firstPadded =
        logicalBytes == 0 ? std::uint32_t{0} : static_cast<std::uint32_t>(std::bit_width(logicalBytes - 1));
    const auto paddedLanes = laneMask & ~lowMask(firstPadded);
    if (logicalBytes == 0)
    {
        for (std::size_t state = 0; state < count; ++state)
        {
            checkpoint(1);
            saved[state] = boundary[state] != 0 ? laneMask : 0;
            working[state] = saved[state];
        }
        return;
    }

    std::pmr::vector<std::size_t> offsets(count + 1, std::size_t{0}, memory);
    std::pmr::vector<std::uint32_t> accepting(memory);
    for (std::size_t state = 0; state < count; ++state)
    {
        checkpoint(1);
        const auto& value = program.states[state];
        if (value.kind == regex_detail::Kind::Accept)
        {
            accepting.push_back(static_cast<std::uint32_t>(state));
        }
        else
        {
            ++offsets[static_cast<std::size_t>(value.first) + 1];
            if (value.kind == regex_detail::Kind::Split)
            {
                ++offsets[static_cast<std::size_t>(value.second) + 1];
            }
        }
    }
    for (std::size_t index = 1; index < offsets.size(); ++index)
    {
        checkpoint(1);
        offsets[index] += offsets[index - 1];
    }
    std::pmr::vector<std::uint32_t> edges(offsets.back(), std::uint32_t{0}, memory);
    {
        std::pmr::vector<std::size_t> cursor(offsets, memory);
        for (std::size_t state = 0; state < count; ++state)
        {
            checkpoint(1);
            const auto& value = program.states[state];
            if (value.kind != regex_detail::Kind::Accept)
            {
                edges[cursor[value.first]++] = static_cast<std::uint32_t>(state);
                if (value.kind == regex_detail::Kind::Split)
                {
                    edges[cursor[value.second]++] = static_cast<std::uint32_t>(state);
                }
            }
        }
    }
    std::pmr::vector<std::uint32_t> active(memory);
    std::pmr::vector<std::uint32_t> next(memory);
    std::pmr::vector<std::uint32_t> pending(memory);
    active.reserve(count);
    next.reserve(count);
    pending.reserve(count);
    std::pmr::vector<std::uint8_t> visited(count, std::uint8_t{0}, memory);
    std::uint8_t generation = 1;
    const auto consumes = [](regex_detail::Kind kind)
    {
        return kind == regex_detail::Kind::Character || kind == regex_detail::Kind::Class ||
               kind == regex_detail::Kind::Any;
    };
    for (std::size_t state = 0; state < count; ++state)
    {
        checkpoint(1);
        saved[state] = boundary[state] != 0 ? paddedLanes : 0;
        if (boundary[state] == 0)
        {
            continue;
        }
        visited[state] = generation;
        for (auto edge = offsets[state]; edge < offsets[state + 1]; ++edge)
        {
            checkpoint(1);
            const auto predecessor = edges[edge];
            if (consumes(program.states[predecessor].kind))
            {
                active.push_back(predecessor);
            }
        }
    }
    const auto add = [&](std::uint32_t initial, std::size_t position)
    {
        if (visited[initial] == generation)
        {
            return;
        }
        visited[initial] = generation;
        pending.push_back(initial);
        while (!pending.empty())
        {
            checkpoint(1);
            const auto state = pending.back();
            pending.pop_back();
            for (auto edge = offsets[state]; edge < offsets[static_cast<std::size_t>(state) + 1]; ++edge)
            {
                checkpoint(1);
                const auto predecessor = edges[edge];
                const auto kind = program.states[predecessor].kind;
                if (kind == regex_detail::Kind::Split ||
                    (kind == regex_detail::Kind::Begin && position == 0 && startsAtAbsoluteBegin))
                {
                    if (visited[predecessor] != generation)
                    {
                        visited[predecessor] = generation;
                        pending.push_back(predecessor);
                    }
                }
                else if (consumes(kind))
                {
                    // Every consuming state has one successor; visiting that
                    // successor once admits this predecessor at most once.
                    next.push_back(predecessor);
                }
            }
        }
    };
    bool cachePredicates = !predicates.empty() && predicates.size() <= 8;
    if (cachePredicates)
    {
        for (const auto predicate : predicates)
        {
            checkpoint(1);
            const auto& state = program.states[predicate];
            if (state.kind == regex_detail::Kind::Class && state.count > 8)
            {
                cachePredicates = false;
                break;
            }
        }
    }
    auto position = logicalBytes;
    while (position != 0)
    {
        --position;
        checkpoint(1);
        if ((static_cast<std::uint8_t>(text[position]) & 0xC0U) != 0x80U)
        {
            const auto decoded = unicode::decodeUtf8(text, position);
            if (!decoded)
            {
                std::terminate();
            }
            if (generation == std::numeric_limits<std::uint8_t>::max())
            {
                checkpoint(static_cast<std::uint64_t>(count));
                std::fill(visited.begin(), visited.end(), std::uint8_t{0});
                generation = 1;
            }
            else
            {
                ++generation;
            }
            next.clear();
            // Repeated consuming states share at most eight prepared
            // small predicates. Require four active states per predicate before
            // paying for a complete small predicate row and its map lookups.
            if (cachePredicates && active.size() >= predicates.size() * 4)
            {
                std::array<std::uint8_t, 8> matches{};
                for (std::size_t predicate = 0; predicate < predicates.size(); ++predicate)
                {
                    checkpoint(1);
                    matches[predicate] = static_cast<std::uint8_t>(regex_detail::characterMatches(
                        program, program.states[predicates[predicate]], decoded->scalar, checkpoint));
                }
                for (const auto state : active)
                {
                    checkpoint(1);
                    if (matches[predicateOfState[state]] != 0)
                    {
                        add(state, position);
                    }
                }
            }
            else
            {
                for (const auto state : active)
                {
                    checkpoint(1);
                    if (regex_detail::characterMatches(program, program.states[state], decoded->scalar, checkpoint))
                    {
                        add(state, position);
                    }
                }
            }
            for (const auto state : accepting)
            {
                add(state, position);
            }
            active.swap(next);
        }
        if (std::has_single_bit(position))
        {
            const auto lane = std::uint64_t{1} << std::countr_zero(position);
            for (std::size_t state = 0; state < count; ++state)
            {
                checkpoint(1);
                if (visited[state] == generation)
                {
                    saved[state] |= lane;
                }
            }
        }
    }
    for (std::size_t state = 0; state < count; ++state)
    {
        checkpoint(1);
        working[state] = ((saved[state] << 1) & laneMask) | (visited[state] == generation ? 1U : 0U);
    }
}
} // namespace litrity::runtime::stdlib::regex_detail::replacement
