#pragma once

#include "Runtime/OperationFailure.h"
#include "Runtime/StandardLibrary/RegexProgram.h"
#include "Runtime/StandardLibrary/RegexReplacementSeed.h"
#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory_resource>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace litrity::runtime::stdlib::regex_detail::replacement
{
struct InputPlanes
{
    std::array<std::uint64_t, 21> scalar{};
    std::uint64_t consuming = 0;
    std::uint64_t beginning = 0;
};

struct DecodedInputPlanes : InputPlanes
{
    // This native specialization is admitted when S >= the 64 lane width.
    // It avoids reconstructing the same scalar separately for each class.
    std::array<std::uint32_t, 64> scalarAtDepth{};
};

template <class Input> class PreparedInput
{
public:
    explicit PreparedInput(const Input& input)
        : source(input)
        , scalar(input.scalar)
        , consuming(input.consuming)
    {
        upperNonzero[21] = 0;
        for (std::uint32_t digit = 21; digit-- != 0;)
        {
            upperNonzero[digit] = upperNonzero[digit + 1] | scalar[digit];
        }
    }

    [[nodiscard]] std::uint32_t point(std::uint64_t lane) const noexcept
    {
        if constexpr (requires { source.scalarAtDepth[0]; })
        {
            return source.scalarAtDepth[static_cast<std::uint32_t>(std::countr_zero(lane))];
        }
        else
        {
            std::uint32_t value = 0;
            for (std::uint32_t digit = 0; digit < 21; ++digit)
            {
                if ((scalar[digit] & lane) != 0)
                {
                    value |= std::uint32_t{1} << digit;
                }
            }
            return value;
        }
    }

    [[nodiscard]] static constexpr std::uint32_t pointCost() noexcept
    {
        if constexpr (requires(const Input& input) { input.scalarAtDepth[0]; })
        {
            return 1;
        }
        else
        {
            return 21;
        }
    }

    const Input& source;
    const std::array<std::uint64_t, 21>& scalar;
    std::uint64_t consuming;
    std::array<std::uint64_t, 22> upperNonzero{};
};

[[nodiscard]] inline std::uint64_t lowMask(std::uint32_t count) noexcept
{
    return count >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << count) - 1;
}

[[nodiscard]] inline std::uint64_t saturatingAdd(std::uint64_t left, std::uint64_t right) noexcept
{
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    return right > maximum - left ? maximum : left + right;
}

// Public dispatch reaches this kernel only for more than 64 original states.
// Each segment has at most 64 depth lanes, so direct input gathering costs O(S).
// The growing-word construction and its other regimes are documented in Test;
// this is its standard uint64_t specialization, with no input-sized row table.
class Input
{
public:
    Input(std::string_view text,
          std::uint64_t paddedLength,
          std::size_t,
          std::pmr::memory_resource*,
          bool startsAtAbsoluteBegin = true,
          std::optional<std::size_t> logicalBytes = std::nullopt)
        : text_(text)
        , logicalBytes_(logicalBytes.value_or(text.size()))
        , paddedLength_(paddedLength)
        , startsAtAbsoluteBegin_(startsAtAbsoluteBegin)
    {
    }

    template <class Checkpoint>
    [[nodiscard]] const DecodedInputPlanes& at(std::uint64_t tick, std::uint64_t active, Checkpoint checkpoint)
    {
        if (!scalarOnly_)
        {
            planes_.scalar.fill(0);
        }
        planes_.consuming = 0;
        planes_.beginning = 0;
        while (active != 0)
        {
            checkpoint(1);
            const auto depth = static_cast<std::uint32_t>(std::countr_zero(active));
            const auto lane = std::uint64_t{1} << depth;
            const auto position = (tick ^ (lane - 1)) - (paddedLength_ - lane);
            active &= active - 1;
            if (position >= logicalBytes_ ||
                (static_cast<std::uint8_t>(text_[static_cast<std::size_t>(position)]) & 0xC0U) == 0x80U)
            {
                continue;
            }
            const auto decoded = unicode::decodeUtf8(text_, static_cast<std::size_t>(position));
            if (!decoded)
            {
                std::terminate();
            }
            planes_.scalarAtDepth[depth] = decoded->scalar;
            planes_.consuming |= lane;
            if (position == 0 && startsAtAbsoluteBegin_)
            {
                planes_.beginning |= lane;
            }
            if (!scalarOnly_)
            {
                auto point = decoded->scalar;
                while (point != 0)
                {
                    checkpoint(1);
                    const auto digit = static_cast<std::uint32_t>(std::countr_zero(point));
                    planes_.scalar[digit] |= lane;
                    point &= point - 1;
                }
            }
        }
        return planes_;
    }

    void setScalarOnly(bool value) noexcept
    {
        scalarOnly_ = value;
    }

private:
    bool scalarOnly_ = false;
    std::string_view text_;
    std::size_t logicalBytes_;
    std::uint64_t paddedLength_;
    bool startsAtAbsoluteBegin_;
    DecodedInputPlanes planes_;
};

struct EpsilonTargets
{
    std::array<std::uint32_t, 2> values{};
    std::uint32_t count = 0;
};

[[nodiscard]] inline EpsilonTargets epsilonTargets(const State& state, std::uint32_t context) noexcept
{
    if (state.kind == Kind::Split)
    {
        return {{state.first, state.second}, 2};
    }
    if ((state.kind == Kind::Begin && (context & 1U) != 0) || (state.kind == Kind::End && (context & 2U) != 0))
    {
        return {{state.first, 0}, 1};
    }
    return {};
}

