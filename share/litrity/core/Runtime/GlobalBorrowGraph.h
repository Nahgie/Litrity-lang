#pragma once

#include "Runtime/PhysicalSize.h"
#include "Compiler/SourceManager.h"
#include "Runtime/BorrowVerificationMemory.h"
#include "Runtime/StoragePath.h"
#include "Runtime/ContainerOperation.h"
#include "Runtime/VerificationAlgorithms.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <expected>
#include <memory_resource>
#include <optional>
#include <span>
#include "Runtime/VerificationBuffer.h"
#include <cstddef>
#include <limits>

namespace litrity::runtime
{
inline constexpr std::uint32_t kNoBorrowNode = std::numeric_limits<std::uint32_t>::max();
inline constexpr std::uint8_t kGlobalRead = 1;
inline constexpr std::uint8_t kGlobalWrite = 2;
enum class GlobalBorrowPathStep : std::uint8_t
{
    Unknown,
    Root,
    Copy,
    Field,
    Element,
    Matrix
};

struct GlobalBorrowInstruction
{
    SourceRange range;
    std::uint32_t definition = kNoBorrowNode;
    std::uint32_t origin = kNoBorrowNode;
    std::uint32_t root = kNoBorrowNode;
    std::uint32_t global = kNoBorrowNode;
    std::uint32_t callee = kNoBorrowNode;
    std::uint32_t branch = kNoBorrowNode;
    std::uint32_t firstUse = 0;
    std::uint32_t useCount = 0;
    std::uint8_t access = 0;
    bool endsFlow = false;
    bool endsValueLifetime = false;
    GlobalBorrowPathStep pathStep = GlobalBorrowPathStep::Unknown;
    std::uint64_t pathIndex = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t pathSecondIndex = std::numeric_limits<std::uint64_t>::max();
    bool lexicalLoan = false;
    bool narrowsToUse = false;
};

struct GlobalBorrowBlock
{
    std::uint32_t firstInstruction = 0;
    std::uint32_t instructionCount = 0;
    std::uint32_t fallthrough = kNoBorrowNode;
};

struct GlobalBorrowFunction
{
    std::uint32_t firstBlock = 0;
    std::uint32_t blockCount = 0;
    std::uint32_t firstReference = 0;
    std::uint32_t referenceCount = 0;
    std::uint32_t entryBlock = kNoBorrowNode;
};

// Builders supply independently checked operands and function-local CFG edges.
// Only reference/unique-value uses and definitions, calls, global access and flow are retained.
class GlobalBorrowGraph
{
private:
    struct Edge
    {
        std::uint32_t source;
        std::uint32_t target;
    };

    struct GlobalFact
    {
        std::uint32_t global;
        std::uint32_t owner;
        std::uint32_t definition = kNoBorrowNode;
        std::uint8_t access = 0;
    };

    BorrowVerificationMemory memory_;
    std::uint64_t remainingWork_;
    std::uint64_t work_ = 0;

public:
    struct Cancelled
    {
    };

    using Result = std::expected<std::optional<SourceRange>, Cancelled>;

    GlobalBorrowGraph(std::pmr::memory_resource* memory, std::uint64_t scratch, std::uint64_t work) noexcept
        : memory_(memory, scratch)
        , remainingWork_(work)
        , functions(&memory_)
        , blocks(&memory_)
        , instructions(&memory_)
        , uses(&memory_)
        , readOnly(&memory_)
        , parameters(&memory_)
        , lexicalCache_(&memory_)
        , lexicalIncoming_(&memory_)
        , lexicalReachable_(&memory_)
        , paths_(&memory_)
        , leftPath_(&memory_)
        , rightPath_(&memory_)
    {
    }

