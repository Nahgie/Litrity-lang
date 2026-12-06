#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/BorrowVerificationMemory.h"
#include "Runtime/StoragePath.h"
#include "Runtime/VerificationAlgorithms.h"
#include "Runtime/VerificationBuffer.h"

#include <algorithm>
#include <bit>
#include <expected>
#include <limits>
#include <optional>
#include <cstdint>

namespace litrity::runtime
{
// This proof owns no executable pointers. Origins come from checked definitions,
// not from frontend borrow annotations. A locator grants no exclusion or alias
// promise: every terminal access is checked against all may-live lexical loans.
class LocalBorrowGraph
{
private:
    BorrowVerificationMemory memory_;
    std::uint64_t remainingWork_;
    std::uint64_t work_ = 0;

public:
    static constexpr std::uint32_t kNone = std::numeric_limits<std::uint32_t>::max();
    static constexpr std::uint64_t kUnknownRoot = std::numeric_limits<std::uint64_t>::max();
    static constexpr std::uint64_t kGlobalRoot = std::uint64_t{1} << 63;

    struct Node
    {
        SourceRange range;
        std::uint32_t parent = kNone;
        std::uint64_t root = kUnknownRoot;
        std::uint32_t capability = kNone;
        std::uint32_t generation = kNone;
        std::uint32_t firstOrigin = kNone;
        std::uint64_t parameterRoot = kUnknownRoot;
        std::uint64_t resolvedRoot = kUnknownRoot;
        StorageProjection first;
        StorageProjection second;
        std::uint8_t steps = 0;
        ReferenceRole role = ReferenceRole::Loan;
        bool readOnly = false;
        bool parameter = false;
        bool copy = false;
        bool cursor = false;
        bool defined = false;
        bool ambiguous = false;
        bool mayBeLocator = false;
        std::uint32_t children = 0;
        std::uint32_t reads = 0;
        std::uint32_t writes = 0;
        std::uint32_t calls = 0;
    };

    struct Access
    {
        std::uint64_t root = kUnknownRoot;
        std::uint32_t node = kNone;
        std::uint32_t firstStep = 0;
        std::uint32_t stepCount = 0;
        bool write = false;
    };

    struct Copy
    {
        SourceRange range;
        std::uint32_t source = kNone;
    };

    struct Origin
    {
        std::uint32_t parent = kNone;
        std::uint64_t root = kUnknownRoot;
        std::uint32_t next = kNone;
    };

    struct Instruction
    {
        SourceRange range;
        std::uint32_t definition = kNone;
        std::uint32_t retirement = kNone;
        std::uint32_t cursorAdvance = kNone;
        std::uint32_t firstAccess = 0;
        std::uint32_t accessCount = 0;
        std::uint32_t branch = kNone;
        bool endsFlow = false;
        bool copyDefinition = false;
    };

    struct Block
    {
        std::uint32_t first = 0;
        std::uint32_t count = 0;
        std::uint32_t fallthrough = kNone;
    };

    struct Cancelled
    {
    };

    using Result = std::expected<std::optional<SourceRange>, Cancelled>;

    LocalBorrowGraph(std::pmr::memory_resource* resource, std::uint64_t scratch, std::uint64_t work) noexcept
        : memory_(resource, scratch)
        , remainingWork_(work)
        , nodes(&memory_)
        , registers(&memory_)
        , constants(&memory_)
        , definitions(&memory_)
        , blocks(&memory_)
        , instructions(&memory_)
        , accesses(&memory_)
        , steps(&memory_)
        , copies(&memory_)
        , origins(&memory_)
        , leftPath_(&memory_)
        , rightPath_(&memory_)
        , generationMembers_(&memory_)
    {
    }

    VerificationBuffer<Node> nodes;
    VerificationBuffer<std::uint32_t> registers;
    VerificationBuffer<std::uint64_t> constants;
    VerificationBuffer<std::uint8_t> definitions;
    VerificationBuffer<Block> blocks;
    VerificationBuffer<Instruction> instructions;
    VerificationBuffer<Access> accesses;
    VerificationBuffer<StorageProjection> steps;
    VerificationBuffer<Copy> copies;
    VerificationBuffer<Origin> origins;
    std::uint32_t firstRegister = 0;
    std::uint32_t entry = 0;
    std::optional<SourceRange> malformed;