// Epsilon SCCs are static for each of the four absolute-anchor contexts.
// Component IDs have source-before-target topological order. Applying the
// condensation performs O(S) word OR operations, simultaneously for all lanes.
class Condensation
{
public:
    template <class Checkpoint>
    Condensation(const Program& program,
                 std::uint32_t context,
                 std::pmr::memory_resource* memory,
                 Checkpoint checkpoint)
        : program_(program)
        , context_(context)
        , component_(program.states.size(), regex_detail::kAbsent, memory)
        , memberOffsets_(memory)
        , members_(program.states.size(), std::uint32_t{0}, memory)
    {
        const auto count = static_cast<std::uint32_t>(program.states.size());
        std::pmr::vector<std::size_t> reverseOffsets(program.states.size() + 1, std::size_t{0}, memory);
        for (const auto& state : program.states)
        {
            const auto targets = epsilonTargets(state, context);
            for (std::uint32_t edge = 0; edge < targets.count; ++edge)
            {
                checkpoint(1);
                ++reverseOffsets[targets.values[edge] + 1];
            }
        }
        for (std::size_t index = 1; index < reverseOffsets.size(); ++index)
        {
            checkpoint(1);
            reverseOffsets[index] += reverseOffsets[index - 1];
        }
        std::pmr::vector<std::uint32_t> reverseEdges(reverseOffsets.back(), std::uint32_t{0}, memory);
        std::pmr::vector<std::size_t> cursor(reverseOffsets, memory);
        for (std::uint32_t source = 0; source < count; ++source)
        {
            const auto targets = epsilonTargets(program.states[source], context);
            for (std::uint32_t edge = 0; edge < targets.count; ++edge)
            {
                checkpoint(1);
                reverseEdges[cursor[targets.values[edge]]++] = source;
            }
        }

        struct Frame
        {
            std::uint32_t vertex;
            std::uint32_t next;
        };

        std::pmr::vector<Frame> stack(memory);
        std::pmr::vector<std::uint32_t> order(memory);
        std::pmr::vector<std::uint8_t> visited(count, std::uint8_t{0}, memory);
        stack.reserve(count);
        order.reserve(count);
        for (std::uint32_t root = 0; root < count; ++root)
        {
            if (visited[root] != 0)
            {
                continue;
            }
            visited[root] = 1;
            stack.push_back({root, 0});
            while (!stack.empty())
            {
                checkpoint(1);
                auto& frame = stack.back();
                const auto targets = epsilonTargets(program.states[frame.vertex], context);
                if (frame.next == targets.count)
                {
                    order.push_back(frame.vertex);
                    stack.pop_back();
                    continue;
                }
                const auto target = targets.values[frame.next++];
                if (visited[target] == 0)
                {
                    visited[target] = 1;
                    stack.push_back({target, 0});
                }
            }
        }
        std::uint32_t componentCount = 0;
        for (auto iterator = order.rbegin(); iterator != order.rend(); ++iterator)
        {
            const auto root = *iterator;
            if (component_[root] != regex_detail::kAbsent)
            {
                continue;
            }
            component_[root] = componentCount;
            stack.push_back({root, 0});
            while (!stack.empty())
            {
                checkpoint(1);
                const auto vertex = stack.back().vertex;
                stack.pop_back();
                for (auto edge = reverseOffsets[vertex]; edge < reverseOffsets[vertex + 1]; ++edge)
                {
                    checkpoint(1);
                    const auto target = reverseEdges[edge];
                    if (component_[target] == regex_detail::kAbsent)
                    {
                        component_[target] = componentCount;
                        stack.push_back({target, 0});
                    }
                }
            }
            ++componentCount;
        }
        memberOffsets_.resize(static_cast<std::size_t>(componentCount) + 1, 0);
        for (const auto component : component_)
        {
            ++memberOffsets_[component + 1];
        }
        for (std::size_t index = 1; index < memberOffsets_.size(); ++index)
        {
            memberOffsets_[index] += memberOffsets_[index - 1];
        }
        cursor.assign(memberOffsets_.begin(), memberOffsets_.end());
        for (std::uint32_t vertex = 0; vertex < count; ++vertex)
        {
            members_[cursor[component_[vertex]]++] = vertex;
        }
    }

    template <class Checkpoint>
    void apply(std::span<const std::uint64_t> bases,
               std::uint64_t mask,
               std::span<std::uint64_t> values,
               std::span<std::uint64_t> output,
               Checkpoint checkpoint) const
    {
        if (mask == 0)
        {
            return;
        }
        for (auto component = memberOffsets_.size() - 1; component-- != 0;)
        {
            std::uint64_t value = 0;
            for (auto index = memberOffsets_[component]; index < memberOffsets_[component + 1]; ++index)
            {
                checkpoint(1);
                const auto vertex = members_[index];
                value |= bases[vertex] & mask;
                const auto targets = epsilonTargets(program_.states[vertex], context_);
                for (std::uint32_t edge = 0; edge < targets.count; ++edge)
                {
                    checkpoint(1);
                    const auto targetComponent = component_[targets.values[edge]];
                    if (targetComponent != component)
                    {
                        if (targetComponent < component)
                        {
                            std::terminate();
                        }
                        value |= values[targetComponent];
                    }
                }
            }
            values[component] = value;
        }
        for (std::size_t vertex = 0; vertex < component_.size(); ++vertex)
        {
            checkpoint(1);
            output[vertex] |= values[component_[vertex]];
        }
    }

private:
    friend class ExecutionPlan;
    const Program& program_;
    std::uint32_t context_;
    std::pmr::vector<std::uint32_t> component_;
    std::pmr::vector<std::uint32_t> memberOffsets_;
    std::pmr::vector<std::uint32_t> members_;
};