    VerificationBuffer<GlobalBorrowFunction> functions;
    VerificationBuffer<GlobalBorrowBlock> blocks;
    VerificationBuffer<GlobalBorrowInstruction> instructions;
    VerificationBuffer<std::uint32_t> uses;
    VerificationBuffer<std::uint8_t> readOnly;
    VerificationBuffer<std::uint32_t> parameters;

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
                                   "global borrow verification work limit exceeded"};
        }
        remainingWork_ -= amount;
        work_ += amount;
    }

    [[nodiscard]] static std::uint32_t index(std::size_t value)
    {
        if (value >= kNoBorrowNode)
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit,
                                   "global borrow verification index limit exceeded"};
        }
        return static_cast<std::uint32_t>(value);
    }

    [[nodiscard]] std::optional<SourceRange> verify()
    {
        UncancelledVerification cancellation;
        return *verify(cancellation);
    }

    template <class Cancellation> [[nodiscard]] Result verify(Cancellation& cancellation)
    {
        // Cancellation controls latch a successful poll for the entire call.
        // Discard this proof's scratch after cancellation; no partial result is valid.
        if (cancellation.requested() || !preparePaths(cancellation))
        {
            return std::unexpected(Cancelled{});
        }
        VerificationBuffer<Edge> calls(memory()), origins(memory());
        VerificationBuffer<GlobalFact> facts(memory());
        VerificationBuffer<std::uint32_t> globals(memory());
        for (std::uint32_t owner = 0; owner < functions.size(); ++owner)
        {
            if (cancellation.poll())
            {
                return std::unexpected(Cancelled{});
            }
            const auto& function = functions[owner];
            for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
            {
                if (cancellation.poll())
                {
                    return std::unexpected(Cancelled{});
                }
                for (const auto& instruction : blockInstructions(block))
                {
                    if (cancellation.poll())
                    {
                        return std::unexpected(Cancelled{});
                    }
                    spend(1);
                    if (instruction.callee != kNoBorrowNode)
                    {
                        calls.push_back({instruction.callee, owner});
                    }
                    if (instruction.origin != kNoBorrowNode)
                    {
                        origins.push_back({instruction.origin, instruction.definition});
                    }
                    if (instruction.root != kNoBorrowNode)
                    {
                        globals.push_back(instruction.root);
                    }
                }
            }
        }
        const auto sortEdges = [&](auto& edges)
        {
            if (!sortVerificationValues(
                    std::span{edges},
                    [&](const Edge& left, const Edge& right)
                    {
                        spend(1);
                        return left.source != right.source ? left.source < right.source : left.target < right.target;
                    },
                    cancellation))
            {
                return false;
            }
            spend(edges.size());
            edges.erase(std::unique(edges.begin(),
                                    edges.end(),
                                    [](const Edge& left, const Edge& right)
                                    {
                                        return left.source == right.source && left.target == right.target;
                                    }),
                        edges.end());
            return !cancellation.requested();
        };
        if (!sortEdges(calls) || !sortEdges(origins))
        {
            return std::unexpected(Cancelled{});
        }
        if (!sortVerificationValues(
                std::span{globals},
                [&](auto left, auto right)
                {
                    spend(1);
                    return left < right;
                },
                cancellation))
        {
            return std::unexpected(Cancelled{});
        }
        spend(globals.size());
        globals.erase(std::unique(globals.begin(), globals.end()), globals.end());
        if (cancellation.requested())
        {
            return std::unexpected(Cancelled{});
        }
        const auto offsets = [&](const auto& edges, std::size_t count, auto& result)
        {
            spend(count + edges.size());
            result.assign(count + 1, 0);
            for (std::size_t begin = 0; begin < edges.size();)
            {
                const auto end = begin + std::min<std::size_t>(edges.size() - begin, std::size_t{1024});
                for (auto at = begin; at < end; ++at)
                {
                    ++result[edges[at].source + 1];
                }
                if (cancellation.pollBatch(static_cast<std::uint32_t>(end - begin)))
                {
                    return false;
                }
                begin = end;
            }
            for (std::size_t begin = 1; begin < result.size();)
            {
                const auto end = begin + std::min<std::size_t>(result.size() - begin, std::size_t{1024});
                for (auto at = begin; at < end; ++at)
                {
                    result[at] += result[at - 1];
                }
                if (cancellation.pollBatch(static_cast<std::uint32_t>(end - begin)))
                {
                    return false;
                }
                begin = end;
            }
            return !cancellation.requested();
        };
        VerificationBuffer<std::uint32_t> callers(memory()), descendants(memory());
        if (!offsets(calls, functions.size(), callers) || !offsets(origins, readOnly.size(), descendants))
        {
            return std::unexpected(Cancelled{});
        }
        if (globals.size() > kMaximumDirectGlobals)
        {
            for (std::uint32_t owner = 0; owner < functions.size(); ++owner)
            {
                const auto& function = functions[owner];
                for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
                {
                    for (const auto& instruction : blockInstructions(block))
                    {
                        if (cancellation.poll())
                        {
                            return std::unexpected(Cancelled{});
                        }
                        spend(1);
                        if (instruction.global != kNoBorrowNode)
                        {
                            facts.push_back(
                                {instruction.global,
                                 owner,
                                 instruction.root == instruction.global ? instruction.definition : kNoBorrowNode,
                                 instruction.access});
                        }
                        if (instruction.root != kNoBorrowNode && instruction.root != instruction.global)
                        {
                            facts.push_back({instruction.root, owner, instruction.definition, 0});
                        }
                    }
                }
            }
            if (!sortVerificationValues(
                    std::span{facts},
                    [&](const GlobalFact& left, const GlobalFact& right)
                    {
                        spend(1);
                        return left.global < right.global;
                    },
                    cancellation))
            {
                return std::unexpected(Cancelled{});
            }
        }
        if (!prepareLexicalCache(globals.size(), cancellation))
        {
            return std::unexpected(Cancelled{});
        }
        VerificationBuffer<std::uint8_t> effects(functions.size(), 0, memory()), rooted(readOnly.size(), 0, memory());
        VerificationBuffer<std::uint32_t> pending(memory());
        pending.reserve(std::max<std::size_t>(functions.size() * 2, readOnly.size()));
        for (const auto global : globals)
        {
            if (cancellation.poll())
            {
                return std::unexpected(Cancelled{});
            }
            spend(effects.size() + rooted.size());
            std::fill(effects.begin(), effects.end(), std::uint8_t{0});
            std::fill(rooted.begin(), rooted.end(), std::uint8_t{0});
            pending.clear();
            if (globals.size() <= kMaximumDirectGlobals)
            {
                for (std::uint32_t owner = 0; owner < functions.size(); ++owner)
                {
                    if (cancellation.poll())
                    {
                        return std::unexpected(Cancelled{});
                    }
                    const auto& function = functions[owner];
                    for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
                    {
                        if (cancellation.poll())
                        {
                            return std::unexpected(Cancelled{});
                        }
                        for (const auto& instruction : blockInstructions(block))
                        {
                            if (cancellation.poll())
                            {
                                return std::unexpected(Cancelled{});
                            }
                            spend(1);
                            if (instruction.global == global)
                            {
                                effects[owner] |= instruction.access;
                            }
                            if (instruction.root == global)
                            {
                                rooted[instruction.definition] = 1;
                            }
                        }
                    }
                    if (effects[owner])
                    {
                        pending.push_back(owner);
                    }
                }
            }
            else
            {
                auto fact = std::lower_bound(facts.begin(),
                                             facts.end(),
                                             global,
                                             [&](const GlobalFact& value, std::uint32_t id)
                                             {
                                                 spend(1);
                                                 return value.global < id;
                                             });
                for (; fact != facts.end() && fact->global == global; ++fact)
                {
                    if (cancellation.poll())
                    {
                        return std::unexpected(Cancelled{});
                    }
                    spend(1);
                    if (fact->access != 0)
                    {
                        if (effects[fact->owner] == 0)
                        {
                            pending.push_back(fact->owner);
                        }
                        effects[fact->owner] |= fact->access;
                    }
                    if (fact->definition != kNoBorrowNode)
                    {
                        rooted[fact->definition] = 1;
                    }
                }
            }
            for (std::size_t next = 0; next < pending.size(); ++next)
            {
                if (cancellation.poll())
                {
                    return std::unexpected(Cancelled{});
                }
                const auto callee = pending[next];
                spend(1ULL + callers[callee + 1] - callers[callee]);
                for (auto edge = callers[callee]; edge < callers[callee + 1]; ++edge)
                {
                    if (cancellation.poll())
                    {
                        return std::unexpected(Cancelled{});
                    }
                    const auto caller = calls[edge].target;
                    if ((effects[caller] & effects[callee]) == effects[callee])
                    {
                        continue;
                    }
                    effects[caller] |= effects[callee];
                    pending.push_back(caller);
                }
            }
            pending.clear();
            spend(rooted.size());
            for (std::uint32_t reference = 0; reference < rooted.size(); ++reference)
            {
                if (cancellation.poll())
                {
                    return std::unexpected(Cancelled{});
                }
                if (rooted[reference])
                {
                    pending.push_back(reference);
                }
            }
            for (std::size_t next = 0; next < pending.size(); ++next)
            {
                if (cancellation.poll())
                {
                    return std::unexpected(Cancelled{});
                }
                const auto reference = pending[next];
                spend(1ULL + descendants[reference + 1] - descendants[reference]);
                for (auto edge = descendants[reference]; edge < descendants[reference + 1]; ++edge)
                {
                    if (cancellation.poll())
                    {
                        return std::unexpected(Cancelled{});
                    }
                    const auto child = origins[edge].target;
                    if (rooted[child])
                    {
                        continue;
                    }
                    rooted[child] = 1;
                    pending.push_back(child);
                }
            }
            for (std::uint32_t functionId = 0; functionId < functions.size(); ++functionId)
            {
                const auto& function = functions[functionId];
                if (cancellation.poll())
                {
                    return std::unexpected(Cancelled{});
                }
                spend(function.referenceCount);
                bool hasRoot = false;
                for (std::uint32_t local = 0; local < function.referenceCount; ++local)
                {
                    if (cancellation.poll())
                    {
                        return std::unexpected(Cancelled{});
                    }
                    if (rooted[function.firstReference + local])
                    {
                        hasRoot = true;
                        break;
                    }
                }
                if (!hasRoot)
                {
                    continue;
                }
                const auto conflict = verifyFunction(functionId, function, global, effects, rooted, cancellation);
                if (!conflict || *conflict)
                {
                    return conflict;
                }
            }
        }
        if (cancellation.requested())
        {
            return std::unexpected(Cancelled{});
        }
        return {};
    }

