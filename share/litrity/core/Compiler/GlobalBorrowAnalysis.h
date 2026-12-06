#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/VerificationAlgorithms.h"
#include "Runtime/VerificationBuffer.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <tuple>

namespace litrity::detail
{
inline constexpr std::uint64_t kGlobalBorrowScratchLimit = 64ULL * 1024 * 1024;
inline constexpr std::uint64_t kGlobalBorrowWorkLimit = 64ULL * 1024 * 1024;

struct GlobalBorrowCall
{
    IrFunctionId callee;
    std::size_t globalSymbol;
    SourceRange range;
    bool exclusive;
};

struct GlobalBorrowCallEdge
{
    IrFunctionId callee;
    IrFunctionId caller;
};

struct GlobalBorrowAccess
{
    IrGlobalId global;
    IrFunctionId function;
    std::uint8_t modes;
};

// The semantic owner supplies already-valid IR and live lexical observations.
// Scratch shares its resource with retained observations; callbacks borrow both.
// False means cancellation: no caller may use the partial analysis as a proof.
template <class Cancellation, class GlobalId, class Conflict>
[[nodiscard]] bool analyzeGlobalBorrowCalls(const TypedProgram& program,
                                            std::span<GlobalBorrowCall> calls,
                                            std::pmr::memory_resource* resource,
                                            std::uint64_t& remainingWork,
                                            Cancellation& cancellation,
                                            GlobalId globalId,
                                            Conflict conflict)
{
    if (cancellation.requested())
    {
        return false;
    }
    if (calls.empty())
    {
        return true;
    }
    constexpr std::uint8_t kReadGlobal = 1;
    constexpr std::uint8_t kWriteGlobal = 2;
    const auto functions = program.functionCount();
    const auto spend = [&](std::uint64_t amount)
    {
        if (amount > remainingWork)
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                            "global borrow analysis work limit exceeded"};
        }
        remainingWork -= amount;
    };
    const auto reserve = [](auto& values, std::uint64_t count)
    {
        if (count > std::numeric_limits<std::size_t>::max())
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                            "global borrow analysis index limit exceeded"};
        }
        values.reserve(static_cast<std::size_t>(count));
    };
    const auto visitInstructions = [&](auto&& visit)
    {
        for (IrFunctionId owner = 0; owner < functions; ++owner)
        {
            if (cancellation.poll())
            {
                return false;
            }
            spend(1);
            const auto& function = program.function(owner);
            for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                spend(1);
                for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                     id = program.instruction(id).next)
                {
                    if (cancellation.poll())
                    {
                        return false;
                    }
                    spend(1);
                    visit(owner, program.instruction(id));
                }
            }
        }
        return !cancellation.requested();
    };
    const auto accessMode = [&](const IrInstruction& instruction) -> std::uint8_t
    {
        switch (instruction.opcode)
        {
        case IrOpcode::LoadGlobal:
            return kReadGlobal;
        case IrOpcode::StoreGlobal:
            return kWriteGlobal;
        case IrOpcode::MakeReference:
            if (instruction.global != kInvalidIrGlobalId)
            {
                return program.referenceType(instruction.referenceType).readOnly ? kReadGlobal : kWriteGlobal;
            }
            return 0;
        default:
            return 0;
        }
    };
    const auto isCall = [](IrOpcode opcode)
    {
        switch (opcode)
        {
        case IrOpcode::Call:
        case IrOpcode::CreateOperation:
        case IrOpcode::SpawnOperation:
        case IrOpcode::GeneratorCreate:
            return true;
        default:
            return false;
        }
    };
    std::uint64_t edgeCount = 0;
    std::uint64_t accessCount = 0;
    if (!visitInstructions(
            [&](IrFunctionId, const IrInstruction& instruction)
            {
                edgeCount += isCall(instruction.opcode);
                accessCount += accessMode(instruction) != 0;
            }))
    {
        return false;
    }
    runtime::VerificationBuffer<GlobalBorrowCallEdge> edges(resource);
    runtime::VerificationBuffer<GlobalBorrowAccess> accesses(resource);
    reserve(edges, edgeCount);
    if (cancellation.requested())
    {
        return false;
    }
    reserve(accesses, accessCount);
    if (cancellation.requested())
    {
        return false;
    }
    if (!visitInstructions(
            [&](IrFunctionId owner, const IrInstruction& instruction)
            {
                if (isCall(instruction.opcode))
                {
                    edges.push_back({instruction.callee, owner});
                }
                if (const auto mode = accessMode(instruction))
                {
                    accesses.push_back({instruction.global, owner, mode});
                }
            }))
    {
        return false;
    }
    if (!runtime::sortVerificationValues(
            std::span(edges),
            [&](const auto& left, const auto& right)
            {
                spend(1);
                return std::tie(left.callee, left.caller) < std::tie(right.callee, right.caller);
            },
            cancellation))
    {
        return false;
    }
    std::size_t uniqueEdges = 0;
    for (const auto edge : edges)
    {
        if (cancellation.poll())
        {
            return false;
        }
        spend(1);
        if (uniqueEdges != 0 && edges[uniqueEdges - 1].callee == edge.callee &&
            edges[uniqueEdges - 1].caller == edge.caller)
        {
            continue;
        }
        edges[uniqueEdges++] = edge;
    }
    edges.resize(uniqueEdges);
    if (!runtime::sortVerificationValues(
            std::span(accesses),
            [&](const auto& left, const auto& right)
            {
                spend(1);
                return std::tie(left.global, left.function, left.modes) <
                       std::tie(right.global, right.function, right.modes);
            },
            cancellation))
    {
        return false;
    }
    if (!runtime::sortVerificationValues(
            calls,
            [&](const auto& left, const auto& right)
            {
                spend(1);
                return std::tie(left.globalSymbol,
                                left.range.sourceId,
                                left.range.beginOffset,
                                left.callee,
                                left.exclusive) < std::tie(right.globalSymbol,
                                                           right.range.sourceId,
                                                           right.range.beginOffset,
                                                           right.callee,
                                                           right.exclusive);
            },
            cancellation))
    {
        return false;
    }

    spend(static_cast<std::uint64_t>(functions) + edges.size());
    runtime::VerificationBuffer<std::uint32_t> offsets(resource);
    runtime::VerificationBuffer<std::uint8_t> modes(resource);
    runtime::VerificationBuffer<IrFunctionId> pending(resource);
    reserve(offsets, static_cast<std::uint64_t>(functions) + 1);
    if (cancellation.requested())
    {
        return false;
    }
    const auto initialize = [&](auto& values, std::size_t count)
    {
        while (values.size() < count)
        {
            const auto batch = static_cast<std::uint32_t>(std::min<std::size_t>(1024, count - values.size()));
            if (cancellation.pollBatch(batch))
            {
                return false;
            }
            values.resize(values.size() + batch);
        }
        return !cancellation.requested();
    };
    if (!initialize(offsets, static_cast<std::size_t>(functions) + 1))
    {
        return false;
    }
    for (const auto& edge : edges)
    {
        if (cancellation.poll())
        {
            return false;
        }
        ++offsets[edge.callee + 1];
    }
    for (std::size_t index = 1; index < offsets.size(); ++index)
    {
        if (cancellation.poll())
        {
            return false;
        }
        offsets[index] += offsets[index - 1];
    }
    reserve(modes, functions);
    if (cancellation.requested())
    {
        return false;
    }
    if (!initialize(modes, functions))
    {
        return false;
    }
    // Each function acquires at most two monotone access bits, even in a cycle.
    reserve(pending, static_cast<std::uint64_t>(functions) * 2);
    if (cancellation.requested())
    {
        return false;
    }
    for (std::size_t first = 0; first < calls.size();)
    {
        if (cancellation.poll())
        {
            return false;
        }
        const auto symbol = calls[first].globalSymbol;
        const auto global = globalId(symbol);
        spend(functions);
        for (std::size_t at = 0; at < modes.size();)
        {
            const auto batch = static_cast<std::uint32_t>(std::min<std::size_t>(1024, modes.size() - at));
            if (cancellation.pollBatch(batch))
            {
                return false;
            }
            const auto values = modes.subspan(at, batch);
            std::fill(values.begin(), values.end(), std::uint8_t{0});
            at += batch;
        }
        pending.clear();
        auto access = runtime::lowerBoundVerificationValue(std::span(accesses),
                                                           global,
                                                           [&](const auto& entry, IrGlobalId id)
                                                           {
                                                               spend(1);
                                                               return entry.global < id;
                                                           });
        for (; access < accesses.size() && accesses[access].global == global; ++access)
        {
            if (cancellation.poll())
            {
                return false;
            }
            spend(1);
            const auto& entry = accesses[access];
            if ((modes[entry.function] & entry.modes) != entry.modes)
            {
                modes[entry.function] |= entry.modes;
                pending.push_back(entry.function);
            }
        }
        for (std::size_t next = 0; next < pending.size(); ++next)
        {
            if (cancellation.poll())
            {
                return false;
            }
            const auto callee = pending[next];
            const auto incoming = edges.subspan(offsets[callee], offsets[callee + 1] - offsets[callee]);
            spend(1ULL + incoming.size());
            for (const auto& edge : incoming)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                auto& callerModes = modes[edge.caller];
                if ((callerModes & modes[callee]) == modes[callee])
                {
                    continue;
                }
                callerModes |= modes[callee];
                pending.push_back(edge.caller);
            }
        }
        do
        {
            if (cancellation.poll())
            {
                return false;
            }
            spend(1);
            const auto& call = calls[first];
            if (modes[call.callee] & (call.exclusive ? kReadGlobal | kWriteGlobal : kWriteGlobal))
            {
                if (cancellation.requested())
                {
                    return false;
                }
                conflict(call);
                if (cancellation.requested())
                {
                    return false;
                }
            }
            ++first;
        } while (first < calls.size() && calls[first].globalSymbol == symbol);
    }
    return !cancellation.requested();
}
}