// The tape and contiguous consuming runs partition the original states.
// Each external epsilon edge occurs once; absent IDs separate SCC lists.
class ExecutionPlan
{
    struct ConsumeRun
    {
        std::uint32_t state;
        std::uint32_t target;
        std::uint32_t count;
    };

public:
    template <class Checkpoint>
    ExecutionPlan(const Condensation& graph,
                  std::span<const std::uint32_t> predicateOfState,
                  std::pmr::memory_resource* memory,
                  Checkpoint checkpoint)
        : tape_(memory)
        , runs_(memory)
        , predicateOfState_(predicateOfState)
    {
        const auto& states = graph.program_.states;
        if (states.size() > tape_.max_size() / 5)
        {
            throw std::bad_alloc{};
        }
        tape_.reserve(states.size() * 5);
        if (states.size() / 4 > runs_.max_size())
        {
            throw std::bad_alloc{};
        }
        runs_.reserve(states.size() / 4);
        std::size_t index = 0;
        while (index < states.size())
        {
            checkpoint(1);
            if (!consumes(states[index].kind))
            {
                ++index;
                continue;
            }
            auto end = index + 1;
            while (end < states.size())
            {
                checkpoint(1);
                if (!consumes(states[end].kind) ||
                    static_cast<std::uint64_t>(states[end].first) !=
                        static_cast<std::uint64_t>(states[index].first) + static_cast<std::uint64_t>(end - index))
                {
                    break;
                }
                ++end;
            }
            if (end - index >= 4)
            {
                runs_.push_back(
                    {static_cast<std::uint32_t>(index), states[index].first, static_cast<std::uint32_t>(end - index)});
            }
            else
            {
                for (auto state = index; state < end; ++state)
                {
                    checkpoint(1);
                    tape_.push_back(static_cast<std::uint32_t>(state));
                    tape_.push_back(states[state].first);
                    tape_.push_back(predicateOfState[state]);
                }
            }
            index = end;
        }
        consumingEnd_ = tape_.size();
        for (std::size_t index = 0; index < states.size(); ++index)
        {
            checkpoint(1);
            if (states[index].kind == Kind::Accept)
            {
                tape_.push_back(static_cast<std::uint32_t>(index));
            }
        }
        acceptingEnd_ = tape_.size();
        for (std::size_t index = 0; index < states.size(); ++index)
        {
            checkpoint(1);
            const auto& state = states[index];
            if (!consumes(state.kind) && state.kind != Kind::Accept && epsilonTargets(state, graph.context_).count == 0)
            {
                tape_.push_back(static_cast<std::uint32_t>(index));
            }
        }
        zeroEnd_ = tape_.size();
        for (auto component = graph.memberOffsets_.size() - 1; component-- != 0;)
        {
            const auto first = graph.memberOffsets_[component];
            const auto last = graph.memberOffsets_[component + 1];
            if (last - first == 1 && epsilonTargets(states[graph.members_[first]], graph.context_).count == 0)
            {
                continue;
            }
            for (auto index = first; index < last; ++index)
            {
                checkpoint(1);
                const auto targets = epsilonTargets(states[graph.members_[index]], graph.context_);
                for (std::uint32_t edge = 0; edge < targets.count; ++edge)
                {
                    checkpoint(1);
                    const auto target = targets.values[edge];
                    if (graph.component_[target] != component)
                    {
                        tape_.push_back(target);
                    }
                }
            }
            tape_.push_back(regex_detail::kAbsent);
            for (auto index = first; index < last; ++index)
            {
                checkpoint(1);
                tape_.push_back(graph.members_[index]);
            }
            tape_.push_back(regex_detail::kAbsent);
        }
    }

    template <class Checkpoint>
    void closeAndMerge(std::span<const std::uint64_t> oldWorking,
                       std::span<const std::uint64_t> oldSaved,
                       std::span<std::uint64_t> newWorking,
                       std::span<std::uint64_t> newSaved,
                       std::span<const std::uint64_t> predicates,
                       std::uint64_t consuming,
                       std::uint64_t starts,
                       std::uint64_t left,
                       std::uint64_t right,
                       Checkpoint checkpoint) const
    {
        const auto transitioned = [&](std::uint32_t state)
        {
            const auto incoming = ((oldWorking[state] >> 1) & left) | ((oldSaved[state] >> 1) & right);
            return (oldWorking[state] & ~starts) | incoming;
        };
        const auto publish = [&](std::uint32_t state, std::uint64_t value)
        {
            checkpoint(2);
            const auto incoming = ((oldWorking[state] >> 1) & left) | ((oldSaved[state] >> 1) & right);
            const auto own = (oldWorking[state] & ~starts) | incoming;
            newWorking[state] = (own & ~consuming) | value;
            newSaved[state] = (oldSaved[state] & ~starts) | incoming;
        };
        for (std::size_t index = 0; index < consumingEnd_; index += 3)
        {
            publish(tape_[index], transitioned(tape_[index + 1]) & predicates[tape_[index + 2]]);
        }
        for (const auto& run : runs_)
        {
            const auto* oldOwnWorking = oldWorking.data() + run.state;
            const auto* oldOwnSaved = oldSaved.data() + run.state;
            const auto* oldTargetWorking = oldWorking.data() + run.target;
            const auto* oldTargetSaved = oldSaved.data() + run.target;
            const auto* predicateIds = predicateOfState_.data() + run.state;
            auto* ownWorking = newWorking.data() + run.state;
            auto* ownSaved = newSaved.data() + run.state;
            for (std::size_t index = 0; index < run.count; ++index)
            {
                checkpoint(2);
                const auto incoming = ((oldOwnWorking[index] >> 1) & left) | ((oldOwnSaved[index] >> 1) & right);
                const auto own = (oldOwnWorking[index] & ~starts) | incoming;
                const auto targetIncoming =
                    ((oldTargetWorking[index] >> 1) & left) | ((oldTargetSaved[index] >> 1) & right);
                const auto target = (oldTargetWorking[index] & ~starts) | targetIncoming;
                ownWorking[index] = (own & ~consuming) | (target & predicates[predicateIds[index]]);
                ownSaved[index] = (oldOwnSaved[index] & ~starts) | incoming;
            }
        }
        for (auto index = consumingEnd_; index < acceptingEnd_; ++index)
        {
            publish(tape_[index], consuming);
        }
        for (auto index = acceptingEnd_; index < zeroEnd_; ++index)
        {
            publish(tape_[index], 0);
        }
        auto index = zeroEnd_;
        while (index < tape_.size())
        {
            std::uint64_t value = 0;
            while (tape_[index] != regex_detail::kAbsent)
            {
                checkpoint(1);
                value |= newWorking[tape_[index++]] & consuming;
            }
            ++index;
            while (tape_[index] != regex_detail::kAbsent)
            {
                publish(tape_[index++], value);
            }
            ++index;
        }
    }

private:
    [[nodiscard]] static bool consumes(Kind kind) noexcept
    {
        return kind == Kind::Character || kind == Kind::Class || kind == Kind::Any;
    }

