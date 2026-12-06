#pragma once

#include "Compiler/IrCallArguments.h"
#include "Runtime/LibraryOperation.h"

#include <memory_resource>
#include <stop_token>
#include <vector>

namespace litrity::cpp_detail
{
// A verified read follows an initialization on every path, including after an End.
// A single literal definition therefore covers branches and loop iterations until
// another write or an address escape makes the value unknown.
class PrintLiteralPlan
{
public:
    explicit PrintLiteralPlan(std::pmr::memory_resource* memory)
        : facts_(memory)
    {
    }

    [[nodiscard]] static bool isPrint(const IrInstruction& instruction) noexcept
    {
        return instruction.opcode == IrOpcode::LibraryCall &&
               (instruction.fieldIndex == static_cast<std::uint32_t>(runtime::LibraryOperation::IoPrint) ||
                instruction.fieldIndex == static_cast<std::uint32_t>(runtime::LibraryOperation::IoPrintln));
    }

    [[nodiscard]] static bool joinsPrintFields(const TypedProgram& program, const IrInstruction& instruction)
    {
        if (instruction.opcode != IrOpcode::ConcatStrings || instruction.argumentCount < 2 ||
            instruction.argumentCount > 8 || instruction.next == kInvalidIrInstructionId)
        {
            return false;
        }
        const auto& call = program.instruction(instruction.next);
        return isPrint(call) && program.callArgument(call.argumentOffset) == instruction.result;
    }

    [[nodiscard]] bool prepare(const TypedProgram& program, const IrFunction& function, const std::stop_token& stop)
    {
        first_ = function.firstRegister;
        facts_.clear();
        bool prints = false;
        for (std::uint32_t index = 0; index < function.blockCount && !prints; ++index)
        {
            for (auto id = program.block(function.firstBlock + index).firstInstruction; id != kInvalidIrInstructionId;)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& instruction = program.instruction(id);
                if (isPrint(instruction))
                {
                    prints = true;
                    break;
                }
                id = instruction.next;
            }
        }
        if (!prints)
        {
            return true;
        }
        facts_.assign(function.registerCount, {});
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            exclude(program.parameterRegister(function.parameterOffset + index));
        }
        for (std::uint32_t index = 0; index < function.blockCount; ++index)
        {
            for (auto id = program.block(function.firstBlock + index).firstInstruction; id != kInvalidIrInstructionId;)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& instruction = program.instruction(id);
                if (instruction.result != kInvalidIrRegister &&
                    program.registerType(instruction.result) == ValueType::String)
                {
                    auto& fact = facts_[instruction.result - first_];
                    if (fact.definition != kInvalidIrInstructionId ||
                        (instruction.opcode != IrOpcode::LoadString && instruction.opcode != IrOpcode::Move &&
                         instruction.opcode != IrOpcode::ScalarToString))
                    {
                        fact.excluded = true;
                    }
                    fact.definition = id;
                }
                if (instruction.opcode == IrOpcode::MakeReference || instruction.opcode == IrOpcode::GeneratorNext)
                {
                    exclude(instruction.first);
                    if (instruction.first != kInvalidIrRegister)
                    {
                        facts_[instruction.first - first_].indirect = true;
                    }
                }
                if (instruction.opcode == IrOpcode::StringGraphemeNext)
                {
                    exclude(instruction.third);
                }
                if (instruction.opcode != IrOpcode::EndValueLifetime)
                {
                    observe(instruction.first);
                }
                observe(instruction.second);
                observe(instruction.third);
                if (hasCallArguments(instruction.opcode))
                {
                    const bool joined = joinsPrintFields(program, instruction);
                    for (std::uint32_t i = 0; i < instruction.argumentCount; ++i)
                    {
                        if (stop.stop_requested())
                        {
                            return false;
                        }
                        const auto reg = program.callArgument(instruction.argumentOffset + i);
                        if (joined)
                        {
                            auto& fact = facts_[reg - first_];
                            fact.observed |= fact.join != kInvalidIrInstructionId && fact.join != id;
                            fact.join = id;
                        }
                        else
                        {
                            observe(reg);
                        }
                    }
                }
                id = instruction.next;
            }
        }
        // Lowering allocates the initializer before its destination. Forward only
        // such copies, so copy chains take linear time and cannot form a cycle.
        for (std::size_t offset = 0; offset < facts_.size(); ++offset)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            auto& fact = facts_[offset];
            if (!fact.excluded && fact.definition != kInvalidIrInstructionId)
            {
                const auto& def = program.instruction(fact.definition);
                if (def.opcode == IrOpcode::LoadString)
                {
                    if (program.stringConstant(def.stringConstant).size() <= 64)
                    {
                        fact.literal = def.stringConstant;
                        fact.literalLoad = true;
                    }
                }
                else if (def.opcode == IrOpcode::Move && def.first >= first_ && def.first - first_ < offset)
                {
                    fact.literal = facts_[def.first - first_].literal;
                }
                else if (def.opcode == IrOpcode::ScalarToString && !fact.observed &&
                         fact.join != kInvalidIrInstructionId && isIntegerType(program.registerType(def.first)) &&
                         !facts_[def.first - first_].indirect && canDeferInteger(program, def, fact.join))
                {
                    fact.integer = def.first;
                }
            }
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] IrStringId literal(IrRegister reg) const noexcept
    {
        return reg >= first_ && reg - first_ < facts_.size() ? facts_[reg - first_].literal : kInvalidIrStringId;
    }

    [[nodiscard]] bool inlineField(IrRegister reg) const noexcept
    {
        if (literal(reg) == kInvalidIrStringId)
        {
            return false;
        }
        const auto& fact = facts_[reg - first_];
        return fact.literalLoad && fact.join != kInvalidIrInstructionId && !fact.observed;
    }

    [[nodiscard]] IrRegister integer(IrRegister reg) const noexcept
    {
        return reg >= first_ && reg - first_ < facts_.size() ? facts_[reg - first_].integer : kInvalidIrRegister;
    }

