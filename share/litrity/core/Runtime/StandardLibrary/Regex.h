#pragma once

#include "Runtime/OperationFailure.h"
#include "Runtime/PhysicalSize.h"
#include "Runtime/StandardLibrary/Kernel.h"
#include "Runtime/StandardLibrary/RegexProgram.h"
#include "Runtime/StandardLibrary/RegexReplacement.h"
#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace litrity::runtime::stdlib
{
namespace regex_detail
{
struct Node
{
    Kind kind = Kind::Empty;
    std::uint32_t first = kAbsent;
    std::uint32_t second = kAbsent;
    std::uint32_t minimum = 0;
    std::uint32_t maximum = 0;
    bool negative = false;
    bool nullable = true;
    bool consumes = false;
    bool acceptsEveryPrefix = true;
};

template <class T> std::uint32_t append(std::pmr::vector<T>& values, T value)
{
    if (values.size() >= kAbsent)
    {
        throw OperationFailure{OperationFailureKind::ResourceLimit, "regular expression state limit"};
    }
    const auto index = static_cast<std::uint32_t>(values.size());
    values.push_back(value);
    return index;
}

[[nodiscard]] inline std::optional<std::uint32_t> character(std::string_view text, std::size_t& position)
{
    if (position == text.size())
    {
        return std::nullopt;
    }
    if (text[position] == '\\')
    {
        if (++position == text.size())
        {
            return std::nullopt;
        }
        const char escaped = text[position++];
        switch (escaped)
        {
        case 'n':
            return '\n';
        case 'r':
            return '\r';
        case 't':
            return '\t';
        default:
            if (std::string_view(".^$[]()|?*+{}\\-").find(escaped) != std::string_view::npos)
            {
                return static_cast<std::uint32_t>(static_cast<std::uint8_t>(escaped));
            }
            return std::nullopt;
        }
    }
    const auto scalar = unicode::decodeUtf8(text, position);
    if (!scalar)
    {
        return std::nullopt;
    }
    position += scalar->width;
    return scalar->scalar;
}

[[nodiscard]] inline std::optional<std::uint32_t> count(std::string_view text, std::size_t& position)
{
    const auto first = position;
    std::uint32_t value = 0;
    while (position < text.size() && text[position] >= '0' && text[position] <= '9')
    {
        const auto digit = static_cast<std::uint32_t>(text[position++] - '0');
        if (value > (kAbsent - 1 - digit) / 10)
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit, "regular expression repeat extent"};
        }
        value = value * 10 + digit;
    }
    if (first == position)
    {
        return std::nullopt;
    }
    return value;
}

template <class Checkpoint>
[[nodiscard]] std::optional<std::uint32_t>
syntax(std::string_view text, std::pmr::vector<Node>& nodes, Program& program, Checkpoint checkpoint)
{
    struct Group
    {
        std::uint32_t sequence = kAbsent;
        std::uint32_t atom = kAbsent;
        std::uint32_t alternatives = kAbsent;
        bool repeated = false;
    };

    std::pmr::vector<Group> groups(nodes.get_allocator().resource());
    groups.emplace_back();
    const auto flush = [&](Group& group)
    {
        if (group.atom != kAbsent)
        {
            group.sequence =
                group.sequence == kAbsent
                    ? group.atom
                    : append(nodes, Node{.kind = Kind::Concat, .first = group.sequence, .second = group.atom});
            group.atom = kAbsent;
        }
        group.repeated = false;
    };
    const auto finish = [&](Group& group)
    {
        flush(group);
        const auto branch = group.sequence == kAbsent ? append(nodes, Node{}) : group.sequence;
        return group.alternatives == kAbsent
                   ? branch
                   : append(nodes, Node{.kind = Kind::Alternate, .first = group.alternatives, .second = branch});
    };
    std::size_t position = 0;
    while (position < text.size())
    {
        checkpoint(1);
        const char token = text[position];
        auto& group = groups.back();
        if (token == '(')
        {
            flush(group);
            ++position;
            groups.emplace_back();
            continue;
        }
        if (token == ')')
        {
            if (groups.size() == 1)
            {
                return std::nullopt;
            }
            const auto child = finish(group);
            groups.pop_back();
            groups.back().atom = child;
            ++position;
            continue;
        }
        if (token == '|')
        {
            group.alternatives = finish(group);
            group.sequence = kAbsent;
            ++position;
            continue;
        }
        if (token == '*' || token == '+' || token == '?' || token == '{')
        {
            if (group.atom == kAbsent || group.repeated)
            {
                return std::nullopt;
            }
            ++position;
            std::uint32_t minimum = token == '+' ? 1U : 0U;
            std::uint32_t maximum = token == '?' ? 1U : kAbsent;
            if (token == '{')
            {
                const auto low = count(text, position);
                if (!low)
                {
                    return std::nullopt;
                }
                minimum = *low;
                maximum = minimum;
                if (position < text.size() && text[position] == ',')
                {
                    ++position;
                    const auto high = count(text, position);
                    if (!high)
                    {
                        return std::nullopt;
                    }
                    maximum = *high;
                }
                if (position == text.size() || text[position++] != '}' || minimum > maximum)
                {
                    return std::nullopt;
                }
            }
            group.atom =
                append(nodes, Node{.kind = Kind::Repeat, .first = group.atom, .minimum = minimum, .maximum = maximum});
            group.repeated = true;
            continue;
        }
        flush(group);
        Node atom;
        if (token == '[')
        {
            ++position;
            atom.kind = Kind::Class;
            atom.negative = position < text.size() && text[position] == '^';
            if (atom.negative)
            {
                ++position;
            }
            atom.first = static_cast<std::uint32_t>(program.ranges.size());
            while (position < text.size() && text[position] != ']')
            {
                checkpoint(1);
                const auto first = character(text, position);
                if (!first)
                {
                    return std::nullopt;
                }
                auto last = *first;
                if (position + 1 < text.size() && text[position] == '-' && text[position + 1] != ']')
                {
                    ++position;
                    const auto end = character(text, position);
                    if (!end || *end < *first)
                    {
                        return std::nullopt;
                    }
                    last = *end;
                }
                append(program.ranges, Range{*first, last});
            }
            if (position == text.size() || program.ranges.size() == atom.first)
            {
                return std::nullopt;
            }
            ++position;
            const auto first = program.ranges.begin() + atom.first;
            std::sort(first,
                      program.ranges.end(),
                      [&](const Range& left, const Range& right)
                      {
                          checkpoint(1);
                          return left.first < right.first || (left.first == right.first && left.last < right.last);
                      });
            auto count = atom.first;
            for (auto index = atom.first; index < program.ranges.size(); ++index)
            {
                checkpoint(1);
                const auto range = program.ranges[index];
                if (count != atom.first && range.first <= program.ranges[count - 1].last + 1)
                {
                    program.ranges[count - 1].last = std::max(program.ranges[count - 1].last, range.last);
                }
                else
                {
                    program.ranges[count++] = range;
                }
            }
            program.ranges.resize(count);
            atom.second = static_cast<std::uint32_t>(program.ranges.size()) - atom.first;
        }
        else if (token == '.' || token == '^' || token == '$')
        {
            ++position;
            atom.kind = token == '.' ? Kind::Any : token == '^' ? Kind::Begin : Kind::End;
        }
        else
        {
            if (token == ']' || token == '}')
            {
                return std::nullopt;
            }
            const auto scalar = character(text, position);
            if (!scalar)
            {
                return std::nullopt;
            }
            atom.kind = Kind::Character;
            atom.first = *scalar;
        }
        group.atom = append(nodes, atom);
    }
    if (groups.size() != 1)
    {
        return std::nullopt;
    }
    return finish(groups.back());
}

template <class Checkpoint>
[[nodiscard]] std::uint32_t
maximumMatchScalars(std::pmr::vector<Node>& nodes, std::uint32_t root, Checkpoint checkpoint)
{
    // Syntax children precede their parents. A finite bound cannot exceed the
    // consuming-state count after counted repetitions have been expanded.
    // The same pass certifies that every emitted consuming successor can
    // epsilon-reach the fragment exit, with no emitted assertions. In a
    // concatenation, consuming the left fragment also requires a nullable
    // right fragment; mandatory repeated copies likewise require nullability.
    std::pmr::vector<std::uint32_t> lengths(nodes.get_allocator().resource());
    lengths.reserve(nodes.size());
    for (auto& node : nodes)
    {
        checkpoint(1);
        std::uint64_t length = 0;
        switch (node.kind)
        {
        case Kind::Character:
        case Kind::Class:
        case Kind::Any:
            length = 1;
            node.nullable = false;
            node.consumes = true;
            break;
        case Kind::Concat:
            length = static_cast<std::uint64_t>(lengths[node.first]) + lengths[node.second];
            node.nullable = nodes[node.first].nullable && nodes[node.second].nullable;
            node.consumes = nodes[node.first].consumes || nodes[node.second].consumes;
            node.acceptsEveryPrefix = nodes[node.first].acceptsEveryPrefix && nodes[node.second].acceptsEveryPrefix &&
                                      (!nodes[node.first].consumes || nodes[node.second].nullable);
            break;
        case Kind::Alternate:
            length = std::max(lengths[node.first], lengths[node.second]);
            node.nullable = nodes[node.first].nullable || nodes[node.second].nullable;
            node.consumes = nodes[node.first].consumes || nodes[node.second].consumes;
            node.acceptsEveryPrefix = nodes[node.first].acceptsEveryPrefix && nodes[node.second].acceptsEveryPrefix;
            break;
        case Kind::Repeat:
            length = lengths[node.first] == 0 || node.maximum == 0 ? 0
                     : lengths[node.first] == kAbsent || node.maximum == kAbsent
                         ? kAbsent
                         : static_cast<std::uint64_t>(lengths[node.first]) * node.maximum;
            if (node.maximum != 0)
            {
                node.nullable = node.minimum == 0 || nodes[node.first].nullable;
                node.consumes = nodes[node.first].consumes;
                node.acceptsEveryPrefix =
                    nodes[node.first].acceptsEveryPrefix && (node.minimum <= 1 || nodes[node.first].nullable);
            }
            break;
        case Kind::Begin:
        case Kind::End:
            node.acceptsEveryPrefix = false;
            break;
        default:
            break;
        }
        lengths.push_back(length >= kAbsent ? kAbsent : static_cast<std::uint32_t>(length));
    }
    return lengths[root];
}