    std::pmr::vector<std::uint32_t> tape_;
    std::pmr::vector<ConsumeRun> runs_;
    // The immutable state mapping belongs to the containing row stream.
    std::span<const std::uint32_t> predicateOfState_;
    std::size_t consumingEnd_ = 0;
    std::size_t acceptingEnd_ = 0;
    std::size_t zeroEnd_ = 0;
};

template <class Input> [[nodiscard]] inline std::uint64_t lessEqual(const Input& input, std::uint32_t limit) noexcept
{
    if (limit >= 0x10FFFFU)
    {
        return input.consuming;
    }
    const auto digits = static_cast<std::uint32_t>(std::bit_width(limit));
    std::uint64_t less = 0;
    auto equal = input.consuming & ~input.upperNonzero[digits];
    if ((limit & (limit + 1)) == 0)
    {
        return equal;
    }
    for (auto digit = digits; digit-- != 0;)
    {
        if ((limit & (std::uint32_t{1} << digit)) != 0)
        {
            less |= equal & ~input.scalar[digit];
            equal &= input.scalar[digit];
        }
        else
        {
            equal &= ~input.scalar[digit];
        }
    }
    return less | equal;
}

template <class Input> [[nodiscard]] inline std::uint64_t equal(const Input& input, std::uint32_t scalar) noexcept
{
    const auto digits = static_cast<std::uint32_t>(std::bit_width(scalar));
    auto result = input.consuming & ~input.upperNonzero[digits];
    for (std::uint32_t digit = 0; digit < digits; ++digit)
    {
        result &= (scalar & (std::uint32_t{1} << digit)) != 0 ? input.scalar[digit] : ~input.scalar[digit];
    }
    return result;
}

template <class Input>
[[nodiscard]] inline std::uint64_t
lessEqualLow(const Input& input, std::uint32_t limit, std::uint32_t digits, std::uint64_t lanes) noexcept
{
    std::uint64_t less = 0;
    auto equal = lanes;
    for (auto digit = digits; digit-- != 0;)
    {
        if ((limit & (std::uint32_t{1} << digit)) != 0)
        {
            less |= equal & ~input.scalar[digit];
            equal &= input.scalar[digit];
        }
        else
        {
            equal &= ~input.scalar[digit];
        }
    }
    return less | equal;
}

template <class Input>
[[nodiscard]] inline std::uint64_t rangeMask(const Input& input, std::uint32_t first, std::uint32_t last) noexcept
{
    if (first == 0)
    {
        return lessEqual(input, last);
    }
    if (first == last)
    {
        return equal(input, first);
    }
    const auto digits = static_cast<std::uint32_t>(std::bit_width(last));
    const auto changing = static_cast<std::uint32_t>(std::bit_width(first ^ last));
    auto result = input.consuming & ~input.upperNonzero[digits];
    for (auto digit = changing; digit < digits; ++digit)
    {
        result &= (first & (std::uint32_t{1} << digit)) != 0 ? input.scalar[digit] : ~input.scalar[digit];
    }
    const auto lowMask = (std::uint32_t{1} << changing) - 1;
    const auto lower = first & lowMask;
    const auto upper = last & lowMask;
    if (upper != lowMask)
    {
        result = lessEqualLow(input, upper, changing, result);
    }
    if (lower != 0)
    {
        result &= ~lessEqualLow(input, lower - 1, changing, result);
    }
    return result;
}

template <class Input, class Checkpoint>
[[nodiscard]] std::uint64_t
matches(const Program& program, const State& state, const Input& input, Checkpoint checkpoint)
{
    if (state.kind == Kind::Character)
    {
        checkpoint(static_cast<std::uint64_t>(std::bit_width(state.scalar)) + 1);
        return equal(input, state.scalar);
    }
    if (state.kind == Kind::Any)
    {
        checkpoint(5);
        return input.consuming & ~equal(input, '\n');
    }
    if (state.kind != Kind::Class)
    {
        return 0;
    }
    const auto lanes = static_cast<std::uint64_t>(std::popcount(input.consuming));
    const auto scalarCost = Input::pointCost() + 2 * static_cast<std::uint32_t>(std::bit_width(state.count));
    if (static_cast<std::uint64_t>(state.count) * 16 > lanes * scalarCost)
    {
        // Sparse lanes are cheaper than a large interval circuit. Reuse a
        // decoded scalar when the admitted native gather provides one. The binary search
        // performs at most 20 comparisons in the fixed Unicode alphabet.
        std::uint64_t result = 0;
        auto remaining = input.consuming;
        while (remaining != 0)
        {
            const auto lane = remaining & (0 - remaining);
            remaining &= remaining - 1;
            checkpoint(Input::pointCost());
            const auto point = input.point(lane);
            if (regex_detail::characterMatches(program, state, point, checkpoint))
            {
                result |= lane;
            }
        }
        return result;
    }
    std::uint64_t result = 0;
    for (std::uint32_t index = 0; index < state.count; ++index)
    {
        checkpoint(63);
        const auto& range = program.ranges[state.scalar + index];
        result |= rangeMask(input, range.first, range.last);
    }
    return state.negative ? input.consuming & ~result : result;
}