private:
    struct Fact
    {
        IrInstructionId definition = kInvalidIrInstructionId;
        IrStringId literal = kInvalidIrStringId;
        bool excluded = false;
        IrInstructionId join = kInvalidIrInstructionId;
        IrRegister integer = kInvalidIrRegister;
        bool indirect = false;
        bool observed = false;
        bool literalLoad = false;
    };

    // Integer conversion is total and allocates no storage. Borrow the scalar
    // only within one short, non-suspending instruction chain that preserves it.
    [[nodiscard]] static bool
    canDeferInteger(const TypedProgram& program, const IrInstruction& conversion, IrInstructionId join)
    {
        auto id = conversion.next;
        for (unsigned distance = 0; distance < 64 && id != kInvalidIrInstructionId; ++distance)
        {
            if (id == join)
            {
                return true;
            }
            const auto& instruction = program.instruction(id);
            if (instruction.result == conversion.first)
            {
                return false;
            }
            switch (instruction.opcode)
            {
            case IrOpcode::EndValueLifetime:
                if (instruction.first == conversion.first)
                {
                    return false;
                }
                break;
            case IrOpcode::Move:
            case IrOpcode::LoadI32:
            case IrOpcode::LoadString:
            case IrOpcode::LoadFloat:
            case IrOpcode::ScalarToString:
            case IrOpcode::ConvertIntegerChecked:
            case IrOpcode::ConvertNumericChecked:
            case IrOpcode::AddI32Checked:
            case IrOpcode::SubtractI32Checked:
            case IrOpcode::MultiplyI32Checked:
            case IrOpcode::DivideI32Checked:
            case IrOpcode::RemainderI32Checked:
            case IrOpcode::AddFloat:
            case IrOpcode::SubtractFloat:
            case IrOpcode::MultiplyFloat:
            case IrOpcode::DivideFloat:
            case IrOpcode::LibraryCall:
                break;
            default:
                return false;
            }
            id = instruction.next;
        }
        return false;
    }

    void exclude(IrRegister reg) noexcept
    {
        if (reg != kInvalidIrRegister)
        {
            facts_[reg - first_].excluded = true;
        }
    }

    void observe(IrRegister reg) noexcept
    {
        if (reg != kInvalidIrRegister)
        {
            facts_[reg - first_].observed = true;
        }
    }

    IrRegister first_ = kInvalidIrRegister;
    std::pmr::vector<Fact> facts_;
};
}