template <class Checkpoint>
void compile(const std::pmr::vector<Node>& nodes, std::uint32_t root, Program& program, Checkpoint checkpoint)
{
    struct Frame
    {
        std::uint32_t node;
        std::uint32_t next;
        std::uint32_t saved = 0;
        std::uint32_t remaining = 0;
        std::uint8_t phase = 0;
    };

    std::pmr::vector<Frame> stack(nodes.get_allocator().resource());
    const auto accept = append(program.states, State{});
    stack.push_back({root, accept});
    std::uint32_t result = accept;
    while (!stack.empty())
    {
        checkpoint(1);
        auto& frame = stack.back();
        const auto& node = nodes[frame.node];
        if (node.kind == Kind::Concat)
        {
            if (frame.phase == 0)
            {
                frame.phase = 1;
                stack.push_back({node.second, frame.next});
                continue;
            }
            if (frame.phase == 1)
            {
                frame.phase = 2;
                stack.push_back({node.first, result});
                continue;
            }
            stack.pop_back();
            continue;
        }
        if (node.kind == Kind::Alternate)
        {
            if (frame.phase == 0)
            {
                frame.phase = 1;
                stack.push_back({node.first, frame.next});
                continue;
            }
            if (frame.phase == 1)
            {
                frame.phase = 2;
                frame.saved = result;
                stack.push_back({node.second, frame.next});
                continue;
            }
            result = append(program.states, State{.kind = Kind::Split, .first = frame.saved, .second = result});
            stack.pop_back();
            continue;
        }
        if (node.kind == Kind::Repeat)
        {
            if (frame.phase == 0)
            {
                frame.remaining = node.maximum == kAbsent ? node.minimum : node.maximum;
                if (node.maximum == kAbsent)
                {
                    frame.saved = append(program.states, State{.kind = Kind::Split, .second = frame.next});
                    frame.phase = 1;
                    stack.push_back({node.first, frame.saved});
                    continue;
                }
                frame.phase = 2;
            }
            else if (frame.phase == 1)
            {
                program.states[frame.saved].first = result;
                frame.next = frame.saved;
                frame.phase = 2;
            }
            else if (frame.phase == 3)
            {
                frame.next =
                    frame.remaining > node.minimum
                        ? append(program.states, State{.kind = Kind::Split, .first = result, .second = frame.next})
                        : result;
                --frame.remaining;
                frame.phase = 2;
            }
            if (frame.remaining == 0)
            {
                result = frame.next;
                stack.pop_back();
                continue;
            }
            frame.phase = 3;
            stack.push_back({node.first, frame.next});
            continue;
        }
        if (node.kind == Kind::Empty)
        {
            result = frame.next;
        }
        else
        {
            result = append(program.states,
                            State{.kind = node.kind,
                                  .first = frame.next,
                                  .scalar = node.first,
                                  .count = node.second,
                                  .negative = node.negative});
        }
        stack.pop_back();
    }
    program.entry = result;
}

struct Thread
{
    std::uint32_t state;
    std::size_t start;
};

class ForwardSearch
{
public:
    ForwardSearch(const Program& program, std::pmr::memory_resource* memory)
        : program_(program)
        , active_(memory)
        , next_(memory)
        , pending_(memory)
        , visited_(program.states.size(), std::uint8_t{0}, memory)
    {
        active_.reserve(program.states.size());
        next_.reserve(program.states.size());
        pending_.reserve(program.states.size());
    }

    template <class Checkpoint>
    [[nodiscard]] std::optional<RegexMatch>
    scan(std::string_view text, std::size_t from, bool whole, Checkpoint checkpoint, std::size_t* scannedEnd = nullptr)
    {
        const auto& program = program_;
        auto& active = active_;
        auto& next = next_;
        auto& pending = pending_;
        auto& visited = visited_;
        active.clear();
        next.clear();
        const auto reset = [&]()
        {
            checkpoint(1);
            if (generation_ == std::numeric_limits<std::uint8_t>::max())
            {
                checkpoint(static_cast<std::uint64_t>(visited.size()));
                std::fill(visited.begin(), visited.end(), std::uint8_t{0});
                generation_ = 1;
            }
            else
            {
                ++generation_;
            }
        };
        reset();
        std::optional<RegexMatch> best;
        const auto add = [&](auto& target, std::uint32_t initial, std::size_t start, std::size_t position)
        {
            pending.push_back(initial);
            while (!pending.empty())
            {
                const auto index = pending.back();
                pending.pop_back();
                if (visited[index] == generation_)
                {
                    continue;
                }
                visited[index] = generation_;
                checkpoint(1);
                const auto& state = program.states[index];
                switch (state.kind)
                {
                case Kind::Split:
                    pending.push_back(state.second);
                    pending.push_back(state.first);
                    break;
                case Kind::Begin:
                    if (position == 0)
                    {
                        pending.push_back(state.first);
                    }
                    break;
                case Kind::End:
                    if (position == text.size())
                    {
                        pending.push_back(state.first);
                    }
                    break;
                case Kind::Accept:
                    if ((!whole || position == text.size()) &&
                        (!best || start < best->start || (start == best->start && position - start > best->count)))
                    {
                        best =
                            RegexMatch{static_cast<std::uint64_t>(start), static_cast<std::uint64_t>(position - start)};
                    }
                    break;
                default:
                    target.push_back({index, start});
                    break;
                }
            }
        };
        add(active, program.entry, from, from);
        std::size_t position = from;
        while (position < text.size())
        {
            if (best && active.empty())
            {
                break;
            }
            const auto decoded = unicode::decodeUtf8(text, position);
            const auto after = position + decoded->width;
            reset();
            next.clear();
            for (const auto& thread : active)
            {
                checkpoint(1);
                const auto& state = program.states[thread.state];
                if (characterMatches(program, state, decoded->scalar, checkpoint))
                {
                    add(next, state.first, thread.start, after);
                }
            }
            if (!whole && !best)
            {
                add(next, program.entry, after, after);
            }
            active.swap(next);
            position = after;
        }
        if (scannedEnd)
        {
            *scannedEnd = position;
        }
        return best;
    }

    template <class Record, class Checkpoint>
    [[nodiscard]] std::optional<std::size_t> scanBounded(std::string_view text, Record record, Checkpoint checkpoint)
    {
        // Only exact matches are committed. Each search reads its committed
        // prefix plus lookahead past the next cursor. Bank up to s bytes of
        // committed progress to pay for future lookahead. Even the final
        // overdrawn search reads at most n scalars: O(n*s) including fallback.
        const auto capacity = std::min(text.size(), program_.states.size());
        auto credit = capacity;
        std::size_t cursor = 0;
        for (;;)
        {
            std::size_t scannedEnd = cursor;
            const auto match = scan(text, cursor, false, checkpoint, &scannedEnd);
            if (!match)
            {
                return std::nullopt;
            }
            const auto resume = record(*match);
            if (match->count == 0 && match->start == text.size())
            {
                return std::nullopt;
            }
            const auto reread = scannedEnd - std::min(scannedEnd, resume);
            if (reread > credit)
            {
                return resume;
            }
            credit -= reread;
            credit += std::min(capacity - credit, resume - cursor);
            cursor = resume;
        }
    }

private:
    const Program& program_;
    std::pmr::vector<Thread> active_;
    std::pmr::vector<Thread> next_;
    std::pmr::vector<std::uint32_t> pending_;
    std::pmr::vector<std::uint8_t> visited_;
    std::uint8_t generation_ = 0;
};

template <class Checkpoint>
[[nodiscard]] std::optional<RegexMatch> search(const Program& program,
                                               std::string_view text,
                                               std::size_t from,
                                               bool whole,
                                               std::pmr::memory_resource* memory,
                                               Checkpoint checkpoint)
{
    ForwardSearch search(program, memory);
    return search.scan(text, from, whole, checkpoint);
}