// The native direct regime has S > 64. A bounded cache of 256 codepoints stores
// 256*ceil(P/64) <= 4P+252 words for P distinct consuming predicates. It never
// stores input positions or grows with n. A cache row is used immediately.
class PredicateMembershipCache
{
public:
    PredicateMembershipCache(const Program& program,
                             std::span<const std::uint32_t> predicates,
                             std::pmr::memory_resource* memory)
        : program_(program)
        , predicates_(predicates)
        , wordsPerPoint_(predicates.empty() ? 0 : (predicates.size() - 1) / 64 + 1)
        , membership_(memory)
    {
        if (wordsPerPoint_ > std::numeric_limits<std::size_t>::max() / 256)
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit, "predicate cache size overflow"};
        }
        membership_.resize(wordsPerPoint_ * 256);
        keys_.fill(0x110000U);
    }

    template <class Checkpoint>
    void calculate(const std::array<std::uint32_t, 64>& scalars,
                   std::uint64_t consuming,
                   std::span<std::uint64_t> masks,
                   Checkpoint checkpoint)
    {
        checkpoint(static_cast<std::uint64_t>(masks.size()));
        std::fill(masks.begin(), masks.end(), std::uint64_t{0});
        std::uint32_t groups = 0;
        while (consuming != 0)
        {
            checkpoint(1);
            const auto depth = static_cast<std::uint32_t>(std::countr_zero(consuming));
            const auto lane = std::uint64_t{1} << depth;
            consuming &= consuming - 1;
            const auto point = scalars[depth];
            std::uint32_t group = 0;
            while (group < groups)
            {
                checkpoint(1);
                if (groupPoints_[group] == point)
                {
                    break;
                }
                ++group;
            }
            if (group == groups)
            {
                groupPoints_[group] = point;
                groupLanes_[group] = 0;
                ++groups;
            }
            groupLanes_[group] |= lane;
        }
        for (std::uint32_t group = 0; group < groups; ++group)
        {
            const auto row = lookup(groupPoints_[group], checkpoint);
            for (std::size_t word = 0; word < row.size(); ++word)
            {
                auto bits = row[word];
                while (bits != 0)
                {
                    checkpoint(1);
                    const auto digit = static_cast<std::uint32_t>(std::countr_zero(bits));
                    masks[word * 64 + digit] |= groupLanes_[group];
                    bits &= bits - 1;
                }
            }
        }
    }

private:
    template <class Checkpoint>
    [[nodiscard]] std::span<const std::uint64_t> lookup(std::uint32_t point, Checkpoint checkpoint)
    {
        std::uint32_t slot = 0;
        bool appendLinear = false;
        if (!hashed_)
        {
            for (std::uint32_t index = 0; index < occupied_; ++index)
            {
                checkpoint(1);
                if (keys_[index] == point)
                {
                    return std::span<const std::uint64_t>(membership_).subspan(index * wordsPerPoint_, wordsPerPoint_);
                }
            }
            if (occupied_ < 64)
            {
                slot = occupied_;
                appendLinear = true;
            }
            else
            {
                // Small alphabets retain the fully associative cache. At the
                // first overflow, discard keys without moving membership rows.
                // Throwing before this publication leaves the linear cache intact.
                checkpoint(static_cast<std::uint64_t>(keys_.size()));
                keys_.fill(0x110000U);
                hashed_ = true;
            }
        }
        if (hashed_)
        {
            const auto hash =
                static_cast<std::uint32_t>(static_cast<std::uint64_t>(point) * std::uint64_t{0x9E3779B9U});
            const auto bucket = hash >> 25;
            const auto first = bucket * 2;
            checkpoint(2);
            if (keys_[first] == point)
            {
                return std::span<const std::uint64_t>(membership_).subspan(first * wordsPerPoint_, wordsPerPoint_);
            }
            if (keys_[first + 1] == point)
            {
                return std::span<const std::uint64_t>(membership_)
                    .subspan((first + 1) * wordsPerPoint_, wordsPerPoint_);
            }
            slot = keys_[first] == 0x110000U       ? first
                   : keys_[first + 1] == 0x110000U ? first + 1
                                                   : first + victims_[bucket];
            victims_[bucket] = static_cast<std::uint8_t>((slot - first) ^ 1U);
        }
        // An exception at any subsequent checkpoint must leave this slot
        // unobservable as a hit. Publish the key only after the entire row.
        keys_[slot] = 0x110000U;
        auto row = std::span<std::uint64_t>(membership_).subspan(slot * wordsPerPoint_, wordsPerPoint_);
        checkpoint(static_cast<std::uint64_t>(row.size()));
        std::fill(row.begin(), row.end(), std::uint64_t{0});
        for (std::size_t predicate = 0; predicate < predicates_.size(); ++predicate)
        {
            checkpoint(1);
            if (regex_detail::characterMatches(program_, program_.states[predicates_[predicate]], point, checkpoint))
            {
                row[predicate / 64] |= std::uint64_t{1} << (predicate % 64);
            }
        }
        checkpoint(1);
        keys_[slot] = point;
        if (appendLinear)
        {
            ++occupied_;
        }
        return row;
    }

    const Program& program_;
    std::span<const std::uint32_t> predicates_;
    std::size_t wordsPerPoint_;
    std::pmr::vector<std::uint64_t> membership_;
    std::array<std::uint32_t, 256> keys_{};
    std::array<std::uint32_t, 64> groupPoints_{};
    std::array<std::uint64_t, 64> groupLanes_{};
    std::array<std::uint8_t, 128> victims_{};
    std::uint32_t occupied_ = 0;
    bool hashed_ = false;
};

