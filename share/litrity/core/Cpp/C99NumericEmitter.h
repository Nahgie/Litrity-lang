#pragma once

#include "Compiler/TypedIR.h"
#include "Cpp/ReadOnlyCallPlan.h"
#include "Runtime/FixedMathSignature.h"
#include "Runtime/LibraryOperation.h"

namespace litrity::cpp_detail
{
template <typename Writer> class C99NumericEmitter
{
public:
    explicit C99NumericEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    [[nodiscard]] static bool
    reusableBeta(const TypedProgram& program, const IrFunction& function, const std::stop_token& stop)
    {
        IrBlockId lastBeta = kInvalidIrBlockId;
        bool loopContainsBeta = false;
        for (std::uint32_t i = 0; i < function.blockCount; ++i)
        {
            const auto blockId = function.firstBlock + i;
            const auto& block = program.block(blockId);
            if (!block.reachable)
            {
                continue;
            }
            for (auto id = block.firstInstruction; id != kInvalidIrInstructionId; id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& op = program.instruction(id);
                if (op.opcode == IrOpcode::LibraryCall &&
                    op.fieldIndex == static_cast<std::uint32_t>(runtime::LibraryOperation::MathBeta) &&
                    program.registerType(op.result) == ValueType::F64)
                {
                    lastBeta = blockId;
                }
                else if (!ReadOnlyCallPlan::pureScalarInstruction(program, op))
                {
                    return false;
                }
                // A beta call before or after an unrelated loop needs no retained slot.
                loopContainsBeta |= (op.opcode == IrOpcode::Jump || op.opcode == IrOpcode::JumpIfFalse) &&
                                    op.target <= lastBeta && lastBeta <= blockId;
            }
        }
        return loopContainsBeta;
    }

    void emit(const IrInstruction& instruction)
    {
        using runtime::LibraryOperation;
        const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
        writer_.append("    {\n        auto value = cpp_runtime::");
        if (writer_.reuseBeta_ && operation == LibraryOperation::MathBeta)
        {
            writer_.append("betaWithSlot(beta, ");
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset));
            writer_.append(", ");
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + 1));
            writer_.append(")");
            writer_.finishValue(instruction.result);
            return;
        }
        if (runtime::fixedMathOperation(operation))
        {
            writer_.append("fixedMath<static_cast<runtime::LibraryOperation>(");
            writer_.number(instruction.fieldIndex);
            const auto widthIndex = runtime::specialMathOrders(operation);
            const auto regAt = [&](std::uint32_t i)
            {
                return writer_.program_.callArgument(instruction.argumentOffset + i);
            };
            writer_.append(writer_.program_.registerType(regAt(widthIndex)) == ValueType::F32 ? "U), float>({"
                                                                                              : "U), double>({");
            const auto last = instruction.argumentCount - 1;
            const bool output = runtime::fixedMathOutput(runtime::fixedMathArgument(operation, last));
            for (std::uint32_t i = 0; i < instruction.argumentCount - static_cast<unsigned>(output); ++i)
            {
                writer_.append("\n            runtime::fixedMathWord(");
                writer_.reg(regAt(i));
                writer_.append("),");
            }
            writer_.append(writer_.hasManaged_ && output ? "\n        }, state.memory, " : "\n        }, nullptr, ");
            if (output)
            {
                writer_.reg(regAt(last));
            }
            else
            {
                writer_.append("nullptr");
            }
            writer_.append(")");
            writer_.finishValue(instruction.result);
            return;
        }
        bool reference = true;
        switch (operation)
        {
        case LibraryOperation::MathLdexp:
        case LibraryOperation::MathScalbn:
        case LibraryOperation::MathScalbln:
            writer_.append("c99Scale(");
            reference = false;
            break;
        case LibraryOperation::MathIlogb:
            writer_.append("c99Ilogb(");
            reference = false;
            break;
        case LibraryOperation::MathTryIlogb:
            writer_.append("c99TryIlogb(");
            break;
        case LibraryOperation::MathFrexp:
            writer_.append("c99Frexp(");
            break;
        case LibraryOperation::MathModf:
            writer_.append("c99Modf(");
            break;
        case LibraryOperation::MathRemquo:
            writer_.append("c99Remquo(");
            break;
        default:
            return;
        }
        if (reference)
        {
            writer_.append(writer_.hasManaged_ ? "state.memory, " : "nullptr, ");
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (index != 0)
            {
                writer_.append(", ");
            }
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
        }
        writer_.append(")");
        writer_.finishValue(instruction.result);
    }

private:
    Writer& writer_;
};
} // namespace litrity::cpp_detail