// Reverse all suffix searches in one pass. Threads are visited in descending
// endpoint order, so the first visit to a state preserves its longest match.
// The result contains matching boundaries in descending start order. Unlike
// repeated forward search, an unsuccessful long alternative is visited only
// once per input position, even when a short alternative matches everywhere.
class ReplacementSearch
{
private:
    struct Edge
    {
        std::uint32_t predecessor;
        std::uint32_t next;
    };

public:
    template <class Checkpoint>
    ReplacementSearch(const Program& program, std::pmr::memory_resource* memory, Checkpoint checkpoint)
        : program_(program)
        , heads_(program.states.size(), kAbsent, memory)
        , edges_(memory)
        , accepts_(memory)
        , active_(memory)
        , next_(memory)
        , pending_(memory)
        , visited_(program.states.size(), std::uint8_t{0}, memory)
        , matches_(memory)
    {
        for (std::uint32_t index = 0; index < program.states.size(); ++index)
        {
            checkpoint(1);
            const auto& state = program.states[index];
            const auto edge = [&](std::uint32_t target)
            {
                const auto previous = heads_[target];
                heads_[target] = append(edges_, Edge{index, previous});
            };
            if (state.kind == Kind::Accept)
            {
                accepts_.push_back(index);
            }
            else
            {
                edge(state.first);
                if (state.kind == Kind::Split)
                {
                    edge(state.second);
                }
            }
        }
        active_.reserve(program.states.size());
        next_.reserve(program.states.size());
        pending_.reserve(program.states.size());
    }

    class ReplacementLength
    {
    public:
        std::size_t bytes = 0;
        bool overflow = false;

        void append(std::size_t count, std::size_t limit) noexcept
        {
            if (overflow || count > limit - bytes)
            {
                bytes = 0;
                overflow = true;
            }
            else
            {
                bytes += count;
            }
        }

        void append(const ReplacementLength& suffix, std::size_t limit) noexcept
        {
            if (suffix.overflow)
            {
                bytes = 0;
                overflow = true;
            }
            else
            {
                append(suffix.bytes, limit);
            }
        }
    };

    template <class Checkpoint, class Initialize = std::nullptr_t>
    [[nodiscard]] ReplacementLength boundedResultLength(std::string_view text,
                                                        std::string_view replacement,
                                                        std::size_t limit,
                                                        Checkpoint checkpoint,
                                                        Initialize initialize = nullptr)
    {
        class LengthThread
        {
        public:
            std::uint32_t state;
            std::size_t end;
            ReplacementLength suffix;
        };

        auto* memory = heads_.get_allocator().resource();
        std::pmr::vector<LengthThread> active(memory);
        std::pmr::vector<LengthThread> next(memory);
        active.reserve(program_.states.size());
        next.reserve(program_.states.size());
        pending_.clear();
        auto generation = resetVisited(checkpoint);
        std::optional<std::size_t> longest;
        ReplacementLength longestSuffix;
        const auto add = [&](auto& target,
                             std::uint32_t initial,
                             std::size_t end,
                             const ReplacementLength& suffix,
                             std::size_t position)
        {
            pending_.push_back(initial);
            while (!pending_.empty())
            {
                const auto index = pending_.back();
                pending_.pop_back();
                if (visited_[index] == generation)
                {
                    continue;
                }
                visited_[index] = generation;
                checkpoint(1);
                if (index == program_.entry && !longest)
                {
                    longest = end;
                    longestSuffix = suffix;
                }
                for (auto edge = heads_[index]; edge != kAbsent; edge = edges_[edge].next)
                {
                    checkpoint(1);
                    const auto predecessor = edges_[edge].predecessor;
                    const auto kind = program_.states[predecessor].kind;
                    if (kind == Kind::Split || (kind == Kind::Begin && position == 0) ||
                        (kind == Kind::End && position == text.size()))
                    {
                        pending_.push_back(predecessor);
                    }
                    else if (kind == Kind::Character || kind == Kind::Class || kind == Kind::Any)
                    {
                        target.push_back(LengthThread{predecessor, end, suffix});
                    }
                }
            }
        };
        const auto accept = [&](auto& target, std::size_t position)
        {
            for (const auto index : accepts_)
            {
                add(target, index, position, ReplacementLength{}, position);
            }
        };
        const auto finish =
            [&](auto& target, std::size_t position, std::size_t scalarBytes, const ReplacementLength& following)
        {
            ReplacementLength result;
            if (longest)
            {
                result.append(replacement.size(), limit);
            }
            if (longest && *longest > position)
            {
                result.append(longestSuffix, limit);
            }
            else
            {
                result.append(scalarBytes, limit);
                result.append(following, limit);
            }
            // New endpoint tags were placeholders. Equal endpoints have the
            // same result length, independent of their accepting NFA path.
            for (auto iterator = target.rbegin(); iterator != target.rend() && iterator->end == position; ++iterator)
            {
                checkpoint(1);
                iterator->suffix = result;
            }
            return result;
        };
        auto position = text.size();
        ReplacementLength result;
        if constexpr (std::is_same_v<Initialize, std::nullptr_t>)
        {
            accept(active, position);
            result = finish(active, position, 0, ReplacementLength{});
        }
        else
        {
            // The supplied row has already processed this absolute boundary.
            // Resume strictly before it without accepting or finishing it twice.
            const auto initial = initialize(active);
            position = initial.first;
            result = initial.second;
        }
        while (position != 0)
        {
            auto before = position - 1;
            while ((static_cast<std::uint8_t>(text[before]) & 0xC0U) == 0x80U)
            {
                --before;
            }
            const auto decoded = unicode::decodeUtf8(text, before);
            generation = resetVisited(checkpoint);
            next.clear();
            longest.reset();
            for (const auto& thread : active)
            {
                checkpoint(1);
                const auto& state = program_.states[thread.state];
                if (state.kind == Kind::Class ? characterMatches(program_, state, decoded->scalar, checkpoint)
                                              : simpleCharacterMatches(state, decoded->scalar))
                {
                    add(next, thread.state, thread.end, thread.suffix, before);
                }
            }
            accept(next, before);
            result = finish(next, before, position - before, result);
            active.swap(next);
            position = before;
        }
        return result;
    }