template <class Gather = Input> class PipelineRowStream
{
public:
    template <class Checkpoint>
    PipelineRowStream(const Program& program,
                      std::string_view text,
                      std::pmr::memory_resource* memory,
                      Checkpoint checkpoint,
                      bool startsAtAbsoluteBegin = true,
                      std::span<const std::uint8_t> boundary = {},
                      std::optional<std::size_t> logicalBytes = std::nullopt)
        : program_(program)
        , logicalSize_(logicalBytes.value_or(text.size()))
        , paddedLength_(paddedLength(logicalSize_))
        , height_(static_cast<std::uint32_t>(std::bit_width(paddedLength_) - 1))
        , input_(text, paddedLength_, program.states.size(), memory, startsAtAbsoluteBegin, logicalBytes)
        , working_(program.states.size(), std::uint64_t{0}, memory)
        , saved_(program.states.size(), std::uint64_t{0}, memory)
        , closure_(program.states.size(), std::uint64_t{0}, memory)
        , nextSaved_(program.states.size(), std::uint64_t{0}, memory)
        , terminal_(program.states.size(), std::uint64_t{0}, memory)
        , predicateOfState_(program.states.size(), regex_detail::kAbsent, memory)
        , predicates_(memory)
        , predicateMasks_(memory)
    {
        if (logicalSize_ > text.size() ||
            (logicalSize_ < text.size() && (logicalSize_ != paddedLength_ || boundary.empty())) ||
            (!boundary.empty() && boundary.size() != program.states.size()))
        {
            std::terminate();
        }
        std::pmr::vector<std::uint64_t> bases(program.states.size(), std::uint64_t{0}, memory);
        std::pmr::vector<std::uint64_t> componentValues(program.states.size(), std::uint64_t{0}, memory);
        predicates_.reserve(program.states.size());
        for (std::size_t index = 0; index < program.states.size(); ++index)
        {
            checkpoint(1);
            bases[index] = program.states[index].kind == Kind::Accept ? 1 : 0;
            const auto kind = program.states[index].kind;
            anchorMask_ |= kind == Kind::Begin ? 1U : kind == Kind::End ? 2U : 0U;
            if (kind == Kind::Character || kind == Kind::Class || kind == Kind::Any)
            {
                predicates_.push_back(static_cast<std::uint32_t>(index));
            }
        }
        for (std::uint32_t context = 0; context < graphs_.size(); ++context)
        {
            if ((context & ~anchorMask_) == 0)
            {
                graphs_[context].emplace(program, context, memory, checkpoint);
            }
        }
        const auto compare = [&](std::uint32_t leftIndex, std::uint32_t rightIndex)
        {
            checkpoint(1);
            const auto& left = program.states[leftIndex];
            const auto& right = program.states[rightIndex];
            if (left.kind != right.kind)
            {
                return left.kind < right.kind;
            }
            if (left.kind == Kind::Character)
            {
                return left.scalar < right.scalar;
            }
            if (left.kind != Kind::Class)
            {
                return false;
            }
            if (left.negative != right.negative)
            {
                return left.negative < right.negative;
            }
            if (left.count != right.count)
            {
                return left.count < right.count;
            }
            if (left.scalar == right.scalar)
            {
                return false;
            }
            // Bound content deduplication to small lists. Large classes share
            // a mask only when they already share the same immutable span.
            if (left.count > 8)
            {
                return left.scalar < right.scalar;
            }
            for (std::uint32_t index = 0; index < left.count; ++index)
            {
                checkpoint(1);
                const auto& leftRange = program.ranges[left.scalar + index];
                const auto& rightRange = program.ranges[right.scalar + index];
                if (leftRange.first != rightRange.first)
                {
                    return leftRange.first < rightRange.first;
                }
                if (leftRange.last != rightRange.last)
                {
                    return leftRange.last < rightRange.last;
                }
            }
            return false;
        };
        // The sort is enabled only when S <= n: S log S <= n S. With fewer
        // input bytes, keep linear setup and evaluate the original predicates.
        if (logicalSize_ >= program.states.size())
        {
            std::sort(predicates_.begin(), predicates_.end(), compare);
            std::size_t unique = 0;
            for (const auto state : predicates_)
            {
                if (unique == 0 || compare(predicates_[unique - 1], state))
                {
                    predicates_[unique++] = state;
                }
                predicateOfState_[state] = static_cast<std::uint32_t>(unique - 1);
            }
            predicates_.resize(unique);
        }
        else
        {
            for (std::size_t index = 0; index < predicates_.size(); ++index)
            {
                predicateOfState_[predicates_[index]] = static_cast<std::uint32_t>(index);
            }
        }
        // Warmup already produced G(0), including BOF. Resumed ticks start
        // at N and never visit byte zero; EOF reads terminal_ directly.
        // Only the ordinary epsilon context executes in the row kernel.
        plan_.emplace(*graphs_[0], predicateOfState_, memory, checkpoint);
        predicateMasks_.resize(predicates_.size());
        using Gathered = std::remove_cvref_t<decltype(input_.at(0, 0, checkpoint))>;
        if constexpr (requires(const Gathered& input) { input.scalarAtDepth[0]; })
        {
            if (program.states.size() > 64 && predicates_.size() > 8 && logicalSize_ >= program.states.size())
            {
                cache_.emplace(program, std::span<const std::uint32_t>(predicates_), memory);
                if constexpr (requires { input_.setScalarOnly(true); })
                {
                    input_.setScalarOnly(true);
                }
            }
        }
        if (boundary.empty())
        {
            const auto terminalContext = text.empty() && startsAtAbsoluteBegin ? 3U : 2U;
            graphs_[terminalContext & anchorMask_]->apply(bases, 1, componentValues, terminal_, checkpoint);
        }
        else
        {
            for (std::size_t state = 0; state < boundary.size(); ++state)
            {
                terminal_[state] = boundary[state];
            }
        }
        seedWarmup(program,
                   text,
                   logicalSize_,
                   paddedLength_,
                   terminal_,
                   startsAtAbsoluteBegin,
                   predicateOfState_,
                   predicates_,
                   saved_,
                   working_,
                   memory,
                   checkpoint);
        nextTick_ = paddedLength_;
        executedTicks_ = static_cast<std::uint64_t>(logicalSize_);
        position_ = 0;
        ready_ = true;
    }

    template <class Checkpoint> void advanceTo(std::size_t position, Checkpoint checkpoint)
    {
        if (position > logicalSize_ || (ready_ && position < position_))
        {
            std::terminate();
        }
        if (position == logicalSize_)
        {
            position_ = position;
            ready_ = true;
            return;
        }
        while (!ready_ || position_ < position)
        {
            step(checkpoint);
        }
    }

    [[nodiscard]] bool accepts(std::uint32_t state) const noexcept
    {
        return position_ == logicalSize_ ? terminal_[state] != 0 : (working_[state] & 1U) != 0;
    }

    void copyCurrent(std::span<std::uint8_t> target) const noexcept
    {
        for (std::size_t state = 0; state < target.size(); ++state)
        {
            target[state] = static_cast<std::uint8_t>(accepts(static_cast<std::uint32_t>(state)));
        }
    }

    [[nodiscard]] std::uint64_t ticks() const noexcept
    {
        return executedTicks_;
    }

    [[nodiscard]] const Gather& input() const noexcept
    {
        return input_;
    }

private:
    [[nodiscard]] static std::uint64_t paddedLength(std::size_t size)
    {
        // SegmentedRows divides larger physical inputs into two such blocks.
        if (size > (std::uint64_t{1} << 63))
        {
            std::terminate();
        }
        return std::bit_ceil(std::max(std::uint64_t{1}, static_cast<std::uint64_t>(size)));
    }

    template <class Checkpoint> void step(Checkpoint checkpoint)
    {
        const auto tick = nextTick_++;
        ++executedTicks_;
        const auto laneMask = lowMask(height_ + 1);
        std::uint64_t valid;
        if (tick < paddedLength_)
        {
            const auto first = static_cast<std::uint32_t>(std::bit_width(paddedLength_ - tick - 1));
            valid = laneMask & ~lowMask(first);
        }
        else
        {
            const auto count = static_cast<std::uint32_t>(std::bit_width(paddedLength_ - 1 - (tick - paddedLength_)));
            valid = lowMask(count);
        }
        const auto trailing = tick == 0 ? height_ : static_cast<std::uint32_t>(std::countr_zero(tick));
        const auto starts = valid & lowMask(trailing + 1) & ~(std::uint64_t{1} << height_);
        const auto left = starts & tick;
        const auto right = starts & ~tick;
        const auto active = valid & (~(tick << 1) | 1U);
        const auto& input = input_.at(tick, active, checkpoint);
        if (input.consuming != 0)
        {
            bool usedCache = false;
            if constexpr (requires { input.scalarAtDepth[0]; })
            {
                if (cache_)
                {
                    cache_->calculate(input.scalarAtDepth, input.consuming, predicateMasks_, checkpoint);
                    usedCache = true;
                }
            }
            if (!usedCache)
            {
                checkpoint(21);
                const PreparedInput prepared(input);
                for (std::size_t index = 0; index < predicates_.size(); ++index)
                {
                    predicateMasks_[index] =
                        matches(program_, program_.states[predicates_[index]], prepared, checkpoint);
                }
            }
            plan_->closeAndMerge(working_,
                                 saved_,
                                 closure_,
                                 nextSaved_,
                                 predicateMasks_,
                                 input.consuming,
                                 starts,
                                 left,
                                 right,
                                 checkpoint);
        }
        else
        {
            for (std::size_t state = 0; state < working_.size(); ++state)
            {
                checkpoint(1);
                const auto incoming = ((working_[state] >> 1) & left) | ((saved_[state] >> 1) & right);
                closure_[state] = (working_[state] & ~starts) | incoming;
                nextSaved_[state] = (saved_[state] & ~starts) | incoming;
            }
        }
        working_.swap(closure_);
        saved_.swap(nextSaved_);
        if (tick >= paddedLength_ - 1)
        {
            position_ = static_cast<std::size_t>(tick - (paddedLength_ - 1));
            ready_ = true;
        }
    }

    const Program& program_;
    std::size_t logicalSize_;
    std::uint64_t paddedLength_;
    std::uint32_t height_;
    Gather input_;
    std::array<std::optional<Condensation>, 4> graphs_;
    std::optional<ExecutionPlan> plan_;
    std::uint32_t anchorMask_ = 0;
    std::pmr::vector<std::uint64_t> working_;
    std::pmr::vector<std::uint64_t> saved_;
    std::pmr::vector<std::uint64_t> closure_;
    std::pmr::vector<std::uint64_t> nextSaved_;
    std::pmr::vector<std::uint64_t> terminal_;
    std::pmr::vector<std::uint32_t> predicateOfState_;
    std::pmr::vector<std::uint32_t> predicates_;
    std::pmr::vector<std::uint64_t> predicateMasks_;
    std::optional<PredicateMembershipCache> cache_;
    std::uint64_t nextTick_ = 0;
    std::uint64_t executedTicks_ = 0;
    std::size_t position_ = 0;
    bool ready_ = false;
};

