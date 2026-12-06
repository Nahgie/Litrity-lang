#pragma once

#include <cstdint>

#include "Compiler/TypedIR.h"
#include "Cpp/ExecutionPlan.h"

#include <cstddef>
#include <stop_token>

namespace litrity::cpp_detail
{

// A tail-recursive scalar frame may call a bounded scalar leaf without creating
// a resumable continuation. The leaf retains its own logical admission/traps.
class ScalarTailCallPlan
{
public:
    [[nodiscard]] static bool scalarOperation(IrOpcode opcode) noexcept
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
        case IrOpcode::BitwiseNotI32:
        case IrOpcode::ShiftLeftChecked:
        case IrOpcode::ShiftRightChecked:
        case IrOpcode::ConvertIntegerChecked:
        case IrOpcode::EqualI32:
        case IrOpcode::NotEqualI32:
        case IrOpcode::LessI32:
        case IrOpcode::LessEqualI32:
        case IrOpcode::GreaterI32:
        case IrOpcode::GreaterEqualI32:
        case IrOpcode::EqualBool:
        case IrOpcode::NotEqualBool:
        case IrOpcode::NotBool:
        case IrOpcode::Jump:
        case IrOpcode::JumpIfFalse:
        case IrOpcode::Assert:
        case IrOpcode::Return:
            return true;
        default:
            return false;
        }
    }

    [[nodiscard]] static bool tailCall(const TypedProgram& program, const IrInstruction& instruction) noexcept
    {
        if (instruction.next == kInvalidIrInstructionId)
        {
            return false;
        }
        const auto& returned = program.instruction(instruction.next);
        return returned.opcode == IrOpcode::Return && returned.first == instruction.result &&
               returned.next == kInvalidIrInstructionId;
    }

    [[nodiscard]] static bool leaf(const TypedProgram& program,
                                   IrFunctionId id,
                                   std::uint32_t availableRegisters,
                                   const std::stop_token& stop) noexcept
    {
        const auto& function = program.function(id);
        const auto scalar = [](ValueType value)
        {
            return isIntegerType(value) || value == ValueType::Bool;
        };
        if (function.kind != FunctionKind::Ordinary || function.registerCount > availableRegisters ||
            function.blockCount > 128 || !scalar(function.returnType) || function.returnEnumType != kInvalidIrEnumId)
        {
            return false;
        }
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            const std::uint32_t value = function.firstRegister + index;
            if (!scalar(program.registerType(value)) || program.registerEnumType(value) != kInvalidIrEnumId)
            {
                return false;
            }
        }
        std::size_t visited = 0;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            for (auto instruction = program.block(function.firstBlock + offset).firstInstruction;
                 instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next)
            {
                if (stop.stop_requested() || ++visited > 1024)
                {
                    return false;
                }
                if (!scalarOperation(program.instruction(instruction).opcode))
                {
                    return false;
                }
            }
        }
        return !stop.stop_requested();
    }

    // Preserve the existing framed tail-loop proof independently of the
    // stricter exclusive invocation specialization and its caller graph.
    [[nodiscard]] static bool recursive(const TypedProgram& program,
                                        IrFunctionId id,
                                        const ExecutionPlan& execution,
                                        const std::stop_token& stop) noexcept
    {
        const auto& function = program.function(id);
        const auto scalar = [](ValueType value) noexcept
        {
            return isIntegerType(value) || value == ValueType::Bool;
        };
        if (!execution.framed(id) || function.kind != FunctionKind::Ordinary ||
            function.registerCount > ExecutionPlan::kMaximumDirectRegisters || !scalar(function.returnType) ||
            function.returnEnumType != kInvalidIrEnumId)
        {
            return false;
        }
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            const auto value = function.firstRegister + index;
            if (!scalar(program.registerType(value)) || program.registerEnumType(value) != kInvalidIrEnumId)
            {
                return false;
            }
        }
        bool recursive = false;
        for (std::uint32_t index = 0; index < function.blockCount; ++index)
        {
            const auto& block = program.block(function.firstBlock + index);
            if (!block.reachable)
            {
                continue;
            }
            for (auto cursor = block.firstInstruction; cursor != kInvalidIrInstructionId;
                 cursor = program.instruction(cursor).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& instruction = program.instruction(cursor);
                if (instruction.opcode != IrOpcode::Call)
                {
                    if (!scalarOperation(instruction.opcode))
                    {
                        return false;
                    }
                }
                else if (instruction.callee != id)
                {
                    if (execution.framed(instruction.callee) ||
                        !leaf(program,
                              instruction.callee,
                              ExecutionPlan::kMaximumDirectRegisters - function.registerCount,
                              stop))
                    {
                        return false;
                    }
                }
                else
                {
                    if (!tailCall(program, instruction))
                    {
                        return false;
                    }
                    recursive = true;
                }
            }
        }
        return recursive;
    }
};

}