    template <class Checkpoint>
    [[nodiscard]] bool boundedStateResult(std::string_view text,
                                          std::string_view replacement,
                                          std::pmr::string& output,
                                          Checkpoint checkpoint,
                                          const std::optional<ReplacementLength>& knownLength = {})
    {
        // Compiled programs are nonempty; entry and every edge target index
        // lie below states.size(). The explicit gate makes each mask shift valid.
        // Exact failed frontiers cost O(n*s*s); this fixed domain caps the extra
        // state factor at 64, without a larger automaton or input history.
        constexpr std::uint32_t kMaximumStates = 64;
        if (program_.states.size() > kMaximumStates)
        {
            return false;
        }

        class Frontier
        {
        public:
            std::uint64_t reached = 0;
            std::uint64_t consuming = 0;
            bool accepted = false;
        };

        std::uint64_t consumingMask = 0;
        std::uint64_t acceptingMask = 0;
        using ClosureRow = std::array<std::uint64_t, 4>;
        std::pmr::vector<ClosureRow> closures(heads_.get_allocator().resource());
        const auto prepareClosures = [&]()
        {
            // Four absolute-boundary cases, one original-state mask per row.
            // O(s*s) setup and4*s words are bounded on this explicit <=64 domain.
            checkpoint(static_cast<std::uint64_t>(program_.states.size()));
            closures.reserve(program_.states.size());
            for (std::uint32_t initial = 0; initial < program_.states.size(); ++initial)
            {
                checkpoint(1);
                const auto kind = program_.states[initial].kind;
                const auto bit = std::uint64_t{1} << initial;
                if (kind == Kind::Character || kind == Kind::Any || kind == Kind::Class)
                {
                    consumingMask |= bit;
                }
                else if (kind == Kind::Accept)
                {
                    acceptingMask |= bit;
                }
                auto& row = closures.emplace_back();
                for (std::uint32_t flags = 0; flags < 4; ++flags)
                {
                    auto pending = bit;
                    std::uint64_t reached = 0;
                    while (pending != 0)
                    {
                        const auto index = static_cast<std::uint32_t>(std::countr_zero(pending));
                        const auto currentBit = std::uint64_t{1} << index;
                        pending &= pending - 1;
                        if ((reached & currentBit) != 0)
                        {
                            continue;
                        }
                        reached |= currentBit;
                        checkpoint(1);
                        const auto& state = program_.states[index];
                        switch (state.kind)
                        {
                        case Kind::Split:
                            pending |= (std::uint64_t{1} << state.first) | (std::uint64_t{1} << state.second);
                            break;
                        case Kind::Begin:
                            if ((flags & 1U) != 0)
                            {
                                pending |= std::uint64_t{1} << state.first;
                            }
                            break;
                        case Kind::End:
                            if ((flags & 2U) != 0)
                            {
                                pending |= std::uint64_t{1} << state.first;
                            }
                            break;
                        default:
                            break;
                        }
                    }
                    row[flags] = reached;
                }
            }
        };
        const auto boundaryFlags = [&](std::size_t position)
        {
            return (position == 0 ? std::uint32_t{1} : std::uint32_t{0}) |
                   (position == text.size() ? std::uint32_t{2} : std::uint32_t{0});
        };
        const auto frontier = [&](std::uint64_t reached, std::uint64_t blocked)
        {
            // Every dead set is closed under epsilon edges at this boundary:
            // a reached closure, or its union with consuming-only saved seeds.
            // Thus full closure minus dead equals traversal with dead blocking.
            reached &= ~blocked;
            return Frontier{reached, reached & consumingMask, (reached & acceptingMask) != 0};
        };
        const auto closure = [&](std::uint64_t roots, std::uint64_t blocked, std::size_t position)
        {
            std::uint64_t reached = 0;
            const auto flags = boundaryFlags(position);
            while (roots != 0)
            {
                const auto index = static_cast<std::uint32_t>(std::countr_zero(roots));
                roots &= roots - 1;
                checkpoint(1);
                reached |= closures[index][flags];
            }
            return frontier(reached, blocked);
        };
        const auto advance = [&](std::uint64_t active, std::uint32_t scalar, std::size_t after, std::uint64_t blocked)
        {
            std::uint64_t reached = 0;
            const auto flags = boundaryFlags(after);
            active &= consumingMask;
            while (active != 0)
            {
                const auto index = static_cast<std::uint32_t>(std::countr_zero(active));
                active &= active - 1;
                checkpoint(1);
                const auto& state = program_.states[index];
                if (state.kind == Kind::Class ? characterMatches(program_, state, scalar, checkpoint)
                                              : simpleCharacterMatches(state, scalar))
                {
                    reached |= closures[state.first][flags];
                }
            }
            return frontier(reached, blocked);
        };
        const auto traverse = [&](auto emit)
        {
            std::size_t cursor = 0;
            std::uint64_t dead = 0;
            for (;;)
            {
                checkpoint(1);
                const auto initial = closure(std::uint64_t{1} << program_.entry, dead, cursor);
                auto active = initial.consuming;
                std::optional<std::size_t> best;
                if (initial.accepted)
                {
                    best = cursor;
                }
                auto bestDead = dead;
                auto bestActive = active;
                std::uint64_t firstUnion = 0;
                std::size_t firstAfter = cursor;
                auto position = cursor;
                while (position < text.size() && active != 0)
                {
                    const auto decoded = unicode::decodeUtf8(text, position);
                    const auto after = position + decoded->width;
                    const auto nextDead = advance(dead, decoded->scalar, after, 0);
                    const auto next = advance(active, decoded->scalar, after, nextDead.reached);
                    if (firstAfter == cursor)
                    {
                        firstUnion = nextDead.reached | next.reached;
                        firstAfter = after;
                    }
                    position = after;
                    dead = nextDead.reached;
                    active = next.consuming;
                    if (next.accepted)
                    {
                        best = position;
                        bestDead = dead;
                        bestActive = active;
                    }
                }
                if (best)
                {
                    emit(replacement);
                }
                if (best && *best > cursor)
                {
                    cursor = *best;
                    // Only consuming states are newly certified at an accept.
                    // Their accepting continuation would have ended after best.
                    dead = bestDead | bestActive;
                    continue;
                }
                if (cursor == text.size())
                {
                    break;
                }
                if (firstAfter == cursor)
                {
                    const auto decoded = unicode::decodeUtf8(text, cursor);
                    firstAfter = cursor + decoded->width;
                    firstUnion = advance(bestDead, decoded->scalar, firstAfter, 0).reached;
                }
                emit(text.substr(cursor, firstAfter - cursor));
                cursor = firstAfter;
                dead = firstUnion;
            }
        };
        const auto resultLimit =
            std::min(output.max_size(), physicalSizeLimit(std::numeric_limits<std::uint64_t>::max()));
        const auto resultLength =
            knownLength ? *knownLength : boundedResultLength(text, replacement, resultLimit, checkpoint);
        if (resultLength.overflow)
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit, "regular expression replacement size"};
        }
        // Build closure masks only after final-length validation succeeds.
        prepareClosures();
        // Intermediate suffix overflow is not a failure: a longer selected
        // match may recover. Charge only the final result, before reserving it.
        checkpoint(static_cast<std::uint64_t>(resultLength.bytes));
        std::pmr::string staged(output.get_allocator().resource());
        staged.reserve(resultLength.bytes);
        traverse(
            [&](std::string_view piece)
            {
                staged.append(piece);
            });
        if (staged.size() != resultLength.bytes)
        {
            throw OperationFailure{OperationFailureKind::InternalFailure, "regular expression replacement length"};
        }
        output.swap(staged);
        return true;
    }

    struct Probe
    {
        std::optional<RegexMatch> earliest;
        std::size_t maximumBytes = 0;
        bool complete = true;
        bool aborted = false;
        std::size_t chainFirst = 0;
        std::size_t chainEnd = 0;
        std::size_t chainCount = 0;
        bool adjacent = true;
        bool finalEmpty = false;
    };

    struct SmallResult
    {
        static constexpr std::size_t kCapacity = 16;
        std::array<char, kCapacity> bytes{};
        std::size_t size = 0;

        void append(std::string_view part) noexcept
        {
            if (size > kCapacity || part.size() > kCapacity - size)
            {
                size = kCapacity + 1;
                return;
            }
            std::copy(part.begin(), part.end(), bytes.begin() + static_cast<std::ptrdiff_t>(size));
            size += part.size();
        }

        void append(const SmallResult& part) noexcept
        {
            if (part.size > kCapacity)
            {
                size = kCapacity + 1;
            }
            else
            {
                append(std::string_view(part.bytes.data(), part.size));
            }
        }
    };

    // Verify every descending longest-match record before compressing it.
    // The two fixed periods retain only a state-sized prefix description;
    // exceeding the physical byte budget declines before output publication.
    template <std::size_t Period> class RecordStrips
    {
        static_assert(Period == 1 || Period == 2);

    public:
        struct Point
        {
            std::size_t start = 0;
            std::size_t end = 0;
        };

        struct Strip
        {
            std::array<Point, Period> first{};
            std::size_t count = 1;
            std::size_t stride = 0;
            std::uint8_t endMask = 0;
            std::uint8_t lanes = 0;
        };

        RecordStrips(std::size_t states, std::pmr::memory_resource* memory)
            : allocator_(memory)
        {
            const auto maximum = std::numeric_limits<std::size_t>::max();
            const auto words = states > (maximum - 64) / 8 ? maximum : states * 8 + 64;
            const auto bytes = words > maximum / sizeof(std::size_t) ? maximum : words * sizeof(std::size_t);
            capacity_ = bytes <= sizeof(RecordStrips) ? 0 : (bytes - sizeof(RecordStrips)) / sizeof(Strip);
            // vector::reserve permits a larger actual capacity. This private
            // PMR block enforces the explicit byte budget, including this object.
            if (capacity_ != 0)
            {
                strips_ = allocator_.allocate(capacity_);
            }
        }

        RecordStrips(const RecordStrips&) = delete;
        RecordStrips& operator=(const RecordStrips&) = delete;

        ~RecordStrips()
        {
            if (strips_ != nullptr)
            {
                std::destroy_n(strips_, size_);
                allocator_.deallocate(strips_, capacity_);
            }
        }

        [[nodiscard]] bool failed() const noexcept
        {
            return failed_;
        }

        template <class Checkpoint> void push(Point point, Checkpoint checkpoint)
        {
            if (failed_)
            {
                return;
            }
            checkpoint(1);
            buffer_[used_++] = point;
            if (used_ != Period)
            {
                return;
            }
            if (!haveActive_)
            {
                startBlock();
                return;
            }
            const auto stride = last_[0].start >= buffer_[0].start ? last_[0].start - buffer_[0].start : 0;
            bool compatible = stride != 0;
            std::uint8_t mask = 0;
            for (std::uint8_t lane = 0; lane < Period; ++lane)
            {
                checkpoint(1);
                compatible = compatible && last_[lane].start >= buffer_[lane].start &&
                             last_[lane].start - buffer_[lane].start == stride;
                if (last_[lane].end < buffer_[lane].end)
                {
                    compatible = false;
                    continue;
                }
                const auto step = last_[lane].end - buffer_[lane].end;
                if (step == stride)
                {
                    mask = static_cast<std::uint8_t>(mask | (std::uint32_t{1} << lane));
                }
                else if (step != 0)
                {
                    compatible = false;
                }
            }
            if (active_.count != 1)
            {
                compatible = compatible && active_.stride == stride && active_.endMask == mask;
            }
            if (compatible && active_.count != std::numeric_limits<std::size_t>::max())
            {
                active_.stride = stride;
                active_.endMask = mask;
                ++active_.count;
                last_ = buffer_;
                used_ = 0;
            }
            else if (flush(checkpoint))
            {
                startBlock();
            }
        }

        template <class Checkpoint> [[nodiscard]] bool finish(Checkpoint checkpoint)
        {
            if (failed_ || (haveActive_ && !flush(checkpoint)))
            {
                return false;
            }
            if (used_ != 0)
            {
                active_ = Strip{buffer_, 1, 0, 0, used_};
                haveActive_ = true;
                used_ = 0;
                return flush(checkpoint);
            }
            return true;
        }

        template <class Record, class Checkpoint>
        bool visitMatches(const std::size_t& position, Record record, Checkpoint checkpoint) const
        {
            for (auto index = size_; index != 0; --index)
            {
                const auto* strip = strips_ + (index - 1);
                for (auto remaining = strip->count; remaining != 0; --remaining)
                {
                    const auto group = remaining - 1;
                    // Every last-block subtraction was verified in push. Hence
                    // group*stride is bounded by each lane's first start/end.
                    const auto distance = group * strip->stride;
                    for (auto laneEnd = strip->lanes; laneEnd != 0; --laneEnd)
                    {
                        checkpoint(1);
                        const auto lane = static_cast<std::uint8_t>(laneEnd - 1);
                        const auto start = strip->first[lane].start - distance;
                        if (start < position)
                        {
                            continue;
                        }
                        const auto end = strip->first[lane].end -
                                         ((strip->endMask & (std::uint32_t{1} << lane)) != 0 ? distance : 0);
                        if (!record(start, end))
                        {
                            return false;
                        }
                    }
                }
            }
            return true;
        }

        template <class Tail, class Checkpoint>
        void emit(std::string_view text,
                  std::string_view replacement,
                  std::pmr::string& output,
                  std::size_t cut,
                  const SmallResult& base,
                  Tail tail,
                  Checkpoint checkpoint)
        {
            std::size_t position = 0;
            if (!visitMatches(
                    position,
                    [&](std::size_t start, std::size_t end)
                    {
                        checkpoint(static_cast<std::uint64_t>(start - position));
                        output.append(text.substr(position, start - position));
                        checkpoint(static_cast<std::uint64_t>(replacement.size()));
                        output.append(replacement);
                        position = end;
                        if (end >= cut)
                        {
                            const auto& suffix = tail(end);
                            checkpoint(static_cast<std::uint64_t>(suffix.size));
                            output.append(suffix.bytes.data(), suffix.size);
                            return false;
                        }
                        if (start == end && end != text.size())
                        {
                            const auto width = unicode::decodeUtf8(text, position)->width;
                            checkpoint(width);
                            output.append(text.substr(position, width));
                            position += width;
                        }

                        return true;
                    },
                    checkpoint))
            {
                return;
            }
            checkpoint(static_cast<std::uint64_t>(cut - position));
            output.append(text.substr(position, cut - position));
            checkpoint(static_cast<std::uint64_t>(base.size));
            output.append(base.bytes.data(), base.size);
        }

    private:
        void startBlock() noexcept
        {
            active_ = Strip{buffer_, 1, 0, 0, static_cast<std::uint8_t>(Period)};
            last_ = buffer_;
            used_ = 0;
            haveActive_ = true;
        }

        template <class Checkpoint> [[nodiscard]] bool flush(Checkpoint checkpoint)
        {
            checkpoint(1);
            if (size_ == capacity_)
            {
                failed_ = true;
                return false;
            }
            std::construct_at(strips_ + size_, active_);
            ++size_;
            haveActive_ = false;
            return true;
        }

        std::pmr::polymorphic_allocator<Strip> allocator_;
        Strip* strips_ = nullptr;
        std::size_t size_ = 0;
        std::size_t capacity_ = 0;
        Strip active_;
        std::array<Point, Period> last_{};
        std::array<Point, Period> buffer_{};
        std::uint8_t used_ = 0;
        bool haveActive_ = false;
        bool failed_ = false;
    };

    template <class Checkpoint>
    [[nodiscard]] bool richResultShared(std::string_view text,
                                        std::string_view replacement,
                                        std::pmr::string& output,
                                        Checkpoint checkpoint,
                                        std::optional<ReplacementLength>* knownLength = nullptr)
    {
        if (replacement.size() > SmallResult::kCapacity)
        {
            return false;
        }

        if (knownLength != nullptr)
        {
            if (program_.states.size() > 64)
            {
                throw OperationFailure{OperationFailureKind::InternalFailure,
                                       "regular expression length tracking domain"};
            }
        }

        struct ResultThread
        {
            std::uint32_t state;
            std::size_t end;
            SmallResult suffix;
        };

        auto* memory = heads_.get_allocator().resource();
        std::pmr::vector<ResultThread> active(memory);
        std::pmr::vector<ResultThread> next(memory);
        std::pmr::vector<ResultThread> savedTails(memory);
        const auto resultLimit =
            std::min(output.max_size(), physicalSizeLimit(std::numeric_limits<std::uint64_t>::max()));
        // Invalid small payload bytes are never emitted. In the tracked
        // phase they carry the exact logical count and overflow flag instead.
        // memcpy keeps alignment and object representation independent of layout.
        const auto readLength = [&](const SmallResult& suffix)
        {
            ReplacementLength result;
            if (suffix.size <= SmallResult::kCapacity)
            {
                result.append(suffix.size, resultLimit);
            }
            else
            {
                std::uint64_t count;
                std::memcpy(&count, suffix.bytes.data(), sizeof(count));
                // Stored counts came from this same capped physical result
                // domain, so conversion is exact even when size_t is narrower.
                result.bytes = static_cast<std::size_t>(count);
                result.overflow = suffix.bytes[sizeof(count)] != 0;
            }
            return result;
        };
        const auto storeLength = [&](SmallResult& suffix, const ReplacementLength& length)
        {
            if (suffix.size > SmallResult::kCapacity)
            {
                static_assert(sizeof(std::uint64_t) + 1 <= SmallResult::kCapacity);
                // The count was capped at physicalSizeLimit(uint64 max);
                // overflowed lengths hold zero. No wider-size_t narrowing occurs.
                const auto count = static_cast<std::uint64_t>(length.bytes);
                std::memcpy(suffix.bytes.data(), &count, sizeof(count));
                suffix.bytes[sizeof(count)] = length.overflow ? char{1} : char{0};
            }
        };
        std::optional<RecordStrips<1>> single;
        std::optional<RecordStrips<2>> pairs;
        std::size_t cut = 0;
        SmallResult base;
        std::optional<ResultThread> firstCrossing;
        active.reserve(program_.states.size());
        next.reserve(program_.states.size());
        pending_.clear();
        auto generation = resetVisited(checkpoint);
        std::optional<std::size_t> longest;
        SmallResult longestSuffix;
        std::size_t smallThreads = 0;
        const auto add =
            [&](auto& target, std::uint32_t initial, std::size_t end, const SmallResult& suffix, std::size_t position)
        {
            pending_.push_back(initial);
            while (!pending_.empty())
            {
                const auto index = pending_.back();
                pending_.pop_back();
                if (visited_[index] == generation)
                {
                    continue;
                }
                visited_[index] = generation;
                checkpoint(1);
                if (index == program_.entry && !longest)
                {
                    longest = end;
                    longestSuffix = suffix;
                }
                for (auto edge = heads_[index]; edge != kAbsent; edge = edges_[edge].next)
                {
                    checkpoint(1);
                    const auto predecessor = edges_[edge].predecessor;
                    const auto kind = program_.states[predecessor].kind;
                    if (kind == Kind::Split || (kind == Kind::Begin && position == 0) ||
                        (kind == Kind::End && position == text.size()))
                    {
                        pending_.push_back(predecessor);
                    }
                    else if (kind == Kind::Character || kind == Kind::Class || kind == Kind::Any)
                    {
                        // This predecessor consumes immediately before position;
                        // its successor accepts [position,end). Equal endpoints
                        // have the same bounded replacement suffix.
                        target.push_back(ResultThread{predecessor, end, suffix});
                        smallThreads += suffix.size <= SmallResult::kCapacity ? 1 : 0;
                    }
                }
            }
        };
        const auto accept = [&](auto& target, std::size_t position)
        {
            for (const auto index : accepts_)
            {
                add(target, index, position, SmallResult{}, position);
            }
        };
        const auto finish =
            [&]<bool Length>(auto& target, std::size_t position, std::string_view scalar, const SmallResult& following)
        {
            SmallResult result;
            if (longest)
            {
                result.append(replacement);
            }
            if (longest && *longest > position)
            {
                result.append(longestSuffix);
            }
            else
            {
                // An empty match emits replacement, preserves one scalar, and
                // resumes after it. At EOF scalar/following are both empty.
                result.append(scalar);
                result.append(following);
            }
            if constexpr (Length)
            {
                ReplacementLength exactCurrent;
                if (longest)
                {
                    exactCurrent.append(replacement.size(), resultLimit);
                }
                if (longest && *longest > position)
                {
                    exactCurrent.append(readLength(longestSuffix), resultLimit);
                }
                else
                {
                    exactCurrent.append(scalar.size(), resultLimit);
                    exactCurrent.append(readLength(following), resultLimit);
                }
                storeLength(result, exactCurrent);
            }
            // New endpoint-position tags were placeholders. Their result now
            // exists without self-reference; older endpoints were already final.
            for (auto iterator = target.rbegin(); iterator != target.rend() && iterator->end == position; ++iterator)
            {
                checkpoint(1);
                iterator->suffix = result;
                if (result.size > SmallResult::kCapacity)
                {
                    --smallThreads;
                }
            }
            return result;
        };
        std::size_t position = text.size();
        accept(active, position);
        auto result = finish.template operator()<false>(active, position, {}, SmallResult{});
        const auto collect = [&](std::size_t current)
        {
            if (longest)
            {
                single->push({current, *longest}, checkpoint);
                pairs->push({current, *longest}, checkpoint);
            }
        };
        const auto activate = [&](std::size_t current, SmallResult& currentResult)
        {
            // active and result still belong to the previous boundary c.
            // Every later endpoint >=c must descend from one of these old
            // carriers; new accepting endpoints are strictly below c.
            if (knownLength != nullptr)
            {
                ReplacementLength firstLength;
                // This is the first oversized result. Every already-computed
                // operand still has its exact <=16-byte size, including suffixes
                // whose endpoint is later than this cut.
                if (longest)
                {
                    firstLength.append(replacement.size(), resultLimit);
                }
                if (longest && *longest > current)
                {
                    firstLength.append(longestSuffix.size, resultLimit);
                }
                else
                {
                    firstLength.append(position - current, resultLimit);
                    firstLength.append(result.size, resultLimit);
                }
                storeLength(currentResult, firstLength);
                // finish already assigned this new endpoint's invalid payload.
                // Retag it once at the activation cut; older tags remain valid.
                for (auto iterator = next.rbegin(); iterator != next.rend() && iterator->end == current; ++iterator)
                {
                    checkpoint(1);
                    iterator->suffix = currentResult;
                }
            }
            cut = position;
            base = result;
            checkpoint(static_cast<std::uint64_t>(active.size()));
            savedTails = active;
            if (longest && *longest >= cut)
            {
                firstCrossing = ResultThread{0, *longest, longestSuffix};
            }
            single.emplace(program_.states.size(), memory);
            pairs.emplace(program_.states.size(), memory);
            collect(current);
        };
        const auto scan = [&]<bool Collect, bool Length>()
        {
            while (position != 0)
            {
                auto before = position - 1;
                while ((static_cast<std::uint8_t>(text[before]) & 0xC0U) == 0x80U)
                {
                    --before;
                }
                const auto decoded = unicode::decodeUtf8(text, before);
                generation = resetVisited(checkpoint);
                next.clear();
                longest.reset();
                smallThreads = 0;
                for (const auto& thread : active)
                {
                    checkpoint(1);
                    const auto& state = program_.states[thread.state];
                    if (state.kind == Kind::Class ? characterMatches(program_, state, decoded->scalar, checkpoint)
                                                  : simpleCharacterMatches(state, decoded->scalar))
                    {
                        add(next, thread.state, thread.end, thread.suffix, before);
                    }
                }
                accept(next, before);
                auto current =
                    finish.template operator()<Length>(next, before, text.substr(before, position - before), result);
                if constexpr (Collect)
                {
                    collect(before);
                    if (current.size > SmallResult::kCapacity && smallThreads == 0 && single->failed() &&
                        pairs->failed())
                    {
                        if constexpr (Length)
                        {
                            // This boundary has already been decoded, closed and
                            // finished. Commit it once before length-only resume.
                            result = current;
                            active.swap(next);
                            position = before;
                        }
                        return false;
                    }
                }
                else if (current.size > SmallResult::kCapacity)
                {
                    activate(before, current);
                    result = current;
                    active.swap(next);
                    position = before;
                    return true;
                }
                result = current;
                active.swap(next);
                position = before;
            }
            return true;
        };
        // The small loop stops exactly once, at first activation or at zero.
        // Collection resumes its already-computed cursor/frontier, without
        // another input scan or per-boundary collector branches before cut.
        static_cast<void>(scan.template operator()<false, false>());
        if (knownLength != nullptr)
        {
            if (single)
            {
                if (!scan.template operator()<true, true>())
                {
                    *knownLength = boundedResultLength(
                        text,
                        replacement,
                        resultLimit,
                        checkpoint,
                        [&](auto& target)
                        {
                            for (const auto& thread : active)
                            {
                                checkpoint(1);
                                target.push_back({thread.state, thread.end, readLength(thread.suffix)});
                            }
                            return std::pair{position, readLength(result)};
                        });
                    return false;
                }
            }
        }
        else if (single && !scan.template operator()<true, false>())
        {
            return false;
        }
        // With a small carrier still present, an earlier selected match can
        // recover from oversized intermediate suffixes. Decide admission here
        // only after reaching zero; all-carrier decline above is separately exact.
        if (result.size <= SmallResult::kCapacity)
        {
            checkpoint(static_cast<std::uint64_t>(result.size));
            output.append(result.bytes.data(), result.size);
            return true;
        }
        const auto tail = [&](std::size_t endpoint) -> const SmallResult&
        {
            if (endpoint == cut)
            {
                return base;
            }
            if (firstCrossing && firstCrossing->end == endpoint)
            {
                return firstCrossing->suffix;
            }
            for (const auto& thread : savedTails)
            {
                checkpoint(1);
                if (thread.end == endpoint)
                {
                    return thread.suffix;
                }
            }
            // Endpoint propagation cannot invent a post-cut endpoint. A
            // missing carrier is an internal invariant failure.
            throw OperationFailure{OperationFailureKind::InternalFailure,
                                   "regular expression suffix carrier is absent"};
        };
        if (single->finish(checkpoint))
        {
            single->emit(text, replacement, output, cut, base, tail, checkpoint);
            return true;
        }
        if (pairs->finish(checkpoint))
        {
            pairs->emit(text, replacement, output, cut, base, tail, checkpoint);
            return true;
        }
        if (knownLength != nullptr)
        {
            *knownLength = readLength(result);
        }
        return false;
    }

    template <bool TrackLength = false, class Checkpoint>
    [[nodiscard]] bool richResult(std::string_view text,
                                  std::string_view replacement,
                                  std::pmr::string& output,
                                  Checkpoint checkpoint,
                                  std::optional<ReplacementLength>* knownLength = nullptr)
    {
        if constexpr (TrackLength)
        {
            if (knownLength == nullptr && replacement.size() <= SmallResult::kCapacity)
            {
                throw OperationFailure{OperationFailureKind::InternalFailure,
                                       "regular expression length tracking domain"};
            }
            return richResultShared(text, replacement, output, checkpoint, knownLength);
        }
        else
        {
            return richResultShared(text, replacement, output, checkpoint, nullptr);
        }
    }

    // The retained rightmost records only choose whether to collect exact
    // lengths during rich reconstruction. Earlier records may be irregular;
    // declining without a known length still invokes the exact sizing pass.
    template <class Checkpoint> [[nodiscard]] bool hasPeriodicProbeRecords(Checkpoint checkpoint) const
    {
        const auto repeats = [&]<std::size_t Period>()
        {
            if (matches_.size() < 2 * Period)
            {
                return false;
            }
            if (matches_[0].start <= matches_[Period].start)
            {
                return false;
            }
            const auto stride = matches_[0].start - matches_[Period].start;
            std::array<std::uint64_t, Period> endSteps{};
            for (std::size_t index = Period; index < matches_.size(); ++index)
            {
                checkpoint(1);
                const auto& previous = matches_[index - Period];
                const auto& current = matches_[index];
                if (previous.start < current.start || previous.start - current.start != stride)
                {
                    return false;
                }
                const auto maximum = std::numeric_limits<std::uint64_t>::max();
                if (previous.count > maximum - previous.start || current.count > maximum - current.start)
                {
                    return false;
                }
                const auto previousEnd = previous.start + previous.count;
                const auto currentEnd = current.start + current.count;
                if (previousEnd < currentEnd)
                {
                    return false;
                }
                const auto step = previousEnd - currentEnd;
                if (step != 0 && step != stride)
                {
                    return false;
                }
                const auto lane = index % Period;
                if (index < 2 * Period)
                {
                    endSteps[lane] = step;
                }
                else if (endSteps[lane] != step)
                {
                    return false;
                }
            }
            return true;
        };
        return repeats.template operator()<1>() || repeats.template operator()<2>();
    }

    [[nodiscard]] const std::pmr::vector<RegexMatch>& matches() const noexcept
    {
        return matches_;
    }

    template <class Checkpoint>
    [[nodiscard]] Probe probe(std::string_view text, std::size_t byteLimit, Checkpoint checkpoint)
    {
        // Retain only the rightmost s+1 matching starts. The final callback is
        // the exact earliest match unless the probe deliberately declines.
        matches_.clear();
        Probe result;
        const auto capacity = program_.states.size() + 1;
        visit(text,
              0,
              text.size(),
              text.size(),
              checkpoint,
              [&](const RegexMatch& match)
              {
                  result.earliest = match;
                  result.maximumBytes = std::max(result.maximumBytes, static_cast<std::size_t>(match.count));
                  if (result.adjacent)
                  {
                      // Visit emits exact longest matches at descending starts.
                      // Adjacent nonempty records form the complete greedy
                      // selection; only an empty match at absolute EOF may
                      // coexist without introducing interior progress points.
                      if (match.count == 0)
                      {
                          if (match.start == text.size())
                          {
                              result.finalEmpty = true;
                          }
                          else
                          {
                              result.adjacent = false;
                          }
                      }
                      else
                      {
                          const auto end = static_cast<std::size_t>(match.start + match.count);
                          if (result.chainCount == 0)
                          {
                              result.chainEnd = end;
                          }
                          else if (end != result.chainFirst)
                          {
                              result.adjacent = false;
                          }
                          result.chainFirst = static_cast<std::size_t>(match.start);
                          ++result.chainCount;
                      }
                  }
                  if (matches_.size() < capacity)
                  {
                      matches_.push_back(match);
                  }
                  else
                  {
                      result.complete = false;
                  }
                  if (!result.complete && !result.adjacent && result.maximumBytes > byteLimit)
                  {
                      const auto end = static_cast<std::size_t>(match.start + match.count);
                      const auto resume =
                          end + ((match.count == 0 && end != text.size()) ? unicode::decodeUtf8(text, end)->width : 0);
                      if (resume < matches_.back().start)
                      {
                          // Earlier, unvisited starts might recover the suffix
                          // jump. Declining is safe and avoids a full extra pass
                          // on alternating long/short candidates.
                          result.aborted = true;
                          return false;
                      }
                  }
                  return true;
              });
        return result;
    }

    template <class Checkpoint>
    [[nodiscard]] const std::pmr::vector<RegexMatch>&
    scan(std::string_view text, std::size_t first, std::size_t last, std::size_t recordEnd, Checkpoint checkpoint)
    {
        matches_.clear();
        visit(text,
              first,
              last,
              recordEnd,
              checkpoint,
              [&](const RegexMatch& match)
              {
                  matches_.push_back(match);
                  return true;
              });
        return matches_;
    }

