#include "Compiler/HostDestinationVerification.h"
#include "Compiler/HostExecution.h"
#include "Bytecode/VerificationBudget.h"
#include "Compiler/HostDestinationProof.h"
#include "Compiler/VerificationCancellation.h"
#include "Runtime/HostOwnership.h"

#include <algorithm>
#include <optional>

namespace litrity::detail
{
namespace
{
constexpr auto kDestinationConflict = "host object task destination conflicts with its required executor";

template <class Cancellation>
std::expected<void, TypedIRVerificationError> verifyTypedHostDestinations(const TypedProgram& program,
                                                                          const runtime::HostOwnershipTypes& ownership,
                                                                          Cancellation& cancellation)
{
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (ownership.empty())
    {
        return {};
    }
    if constexpr (std::is_same_v<Cancellation, UncancelledVerification>)
    {
        if (!program.requiresConcurrency())
        {
            return {};
        }
    }
    else
    {
        const auto concurrent = HostDestinationProof::hasConcurrency(program, cancellation);
        if (!concurrent || cancellation.requested())
        {
            return verificationCancelled();
        }
        if (!*concurrent)
        {
            return {};
        }
    }
    HostDestinationProof proof(std::pmr::get_default_resource(), 64ULL * 1024 * 1024, 64ULL * 1024 * 1024);
    for (IrFunctionId owner = 0; owner < program.functionCount(); ++owner)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const auto& function = program.function(owner);
        const auto visit = [&](auto&& visitor)
        {
            for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
            {
                if (cancellation.poll())
                {
                    return;
                }
                for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;)
                {
                    const auto& instruction = program.instruction(id);
                    if (!visitor(instruction))
                    {
                        return;
                    }
                    id = instruction.next;
                }
            }
        };
        const auto checked = proof.verify(
            visit,
            [&](auto index)
            {
                return program.operationArgument(index);
            },
            [&](auto index)
            {
                const auto reg = program.callArgument(index);
                IrTypeMetadata type{.type = program.registerType(reg)};
                switch (type.type)
                {
                case ValueType::Struct:
                    type.structType = program.registerStructType(reg);
                    break;
                case ValueType::FixedArray:
                case ValueType::DynamicArray:
                    type.arrayType = program.registerArrayType(reg);
                    break;
                case ValueType::Container:
                    type.containerType = program.registerContainerType(reg);
                    break;
                default:
                    break;
                }
                return type;
            },
            [&](auto callee)
            {
                return isBlockingHostFunction(program, callee);
            },
            ownership,
            cancellation);
        if constexpr (!std::is_same_v<Cancellation, UncancelledVerification>)
        {
            if (!checked)
            {
                return verificationCancelled();
            }
        }
        if (cancellation.requested())
        {
            return verificationCancelled();
        }
        const auto& conflict = [&]() -> const std::optional<SourceRange>&
        {
            if constexpr (std::is_same_v<Cancellation, UncancelledVerification>)
            {
                return checked;
            }
            else
            {
                return *checked;
            }
        }();
        if (conflict)
        {
            std::expected<void, TypedIRVerificationError> result = std::unexpected(
                TypedIRVerificationError{*conflict, kDestinationConflict, TypedIRVerificationErrorKind::HostOwnership});
            if (cancellation.requested())
            {
                return verificationCancelled();
            }
            return result;
        }
    }
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    return {};
}
}

std::expected<void, TypedIRVerificationError> verifyHostDestinations(const TypedProgram& program,
                                                                     const runtime::HostOwnershipTypes& ownership,
                                                                     const std::stop_token& stop)
{
    if (stop.stop_requested())
    {
        return verificationCancelled();
    }
    if (!stop.stop_possible())
    {
        UncancelledVerification cancellation;
        return verifyTypedHostDestinations(program, ownership, cancellation);
    }
    VerificationCancellation cancellation(stop);
    return verifyTypedHostDestinations(program, ownership, cancellation);
}

std::expected<void, BytecodeVerificationError> verifyHostDestinations(const BytecodeProgram& program,
                                                                      const runtime::HostOwnershipTypes& ownership,
                                                                      VerificationBudget& budget,
                                                                      std::uint64_t persistentScratchBytes)
{
    if (ownership.empty())
    {
        return {};
    }
    if (auto memory = requireScratch(budget, persistentScratchBytes); !memory)
    {
        return memory;
    }
    HostDestinationProof proof(
        budget.resource(), budget.maximumScratchBytes() - persistentScratchBytes, budget.remainingWork());
    UncancelledVerification cancellation;
    std::optional<SourceRange> conflict;
    for (const auto& function : program.functions)
    {
        if (!function.concurrency)
        {
            continue;
        }
        const auto visit = [&](auto&& visitor)
        {
            for (const auto& instruction : function.instructions)
            {
                if (!visitor(instruction))
                {
                    return;
                }
            }
        };
        conflict = proof.verify(
            visit,
            [&](auto index)
            {
                return function.concurrency->arguments[index];
            },
            [&](auto index)
            {
                const auto reg = program.callArguments[index];
                IrTypeMetadata type{.type = program.registerTypes[reg]};
                switch (type.type)
                {
                case ValueType::Struct:
                    type.structType = program.registerStructTypes[reg];
                    break;
                case ValueType::FixedArray:
                case ValueType::DynamicArray:
                    type.arrayType = program.registerArrayTypes[reg];
                    break;
                case ValueType::Container:
                    type.containerType = program.registerContainerTypes[reg];
                    break;
                default:
                    break;
                }
                return type;
            },
            [&](auto callee)
            {
                return isBlockingHostFunction(program, callee);
            },
            ownership,
            cancellation);
        if (conflict)
        {
            break;
        }
    }
    if (auto work = consumeWork(budget, proof.workUnits()); !work)
    {
        return work;
    }
    if (conflict)
    {
        return fail(*conflict, kDestinationConflict);
    }
    return {};
}
}