    [[nodiscard]] std::pmr::memory_resource* memory() noexcept
    {
        return &memory_;
    }

    [[nodiscard]] std::uint64_t workUnits() const noexcept
    {
        return work_;
    }

    void spend(std::uint64_t amount)
    {
        if (amount > remainingWork_)
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit,
                                   "local borrow verification work limit exceeded"};
        }
        remainingWork_ -= amount;
        work_ += amount;
    }

    [[nodiscard]] static std::uint32_t index(std::size_t value)
    {
        if (value >= kNone)
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit,
                                   "local borrow verification index limit exceeded"};
        }
        return static_cast<std::uint32_t>(value);
    }

    void reset(std::uint32_t first, std::uint32_t count)
    {
        spend(count);
        firstRegister = first;
        nodes.clear();
        registers.assign(count, kNone);
        constants.assign(count, std::numeric_limits<std::uint64_t>::max());
        definitions.assign(count, 0);
        blocks.clear();
        instructions.clear();
        accesses.clear();
        steps.clear();
        copies.clear();
        origins.clear();
        generationMembers_.clear();
        malformed.reset();
    }

    [[nodiscard]] std::uint32_t node(std::uint32_t reg) const noexcept
    {
        return contains(reg) ? registers[reg - firstRegister] : kNone;
    }

    [[nodiscard]] bool contains(std::uint32_t reg) const noexcept
    {
        return reg >= firstRegister && static_cast<std::uint64_t>(reg) - firstRegister < registers.size();
    }

    [[nodiscard]] std::uint64_t constant(std::uint32_t reg) const noexcept
    {
        return !contains(reg) || definitions[reg - firstRegister] != 1 ? std::numeric_limits<std::uint64_t>::max()
                                                                       : constants[reg - firstRegister];
    }

    void define(std::uint32_t target, Node value)
    {
        auto& prior = nodes[target];
        origins.push_back({value.parent, value.root, prior.firstOrigin});
        prior.firstOrigin = value.firstOrigin = index(origins.size() - 1);
        value.readOnly = prior.readOnly;
        value.cursor = prior.cursor;
        value.defined = true;
        value.mayBeLocator = value.role == ReferenceRole::Locator;
        if (!prior.defined)
        {
            prior = value;
            return;
        }
        prior.mayBeLocator |= value.mayBeLocator;
        // Repeated definitions with the same origin retain their proof. A
        // union of different origins is conservative, never an alias promise.
        if (prior.parent != value.parent || prior.root != value.root || prior.steps != value.steps ||
            prior.first.kind != value.first.kind || prior.first.index != value.first.index ||
            prior.second.kind != value.second.kind || prior.second.index != value.second.index ||
            prior.copy != value.copy || prior.role != value.role || prior.parameter)
        {
            prior.ambiguous = true;
            prior.parent = kNone;
            prior.root = kUnknownRoot;
            prior.steps = 0;
            prior.copy = false;
            // A mixed-role register cannot erase any lexical exclusion.
            prior.role = ReferenceRole::Loan;
        }
    }

    void access(std::uint32_t reg, bool write, bool call = false)
    {
        if (!contains(reg))
        {
            return;
        }
        const auto id = node(reg);
        accesses.push_back({.root = reg, .node = id, .write = write});
        if (id != kNone)
        {
            auto& value = nodes[id];
            if (call)
            {
                ++value.calls;
            }
            else if (write)
            {
                ++value.writes;
            }
            else
            {
                ++value.reads;
            }
        }
    }

    void projectLast(StorageProjection step)
    {
        auto& access = accesses.back();
        if (access.stepCount == 0)
        {
            access.firstStep = index(steps.size());
        }
        steps.push_back(step);
        ++access.stepCount;
    }

    template <class Cancellation> [[nodiscard]] Result verify(Cancellation& cancellation)
    {
        if (cancellation.requested())
        {
            return std::unexpected(Cancelled{});
        }
        if (malformed)
        {
            return malformed;
        }
        VerificationBuffer<std::uint8_t> colors(nodes.size(), 0, memory());
        VerificationBuffer<std::uint32_t> ancestry(memory());
        for (std::uint32_t id = 0; id < nodes.size(); ++id)
        {
            if (cancellation.poll())
            {
                return std::unexpected(Cancelled{});
            }
            ancestry.clear();
            auto ancestor = id;
            while (ancestor != kNone && colors[ancestor] == 0)
            {
                if (cancellation.poll())
                {
                    return std::unexpected(Cancelled{});
                }
                spend(1);
                colors[ancestor] = 1;
                ancestry.push_back(ancestor);
                ancestor = nodes[ancestor].parent;
            }
            if (ancestor != kNone && colors[ancestor] == 1)
            {
                return nodes[id].range;
            }
            for (auto index = ancestry.size(); index != 0; --index)
            {
                if (cancellation.poll())
                {
                    return std::unexpected(Cancelled{});
                }
                spend(1);
                const auto current = ancestry[index - 1];
                auto& value = nodes[current];
                value.capability = value.copy && value.parent != kNone ? nodes[value.parent].capability : current;
                value.generation = value.cursor            ? current
                                   : value.parent != kNone ? nodes[value.parent].generation
                                                           : kNone;
                value.resolvedRoot = value.parent != kNone ? nodes[value.parent].resolvedRoot : value.root;
                colors[current] = value.resolvedRoot == kUnknownRoot ? 4 : 3;
                if (value.parent != kNone)
                {
                    ++nodes[value.parent].children;
                }
            }
        }
        // Original edges include every repeated definition. Propagate a root
        // lattice over reverse edges once, including anchored copy cycles.
        // This recovers identity only, never a path or access authorization.
        if (!recoverRoots(colors, ancestry, cancellation))
        {
            return std::unexpected(Cancelled{});
        }
        // Resolve copies after every definition is known. Only ordinary Loans
        // may be forwarded into named/call capabilities; a Locator cannot escape.
        for (const auto& copy : copies.subspan(0, copies.size()))
        {
            if (cancellation.poll())
            {
                return std::unexpected(Cancelled{});
            }
            spend(1);
            if (copy.source != kNone && nodes[copy.source].mayBeLocator)
            {
                return copy.range;
            }
        }
        bool hasLoan = false;
        std::size_t generationMemberCount = 0;
        for (std::uint32_t id = 0; id < nodes.size(); ++id)
        {
            if (cancellation.poll())
            {
                return std::unexpected(Cancelled{});
            }
            auto& value = nodes[id];
            spend(1);
            generationMemberCount += !value.cursor && value.generation != kNone;
            hasLoan |= value.defined && value.role == ReferenceRole::Loan && !value.cursor;
            if (value.copy && nodes[canonical(id)].role == ReferenceRole::Locator)
            {
                return value.range;
            }
            if (value.mayBeLocator &&
                (value.reads > 1 || value.writes > 1 || value.calls > 1 ||
                 (value.calls != 0 && (value.reads != 0 || value.writes != 0)) ||
                 (value.children != 0 && (value.reads != 0 || value.writes != 0 || value.calls != 0))))
            {
                return value.range;
            }
        }
        if (!hasLoan || blocks.empty())
        {
            return {};
        }
        generationMembers_.clear();
        scanGenerations_ = false;
        if (generationMemberCount != 0)
        {
            // A tiny scan costs less than allocating and sorting an index. For
            // a slightly larger graph, use it only when there is one advance.
            // Both the selection scan and every retirement remain bounded.
            scanGenerations_ = nodes.size() <= 8;
            if (!scanGenerations_ && nodes.size() <= 32 && instructions.size() <= 8)
            {
                std::uint32_t advances = 0;
                for (const auto& instruction : instructions.subspan(0, instructions.size()))
                {
                    if (cancellation.poll())
                    {
                        return std::unexpected(Cancelled{});
                    }
                    spend(1);
                    advances += instruction.cursorAdvance != kNone;
                }
                scanGenerations_ = advances <= 1;
            }
            if (!scanGenerations_)
            {
                generationMembers_.reserve(generationMemberCount);
                for (std::uint32_t id = 0; id < nodes.size(); ++id)
                {
                    if (cancellation.poll())
                    {
                        return std::unexpected(Cancelled{});
                    }
                    spend(1);
                    if (!nodes[id].cursor && nodes[id].generation != kNone)
                    {
                        generationMembers_.push_back({nodes[id].generation, id});
                    }
                }
                if (!sortVerificationValues(
                        std::span{generationMembers_},
                        [&](const auto& left, const auto& right)
                        {
                            spend(1);
                            return left.generation != right.generation ? left.generation < right.generation
                                                                       : left.node < right.node;
                        },
                        cancellation))
                {
                    return std::unexpected(Cancelled{});
                }
            }
        }
        const auto words = (nodes.size() + 63) / 64;
        if (blocks.size() > std::numeric_limits<std::size_t>::max() / words)
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit,
                                   "local borrow verification state size overflows"};
        }
        VerificationBuffer<std::uint64_t> incoming(blocks.size() * words, 0, memory());
        VerificationBuffer<std::uint64_t> state(words, 0, memory());
        VerificationBuffer<std::uint32_t> pending(memory());
        VerificationBuffer<std::uint8_t> queued(blocks.size(), 0, memory());
        VerificationBuffer<std::uint8_t> reached(blocks.size(), 0, memory());
        for (std::uint32_t id = 0; id < nodes.size(); ++id)
        {
            spend(1);
            if (nodes[id].parameter)
            {
                set(incoming.subspan(entry * words, words), id, true);
            }
        }
        pending.push_back(entry);
        queued[entry] = reached[entry] = 1;
        // Monotone forward may-liveness. Each queued block transfers compact
        // loan bits; no instruction-by-register table or recursive CFG walk.
        for (std::size_t next = 0; next < pending.size(); ++next)
        {
            if (cancellation.poll())
            {
                return std::unexpected(Cancelled{});
            }
            const auto block = pending[next];
            queued[block] = 0;
            spend(words);
            std::copy_n(incoming.data() + block * words, words, state.data());
            const auto merge = [&](std::uint32_t target)
            {
                if (target == kNone)
                {
                    return;
                }
                bool changed = !reached[target];
                reached[target] = 1;
                spend(words);
                for (std::size_t word = 0; word < words; ++word)
                {
                    auto& destination = incoming[target * words + word];
                    const auto prior = destination;
                    destination |= state[word];
                    changed |= prior != destination;
                }
                if (changed && !queued[target])
                {
                    queued[target] = 1;
                    pending.push_back(target);
                }
            };
            for (const auto& instruction : blockInstructions(block))
            {
                if (cancellation.poll())
                {
                    return std::unexpected(Cancelled{});
                }
                spend(1);
                if (!retireGeneration(instruction, state.subspan(0, words), cancellation))
                {
                    return std::unexpected(Cancelled{});
                }
                transfer(instruction, state.subspan(0, words));
                merge(instruction.branch);
            }
            merge(blocks[block].fallthrough);
        }
        for (std::uint32_t block = 0; block < blocks.size(); ++block)
        {
            if (cancellation.poll())
            {
                return std::unexpected(Cancelled{});
            }
            if (!reached[block])
            {
                continue;
            }
            spend(words);
            std::copy_n(incoming.data() + block * words, words, state.data());
            for (const auto& instruction : blockInstructions(block))
            {
                if (cancellation.poll())
                {
                    return std::unexpected(Cancelled{});
                }
                spend(1);
                if (!retireGeneration(instruction, state.subspan(0, words), cancellation))
                {
                    return std::unexpected(Cancelled{});
                }
                for (const auto& access : accesses.subspan(instruction.firstAccess, instruction.accessCount))
                {
                    const bool conflict = conflicts(access, state.subspan(0, words), cancellation);
                    if (cancellation.requested())
                    {
                        return std::unexpected(Cancelled{});
                    }
                    if (conflict)
                    {
                        return instruction.range;
                    }
                }
                if (instruction.definition != kNone)
                {
                    const auto id = instruction.definition;
                    const auto& value = nodes[id];
                    if (value.role == ReferenceRole::Loan && !value.cursor && !instruction.copyDefinition)
                    {
                        const bool conflict =
                            test(state.subspan(0, words), id) ||
                            conflicts({.node = id, .write = !value.readOnly}, state.subspan(0, words), cancellation);
                        if (cancellation.requested())
                        {
                            return std::unexpected(Cancelled{});
                        }
                        if (conflict)
                        {
                            return instruction.range;
                        }
                    }
                }
                transfer(instruction, state.subspan(0, words));
            }
        }
        if (cancellation.requested())
        {
            return std::unexpected(Cancelled{});
        }
        return {};
    }

