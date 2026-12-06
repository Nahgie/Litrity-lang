#pragma once

#include "Compiler/TypedIR.h"

#include <stop_token>

namespace litrity::cpp_detail
{

// A uniform, immutable local and a block-local copy whose accesses all name
// the same unmodified index each need only one scalar. The physical frame is
// still admitted at its original size. Checked accesses remain at their sites.
struct UniformFixedCopyPlan
{
    IrInstructionId make = kInvalidIrInstructionId;
    IrInstructionId snapshot = kInvalidIrInstructionId;
    IrInstructionId firstEnd = kInvalidIrInstructionId;
    IrRegister temporary = kInvalidIrRegister;
    IrRegister owner = kInvalidIrRegister;
    IrRegister copy = kInvalidIrRegister;

    [[nodiscard]] bool selected() const noexcept
    {
        return snapshot != kInvalidIrInstructionId;
    }

    [[nodiscard]] static UniformFixedCopyPlan
    analyze(const TypedProgram& program,
            const IrFunction& function,
            const std::stop_token& stop,
            IrInstructionId projectedRead = kInvalidIrInstructionId) noexcept
    {
        UniformFixedCopyPlan plan;
        if (function.kind != FunctionKind::Ordinary || function.entryBlock != function.firstBlock ||
            function.isInitializer || function.blockCount > 64 || function.registerCount > 256)
        {
            return {};
        }
        unsigned arrays = 0;
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            const auto type = program.registerType(function.firstRegister + index);
            if (type == ValueType::FixedArray)
            {
                ++arrays;
            }
            else if (!isIntegerType(type) && type != ValueType::Bool)
            {
                return {};
            }
        }
        if (arrays != 3)
        {
            return {};
        }
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            if (program.registerType(program.parameterRegister(function.parameterOffset + index)) ==
                ValueType::FixedArray)
            {
                return {};
            }
        }
        bool written = false;
        unsigned visited = 0;
        for (std::uint32_t index = 0; index < function.blockCount; ++index)
        {
            const auto& block = program.block(function.firstBlock + index);
            bool liveCopy = false;
            bool branched = false;
            IrRegister subscript = kInvalidIrRegister;
            for (auto cursor = block.firstInstruction; cursor != kInvalidIrInstructionId;
                 cursor = program.instruction(cursor).next)
            {
                if (++visited > 1024 || stop.stop_requested())
                {
                    return {};
                }
                const auto& op = program.instruction(cursor);
                if (op.opcode == IrOpcode::MakeArray)
                {
                    if (index != 0 || branched || plan.make != kInvalidIrInstructionId || op.argumentCount == 0 ||
                        op.argumentCount > 256 || op.next == kInvalidIrInstructionId)
                    {
                        return {};
                    }
                    const auto& array = program.arrayType(op.arrayType);
                    const auto& move = program.instruction(op.next);
                    if (array.dynamic || array.length != op.argumentCount || !isIntegerType(array.element.type) ||
                        move.opcode != IrOpcode::Move || move.first != op.result || move.result == op.result ||
                        move.next == kInvalidIrInstructionId)
                    {
                        return {};
                    }
                    const auto& end = program.instruction(move.next);
                    if (end.opcode != IrOpcode::EndValueLifetime || end.first != op.result)
                    {
                        return {};
                    }
                    for (std::uint32_t i = 1; i < op.argumentCount; ++i)
                    {
                        if (program.callArgument(op.argumentOffset + i) != program.callArgument(op.argumentOffset))
                        {
                            return {};
                        }
                    }
                    plan.make = cursor;
                    plan.temporary = op.result;
                    plan.owner = move.result;
                    plan.firstEnd = move.next;
                    cursor = move.next;
                    continue;
                }
                // The sole copy begins and ends in one block with no interior
                // control transfer. No reference, call, or other domain effect
                // may observe either physical object or invalidate exclusivity.
                if (op.opcode == IrOpcode::Move && op.first == plan.owner && plan.owner != kInvalidIrRegister)
                {
                    if (plan.selected() || op.result == plan.owner || op.result == plan.temporary)
                    {
                        return {};
                    }
                    plan.snapshot = cursor;
                    plan.copy = op.result;
                    liveCopy = true;
                    continue;
                }
                if (op.opcode == IrOpcode::LoadArrayElement || op.opcode == IrOpcode::StoreArrayElement)
                {
                    const bool store = op.opcode == IrOpcode::StoreArrayElement;
                    if (plan.make == kInvalidIrInstructionId || !isIntegerType(program.registerType(op.second)))
                    {
                        return {};
                    }
                    if (liveCopy && op.first == plan.copy)
                    {
                        if ((subscript != kInvalidIrRegister && subscript != op.second) ||
                            (!store && op.result == op.second))
                        {
                            return {};
                        }
                        subscript = op.second;
                        written |= store;
                    }
                    else if (op.first != plan.owner || store ||
                             (liveCopy && subscript != kInvalidIrRegister && op.result == subscript))
                    {
                        return {};
                    }
                    continue;
                }
                // The caller has already proved this instruction returns exactly copy[subscript].
                if (cursor == projectedRead && liveCopy && subscript != kInvalidIrRegister &&
                    op.opcode == IrOpcode::Call && op.argumentCount == 2 &&
                    program.callArgument(op.argumentOffset) == plan.copy &&
                    program.callArgument(op.argumentOffset + 1) == subscript && op.result != subscript)
                {
                    continue;
                }
                if (op.opcode == IrOpcode::EndValueLifetime)
                {
                    if (liveCopy && op.first == plan.copy)
                    {
                        liveCopy = false;
                        continue;
                    }
                    if (plan.owner == kInvalidIrRegister || op.first != plan.owner ||
                        op.next == kInvalidIrInstructionId || program.instruction(op.next).opcode != IrOpcode::Return)
                    {
                        return {};
                    }
                    continue;
                }
                if (op.opcode == IrOpcode::Jump || op.opcode == IrOpcode::JumpIfFalse || op.opcode == IrOpcode::Return)
                {
                    if (liveCopy)
                    {
                        return {};
                    }
                    branched = true;
                }
                else if (!scalarInstruction(op.opcode))
                {
                    return {};
                }
                for (const auto reg : {op.first, op.second, op.third, op.result})
                {
                    if (reg != kInvalidIrRegister && program.registerType(reg) == ValueType::FixedArray)
                    {
                        return {};
                    }
                }
                if (liveCopy && subscript != kInvalidIrRegister && op.result == subscript)
                {
                    return {};
                }
            }
            if (liveCopy)
            {
                return {};
            }
        }
        return written ? plan : UniformFixedCopyPlan{};
    }

private:
    [[nodiscard]] static bool scalarInstruction(IrOpcode opcode) noexcept
    {
        switch (opcode)
        {
        case IrOpcode::LoadI32:
        case IrOpcode::LoadBool:
        case IrOpcode::Move:
        case IrOpcode::AddI32Checked:
        case IrOpcode::SubtractI32Checked:
        case IrOpcode::MultiplyI32Checked:
        case IrOpcode::DivideI32Checked:
        case IrOpcode::RemainderI32Checked:
        case IrOpcode::NegateI32Checked:
        case IrOpcode::BitwiseAndI32:
        case IrOpcode::BitwiseOrI32:
        case IrOpcode::BitwiseXorI32:
        case IrOpcode::LessI32:
        case IrOpcode::LessEqualI32:
        case IrOpcode::GreaterI32:
        case IrOpcode::GreaterEqualI32:
        case IrOpcode::EqualI32:
        case IrOpcode::NotEqualI32:
            return true;
        default:
            return false;
        }
    }
};

}
