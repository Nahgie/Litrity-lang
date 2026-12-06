#pragma once

#include "Cpp/ScalarAggregatePlan.h"

#include <cstdint>
#include <array>

namespace litrity::cpp_detail
{

// A bounded, default-deny proof for the existing value-iteration shape. The
// snapshot owner is unchanged; only its effect-free scalar projection loop is
// versioned. Failed runtime admission retains every original checked label.
class ReadOnlyAggregateLoopPlan
{
public:
    static constexpr std::size_t kMaximumBodyInstructions = 64;

    struct Loop
    {
        IrBlockId body = kInvalidIrBlockId;
        IrBlockId latch = kInvalidIrBlockId;
        IrBlockId exit = kInvalidIrBlockId;
        IrRegister index = kInvalidIrRegister;
        IrRegister limit = kInvalidIrRegister;
        IrRegister step = kInvalidIrRegister;
        IrRegister condition = kInvalidIrRegister;
        IrInstructionId load = kInvalidIrInstructionId;
        IrInstructionId end = kInvalidIrInstructionId;
    };

    [[nodiscard]] static Loop select(const TypedProgram& program,
                                     IrFunctionId functionId,
                                     IrBlockId header,
                                     const ScalarAggregatePlan& aggregates) noexcept
    {
        if (program.integerOverflowMode() != IntegerOverflowMode::Wrapping)
        {
            return {};
        }
        const auto& function = program.function(functionId);
        const auto inFunction = [&](IrBlockId block)
        {
            return block >= function.firstBlock && block - function.firstBlock < function.blockCount &&
                   program.block(block).reachable;
        };
        std::array<IrInstructionId, 3> head{};
        if (!inFunction(header) || !threeInstructions(program, header, head))
        {
            return {};
        }
        const auto& compare = program.instruction(head[0]);
        const auto& branch = program.instruction(head[1]);
        const auto& jump = program.instruction(head[2]);
        if (compare.opcode != IrOpcode::LessI32 || !unsignedIndex(program, compare.first) ||
            !unsignedIndex(program, compare.second) || compare.first == compare.second ||
            branch.opcode != IrOpcode::JumpIfFalse || branch.first != compare.result || jump.opcode != IrOpcode::Jump ||
            !inFunction(branch.target) || !inFunction(jump.target) || branch.target == header ||
            jump.target == header || branch.target == jump.target)
        {
            return {};
        }
        const auto& body = program.block(jump.target);
        if (body.firstInstruction == kInvalidIrInstructionId)
        {
            return {};
        }
        const auto& load = program.instruction(body.firstInstruction);
        if (load.opcode != IrOpcode::LoadArrayElement || !aggregates.omitted(load.result) ||
            program.registerType(load.first) != ValueType::DynamicArray || load.second != compare.first ||
            !program.arrayType(program.registerArrayType(load.first)).dynamic)
        {
            return {};
        }
        const auto projection = ScalarAggregatePlan::projectedRead(program, load);
        if (projection.end == kInvalidIrInstructionId)
        {
            return {};
        }
        const auto next = program.instruction(projection.end).next;
        if (next == kInvalidIrInstructionId || next != body.lastInstruction ||
            program.instruction(next).opcode != IrOpcode::Jump)
        {
            return {};
        }
        const auto latchId = program.instruction(next).target;
        std::array<IrInstructionId, 3> latch{};
        if (!inFunction(latchId) || latchId == header || latchId == jump.target || latchId == branch.target ||
            !threeInstructions(program, latchId, latch))
        {
            return {};
        }
        const auto& add = program.instruction(latch[0]);
        const auto& move = program.instruction(latch[1]);
        const auto& back = program.instruction(latch[2]);
        if (add.opcode != IrOpcode::AddI32Checked || add.first != compare.first ||
            !unsignedIndex(program, add.second) || !unsignedIndex(program, add.result) ||
            move.opcode != IrOpcode::Move || move.first != add.result || move.result != compare.first ||
            back.opcode != IrOpcode::Jump || back.target != header)
        {
            return {};
        }
        const std::array invariant{compare.first, compare.second, add.second, compare.result};
        for (std::size_t left = 0; left < invariant.size(); ++left)
        {
            if (add.result == invariant[left])
            {
                return {};
            }
            for (std::size_t right = left + 1; right < invariant.size(); ++right)
            {
                if (invariant[left] == invariant[right])
                {
                    return {};
                }
            }
        }
        auto id = load.next;
        for (std::size_t visited = 0; id != kInvalidIrInstructionId && visited < kMaximumBodyInstructions; ++visited)
        {
            const auto& value = program.instruction(id);
            if (id == projection.end)
            {
                return {jump.target,
                        latchId,
                        branch.target,
                        compare.first,
                        compare.second,
                        add.second,
                        compare.result,
                        body.firstInstruction,
                        projection.end};
            }
            for (const auto reg : invariant)
            {
                if (value.result == reg)
                {
                    return {};
                }
            }
            if (value.opcode == IrOpcode::LoadStructField)
            {
                if (value.first != load.result || !plainInteger(program, value.result))
                {
                    return {};
                }
            }
            else if (!pureInteger(program, value))
            {
                // In particular, division, shifts, conversions, calls and
                // lifetime ends other than the omitted scratch can fail or
                // change a domain. They must not enter this fast region.
                return {};
            }
            id = value.next;
        }
        return {};
    }

private:
    [[nodiscard]] static bool plainInteger(const TypedProgram& program, IrRegister value) noexcept
    {
        return value != kInvalidIrRegister && isIntegerType(program.registerType(value)) &&
               program.registerEnumType(value) == kInvalidIrEnumId;
    }

    [[nodiscard]] static bool unsignedIndex(const TypedProgram& program, IrRegister value) noexcept
    {
        return plainInteger(program, value) && program.registerType(value) == ValueType::U64;
    }

public:
    [[nodiscard]] static bool pureInteger(const TypedProgram& program, const IrInstruction& value) noexcept
    {
        std::uint32_t operands = 0;
        switch (value.opcode)
        {
        case IrOpcode::LoadI32:
            break;
        case IrOpcode::Move:
        case IrOpcode::NegateI32Checked:
        case IrOpcode::BitwiseNotI32:
            operands = 1;
            break;
        case IrOpcode::AddI32Checked:
        case IrOpcode::SubtractI32Checked:
        case IrOpcode::MultiplyI32Checked:
        case IrOpcode::BitwiseAndI32:
        case IrOpcode::BitwiseOrI32:
        case IrOpcode::BitwiseXorI32:
            operands = 2;
            break;
        default:
            return false;
        }
        return plainInteger(program, value.result) && (operands < 1 || plainInteger(program, value.first)) &&
               (operands < 2 || plainInteger(program, value.second));
    }

private:
    [[nodiscard]] static bool
    threeInstructions(const TypedProgram& program, IrBlockId block, std::array<IrInstructionId, 3>& values) noexcept
    {
        auto id = program.block(block).firstInstruction;
        for (auto& value : values)
        {
            if (id == kInvalidIrInstructionId)
            {
                return false;
            }
            value = id;
            id = program.instruction(id).next;
        }
        return id == kInvalidIrInstructionId;
    }
};

}