// A uint64-addressable input needs at most two blocks of length <=2^63.
// The tail's initial row is computed once, retained in O(S) bytes, and used as
// the head's exact boundary. The tail is replayed after the head. The head
// gathers from the full view, so a UTF-8 scalar may cross the logical seam.
template <class Gather = Input> class SegmentedRows
{
public:
    template <class Checkpoint>
    SegmentedRows(const Program& program,
                  std::string_view text,
                  std::pmr::memory_resource* memory,
                  Checkpoint checkpoint,
                  bool startsAtAbsoluteBegin = true,
                  std::size_t forcedSeam = 0)
        : program_(program)
        , text_(text)
        , memory_(memory)
        , boundary_(memory)
    {
        constexpr auto maximumBlock = std::uint64_t{1} << 63;
        if (text.size() > maximumBlock)
        {
            seam_ = static_cast<std::size_t>(maximumBlock);
        }
        else if (forcedSeam != 0 && forcedSeam < text.size())
        {
            if (!std::has_single_bit(forcedSeam) || forcedSeam > maximumBlock)
            {
                std::terminate();
            }
            seam_ = forcedSeam;
        }
        if (seam_ == 0)
        {
            stream_.emplace(program, text, memory, checkpoint, startsAtAbsoluteBegin);
            return;
        }
        stream_.emplace(program, text.substr(seam_), memory, checkpoint, false);
        stream_->advanceTo(0, checkpoint);
        boundary_.resize(program.states.size());
        stream_->copyCurrent(boundary_);
        completedTicks_ = saturatingAdd(completedTicks_, stream_->ticks());
        stream_.reset();
        stream_.emplace(
            program, text, memory, checkpoint, startsAtAbsoluteBegin, std::span<const std::uint8_t>(boundary_), seam_);
    }

    template <class Checkpoint> void advanceTo(std::size_t position, Checkpoint checkpoint)
    {
        if (seam_ != 0 && position > seam_ && !inTail_)
        {
            completedTicks_ = saturatingAdd(completedTicks_, stream_->ticks());
            stream_.reset();
            stream_.emplace(program_, text_.substr(seam_), memory_, checkpoint, false);
            inTail_ = true;
        }
        stream_->advanceTo(inTail_ ? position - seam_ : position, checkpoint);
    }

    [[nodiscard]] bool accepts(std::uint32_t state) const noexcept
    {
        return stream_->accepts(state);
    }

    void copyCurrent(std::span<std::uint8_t> target) const noexcept
    {
        stream_->copyCurrent(target);
    }

    [[nodiscard]] std::uint64_t ticks() const noexcept
    {
        return saturatingAdd(completedTicks_, stream_->ticks());
    }

private:
    const Program& program_;
    std::string_view text_;
    std::pmr::memory_resource* memory_;
    std::pmr::vector<std::uint8_t> boundary_;
    std::optional<PipelineRowStream<Gather>> stream_;
    std::size_t seam_ = 0;
    std::uint64_t completedTicks_ = 0;
    bool inTail_ = false;
};

