#pragma once

#include "Runtime/BorrowVerificationMemory.h"
#include "Runtime/HostOwnership.h"
#include "Runtime/VerificationAlgorithms.h"
#include "Runtime/VerificationBuffer.h"

#include <cstdint>
#include <expected>
#include <exception>
#include <optional>
#include <type_traits>

namespace litrity::detail
{
class HostDestinationProof
{
public:
    struct Cancelled
    {
    };

    using Result = std::expected<std::optional<SourceRange>, Cancelled>;
    template <class Cancellation>
    using VerificationResult = std::conditional_t<std::is_same_v<Cancellation, runtime::UncancelledVerification>,
                                                  std::optional<SourceRange>,
                                                  Result>;

    HostDestinationProof(std::pmr::memory_resource* resource, std::uint64_t scratch, std::uint64_t work) noexcept
        : memory_(resource, scratch)
        , remaining_(work)
    {
    }

    [[nodiscard]] std::uint64_t workUnits() const noexcept
    {
        return work_;
    }

    template <class Cancellation>
    [[nodiscard]] static std::expected<bool, Cancelled> hasConcurrency(const TypedProgram& program,
                                                                       Cancellation& cancellation)
    {
        if (cancellation.requested())
        {
            return std::unexpected(Cancelled{});
        }
        if constexpr (std::is_same_v<Cancellation, runtime::UncancelledVerification>)
        {
            return program.requiresConcurrency();
        }
        if (program.operationCount() != 0 || program.suspensionCount() != 0)
        {
            return true;
        }
        for (IrFunctionId owner = 0; owner < program.functionCount(); ++owner)
        {
            if (cancellation.poll())
            {
                return std::unexpected(Cancelled{});
            }
            if (program.function(owner).kind != FunctionKind::Ordinary)
            {
                return true;
            }
        }
        for (IrInstructionId id = 0; id < program.instructionCount(); ++id)
        {
            if (cancellation.poll())
            {
                return std::unexpected(Cancelled{});
            }
            const auto opcode = program.instruction(id).opcode;
            if (opcode >= IrOpcode::CreateOperation && opcode <= IrOpcode::OperationScopeEnd)
            {
                return true;
            }
        }
        if (cancellation.requested())
        {
            return std::unexpected(Cancelled{});
        }
        return false;
    }

    template <class Visit, class OperationArgument, class ArgumentType, class Blocking, class Cancellation>
    [[nodiscard]] VerificationResult<Cancellation> verify(Visit&& visit,
                                                          OperationArgument&& operationArgument,
                                                          ArgumentType&& argumentType,
                                                          Blocking&& blocking,
                                                          const runtime::HostOwnershipTypes& ownership,
                                                          Cancellation& cancellation)
    {
        if (cancellation.requested())
        {
            return cancelledResult<Cancellation>();
        }
        bool needed = false;
        bool cancelled = false;
        // Visit stops when its visitor returns false, including an observed stop.
        const auto stopped = [&]
        {
            if (!cancellation.poll())
            {
                return false;
            }
            cancelled = true;
            return true;
        };
        visit(
            [&](const auto& instruction)
            {
                if (stopped())
                {
                    return false;
                }
                using Opcode = decltype(instruction.opcode);
                charge(1);
                switch (instruction.opcode)
                {
                case Opcode::CreateOperation:
                case Opcode::SpawnOperation:
                    break;
                default:
                    return true;
                }
                for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                {
                    if (stopped())
                    {
                        return false;
                    }
                    charge(1);
                    if (ownership.requiredExecutors(argumentType(instruction.argumentOffset + index)))
                    {
                        needed = true;
                        return false;
                    }
                }
                return true;
            });
        if (cancelled || cancellation.requested())
        {
            return cancelledResult<Cancellation>();
        }
        if (!needed)
        {
            return {};
        }
        runtime::VerificationBuffer<IrOperationId> aggregated(&memory_);
        visit(
            [&](const auto& instruction)
            {
                if (stopped())
                {
                    return false;
                }
                using Opcode = decltype(instruction.opcode);
                charge(1);
                if (instruction.opcode == Opcode::AwaitAll)
                {
                    charge(instruction.argumentCount);
                    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                    {
                        if (stopped())
                        {
                            return false;
                        }
                        const bool growing = aggregated.size() == aggregated.capacity();
                        aggregated.push_back(operationArgument(instruction.argumentOffset + index));
                        if (growing && cancellation.requested())
                        {
                            cancelled = true;
                            return false;
                        }
                    }
                }
                return true;
            });
        if (cancelled || cancellation.requested())
        {
            return cancelledResult<Cancellation>();
        }
        const auto compare = [&](IrOperationId left, IrOperationId right)
        {
            charge(1);
            return left < right;
        };
        if constexpr (std::is_same_v<Cancellation, runtime::UncancelledVerification>)
        {
            runtime::sortVerificationValues(std::span{aggregated}, compare);
        }
        else if (!runtime::sortVerificationValues(std::span{aggregated}, compare, cancellation))
        {
            return cancelledResult<Cancellation>();
        }
        std::optional<SourceRange> conflict;
        visit(
            [&](const auto& instruction)
            {
                if (stopped())
                {
                    return false;
                }
                using Opcode = decltype(instruction.opcode);
                charge(1);
                switch (instruction.opcode)
                {
                case Opcode::CreateOperation:
                case Opcode::SpawnOperation:
                    break;
                default:
                    return true;
                }
                const bool dedicated = blocking(instruction.callee);
                if (!dedicated && instruction.opcode != Opcode::SpawnOperation &&
                    !runtime::containsVerificationValue(std::span{aggregated}, instruction.operation, compare))
                {
                    return true;
                }
                const auto destination = dedicated ? interop::HostExecutor::Blocking : interop::HostExecutor::Worker;
                const std::uint32_t allowed = std::uint32_t{1} << static_cast<std::uint32_t>(destination);
                for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                {
                    if (stopped())
                    {
                        return false;
                    }
                    charge(1);
                    if (ownership.requiredExecutors(argumentType(instruction.argumentOffset + index)) & ~allowed)
                    {
                        conflict = instruction.range;
                        return false;
                    }
                }
                return true;
            });
        if (cancelled || cancellation.requested())
        {
            return cancelledResult<Cancellation>();
        }
        return conflict;
    }

private:
    template <class Cancellation> [[nodiscard]] static VerificationResult<Cancellation> cancelledResult() noexcept
    {
        if constexpr (std::is_same_v<Cancellation, runtime::UncancelledVerification>)
        {
            std::terminate();
        }
        else
        {
            return std::unexpected(Cancelled{});
        }
    }

    void charge(std::uint64_t units)
    {
        if (units > remaining_)
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                            "host destination verification work limit exceeded"};
        }
        remaining_ -= units;
        work_ += units;
    }

    runtime::BorrowVerificationMemory memory_;
    std::uint64_t remaining_;
    std::uint64_t work_ = 0;
};
}