private:
    // At most two direct passes avoid index/cache setup without increasing
    // the asymptotic bound. Each pass retains the complete independent proof.
    static constexpr std::size_t kMaximumDirectGlobals = 2;

    struct LexicalCache
    {
        std::uint32_t incoming = kNoBorrowNode;
        std::uint32_t reachable = 0;
        bool needed = false;
        bool ready = false;
    };

    VerificationBuffer<LexicalCache> lexicalCache_;
    VerificationBuffer<std::uint64_t> lexicalIncoming_;
    VerificationBuffer<std::uint8_t> lexicalReachable_;

    template <class Cancellation>
    [[nodiscard]] bool prepareLexicalCache(std::size_t globals, Cancellation& cancellation)
    {
        lexicalCache_.clear();
        lexicalIncoming_.clear();
        lexicalReachable_.clear();
        if (globals <= kMaximumDirectGlobals)
        {
            return true;
        }
        // Reuse only immutable per-function CFG facts. A fixed scratch ceiling
        // avoids retaining a whole-program instruction-by-reference matrix.
        // Functions outside this cache use the original bounded local proof.
        constexpr std::size_t kMaximumCacheBytes = ::litrity::runtime::physicalSizeLimit(std::uint64_t{64} * 1024);
        const auto count = std::min<std::size_t>(functions.size(), kMaximumCacheBytes / sizeof(LexicalCache));
        spend(count);
        lexicalCache_.resize(count);
        std::size_t remaining = kMaximumCacheBytes - count * sizeof(LexicalCache);
        std::size_t incoming = 0;
        std::size_t reachable = 0;
        for (std::size_t id = 0; id < count; ++id)
        {
            auto& cached = lexicalCache_[id];
            const auto& function = functions[id];
            for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
            {
                for (const auto& instruction : blockInstructions(block))
                {
                    if (cancellation.poll())
                    {
                        return false;
                    }
                    spend(1);
                    cached.needed |= instruction.lexicalLoan;
                }
            }
            if (!cached.needed)
            {
                continue;
            }
            const std::size_t words = (static_cast<std::uint64_t>(function.referenceCount) + 63) / 64;
            const std::uint64_t matrix = static_cast<std::uint64_t>(words) * function.blockCount;
            if (function.blockCount > remaining || matrix > (remaining - function.blockCount) / sizeof(std::uint64_t))
            {
                continue;
            }
            cached.incoming = index(incoming);
            cached.reachable = index(reachable);
            incoming += static_cast<std::size_t>(matrix);
            reachable += function.blockCount;
            remaining -= static_cast<std::size_t>(matrix) * sizeof(std::uint64_t) + function.blockCount;
        }
        spend(incoming + reachable);
        lexicalIncoming_.assign(incoming, 0);
        lexicalReachable_.assign(reachable, 0);
        return !cancellation.requested();
    }

    [[nodiscard]] std::span<const GlobalBorrowInstruction> blockInstructions(std::uint32_t block) const noexcept
    {
        const auto& range = blocks[block];
        return instructions.subspan(range.firstInstruction, range.instructionCount);
    }

    struct PathNode
    {
        std::uint32_t instruction = kNoBorrowNode;
        std::uint32_t use = kNoBorrowNode;
        std::uint8_t definitions = 0;
        std::uint8_t uses = 0;
    };

    VerificationBuffer<PathNode> paths_;
    VerificationBuffer<StorageProjection> leftPath_;
    VerificationBuffer<StorageProjection> rightPath_;

    template <class Cancellation> [[nodiscard]] bool preparePaths(Cancellation& cancellation)
    {
        bool projected = false;
        for (const auto& instruction : instructions)
        {
            if (cancellation.poll())
            {
                return false;
            }
            spend(1);
            projected |= instruction.pathStep == GlobalBorrowPathStep::Field ||
                         instruction.pathStep == GlobalBorrowPathStep::Element;
        }
        if (!projected)
        {
            return !cancellation.requested();
        }
        spend(readOnly.size());
        paths_.resize(readOnly.size());
        spend(parameters.size());
        for (const auto parameter : parameters)
        {
            if (cancellation.poll())
            {
                return false;
            }
            paths_[parameter].definitions = 2;
        }
        for (std::uint32_t at = 0; at < instructions.size(); ++at)
        {
            if (cancellation.poll())
            {
                return false;
            }
            const auto& instruction = instructions[at];
            spend(1ULL + instruction.useCount);
            if (instruction.endsValueLifetime)
            {
                // Cleanup keeps a loan live until its end, but neither creates
                // another locator nor reads the aggregate behind that locator.
                // Only payload uses constrain single-projection path proofs.
                continue;
            }
            if (instruction.definition != kNoBorrowNode)
            {
                auto& node = paths_[instruction.definition];
                node.instruction = at;
                if (node.definitions < 2)
                {
                    ++node.definitions;
                }
            }
            for (const auto reference : uses.subspan(instruction.firstUse, instruction.useCount))
            {
                if (cancellation.poll())
                {
                    return false;
                }
                auto& node = paths_[reference];
                node.use = at;
                if (node.uses < 2)
                {
                    ++node.uses;
                }
            }
        }
        return !cancellation.requested();
    }

    template <class Cancellation>
    [[nodiscard]] std::uint32_t projectedUse(std::uint32_t reference, Cancellation& cancellation)
    {
        // Single-use locator chains narrow the footprint; any aggregate use ends the chain.
        for (std::size_t steps = 0; steps < paths_.size(); ++steps)
        {
            if (cancellation.poll())
            {
                return kNoBorrowNode;
            }
            spend(1);
            const auto& node = paths_[reference];
            if (node.definitions != 1 || !instructions[node.instruction].narrowsToUse || node.uses != 1)
            {
                return reference;
            }
            const auto& use = instructions[node.use];
            switch (use.pathStep)
            {
            case GlobalBorrowPathStep::Copy:
            case GlobalBorrowPathStep::Field:
            case GlobalBorrowPathStep::Element:
            case GlobalBorrowPathStep::Matrix:
                break;
            default:
                return reference;
            }
            if (use.origin != reference || use.definition == kNoBorrowNode || paths_[use.definition].definitions != 1)
            {
                return reference;
            }
            reference = use.definition;
        }
        return kNoBorrowNode;
    }

    template <class Cancellation>
    [[nodiscard]] bool storagePath(std::uint32_t reference,
                                   std::uint32_t global,
                                   VerificationBuffer<StorageProjection>& path,
                                   Cancellation& cancellation)
    {
        path.clear();
        reference = projectedUse(reference, cancellation);
        if (cancellation.requested())
        {
            return false;
        }
        for (std::size_t steps = 0; reference != kNoBorrowNode && steps < paths_.size(); ++steps)
        {
            if (cancellation.poll())
            {
                return false;
            }
            spend(1);
            const auto& node = paths_[reference];
            if (node.definitions != 1)
            {
                return false;
            }
            const auto& instruction = instructions[node.instruction];
            switch (instruction.pathStep)
            {
            case GlobalBorrowPathStep::Root:
                spend(path.size());
                std::reverse(path.begin(), path.end());
                return instruction.root == global;
            case GlobalBorrowPathStep::Field:
                path.push_back({StorageProjectionKind::Field, instruction.pathIndex});
                break;
            case GlobalBorrowPathStep::Element:
                path.push_back({StorageProjectionKind::Element, instruction.pathIndex});
                break;
            case GlobalBorrowPathStep::Matrix:
                // Paths are collected from leaf to root and reversed below.
                path.push_back({StorageProjectionKind::MatrixColumn, instruction.pathSecondIndex});
                path.push_back({StorageProjectionKind::MatrixRow, instruction.pathIndex});
                break;
            case GlobalBorrowPathStep::Copy:
                break;
            default:
                return false;
            }
            reference = instruction.origin;
        }
        return false;
    }

    template <class Cancellation>
    [[nodiscard]] bool disjointBorrow(const GlobalBorrowInstruction& instruction,
                                      std::uint32_t reference,
                                      std::uint32_t global,
                                      Cancellation& cancellation)
    {
        if (paths_.empty() || instruction.pathStep != GlobalBorrowPathStep::Root ||
            !storagePath(instruction.definition, global, leftPath_, cancellation) || cancellation.requested() ||
            !storagePath(reference, global, rightPath_, cancellation))
        {
            return false;
        }
        if (cancellation.requested())
        {
            return false;
        }
        spend(std::min(leftPath_.size(), rightPath_.size()));
        return storagePathsDisjoint(leftPath_, rightPath_, cancellation);
    }

    template <class Cancellation>
    [[nodiscard]] Result verifyLexicalLoans(std::uint32_t functionId,
                                            const GlobalBorrowFunction& function,
                                            std::uint32_t global,
                                            std::span<const std::uint8_t> effects,
                                            std::span<const std::uint8_t> rooted,
                                            Cancellation& cancellation)
    {
        auto* cached = functionId < lexicalCache_.size() ? &lexicalCache_[functionId] : nullptr;
        bool needed = cached && cached->needed;
        if (!cached)
        {
            for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
            {
                for (const auto& instruction : blockInstructions(block))
                {
                    if (cancellation.poll())
                    {
                        return std::unexpected(Cancelled{});
                    }
                    spend(1);
                    needed |= instruction.lexicalLoan;
                }
            }
        }
        if (!needed)
        {
            return {};
        }
        if (cached && cached->incoming == kNoBorrowNode)
        {
            cached = nullptr;
        }
        // Payload liveness is insufficient for lexical loans: a call can access
        // their global root after their last read but before explicit retirement.
        const std::size_t words = (static_cast<std::uint64_t>(function.referenceCount) + 63) / 64;
        const std::uint64_t matrix = static_cast<std::uint64_t>(words) * function.blockCount;
        if (matrix > std::numeric_limits<std::size_t>::max())
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit,
                                   "global lexical borrow storage exceeds the host index domain"};
        }
        VerificationBuffer<std::uint64_t> localIncoming(memory()), live(words, 0, memory());
        VerificationBuffer<std::uint8_t> localReachable(memory());
        spend(words);
        if (!cached)
        {
            spend(matrix + function.blockCount);
            localIncoming.assign(static_cast<std::size_t>(matrix), 0);
            localReachable.assign(function.blockCount, 0);
        }
        const auto incoming = cached ? lexicalIncoming_.subspan(cached->incoming, static_cast<std::size_t>(matrix))
                                     : localIncoming.subspan(0, localIncoming.size());
        const auto reachable = cached ? lexicalReachable_.subspan(cached->reachable, function.blockCount)
                                      : localReachable.subspan(0, localReachable.size());
        const bool prepared = cached && cached->ready;
        if (!prepared)
        {
            reachable[(function.entryBlock == kNoBorrowNode ? function.firstBlock : function.entryBlock) -
                      function.firstBlock] = 1;
        }
        const auto transfer = [&](const GlobalBorrowInstruction& instruction)
        {
            spend(1);
            if (instruction.definition != kNoBorrowNode)
            {
                const auto local = instruction.definition - function.firstReference;
                const std::uint64_t mask = std::uint64_t{1} << (local % 64);
                if (instruction.lexicalLoan)
                {
                    live[local / 64] |= mask;
                }
                else
                {
                    live[local / 64] &= ~mask;
                }
            }
        };
        const auto load = [&](std::uint32_t block)
        {
            const auto offset = static_cast<std::size_t>(block - function.firstBlock) * words;
            spend(words);
            for (std::size_t word = 0; word < words; ++word)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                live[word] = incoming[offset + word];
            }
            return true;
        };
        bool changed = !prepared;
        const auto merge = [&](std::uint32_t block)
        {
            const auto local = block - function.firstBlock;
            changed |= reachable[local] == 0;
            reachable[local] = 1;
            const auto offset = static_cast<std::size_t>(block - function.firstBlock) * words;
            spend(words);
            for (std::size_t word = 0; word < words; ++word)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                auto& target = incoming[offset + word];
                const std::uint64_t combined = target | live[word];
                changed |= target != combined;
                target = combined;
            }
            return true;
        };
        while (changed)
        {
            changed = false;
            for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
            {
                if (cancellation.poll())
                {
                    return std::unexpected(Cancelled{});
                }
                spend(1);
                if (!reachable[block - function.firstBlock])
                {
                    continue;
                }
                if (!load(block))
                {
                    return std::unexpected(Cancelled{});
                }
                bool endsFlow = false;
                for (const auto& instruction : blockInstructions(block))
                {
                    if (cancellation.poll())
                    {
                        return std::unexpected(Cancelled{});
                    }
                    transfer(instruction);
                    if (instruction.branch != kNoBorrowNode && !merge(instruction.branch))
                    {
                        return std::unexpected(Cancelled{});
                    }
                    if (instruction.endsFlow)
                    {
                        endsFlow = true;
                        break;
                    }
                }
                if (!endsFlow && blocks[block].fallthrough != kNoBorrowNode && !merge(blocks[block].fallthrough))
                {
                    return std::unexpected(Cancelled{});
                }
            }
        }
        if (cached)
        {
            cached->ready = true;
        }

        for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
        {
            if (cancellation.poll())
            {
                return std::unexpected(Cancelled{});
            }
            spend(1);
            if (!reachable[block - function.firstBlock])
            {
                continue;
            }
            if (!load(block))
            {
                return std::unexpected(Cancelled{});
            }
            for (const auto& instruction : blockInstructions(block))
            {
                if (cancellation.poll())
                {
                    return std::unexpected(Cancelled{});
                }
                const auto access =
                    static_cast<std::uint8_t>((instruction.global == global ? instruction.access : 0) |
                                              (instruction.callee != kNoBorrowNode ? effects[instruction.callee] : 0));
                if (access)
                {
                    spend(words);
                    for (std::size_t word = 0; word < words; ++word)
                    {
                        auto bits = live[word];
                        while (bits != 0)
                        {
                            if (cancellation.poll())
                            {
                                return std::unexpected(Cancelled{});
                            }
                            spend(1);
                            const auto local = static_cast<std::uint32_t>(word * 64 + std::countr_zero(bits));
                            const std::uint32_t reference = function.firstReference + local;
                            bits &= bits - 1;
                            if (rooted[reference] && ((access & kGlobalWrite) || !readOnly[reference]))
                            {
                                const bool disjoint = disjointBorrow(instruction, reference, global, cancellation);
                                if (cancellation.requested())
                                {
                                    return std::unexpected(Cancelled{});
                                }
                                if (!disjoint)
                                {
                                    return instruction.range;
                                }
                            }
                        }
                    }
                }
                transfer(instruction);
                if (instruction.endsFlow)
                {
                    break;
                }
            }
        }
        return {};
    }

    template <class Cancellation>
    [[nodiscard]] Result verifyFunction(std::uint32_t functionId,
                                        const GlobalBorrowFunction& function,
                                        std::uint32_t global,
                                        std::span<const std::uint8_t> effects,
                                        std::span<const std::uint8_t> rooted,
                                        Cancellation& cancellation)
    {
        const auto lexicalConflict = verifyLexicalLoans(functionId, function, global, effects, rooted, cancellation);
        if (!lexicalConflict || *lexicalConflict)
        {
            return lexicalConflict;
        }
        const std::size_t words = (static_cast<std::uint64_t>(function.referenceCount) + 63) / 64;
        const std::uint64_t matrix = static_cast<std::uint64_t>(words) * function.blockCount;
        if (matrix > std::numeric_limits<std::size_t>::max())
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit,
                                   "global borrow liveness storage exceeds the host index domain"};
        }
        spend(matrix + words);
        VerificationBuffer<std::uint64_t> incoming(static_cast<std::size_t>(matrix), 0, memory()),
            live(words, 0, memory());
        const auto merge = [&](std::uint32_t block)
        {
            spend(words);
            const auto offset = static_cast<std::size_t>(block - function.firstBlock) * words;
            const auto source = incoming.subspan(offset, words);
            for (std::size_t begin = 0; begin < words;)
            {
                const auto end = begin + std::min<std::size_t>(words - begin, std::size_t{1024});
                for (auto word = begin; word < end; ++word)
                {
                    live[word] |= source[word];
                }
                if (cancellation.pollBatch(static_cast<std::uint32_t>(end - begin)))
                {
                    return false;
                }
                begin = end;
            }
            return true;
        };
        const auto transfer = [&](const GlobalBorrowInstruction& instruction)
        {
            if (cancellation.poll())
            {
                return false;
            }
            spend(1ULL + instruction.useCount);
            if (instruction.endsFlow)
            {
                spend(words);
                std::fill(live.begin(), live.end(), 0);
            }
            if (instruction.branch != kNoBorrowNode && !merge(instruction.branch))
            {
                return false;
            }
            if (instruction.definition != kNoBorrowNode)
            {
                const auto local = instruction.definition - function.firstReference;
                live[local / 64] &= ~(std::uint64_t{1} << (local % 64));
            }
            for (const auto reference : uses.subspan(instruction.firstUse, instruction.useCount))
            {
                if (cancellation.poll())
                {
                    return false;
                }
                const auto local = reference - function.firstReference;
                live[local / 64] |= std::uint64_t{1} << (local % 64);
            }
            return true;
        };
        bool changed = true;
        while (changed)
        {
            if (cancellation.poll())
            {
                return std::unexpected(Cancelled{});
            }
            changed = false;
            for (std::uint32_t block = function.firstBlock + function.blockCount; block-- > function.firstBlock;)
            {
                if (cancellation.poll())
                {
                    return std::unexpected(Cancelled{});
                }
                spend(words);
                std::fill(live.begin(), live.end(), 0);
                if (blocks[block].fallthrough != kNoBorrowNode && !merge(blocks[block].fallthrough))
                {
                    return std::unexpected(Cancelled{});
                }
                const auto body = blockInstructions(block);
                for (auto instruction = body.rbegin(); instruction != body.rend(); ++instruction)
                {
                    if (!transfer(*instruction))
                    {
                        return std::unexpected(Cancelled{});
                    }
                }
                spend(words);
                const auto offset = static_cast<std::size_t>(block - function.firstBlock) * words;
                const auto target = incoming.subspan(offset, words);
                for (std::size_t begin = 0; begin < words;)
                {
                    const auto end = begin + std::min<std::size_t>(words - begin, std::size_t{1024});
                    for (auto word = begin; word < end; ++word)
                    {
                        if (target[word] != live[word])
                        {
                            target[word] = live[word];
                            changed = true;
                        }
                    }
                    if (cancellation.pollBatch(static_cast<std::uint32_t>(end - begin)))
                    {
                        return std::unexpected(Cancelled{});
                    }
                    begin = end;
                }
            }
        }
        for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
        {
            if (cancellation.poll())
            {
                return std::unexpected(Cancelled{});
            }
            spend(words);
            std::fill(live.begin(), live.end(), 0);
            if (blocks[block].fallthrough != kNoBorrowNode && !merge(blocks[block].fallthrough))
            {
                return std::unexpected(Cancelled{});
            }
            const auto body = blockInstructions(block);
            for (auto at = body.rbegin(); at != body.rend(); ++at)
            {
                const auto& instruction = *at;
                if (!transfer(instruction))
                {
                    return std::unexpected(Cancelled{});
                }
                const auto access =
                    static_cast<std::uint8_t>((instruction.global == global ? instruction.access : 0) |
                                              (instruction.callee != kNoBorrowNode ? effects[instruction.callee] : 0));
                if (!access)
                {
                    continue;
                }
                spend(function.referenceCount);
                for (std::size_t word = 0; word < words; ++word)
                {
                    if (cancellation.poll())
                    {
                        return std::unexpected(Cancelled{});
                    }
                    auto liveBits = live[word];
                    while (liveBits != 0)
                    {
                        if (cancellation.poll())
                        {
                            return std::unexpected(Cancelled{});
                        }
                        const auto local = static_cast<std::uint64_t>(word) * 64 + std::countr_zero(liveBits);
                        if (local >= function.referenceCount)
                        {
                            break;
                        }
                        const std::uint32_t reference = function.firstReference + static_cast<std::uint32_t>(local);
                        if (rooted[reference] && ((access & kGlobalWrite) || !readOnly[reference]))
                        {
                            const bool disjoint = disjointBorrow(instruction, reference, global, cancellation);
                            if (cancellation.requested())
                            {
                                return std::unexpected(Cancelled{});
                            }
                            if (!disjoint)
                            {
                                return instruction.range;
                            }
                        }
                        liveBits &= liveBits - 1;
                    }
                }
            }
        }
        if (cancellation.requested())
        {
            return std::unexpected(Cancelled{});
        }
        return {};
    }
};