struct Statistics
{
    std::uint64_t ticks = 0;
    std::uint64_t matches = 0;
    bool saturated = false;
};

template <class Gather = Input, class Checkpoint, class Emit>
void scan(const Program& program,
          std::string_view wholeText,
          std::size_t from,
          std::pmr::memory_resource* scratch,
          Checkpoint checkpoint,
          Emit emit,
          Statistics* statistics = nullptr,
          bool startsAtAbsoluteBegin = true,
          std::size_t forcedSeam = 0)
{
    if (from > wholeText.size())
    {
        std::terminate();
    }
    const auto text = wholeText.substr(from);
    const bool absoluteBeginning = startsAtAbsoluteBegin && from == 0;
    SegmentedRows<Gather> rows(program, text, scratch, checkpoint, absoluteBeginning, forcedSeam);
    const auto count = program.states.size();
    std::pmr::vector<std::uint8_t> visited(count, std::uint8_t{0}, scratch);
    std::pmr::vector<std::uint32_t> frontier(scratch);
    std::pmr::vector<std::uint32_t> following(scratch);
    std::pmr::vector<std::uint32_t> pending(scratch);
    frontier.reserve(count);
    following.reserve(count);
    pending.reserve(count);
    rows.advanceTo(0, checkpoint);
    bool currentEntry = rows.accepts(program.entry);
    std::size_t position = 0;
    std::uint64_t matchCount = 0;
    std::uint8_t generation = 0;
    for (;;)
    {
        if (currentEntry)
        {
            const auto start = position;
            matchCount = saturatingAdd(matchCount, 1);
            frontier.clear();
            frontier.push_back(program.entry);
            while (position < text.size())
            {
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
                pending.clear();
                for (const auto index : frontier)
                {
                    checkpoint(1);
                    if (visited[index] != generation)
                    {
                        visited[index] = generation;
                        pending.push_back(index);
                    }
                }
                following.clear();
                bool accepted = false;
                const auto decoded = unicode::decodeUtf8(text, position);
                const auto context = position == 0 && absoluteBeginning ? 1U : 0U;
                while (!pending.empty())
                {
                    checkpoint(1);
                    const auto index = pending.back();
                    pending.pop_back();
                    const auto& state = program.states[index];
                    const auto targets = epsilonTargets(state, context);
                    for (std::uint32_t edge = 0; edge < targets.count; ++edge)
                    {
                        const auto target = targets.values[edge];
                        if (visited[target] != generation)
                        {
                            visited[target] = generation;
                            pending.push_back(target);
                        }
                    }
                    if (state.kind == Kind::Accept)
                    {
                        accepted = true;
                    }
                    else if (regex_detail::characterMatches(program, state, decoded->scalar, checkpoint))
                    {
                        following.push_back(state.first);
                    }
                }
                const auto target = position + decoded->width;
                rows.advanceTo(target, checkpoint);
                const bool extends = std::any_of(following.begin(),
                                                 following.end(),
                                                 [&](std::uint32_t state)
                                                 {
                                                     return rows.accepts(state);
                                                 });
                if (!extends)
                {
                    if (!accepted)
                    {
                        std::terminate();
                    }
                    break;
                }
                frontier.swap(following);
                position = target;
                currentEntry = rows.accepts(program.entry);
            }
            emit(RegexMatch{static_cast<std::uint64_t>(from + start), static_cast<std::uint64_t>(position - start)});
            if (position > start)
            {
                continue;
            }
        }
        if (position == text.size())
        {
            if (statistics)
            {
                statistics->ticks = rows.ticks();
                statistics->matches = matchCount;
                statistics->saturated = statistics->ticks == std::numeric_limits<std::uint64_t>::max() ||
                                        matchCount == std::numeric_limits<std::uint64_t>::max();
            }
            return;
        }
        const auto width = unicode::decodeUtf8(text, position)->width;
        checkpoint(width);
        position += width;
        rows.advanceTo(position, checkpoint);
        currentEntry = rows.accepts(program.entry);
    }
}

} // namespace litrity::runtime::stdlib::regex_detail::replacement