private:
    template <class Checkpoint> [[nodiscard]] std::uint8_t resetVisited(Checkpoint checkpoint)
    {
        checkpoint(1);
        if (generation_ == std::numeric_limits<std::uint8_t>::max())
        {
            checkpoint(static_cast<std::uint64_t>(visited_.size()));
            std::fill(visited_.begin(), visited_.end(), std::uint8_t{0});
            generation_ = 1;
        }
        else
        {
            ++generation_;
        }
        return generation_;
    }

    template <class Checkpoint, class Record, class Snapshot = std::nullptr_t>
    void visit(std::string_view text,
               std::size_t first,
               std::size_t last,
               std::size_t recordEnd,
               Checkpoint checkpoint,
               Record recordMatch,
               Snapshot snapshot = nullptr,
               std::optional<std::span<const Thread>> initial = std::nullopt)
    {
        active_.clear();
        next_.clear();
        auto generation = resetVisited(checkpoint);
        std::optional<std::size_t> longest;
        const auto add = [&](auto& target, std::uint32_t initial, std::size_t end, std::size_t position)
        {
            pending_.push_back(initial);
            while (!pending_.empty())
            {
                const auto index = pending_.back();
                pending_.pop_back();
                if (visited_[index] == generation)
                {
                    continue;
                }
                visited_[index] = generation;
                checkpoint(1);
                if (index == program_.entry && !longest)
                {
                    longest = end;
                }
                for (auto edge = heads_[index]; edge != kAbsent; edge = edges_[edge].next)
                {
                    checkpoint(1);
                    const auto predecessor = edges_[edge].predecessor;
                    const auto kind = program_.states[predecessor].kind;
                    if (kind == Kind::Split || (kind == Kind::Begin && position == 0) ||
                        (kind == Kind::End && position == text.size()))
                    {
                        pending_.push_back(predecessor);
                    }
                    else if (kind == Kind::Character || kind == Kind::Class || kind == Kind::Any)
                    {
                        target.push_back(Thread{predecessor, end});
                    }
                }
            }
        };
        const auto accept = [&](auto& target, std::size_t position)
        {
            for (const auto index : accepts_)
            {
                add(target, index, position, position);
            }
        };
        const auto record = [&](std::size_t position)
        {
            if (longest && (position < recordEnd || (recordEnd == text.size() && position == text.size())))
            {
                if (!recordMatch(RegexMatch{static_cast<std::uint64_t>(position),
                                            static_cast<std::uint64_t>(*longest - position)}))
                {
                    return false;
                }
            }
            if constexpr (!std::is_same_v<Snapshot, std::nullptr_t>)
            {
                snapshot(position);
            }
            return true;
        };
        std::size_t position = last;
        if (initial)
        {
            checkpoint(static_cast<std::uint64_t>(initial->size()));
            active_.assign(initial->begin(), initial->end());
        }
        else
        {
            accept(active_, position);
        }
        if (!record(position))
        {
            return;
        }
        while (position != first)
        {
            auto before = position - 1;
            while ((static_cast<std::uint8_t>(text[before]) & 0xC0U) == 0x80U)
            {
                --before;
            }
            const auto decoded = unicode::decodeUtf8(text, before);
            generation = resetVisited(checkpoint);
            next_.clear();
            longest.reset();
            for (const auto& thread : active_)
            {
                checkpoint(1);
                const auto& state = program_.states[thread.state];
                if (state.kind == Kind::Class ? characterMatches(program_, state, decoded->scalar, checkpoint)
                                              : simpleCharacterMatches(state, decoded->scalar))
                {
                    add(next_, thread.state, thread.start, before);
                }
            }
            // New endpoints are smaller than every surviving thread's endpoint.
            // Append them last to retain the first-visit longest-match invariant.
            accept(next_, before);
            active_.swap(next_);
            position = before;
            if (!record(position))
            {
                return;
            }
        }
    }