template <class Instruction, class ReferenceIndex, class Argument, class Cancellation>
[[nodiscard]] bool
appendGlobalBorrowInstruction(GlobalBorrowGraph& graph,
                              const Instruction& source,
                              ReferenceIndex&& reference,
                              Argument&& argument,
                              std::uint32_t branch,
                              std::uint32_t callee,
                              std::uint32_t loanOffset,
                              std::uint32_t loanCount,
                              std::uint64_t constantIndex,
                              Cancellation& cancellation,
                              std::uint64_t constantSecondIndex = std::numeric_limits<std::uint64_t>::max(),
                              bool referenceMove = false)
{
    if (cancellation.poll())
    {
        return false;
    }
    using Opcode = decltype(source.opcode);
    graph.spend(1);
    GlobalBorrowInstruction instruction{.range = source.range,
                                        .callee = callee,
                                        .branch = branch,
                                        .firstUse = GlobalBorrowGraph::index(graph.uses.size())};
    switch (source.opcode)
    {
    case Opcode::MakeReference:
    case Opcode::ReferenceArrayElement:
    case Opcode::ReferenceContainerElement:
    case Opcode::ContainerCursorReference:
    case Opcode::ReferenceStructField:
        instruction.narrowsToUse = source.referenceRole == decltype(source.referenceRole)::Locator;
        instruction.lexicalLoan = !instruction.narrowsToUse;
        break;
    case Opcode::Move:
        instruction.lexicalLoan = referenceMove;
        break;
    default:
        break;
    }
    switch (source.opcode)
    {
    case Opcode::Move:
    case Opcode::MakeReference:
    case Opcode::ReferenceArrayElement:
    case Opcode::ReferenceContainerElement:
    case Opcode::ContainerCursorReference:
    case Opcode::ReferenceStructField:
    case Opcode::LoadReference:
    case Opcode::LoadStructField:
    case Opcode::LoadArrayElement:
    case Opcode::LoadMapValue:
    case Opcode::LoadMapKeyAt:
    case Opcode::LoadMapValueAt:
        instruction.definition = reference(source.result);
        if (instruction.definition != kNoBorrowNode)
        {
            instruction.origin = reference(source.first);
        }
        break;
    case Opcode::LoadGlobal:
    case Opcode::ConvertArray:
    case Opcode::MakeStruct:
    case Opcode::MakeArray:
    case Opcode::MakeMap:
    case Opcode::MakeContainer:
    case Opcode::ContainerCall:
    case Opcode::ContainerCursorRead:
    case Opcode::Call:
    case Opcode::NativeCall:
    case Opcode::HostCall:
    case Opcode::AwaitOperation:
    case Opcode::AwaitAll:
    case Opcode::ArrayPop:
    case Opcode::ArrayRemove:
        instruction.definition = reference(source.result);
        break;
    case Opcode::GeneratorNext:
        instruction.definition = reference(source.first);
        break;
    case Opcode::ContainerCursorBegin:
        instruction.definition = reference(source.result);
        if (source.immediate != static_cast<std::int64_t>(ContainerIterationMode::Snapshot))
        {
            instruction.origin = reference(source.first);
            instruction.pathStep = GlobalBorrowPathStep::Copy;
        }
        break;
    case Opcode::ContainerCursorEnd:
        instruction.definition = reference(source.first);
        break;
    case Opcode::EndValueLifetime:
        instruction.definition = reference(source.first);
        instruction.endsValueLifetime = true;
        break;
    default:
        break;
    }
    switch (source.opcode)
    {
    case Opcode::LoadGlobal:
        instruction.global = source.global;
        instruction.access = kGlobalRead;
        if (instruction.definition != kNoBorrowNode)
        {
            instruction.root = source.global;
        }
        break;
    case Opcode::StoreGlobal:
        instruction.global = source.global;
        instruction.access = kGlobalWrite;
        break;
    case Opcode::MakeReference:
        if (source.global != kNoBorrowNode)
        {
            instruction.global = instruction.root = source.global;
            instruction.access = graph.readOnly[instruction.definition] ? kGlobalRead : kGlobalWrite;
            instruction.pathStep = GlobalBorrowPathStep::Root;
        }
        break;
    case Opcode::Move:
        instruction.pathStep = GlobalBorrowPathStep::Copy;
        break;
    case Opcode::ReferenceStructField:
        instruction.pathStep = GlobalBorrowPathStep::Field;
        instruction.pathIndex = source.fieldIndex;
        break;
    case Opcode::ReferenceArrayElement:
        instruction.pathStep = GlobalBorrowPathStep::Element;
        instruction.pathIndex = constantIndex;
        break;
    case Opcode::ReferenceContainerElement:
        if (source.immediate == static_cast<std::int64_t>(ContainerProjection::Matrix))
        {
            instruction.pathStep = GlobalBorrowPathStep::Matrix;
            instruction.pathIndex = constantIndex;
            instruction.pathSecondIndex = constantSecondIndex;
        }
        else
        {
            instruction.pathStep = GlobalBorrowPathStep::Element;
            instruction.pathIndex = source.immediate == static_cast<std::int64_t>(ContainerProjection::Index)
                                        ? constantIndex
                                        : std::numeric_limits<std::uint64_t>::max();
        }
        break;
    case Opcode::ContainerCursorReference:
        instruction.pathStep = GlobalBorrowPathStep::Element;
        break;
    case Opcode::Jump:
    case Opcode::Return:
        instruction.endsFlow = true;
        break;
    default:
        break;
    }
    const auto use = [&](std::uint32_t reg)
    {
        const auto index = reference(reg);
        if (index != kNoBorrowNode)
        {
            graph.uses.push_back(index);
        }
    };
    if (source.opcode != Opcode::GeneratorNext)
    {
        use(source.first);
    }
    use(source.second);
    use(source.third);
    switch (source.opcode)
    {
    case Opcode::StoreArrayElement:
    case Opcode::StoreMapValue:
        use(source.result);
        break;
    default:
        break;
    }
    switch (source.opcode)
    {
    case Opcode::Call:
    case Opcode::NativeCall:
    case Opcode::HostCall:
    case Opcode::MakeStruct:
    case Opcode::MakeArray:
    case Opcode::MakeMap:
    case Opcode::MakeContainer:
    case Opcode::ContainerCall:
    case Opcode::ConcatStrings:
    case Opcode::LibraryCall:
    case Opcode::FloatApproxEqual:
    case Opcode::CreateOperation:
    case Opcode::SpawnOperation:
    case Opcode::GeneratorCreate:
        graph.spend(source.argumentCount);
        for (std::uint32_t index = 0; index < source.argumentCount; ++index)
        {
            if (cancellation.poll())
            {
                return false;
            }
            use(argument(source.argumentOffset + index));
        }
        break;
    default:
        break;
    }
    graph.spend(loanCount);
    for (std::uint32_t index = 0; index < loanCount; ++index)
    {
        if (cancellation.poll())
        {
            return false;
        }
        use(argument(loanOffset + index));
    }
    instruction.useCount = GlobalBorrowGraph::index(graph.uses.size()) - instruction.firstUse;
    if (instruction.definition != kNoBorrowNode || instruction.useCount || instruction.global != kNoBorrowNode ||
        instruction.callee != kNoBorrowNode || instruction.branch != kNoBorrowNode || instruction.endsFlow)
    {
        graph.instructions.push_back(instruction);
    }
    return !cancellation.requested();
}

template <class Instruction, class ReferenceIndex, class Argument>
void appendGlobalBorrowInstruction(GlobalBorrowGraph& graph,
                                   const Instruction& source,
                                   ReferenceIndex&& reference,
                                   Argument&& argument,
                                   std::uint32_t branch,
                                   std::uint32_t callee,
                                   std::uint32_t loanOffset = 0,
                                   std::uint32_t loanCount = 0,
                                   std::uint64_t constantIndex = std::numeric_limits<std::uint64_t>::max(),
                                   std::uint64_t constantSecondIndex = std::numeric_limits<std::uint64_t>::max(),
                                   bool referenceMove = false)
{
    UncancelledVerification cancellation;
    static_cast<void>(appendGlobalBorrowInstruction(graph,
                                                    source,
                                                    reference,
                                                    argument,
                                                    branch,
                                                    callee,
                                                    loanOffset,
                                                    loanCount,
                                                    constantIndex,
                                                    cancellation,
                                                    constantSecondIndex,
                                                    referenceMove));
}
}
