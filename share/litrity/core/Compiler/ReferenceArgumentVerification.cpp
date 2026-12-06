#include "Compiler/ReferenceArgumentVerification.h"
#include "Compiler/VerificationCancellation.h"
#include "Bytecode/VerificationBudget.h"
#include "Runtime/ReferenceArgumentOrigins.h"

namespace litrity::detail
{
namespace
{
constexpr auto kArgumentConflict =
    "mutable reference arguments must refer to distinct storage; mutable async borrow owners must be exclusive";

class ReferenceCancellation
{
public:
    explicit ReferenceCancellation(const std::stop_token& stop) noexcept
        : progress_(stop)
    {
    }

    [[nodiscard]] bool poll() noexcept
    {
        cancelled_ = cancelled_ || progress_.poll();
        return cancelled_;
    }

    [[nodiscard]] bool requested() const noexcept
    {
        return cancelled_ || progress_.requested();
    }

    [[nodiscard]] bool cancelled() const noexcept
    {
        return cancelled_;
    }

private:
    // Borrow the synchronous caller's token. A latched result lets a nested
    // candidate/path stop its visitor without rereading shared stop state.
    VerificationCancellation progress_;
    bool cancelled_ = false;
};

template <class Cancellation>
std::expected<void, TypedIRVerificationError> verifyTypedReferenceArguments(const TypedProgram& program,
                                                                            Cancellation& cancellation)
{
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (program.referenceTypeCount() == 0)
    {
        return {};
    }
    runtime::ReferenceArgumentOrigins origins(
        std::pmr::get_default_resource(), 64ULL * 1024 * 1024, 64ULL * 1024 * 1024);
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
                for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                     id = program.instruction(id).next)
                {
                    if (!visitor(program.instruction(id)))
                    {
                        return;
                    }
                }
            }
        };
        const auto checked = origins.verify(
            function.firstRegister,
            function.registerCount,
            function.parameterCount,
            visit,
            [&](auto index)
            {
                return program.parameterRegister(function.parameterOffset + index);
            },
            [&](auto index)
            {
                return program.callArgument(index);
            },
            [&](auto reg)
            {
                return reg != kInvalidIrRegister && program.registerType(reg) == ValueType::Reference;
            },
            [&](auto reg)
            {
                return program.referenceType(program.registerReferenceType(reg)).readOnly;
            },
            [&](auto reg)
            {
                return program.registerType(reg);
            },
            cancellation);
        if (!checked || cancellation.requested())
        {
            return verificationCancelled();
        }
        if (*checked)
        {
            std::expected<void, TypedIRVerificationError> result = std::unexpected(
                TypedIRVerificationError{**checked, kArgumentConflict, TypedIRVerificationErrorKind::HostOwnership});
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

std::expected<void, TypedIRVerificationError> verifyReferenceArguments(const TypedProgram& program,
                                                                       const std::stop_token& stop)
{
    if (stop.stop_requested())
    {
        return verificationCancelled();
    }
    if (!stop.stop_possible())
    {
        UncancelledVerification cancellation;
        return verifyTypedReferenceArguments(program, cancellation);
    }
    ReferenceCancellation cancellation(stop);
    return verifyTypedReferenceArguments(program, cancellation);
}

std::expected<void, BytecodeVerificationError> verifyReferenceArguments(const BytecodeProgram& program,
                                                                        VerificationBudget& budget,
                                                                        std::uint64_t persistentScratchBytes)
{
    if (program.referenceTypes.empty())
    {
        return {};
    }
    if (auto memory = requireScratch(budget, persistentScratchBytes); !memory)
    {
        return memory;
    }
    runtime::ReferenceArgumentOrigins origins(
        budget.resource(), budget.maximumScratchBytes() - persistentScratchBytes, budget.remainingWork());
    UncancelledVerification cancellation;
    std::optional<SourceRange> conflict;
    for (const auto& function : program.functions)
    {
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
        auto checked = origins.verify(
            function.firstRegister,
            function.registerCount,
            static_cast<std::uint32_t>(function.parameterRegisters.size()),
            visit,
            [&](auto index)
            {
                return function.parameterRegisters[index];
            },
            [&](auto index)
            {
                return program.callArguments[index];
            },
            [&](auto reg)
            {
                return reg != kInvalidIrRegister && program.registerTypes[reg] == ValueType::Reference;
            },
            [&](auto reg)
            {
                return program.referenceTypes[program.registerReferenceTypes[reg]].readOnly;
            },
            [&](auto reg)
            {
                return program.registerTypes[reg];
            },
            cancellation);
        if (!checked)
        {
            return fail({}, "unexpected reference argument proof cancellation");
        }
        conflict = *checked;
        if (conflict)
        {
            break;
        }
    }
    if (auto work = consumeWork(budget, origins.workUnits()); !work)
    {
        return work;
    }
    if (conflict)
    {
        return fail(*conflict, kArgumentConflict);
    }
    return {};
}
}
