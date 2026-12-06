#pragma once

#include "Compiler/TypedIR.h"

#include <cstdint>
#include <array>
#include <stop_token>

namespace litrity::cpp_detail
{

// A fixed-array foreach snapshot can read its original complete scalar owner
// only while a closed, effect-free region keeps that owner unchanged and live.
// This does not remove a bounds check, scalar operation, branch or domain End.
class FixedSnapshotPlan
{
public:
    static constexpr std::size_t kMaximumBlocks = 128;
    static constexpr std::size_t kMaximumRegisters = 1024;
    static constexpr std::size_t kMaximumInstructions = 2048;

    [[nodiscard]] bool prepare(const TypedProgram& program, IrFunctionId id, const std::stop_token& stop, bool enabled)
    {
        count_ = 0;
        const auto& function = program.function(id);
        if (!enabled || function.blockCount > kMaximumBlocks || function.registerCount > kMaximumRegisters)
        {
            return !stop.stop_requested();
        }
        bool hasFixedArray = false;
        for (std::uint32_t offset = 0; offset < function.registerCount; ++offset)
        {
            const auto type = program.registerType(function.firstRegister + offset);
            if (type == ValueType::Reference)
            {
                return !stop.stop_requested();
            }
            hasFixedArray |= type == ValueType::FixedArray;
        }
        // Selection requires fixed-array source and destination registers.
        // Reuse the reference scan to avoid both instruction walks when absent.
        if (!hasFixedArray)
        {
            return !stop.stop_requested();
        }
        std::size_t visited = 0;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            for (auto cursor = program.block(function.firstBlock + offset).firstInstruction;
                 cursor != kInvalidIrInstructionId;
                 cursor = program.instruction(cursor).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(cursor);
                if (++visited > kMaximumInstructions || value.argumentCount > kMaximumInstructions - visited)
                {
                    return true;
                }
                visited += value.argumentCount;
            }
        }
        for (std::uint32_t offset = 0; offset < function.blockCount && count_ < entries_.size(); ++offset)
        {
            const std::uint32_t block = function.firstBlock + offset;
            for (auto cursor = program.block(block).firstInstruction;
                 cursor != kInvalidIrInstructionId && count_ < entries_.size();
                 cursor = program.instruction(cursor).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto selected = select(program, function, block, cursor);
                if (selected.snapshot != kInvalidIrRegister)
                {
                    entries_[count_++] = selected;
                }
            }
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] IrRegister source(IrRegister snapshot) const noexcept
    {
        for (std::size_t index = 0; index < count_; ++index)
        {
            if (entries_[index].snapshot == snapshot)
            {
                return entries_[index].owner;
            }
        }
        return kInvalidIrRegister;
    }

private:
    struct Entry
    {
        IrRegister snapshot = kInvalidIrRegister;
        IrRegister owner = kInvalidIrRegister;
    };

    [[nodiscard]] static bool scalar(const TypedProgram& program, IrRegister value) noexcept
    {
        if (value == kInvalidIrRegister || program.registerEnumType(value) != kInvalidIrEnumId)
        {
            return false;
        }
        const auto type = program.registerType(value);
        return isIntegerType(type) || isFloatingType(type) || type == ValueType::Bool || type == ValueType::Char;
    }

    [[nodiscard]] static bool fixed(const TypedProgram& program, IrRegister value) noexcept
    {
        if (value == kInvalidIrRegister || program.registerType(value) != ValueType::FixedArray)
        {
            return false;
        }
        const auto& array = program.arrayType(program.registerArrayType(value));
        const auto type = array.element.type;
        return !array.dynamic && array.length <= 32 && array.element.enumType == kInvalidIrEnumId &&
               (isIntegerType(type) || isFloatingType(type) || type == ValueType::Bool || type == ValueType::Char);
    }

    [[nodiscard]] static bool pure(const TypedProgram& program, const IrInstruction& value) noexcept
    {
        std::uint32_t operands = 0;
        switch (value.opcode)
        {
        case IrOpcode::LoadI32:
        case IrOpcode::LoadFloat:
        case IrOpcode::LoadBool:
            break;
        case IrOpcode::Move:
        case IrOpcode::NegateI32Checked:
        case IrOpcode::NegateFloat:
        case IrOpcode::BitwiseNotI32:
        case IrOpcode::NotBool:
        case IrOpcode::ConvertIntegerChecked:
        case IrOpcode::ConvertNumericChecked:
            operands = 1;
            break;
        case IrOpcode::AddI32Checked:
        case IrOpcode::SubtractI32Checked:
        case IrOpcode::MultiplyI32Checked:
        case IrOpcode::DivideI32Checked:
        case IrOpcode::RemainderI32Checked:
        case IrOpcode::BitwiseAndI32:
        case IrOpcode::BitwiseOrI32:
        case IrOpcode::BitwiseXorI32:
        case IrOpcode::ShiftLeftChecked:
        case IrOpcode::ShiftRightChecked:
        case IrOpcode::AddFloat:
        case IrOpcode::SubtractFloat:
        case IrOpcode::MultiplyFloat:
        case IrOpcode::DivideFloat:
        case IrOpcode::EqualI32:
        case IrOpcode::NotEqualI32:
        case IrOpcode::LessI32:
        case IrOpcode::LessEqualI32:
        case IrOpcode::GreaterI32:
        case IrOpcode::GreaterEqualI32:
        case IrOpcode::EqualBool:
        case IrOpcode::NotEqualBool:
            operands = 2;
            break;
        default:
            return false;
        }
        return scalar(program, value.result) && (operands < 1 || scalar(program, value.first)) &&
               (operands < 2 || scalar(program, value.second));
    }