private:
    struct GenerationMember
    {
        std::uint32_t generation;
        std::uint32_t node;
    };

    VerificationBuffer<StorageProjection> leftPath_;
    VerificationBuffer<StorageProjection> rightPath_;
    VerificationBuffer<GenerationMember> generationMembers_;
    bool scanGenerations_ = false;

    template <class Cancellation>
    [[nodiscard]] bool recoverRoots(VerificationBuffer<std::uint8_t>& state,
                                    VerificationBuffer<std::uint32_t>& pending,
                                    Cancellation& cancellation)
    {
        // Bottom means no reachable root yet, then a single root, then conflict.
        // Previously resolved forest roots are immutable terminals, as before.
        constexpr std::uint8_t kBottom = 4;
        constexpr std::uint8_t kSingle = 1;
        constexpr std::uint8_t kConflict = 2;
        constexpr std::uint8_t kTerminal = 3;

        VerificationBuffer<std::uint32_t> heads(memory());
        VerificationBuffer<std::uint32_t> dependents(memory());
        pending.clear();
        bool propagating = false;
        bool seeded = false;
        const auto seed = [&](std::uint32_t id, std::uint64_t root)
        {
            if (state[id] == kConflict)
            {
                return;
            }
            if (root == kUnknownRoot || (state[id] == kSingle && nodes[id].resolvedRoot != root))
            {
                seeded = true;
                state[id] = kConflict;
                nodes[id].resolvedRoot = kUnknownRoot;
                if (propagating)
                {
                    pending.push_back(id);
                }
            }
            else if (state[id] == kBottom)
            {
                seeded = true;
                state[id] = kSingle;
                nodes[id].resolvedRoot = root;
                if (propagating)
                {
                    pending.push_back(id);
                }
            }
        };
        for (std::uint32_t id = 0; id < nodes.size(); ++id)
        {
            if (cancellation.poll())
            {
                return false;
            }
            spend(1);
            if (state[id] == kTerminal)
            {
                continue;
            }
            const auto& value = nodes[id];
            if (value.parameter)
            {
                seed(id, value.parameterRoot);
            }
            if (value.firstOrigin == kNone && !value.parameter)
            {
                seed(id, value.root);
            }
            for (auto edge = value.firstOrigin; edge != kNone; edge = origins[edge].next)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                spend(1);
                const auto parent = origins[edge].parent;
                if (parent == kNone)
                {
                    seed(id, origins[edge].root);
                }
                else if (state[parent] == kTerminal)
                {
                    seed(id, nodes[parent].resolvedRoot);
                }
            }
        }
        if (!seeded)
        {
            return !cancellation.requested();
        }
        // Direct seeds often already form a fixed point (including unanchored
        // cycles). Do not allocate a reverse index unless an edge can add a root.
        bool needsPropagation = false;
        for (std::uint32_t id = 0; id < nodes.size() && !needsPropagation; ++id)
        {
            if (cancellation.poll())
            {
                return false;
            }
            spend(1);
            if (state[id] == kTerminal || state[id] == kConflict)
            {
                continue;
            }
            for (auto edge = nodes[id].firstOrigin; edge != kNone; edge = origins[edge].next)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                spend(1);
                const auto parent = origins[edge].parent;
                if (parent != kNone && state[parent] != kBottom &&
                    (state[id] == kBottom || nodes[parent].resolvedRoot != nodes[id].resolvedRoot))
                {
                    needsPropagation = true;
                    break;
                }
            }
        }
        if (!needsPropagation)
        {
            return !cancellation.requested();
        }
        if (nodes.size() <= 8 && origins.size() <= 32)
        {
            // Retain the original origin traversal for bounded tiny graphs.
            // Only immutable forest roots or a proved conflict are terminals;
            // a provisional single seed is not a complete root proof.
            for (std::uint32_t id = 0; id < nodes.size(); ++id)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                spend(1);
                if (state[id] == kTerminal || state[id] == kConflict)
                {
                    continue;
                }
                std::uint64_t pendingBits = std::uint64_t{1} << id;
                std::uint64_t visited = 0;
                auto root = kUnknownRoot;
                bool unknown = false;
                const auto include = [&](std::uint64_t value)
                {
                    if (value == kUnknownRoot || (root != kUnknownRoot && root != value))
                    {
                        unknown = true;
                    }
                    else
                    {
                        root = value;
                    }
                };
                while (pendingBits != 0 && !unknown)
                {
                    if (cancellation.poll())
                    {
                        return false;
                    }
                    spend(1);
                    const auto current = static_cast<std::uint32_t>(std::countr_zero(pendingBits));
                    pendingBits &= pendingBits - 1;
                    visited |= std::uint64_t{1} << current;
                    const auto& value = nodes[current];
                    if (state[current] == kTerminal || state[current] == kConflict)
                    {
                        include(value.resolvedRoot);
                        continue;
                    }
                    if (value.parameter)
                    {
                        include(value.parameterRoot);
                    }
                    if (value.firstOrigin == kNone && !value.parameter)
                    {
                        include(value.root);
                    }
                    for (auto edge = value.firstOrigin; edge != kNone; edge = origins[edge].next)
                    {
                        if (cancellation.poll())
                        {
                            return false;
                        }
                        spend(1);
                        if (origins[edge].parent == kNone)
                        {
                            include(origins[edge].root);
                        }
                        else
                        {
                            pendingBits |= (std::uint64_t{1} << origins[edge].parent) & ~visited;
                        }
                    }
                }
                nodes[id].resolvedRoot = unknown ? kUnknownRoot : root;
            }
            return !cancellation.requested();
        }
        propagating = true;
        spend(nodes.size() + 1);
        heads.assign(nodes.size() + 1, 0);
        for (std::uint32_t id = 0; id < nodes.size(); ++id)
        {
            if (cancellation.poll())
            {
                return false;
            }
            spend(1);
            if (state[id] == kTerminal)
            {
                continue;
            }
            if (state[id] != kBottom)
            {
                pending.push_back(id);
            }
            for (auto edge = nodes[id].firstOrigin; edge != kNone; edge = origins[edge].next)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                spend(1);
                const auto parent = origins[edge].parent;
                if (parent != kNone && state[parent] != kTerminal)
                {
                    ++heads[parent + 1];
                }
            }
        }
        {
            // Exact CSR storage: count once, allocate once, then fill backwards.
            // After filling, heads[parent + 1] is that parent's first dependent.
            for (std::size_t id = 1; id < heads.size(); ++id)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                spend(1);
                heads[id] += heads[id - 1];
            }
            spend(heads.back());
            dependents.resize(heads.back());
            for (std::uint32_t id = 0; id < nodes.size(); ++id)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                spend(1);
                if (state[id] == kTerminal)
                {
                    continue;
                }
                for (auto edge = nodes[id].firstOrigin; edge != kNone; edge = origins[edge].next)
                {
                    if (cancellation.poll())
                    {
                        return false;
                    }
                    spend(1);
                    const auto parent = origins[edge].parent;
                    if (parent != kNone && state[parent] != kTerminal)
                    {
                        dependents[--heads[parent + 1]] = id;
                    }
                }
            }
        }
        for (std::size_t next = 0; next < pending.size() && !heads.empty(); ++next)
        {
            if (cancellation.poll())
            {
                return false;
            }
            const auto source = pending[next];
            const auto end =
                static_cast<std::size_t>(source) + 2 < heads.size() ? heads[source + 2] : dependents.size();
            for (auto edge = heads[source + 1]; edge < end; ++edge)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                spend(1);
                seed(dependents[edge], nodes[source].resolvedRoot);
            }
        }
        return !cancellation.requested();
    }

    [[nodiscard]] std::span<const Instruction> blockInstructions(std::uint32_t block) const noexcept
    {
        return instructions.subspan(blocks[block].first, blocks[block].count);
    }

    static void set(std::span<std::uint64_t> state, std::uint32_t id, bool live) noexcept
    {
        const std::uint64_t mask = std::uint64_t{1} << (id % 64);
        if (live)
        {
            state[id / 64] |= mask;
        }
        else
        {
            state[id / 64] &= ~mask;
        }
    }

    [[nodiscard]] static bool test(std::span<const std::uint64_t> state, std::uint32_t id) noexcept
    {
        return (state[id / 64] & (std::uint64_t{1} << (id % 64))) != 0;
    }

    template <class Cancellation>
    [[nodiscard]] bool
    retireGeneration(const Instruction& instruction, std::span<std::uint64_t> state, Cancellation& cancellation)
    {
        if (instruction.cursorAdvance == kNone)
        {
            return true;
        }
        if (scanGenerations_)
        {
            spend(nodes.size());
            for (std::uint32_t id = 0; id < nodes.size(); ++id)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                if (!nodes[id].cursor && nodes[id].generation == instruction.cursorAdvance)
                {
                    set(state, id, false);
                }
            }
            return true;
        }
        if (generationMembers_.empty())
        {
            return true;
        }
        // Cursor verification independently rejects use of prior-generation
        // elements. Advancing or ending the cursor ends those element loans.
        auto member = std::lower_bound(generationMembers_.begin(),
                                       generationMembers_.end(),
                                       instruction.cursorAdvance,
                                       [&](const GenerationMember& value, std::uint32_t generation)
                                       {
                                           spend(1);
                                           return value.generation < generation;
                                       });
        while (member != generationMembers_.end() && member->generation == instruction.cursorAdvance)
        {
            if (cancellation.poll())
            {
                return false;
            }
            spend(1);
            set(state, member->node, false);
            ++member;
        }
        return true;
    }

    void transfer(const Instruction& instruction, std::span<std::uint64_t> state)
    {
        if (instruction.retirement != kNone)
        {
            set(state, instruction.retirement, false);
        }
        if (instruction.definition != kNone)
        {
            const auto& value = nodes[instruction.definition];
            set(state, instruction.definition, value.role == ReferenceRole::Loan && !value.cursor);
        }
    }

    [[nodiscard]] std::uint32_t canonical(std::uint32_t id) const noexcept
    {
        return nodes[id].capability;
    }

    template <class Cancellation>
    [[nodiscard]] bool authorized(std::uint32_t access, std::uint32_t loan, Cancellation& cancellation)
    {
        loan = canonical(loan);
        while (access != kNone)
        {
            if (cancellation.poll())
            {
                return false;
            }
            spend(1);
            if (canonical(access) == loan)
            {
                return true;
            }
            if (nodes[access].ambiguous)
            {
                return false;
            }
            access = nodes[access].parent;
        }
        return false;
    }

    template <class Cancellation>
    [[nodiscard]] std::uint64_t
    path(const Access& access, VerificationBuffer<StorageProjection>& result, Cancellation& cancellation)
    {
        result.clear();
        auto root = access.root;
        auto id = access.node;
        while (id != kNone)
        {
            if (cancellation.poll())
            {
                return kUnknownRoot;
            }
            spend(1);
            const auto& value = nodes[id];
            if (value.ambiguous)
            {
                // Root recovery cannot recover a discarded projection prefix.
                // A suffix alone is never a whole-root disjointness proof.
                result.clear();
                return kUnknownRoot;
            }
            if (value.steps == 2)
            {
                result.push_back(value.second);
            }
            if (value.steps != 0)
            {
                result.push_back(value.first);
            }
            root = value.root;
            id = value.parent;
        }
        std::reverse(result.begin(), result.end());
        spend(result.size() + access.stepCount);
        for (const auto step : steps.subspan(access.firstStep, access.stepCount))
        {
            result.push_back(step);
        }
        return root;
    }

    template <class Cancellation>
    [[nodiscard]] bool conflicts(const Access& access, std::span<const std::uint64_t> state, Cancellation& cancellation)
    {
        const auto root = access.node == kNone ? access.root : nodes[access.node].resolvedRoot;
        bool havePath = false;
        auto pathRoot = kUnknownRoot;
        spend(state.size());
        for (std::size_t word = 0; word < state.size(); ++word)
        {
            auto live = state[word];
            while (live != 0)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                spend(1);
                const auto id = index(word * 64 + static_cast<std::size_t>(std::countr_zero(live)));
                live &= live - 1;
                const auto other = nodes[id].resolvedRoot;
                if ((root != kUnknownRoot && other != kUnknownRoot && root != other) ||
                    (!access.write && nodes[id].readOnly) || authorized(access.node, id, cancellation))
                {
                    continue;
                }
                if (!havePath)
                {
                    pathRoot = path(access, leftPath_, cancellation);
                    havePath = true;
                }
                const auto otherPathRoot = path({.node = id}, rightPath_, cancellation);
                spend(std::min(leftPath_.size(), rightPath_.size()));
                if (root == kUnknownRoot || other == kUnknownRoot || pathRoot == kUnknownRoot ||
                    otherPathRoot == kUnknownRoot ||
                    !storagePathsDisjoint(
                        leftPath_.subspan(0, leftPath_.size()), rightPath_.subspan(0, rightPath_.size()), cancellation))
                {
                    return true;
                }
            }
        }
        return false;
    }
};
}