private:
    const Program& program_;
    std::pmr::vector<std::uint32_t> heads_;
    std::pmr::vector<Edge> edges_;
    std::pmr::vector<std::uint32_t> accepts_;
    std::pmr::vector<Thread> active_;
    std::pmr::vector<Thread> next_;
    std::pmr::vector<std::uint32_t> pending_;
    std::pmr::vector<std::uint8_t> visited_;
    std::pmr::vector<RegexMatch> matches_;
    std::uint8_t generation_ = 0;
};
}

class Pattern
{
public:
    Pattern() noexcept = default;

    explicit Pattern(std::shared_ptr<const regex_detail::Program> program) noexcept
        : program_(std::move(program))
    {
    }

    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept
    {
        return program_ ? program_->states.get_allocator().resource() : nullptr;
    }

    [[nodiscard]] std::size_t snapshotSize() const noexcept
    {
        return program_ ? program_->states.size() : 0;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] Pattern cloneTo(std::pmr::memory_resource* memory, Checkpoint checkpoint = {}) const
    {
        if (!program_ || resource() == memory)
        {
            return *this;
        }
        checkpoint(static_cast<std::uint64_t>(program_->states.size()));
        checkpoint(static_cast<std::uint64_t>(program_->ranges.size()));
        auto copy = std::allocate_shared<regex_detail::Program>(
            std::pmr::polymorphic_allocator<regex_detail::Program>(memory), memory);
        copy->states = program_->states;
        copy->ranges = program_->ranges;
        copy->entry = program_->entry;
        copy->maximumMatchScalars = program_->maximumMatchScalars;
        copy->acceptsEveryPrefix = program_->acceptsEveryPrefix;
        return Pattern(std::move(copy));
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] std::expected<std::optional<RegexMatch>, ParseError>
    find(std::string_view text, std::uint64_t from, std::pmr::memory_resource* memory, Checkpoint checkpoint = {}) const
    {
        checkpoint(static_cast<std::uint64_t>(text.size()));
        if (from > text.size() || !unicode::isValidUtf8(text) ||
            (from < text.size() && (static_cast<std::uint8_t>(text[static_cast<std::size_t>(from)]) & 0xC0U) == 0x80U))
        {
            return std::unexpected(ParseError::InvalidArgument);
        }
        return findValidated(text, static_cast<std::size_t>(from), memory, checkpoint);
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] std::expected<bool, ParseError>
    matches(std::string_view text, std::pmr::memory_resource* memory, Checkpoint checkpoint = {}) const
    {
        checkpoint(static_cast<std::uint64_t>(text.size()));
        if (!unicode::isValidUtf8(text))
        {
            return std::unexpected(ParseError::InvalidArgument);
        }
        if (!program_)
        {
            return text.empty();
        }
        return regex_detail::search(*program_, text, 0, true, memory, checkpoint).has_value();
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] std::expected<std::pmr::string, ParseError> replaceAll(std::string_view text,
                                                                         std::string_view replacement,
                                                                         std::pmr::memory_resource* memory,
                                                                         Checkpoint checkpoint = {}) const
    {
        checkpoint(static_cast<std::uint64_t>(text.size()));
        checkpoint(static_cast<std::uint64_t>(replacement.size()));
        if (!unicode::isValidUtf8(text) || !unicode::isValidUtf8(replacement))
        {
            return std::unexpected(ParseError::InvalidArgument);
        }
        std::pmr::string output(memory);
        std::size_t position = 0;
        const auto replace = [&](const RegexMatch& match)
        {
            const auto start = static_cast<std::size_t>(match.start);
            checkpoint(static_cast<std::uint64_t>(start - position));
            output.append(text.substr(position, start - position));
            checkpoint(static_cast<std::uint64_t>(replacement.size()));
            output.append(replacement);
            position = start + static_cast<std::size_t>(match.count);
            if (match.count == 0 && position != text.size())
            {
                const auto width = unicode::decodeUtf8(text, position)->width;
                checkpoint(width);
                output.append(text.substr(position, width));
                position += width;
            }
        };
        if (!program_ ||
            (program_->states.size() == 1 && program_->states[program_->entry].kind == regex_detail::Kind::Accept))
        {
            for (;;)
            {
                const bool last = position == text.size();
                replace(RegexMatch{static_cast<std::uint64_t>(position), 0});
                if (last)
                {
                    break;
                }
            }
            return output;
        }
        if (program_->acceptsEveryPrefix)
        {
            // Every successful scalar extends an accepted prefix. A selected
            // match scans its own scalars and at most one failed extension;
            // that extension is retried at most once. Reuse O(s) frontiers
            // across all matches, including nullable ones.
            regex_detail::ForwardSearch search(*program_, memory);
            for (;;)
            {
                const auto match = search.scan(text, position, false, checkpoint);
                if (!match)
                {
                    break;
                }
                const bool finalEmpty = match->count == 0 && match->start == text.size();
                replace(*match);
                if (finalEmpty)
                {
                    break;
                }
            }
            checkpoint(static_cast<std::uint64_t>(text.size() - position));
            output.append(text.substr(position));
            return output;
        }
        std::optional<regex_detail::ReplacementSearch> searchStorage(std::in_place, *program_, memory, checkpoint);
        auto& search = *searchStorage;
        const auto consume = [&](const auto& matches)
        {
            for (auto iterator = matches.rbegin(); iterator != matches.rend(); ++iterator)
            {
                checkpoint(1);
                if (iterator->start >= position)
                {
                    replace(*iterator);
                }
            }
        };
        const auto windows = [&](std::size_t maximum, bool bytes)
        {
            // Each batch owns s starts. A static scalar bound is <=s; a verified
            // byte bound is <=4s. Round byte lookahead upward so UTF-8 boundaries
            // cannot truncate a match. At most s+1 endpoint records survive,
            // windows overlap a constant number of times, and anchors stay absolute.
            const auto advance = [&](std::size_t from, std::size_t count)
            {
                for (std::size_t index = 0; index < count && from < text.size(); ++index)
                {
                    checkpoint(1);
                    from += unicode::decodeUtf8(text, from)->width;
                }
                return from;
            };
            std::size_t first = 0;
            for (;;)
            {
                const auto end = advance(first, program_->states.size());
                auto last = end;
                if (bytes)
                {
                    const auto limit = end + std::min(maximum, text.size() - end);
                    while (last < limit)
                    {
                        checkpoint(1);
                        last += unicode::decodeUtf8(text, last)->width;
                    }
                }
                else
                {
                    last = advance(end, maximum);
                }
                consume(search.scan(text, first, last, end, checkpoint));
                if (end == text.size())
                {
                    break;
                }
                // A selected match may extend past this batch's last start.
                // Starts before its resume position cannot be selected, so do
                // not reconstruct them in the next batch. Resume is already a
                // scalar boundary, including the progress after an empty match.
                first = std::max(end, position);
            }
        };
        if (program_->maximumMatchScalars != regex_detail::kAbsent)
        {
            windows(program_->maximumMatchScalars, false);
        }
        else
        {
            const auto scalarBytes = std::size_t{4};
            const auto stateCount = program_->states.size();
            const auto limit = stateCount > std::numeric_limits<std::size_t>::max() / scalarBytes
                                   ? std::numeric_limits<std::size_t>::max()
                                   : stateCount * scalarBytes;
            const auto reconstruct = [&]()
            {
                // Both callers precede any output consumption. The old table
                // already fits O(s) for small input; larger input gets one
                // O(n*s)/O(s) pass with fixed suffixes and a state-bounded
                // verified record codec first.
                std::optional<regex_detail::ReplacementSearch::ReplacementLength> knownLength;
                if (text.size() > limit &&
                    replacement.size() <= regex_detail::ReplacementSearch::SmallResult::kCapacity)
                {
                    const auto rich = stateCount <= 64 && !search.hasPeriodicProbeRecords(checkpoint)
                                          ? search.richResult<true>(text, replacement, output, checkpoint, &knownLength)
                                          : search.richResult(text, replacement, output, checkpoint);
                    if (rich)
                    {
                        position = text.size();
                        return;
                    }
                }
                if (text.size() > limit &&
                    search.boundedStateResult(text, replacement, output, checkpoint, knownLength))
                {
                    position = text.size();
                    return;
                }
                if (text.size() > limit)
                {
                    regex_detail::ForwardSearch forward(*program_, memory);
                    const auto remaining = forward.scanBounded(
                        text,
                        [&](const RegexMatch& match)
                        {
                            replace(match);
                            return position;
                        },
                        checkpoint);
                    if (!remaining)
                    {
                        return;
                    }
                }
                if (text.size() - position <= limit)
                {
                    // A short remaining suffix fits the state-sized endpoint buffer.
                    consume(search.scan(text, position, text.size(), text.size(), checkpoint));
                }
                else
                {
                    // The fixed-state route above handles S<=64. Stream only selected
                    // matches with one packed Boolean word per original state.
                    // Earlier admission frontiers have reached their final use.
                    searchStorage.reset();
                    regex_detail::replacement::scan(*program_, text, position, memory, checkpoint, replace);
                }
            };
            const auto probe = search.probe(text, limit, checkpoint);
            if (probe.aborted)
            {
                reconstruct();
            }
            else if (probe.adjacent && probe.chainCount != 0)
            {
                // Every recorded match is selected. Keep only the contiguous
                // interval and count; no input-sized endpoint table is needed.
                checkpoint(static_cast<std::uint64_t>(probe.chainFirst));
                output.append(text.substr(0, probe.chainFirst));
                if (!replacement.empty())
                {
                    for (std::size_t index = 0; index < probe.chainCount; ++index)
                    {
                        checkpoint(static_cast<std::uint64_t>(replacement.size()));
                        output.append(replacement);
                    }
                }
                checkpoint(static_cast<std::uint64_t>(text.size() - probe.chainEnd));
                output.append(text.substr(probe.chainEnd));
                if (probe.finalEmpty)
                {
                    checkpoint(static_cast<std::uint64_t>(replacement.size()));
                    output.append(replacement);
                }
                return output;
            }
            else if (probe.complete)
            {
                consume(search.matches());
            }
            else
            {
                const auto firstEnd = static_cast<std::size_t>(probe.earliest->start + probe.earliest->count);
                const auto resume = firstEnd + ((probe.earliest->count == 0 && firstEnd != text.size())
                                                    ? unicode::decodeUtf8(text, firstEnd)->width
                                                    : 0);
                if (resume >= search.matches().back().start)
                {
                    // The earliest match was not retained. Every omitted start
                    // is before the retained suffix and before resume, including
                    // scalar advance for an empty match. All later eligible
                    // matches are retained; no speculative output is needed.
                    replace(*probe.earliest);
                    consume(search.matches());
                }
                else if (probe.maximumBytes <= limit)
                {
                    windows(probe.maximumBytes, true);
                }
                else
                {
                    // A long match falls outside the bounded windows. Resume
                    // with bounded lookahead and streamed Boolean rows.
                    reconstruct();
                }
            }
        }
        checkpoint(static_cast<std::uint64_t>(text.size() - position));
        output.append(text.substr(position));
        return output;
    }

private:
    template <class Checkpoint>
    [[nodiscard]] std::optional<RegexMatch> findValidated(std::string_view text,
                                                          std::size_t from,
                                                          std::pmr::memory_resource* memory,
                                                          Checkpoint checkpoint) const
    {
        if (!program_)
        {
            return RegexMatch{static_cast<std::uint64_t>(from), 0};
        }
        return regex_detail::search(*program_, text, from, false, memory, checkpoint);
    }

    std::shared_ptr<const regex_detail::Program> program_;
};

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<Pattern, ParseError>
compilePattern(std::string_view text, std::pmr::memory_resource* memory, Checkpoint checkpoint = {})
{
    checkpoint(static_cast<std::uint64_t>(text.size()));
    if (!unicode::isValidUtf8(text))
    {
        return std::unexpected(ParseError::InvalidText);
    }
    auto program = std::allocate_shared<regex_detail::Program>(
        std::pmr::polymorphic_allocator<regex_detail::Program>(memory), memory);
    std::pmr::vector<regex_detail::Node> nodes(memory);
    const auto root = regex_detail::syntax(text, nodes, *program, checkpoint);
    if (!root)
    {
        return std::unexpected(ParseError::InvalidText);
    }
    regex_detail::compile(nodes, *root, *program, checkpoint);
    program->maximumMatchScalars = regex_detail::maximumMatchScalars(nodes, *root, checkpoint);
    // The prefix certificate also applies to finite patterns. Its forward
    // search needs no reverse reconstruction even when a length bound exists.
    program->acceptsEveryPrefix = nodes[*root].acceptsEveryPrefix;
    return Pattern(std::move(program));
}
}