    template <std::size_t Size>
    [[nodiscard]] static bool
    sequence(const TypedProgram& program, IrInstructionId first, std::array<IrInstructionId, Size>& values) noexcept
    {
        for (auto& value : values)
        {
            if (first == kInvalidIrInstructionId)
            {
                return false;
            }
            value = first;
            first = program.instruction(first).next;
        }
        return first == kInvalidIrInstructionId;
    }

    [[nodiscard]] static Entry
    select(const TypedProgram& program, const IrFunction& function, IrBlockId preheader, IrInstructionId copy)
    {
        const auto& move = program.instruction(copy);
        if (move.opcode != IrOpcode::Move || !fixed(program, move.result) || !fixed(program, move.first) ||
            move.result == move.first ||
            program.registerArrayType(move.result) != program.registerArrayType(move.first))
        {
            return {};
        }
        const auto inFunction = [&](IrBlockId block)
        {
            return block >= function.firstBlock && block - function.firstBlock < function.blockCount &&
                   program.block(block).reachable;
        };
        std::array<IrInstructionId, 6> prefix{};
        if (!inFunction(preheader) || !sequence(program, copy, prefix))
        {
            return {};
        }
        const auto& zero = program.instruction(prefix[1]);
        const auto& one = program.instruction(prefix[2]);
        const auto& initial = program.instruction(prefix[3]);
        const auto& length = program.instruction(prefix[4]);
        const auto& entry = program.instruction(prefix[5]);
        const auto u64 = [&](IrRegister value)
        {
            return scalar(program, value) && program.registerType(value) == ValueType::U64;
        };
        if (zero.opcode != IrOpcode::LoadI32 || !u64(zero.result) || zero.unsignedImmediate != 0 ||
            one.opcode != IrOpcode::LoadI32 || !u64(one.result) || one.unsignedImmediate != 1 ||
            initial.opcode != IrOpcode::Move || initial.first != zero.result || !u64(initial.result) ||
            length.opcode != IrOpcode::ArrayLength || length.first != move.result || !u64(length.result) ||
            entry.opcode != IrOpcode::Jump || !inFunction(entry.target))
        {
            return {};
        }
        const auto header = entry.target;
        std::array<IrInstructionId, 3> head{};
        if (!sequence(program, program.block(header).firstInstruction, head))
        {
            return {};
        }
        const auto& compare = program.instruction(head[0]);
        const auto& branch = program.instruction(head[1]);
        const auto& jump = program.instruction(head[2]);
        if (compare.opcode != IrOpcode::LessI32 || compare.first != initial.result || compare.second != length.result ||
            branch.opcode != IrOpcode::JumpIfFalse || branch.first != compare.result || jump.opcode != IrOpcode::Jump ||
            !inFunction(branch.target) || !inFunction(jump.target))
        {
            return {};
        }
        const auto body = jump.target;
        const auto exit = branch.target;
        const auto loadId = program.block(body).firstInstruction;
        const auto& load = program.instruction(loadId);
        const auto& bodyEnd = program.instruction(program.block(body).lastInstruction);
        if (load.opcode != IrOpcode::LoadArrayElement || load.first != move.result || load.second != initial.result ||
            !scalar(program, load.result) || bodyEnd.opcode != IrOpcode::Jump || !inFunction(bodyEnd.target))
        {
            return {};
        }
        const auto latch = bodyEnd.target;
        const std::array blocks{preheader, header, body, latch, exit};
        for (std::size_t left = 0; left < blocks.size(); ++left)
        {
            for (std::size_t right = left + 1; right < blocks.size(); ++right)
            {
                if (blocks[left] == blocks[right])
                {
                    return {};
                }
            }
        }
        std::array<IrInstructionId, 3> tail{};
        if (!sequence(program, program.block(latch).firstInstruction, tail))
        {
            return {};
        }
        const auto& add = program.instruction(tail[0]);
        const auto& advance = program.instruction(tail[1]);
        const auto& back = program.instruction(tail[2]);
        if (add.opcode != IrOpcode::AddI32Checked || add.first != initial.result || add.second != one.result ||
            !u64(add.result) || advance.opcode != IrOpcode::Move || advance.first != add.result ||
            advance.result != initial.result || back.opcode != IrOpcode::Jump || back.target != header)
        {
            return {};
        }
        const std::array controls{zero.result, one.result, initial.result, length.result, compare.result, add.result};
        for (std::size_t left = 0; left < controls.size(); ++left)
        {
            for (std::size_t right = left + 1; right < controls.size(); ++right)
            {
                if (controls[left] == controls[right])
                {
                    return {};
                }
            }
        }
        for (auto cursor = loadId; cursor != program.block(body).lastInstruction;
             cursor = program.instruction(cursor).next)
        {
            const auto& value = program.instruction(cursor);
            if (cursor != loadId && !pure(program, value))
            {
                return {};
            }
            for (const auto control : controls)
            {
                if (value.result == control)
                {
                    return {};
                }
            }
        }
        const auto endId = program.block(exit).firstInstruction;
        const auto& end = program.instruction(endId);
        if (end.opcode != IrOpcode::EndValueLifetime || end.first != move.result || function.entryBlock == header ||
            function.entryBlock == body || function.entryBlock == latch || function.entryBlock == exit)
        {
            return {};
        }
        std::uint32_t ownerDefinitions = 0;
        std::uint32_t ownerEnds = 0;
        IrInstructionId definition = kInvalidIrInstructionId;
        for (std::uint32_t offset = 0; offset < function.parameterCount; ++offset)
        {
            const auto parameter = program.parameterRegister(function.parameterOffset + offset);
            if (parameter == move.first || parameter == move.result)
            {
                return {};
            }
        }
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const std::uint32_t block = function.firstBlock + offset;
            for (auto cursor = program.block(block).firstInstruction; cursor != kInvalidIrInstructionId;
                 cursor = program.instruction(cursor).next)
            {
                const auto& value = program.instruction(cursor);
                if (value.result == move.result && cursor != copy)
                {
                    return {};
                }
                if (value.result == move.first)
                {
                    ++ownerDefinitions;
                    definition = cursor;
                }
                if ((value.first == move.result && cursor != prefix[4] && cursor != loadId && cursor != endId) ||
                    value.second == move.result || value.third == move.result)
                {
                    return {};
                }
                if (value.first == move.first && value.opcode == IrOpcode::EndValueLifetime)
                {
                    ++ownerEnds;
                    if (block != exit || cursor == endId)
                    {
                        return {};
                    }
                }
                if (value.opcode == IrOpcode::Jump || value.opcode == IrOpcode::JumpIfFalse)
                {
                    if ((value.target == header && block != preheader && block != latch) ||
                        (value.target == body && block != header) || (value.target == latch && block != body) ||
                        (value.target == exit && block != header))
                    {
                        return {};
                    }
                }
                // Conservatively reject a snapshot in any register argument
                // table; these are the only producers/consumers of that table.
                switch (value.opcode)
                {
                case IrOpcode::MakeArray:
                case IrOpcode::MakeStruct:
                case IrOpcode::MakeMap:
                case IrOpcode::Call:
                case IrOpcode::NativeCall:
                case IrOpcode::HostCall:
                case IrOpcode::ConcatStrings:
                case IrOpcode::LibraryCall:
                case IrOpcode::FloatApproxEqual:
                case IrOpcode::MakeContainer:
                case IrOpcode::ContainerCall:
                case IrOpcode::GeneratorCreate:
                case IrOpcode::CreateOperation:
                case IrOpcode::SpawnOperation:
                    for (std::uint32_t argument = 0; argument < value.argumentCount; ++argument)
                    {
                        if (program.callArgument(value.argumentOffset + argument) == move.result)
                        {
                            return {};
                        }
                    }
                    break;
                default:
                    break;
                }
            }
        }
        if (ownerDefinitions != 1 || ownerEnds != 1)
        {
            return {};
        }
        const auto& produced = program.instruction(definition);
        if (produced.opcode == IrOpcode::MakeArray)
        {
            return {move.result, move.first};
        }
        if (produced.opcode != IrOpcode::Move || !fixed(program, produced.first))
        {
            return {};
        }
        // Only an adjacent scalar constructor may supply the sole owner write.
        // Independent IR verification supplies definite initialization/liveness;
        // this check additionally excludes parameters and fallible copy chains.
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            for (auto cursor = program.block(function.firstBlock + offset).firstInstruction;
                 cursor != kInvalidIrInstructionId;
                 cursor = program.instruction(cursor).next)
            {
                const auto& value = program.instruction(cursor);
                if (value.opcode == IrOpcode::MakeArray && value.result == produced.first && value.next == definition)
                {
                    return {move.result, move.first};
                }
            }
        }
        return {};
    }

    std::array<Entry, 8> entries_{};
    std::size_t count_ = 0;
};

}
