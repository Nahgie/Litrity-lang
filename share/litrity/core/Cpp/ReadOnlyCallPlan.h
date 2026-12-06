#pragma once

#include "Cpp/ExecutionPlan.h"
#include "Cpp/ReadOnlyParameterPlan.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <stop_token>

namespace litrity::cpp_detail
{

// Reuse only an original End's exclusive-valid observation. Unknown effects
// clear the caller's witness before execution; closed readonly callees cannot
// change the domain. No array value, index, owner or reference count is cached.
class ReadOnlyCallPlan
{
public:
    static constexpr std::size_t kMaximumRegisters = 64;
    static constexpr std::size_t kMaximumBlocks = 16;
    static constexpr std::size_t kMaximumInstructions = 256;
    static constexpr std::size_t kMaximumCalls = 16;

    [[nodiscard]] static bool prepareLeaf(const TypedProgram& program,
                                          IrFunctionId id,
                                          const ExecutionPlan& execution,
                                          IrFunctionId entry,
                                          const std::stop_token& stop,
                                          bool enabled,
                                          ReadOnlyParameterPlan& plan) noexcept
    {
        return plan.prepare(program,
                            id,
                            stop,
                            enabled && id != entry && program.function(id).kind == FunctionKind::Ordinary &&
                                !execution.framed(id));
    }

    [[nodiscard]] static bool leaf(const TypedProgram& program,
                                   IrFunctionId id,
                                   const ExecutionPlan& execution,
                                   IrFunctionId entry,
                                   const std::stop_token& stop,
                                   bool enabled,
                                   bool& selected) noexcept
    {
        selected = false;
        ReadOnlyParameterPlan plan;
        if (!prepareLeaf(program, id, execution, entry, stop, enabled, plan))
        {
            return false;
        }
        selected = plan.selected();
        return true;
    }

    [[nodiscard]] bool prepare(const TypedProgram& program,
                               IrFunctionId id,
                               const ExecutionPlan& execution,
                               IrFunctionId entry,
                               const std::stop_token& stop,
                               bool enabled) noexcept
    {
        count_ = 0;
        calls_.fill(kInvalidIrInstructionId);
        preserves_.fill(false);
        const auto& function = program.function(id);
        firstBlock_ = function.firstBlock;
        if (!enabled || function.kind != FunctionKind::Ordinary || execution.framed(id) ||
            function.registerCount > kMaximumRegisters || function.blockCount > kMaximumBlocks)
        {
            return !stop.stop_requested();
        }
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto value = function.firstRegister + index;
            const auto type = program.registerType(value);
            // Exclude the reference, aggregate and string region rewrites:
            // those emitters may skip several original instructions at once.
            // Scalar-array loop shortcuts are covered by block invalidation.
            if (!scalar(type) && (type != ValueType::DynamicArray ||
                                  !scalar(program.arrayType(program.registerArrayType(value)).element.type)))
            {
                return true;
            }
        }
        bool observesValidity = false;
        std::size_t visited = 0;
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            bool preserves = true;
            for (auto instruction = program.block(firstBlock_ + block).firstInstruction;
                 instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next)
            {
                if (stop.stop_requested())
                {
                    count_ = 0;
                    return false;
                }
                const auto& value = program.instruction(instruction);
                if (++visited > kMaximumInstructions || value.argumentCount > kMaximumInstructions - visited)
                {
                    count_ = 0;
                    return true;
                }
                visited += value.argumentCount;
                if (value.opcode == IrOpcode::Call && value.callee < program.functionCount())
                {
                    bool selected = false;
                    // The emitter supplies program-wide foreign/scheduling/
                    // publication and partitioning exclusions through enabled.
                    // Apply that same context to every candidate callee.
                    if (!leaf(program, value.callee, execution, entry, stop, enabled, selected))
                    {
                        count_ = 0;
                        return false;
                    }
                    if (selected)
                    {
                        if (count_ == calls_.size())
                        {
                            count_ = 0;
                            return true;
                        }
                        calls_[count_++] = instruction;
                    }
                }
                observesValidity |= value.opcode == IrOpcode::EndValueLifetime &&
                                    program.registerType(value.first) == ValueType::DynamicArray;
                preserves &= preservesInstruction(program, value, instruction);
            }
            preserves_[block] = preserves;
        }
        if (!observesValidity || stop.stop_requested())
        {
            count_ = 0;
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] bool enabled() const noexcept
    {
        return count_ != 0;
    }

    [[nodiscard]] bool call(IrInstructionId instruction) const noexcept
    {
        for (std::size_t index = 0; index < count_; ++index)
        {
            if (calls_[index] == instruction)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool preservesMemory(IrBlockId block) const noexcept
    {
        return block >= firstBlock_ && block - firstBlock_ < preserves_.size() && preserves_[block - firstBlock_];
    }

    [[nodiscard]] bool
    preservesInstruction(const TypedProgram& program, const IrInstruction& value, IrInstructionId id) const noexcept
    {
        if (value.opcode == IrOpcode::Call)
        {
            return call(id);
        }
        return pureScalarInstruction(program, value);
    }

    [[nodiscard]] static bool pureScalarInstruction(const TypedProgram& program, const IrInstruction& value) noexcept
    {
        if (value.argumentCount != 0)
        {
            return false;
        }
        if (value.opcode == IrOpcode::Move || value.opcode == IrOpcode::EndValueLifetime)
        {
            return scalar(program.registerType(value.first));
        }
        switch (value.opcode)
        {
        case IrOpcode::LoadI32:
        case IrOpcode::LoadBool:
        case IrOpcode::LoadFloat:
        case IrOpcode::LoadChar:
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
        case IrOpcode::ConvertNumericChecked:
        case IrOpcode::ConvertCharChecked:
        case IrOpcode::ValidateEnum:
        case IrOpcode::AddFloat:
        case IrOpcode::SubtractFloat:
        case IrOpcode::MultiplyFloat:
        case IrOpcode::DivideFloat:
        case IrOpcode::NegateFloat:
        case IrOpcode::EqualI32:
        case IrOpcode::NotEqualI32:
        case IrOpcode::LessI32:
        case IrOpcode::LessEqualI32:
        case IrOpcode::GreaterI32:
        case IrOpcode::GreaterEqualI32:
        case IrOpcode::EqualFloat:
        case IrOpcode::LessFloat:
        case IrOpcode::LessEqualFloat:
        case IrOpcode::GreaterFloat:
        case IrOpcode::GreaterEqualFloat:
        case IrOpcode::EqualChar:
        case IrOpcode::NotEqualChar:
        case IrOpcode::LessChar:
        case IrOpcode::LessEqualChar:
        case IrOpcode::GreaterChar:
        case IrOpcode::GreaterEqualChar:
        case IrOpcode::EqualBool:
        case IrOpcode::NotEqualBool:
        case IrOpcode::NotBool:
        case IrOpcode::Jump:
        case IrOpcode::JumpIfFalse:
        case IrOpcode::Return:
            return true;
        default:
            return false;
        }
    }

private:
    [[nodiscard]] static bool scalar(ValueType type) noexcept
    {
        return isIntegerType(type) || isFloatingType(type) || type == ValueType::Bool || type == ValueType::Char;
    }

    std::array<IrInstructionId, kMaximumCalls> calls_{};
    std::array<bool, kMaximumBlocks> preserves_{};
    IrBlockId firstBlock_ = kInvalidIrBlockId;
    std::size_t count_ = 0;
};

}
