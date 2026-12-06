#pragma once

#include <cstdint>

#include "Compiler/TypedIR.h"

#include <array>
#include <stop_token>

namespace litrity::cpp_detail
{

// Closed local owner groups may be empty or have one fixed positive extent.
// Every owner-producing/consuming instruction is checked; a new opcode rejects
// by default. The ordinary DynamicArray remains the fallback representation.
class BoundedCowArrayPlan
{
public:
    static constexpr std::size_t kMaximumOwners = 32;
    static constexpr std::size_t kMaximumRegisters = 1024;
    static constexpr std::size_t kMaximumInstructions = 2048;
    static constexpr std::size_t kMaximumBlocks = 128;

    [[nodiscard]] bool prepare(const TypedProgram& program, IrFunctionId id, const std::stop_token& stop, bool enabled)
    {
        count_ = 0;
        firstStore_ = kInvalidIrRegister;
        const auto& function = program.function(id);
        if (!enabled || program.integerOverflowMode() != IntegerOverflowMode::Wrapping ||
            function.kind != FunctionKind::Ordinary || function.registerCount > kMaximumRegisters ||
            function.blockCount > kMaximumBlocks ||
            (function.returnType != ValueType::Void && !scalar(function.returnType)))
        {
            return !stop.stop_requested();
        }
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            const std::uint32_t value = function.firstRegister + index;
            const auto type = program.registerType(value);
            if (type == ValueType::DynamicArray)
            {
                const auto& element = program.arrayType(program.registerArrayType(value)).element;
                if (count_ == entries_.size() || !isIntegerType(element.type) || element.enumType != kInvalidIrEnumId)
                {
                    return reject(stop);
                }
                entries_[count_] = Entry{value, static_cast<std::uint32_t>(count_), 0, false};
                ++count_;
            }
            else if (!scalar(type))
            {
                // Includes every reference, aggregate, managed value and cursor.
                return reject(stop);
            }
        }
        if (count_ == 0)
        {
            return !stop.stop_requested();
        }
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            if (owner(program.parameterRegister(function.parameterOffset + index)) != kNoOwner)
            {
                return reject(stop);
            }
        }
        std::size_t visited = 0;
        // Connect all copy edges before attaching extent facts to their groups.
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            if (stop.stop_requested())
            {
                count_ = 0;
                return false;
            }
            for (auto instruction = program.block(function.firstBlock + offset).firstInstruction;
                 instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next)
            {
                const auto& value = program.instruction(instruction);
                if (++visited > kMaximumInstructions || value.argumentCount != 0)
                {
                    return reject(stop);
                }
                if (value.opcode == IrOpcode::Move)
                {
                    const auto from = owner(value.first);
                    const auto to = owner(value.result);
                    if ((from == kNoOwner) != (to == kNoOwner))
                    {
                        return reject(stop);
                    }
                    if (from != kNoOwner)
                    {
                        if (program.registerArrayType(value.first) != program.registerArrayType(value.result))
                        {
                            return reject(stop);
                        }
                        entries_[group(to)].parent = group(from);
                    }
                }
            }
        }
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            if (stop.stop_requested())
            {
                count_ = 0;
                return false;
            }
            for (auto instruction = program.block(function.firstBlock + offset).firstInstruction;
                 instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next)
            {
                const auto& value = program.instruction(instruction);
                if (!admit(program, function, value))
                {
                    return reject(stop);
                }
            }
        }
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto& root = entries_[group(static_cast<std::uint32_t>(index))];
            if (!root.emptyOrigin || root.capacity == 0)
            {
                return reject(stop);
            }
            entries_[index].capacity = root.capacity;
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] std::uint64_t capacity(IrRegister value) const noexcept
    {
        const auto index = owner(value);
        return index == kNoOwner ? 0 : entries_[index].capacity;
    }

    [[nodiscard]] IrRegister firstStore() const noexcept
    {
        return count_ == 0 ? kInvalidIrRegister : firstStore_;
    }

private:
    static constexpr auto kNoOwner = static_cast<std::uint32_t>(-1);

    struct Entry
    {
        IrRegister value;
        std::uint32_t parent;
        std::uint64_t capacity;
        bool emptyOrigin;
    };

    std::array<Entry, kMaximumOwners> entries_;
    std::size_t count_ = 0;
    IrRegister firstStore_ = kInvalidIrRegister;

    [[nodiscard]] bool reject(const std::stop_token& stop) noexcept
    {
        count_ = 0;
        return !stop.stop_requested();
    }

    [[nodiscard]] static bool scalar(ValueType type) noexcept
    {
        return isIntegerType(type) || type == ValueType::Bool || type == ValueType::Char;
    }

    [[nodiscard]] std::uint32_t owner(IrRegister value) const noexcept
    {
        for (std::uint32_t index = 0; index < count_; ++index)
        {
            if (entries_[index].value == value)
            {
                return index;
            }
        }
        return kNoOwner;
    }

    [[nodiscard]] std::uint32_t group(std::uint32_t index) const noexcept
    {
        while (entries_[index].parent != index)
        {
            index = entries_[index].parent;
        }
        return index;
    }

    [[nodiscard]] static std::uint64_t
    constant(const TypedProgram& program, const IrFunction& function, IrRegister value) noexcept
    {
        if (value == kInvalidIrRegister || !isIntegerType(program.registerType(value)) ||
            program.registerEnumType(value) != kInvalidIrEnumId)
        {
            return 0;
        }
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            if (program.parameterRegister(function.parameterOffset + index) == value)
            {
                return 0;
            }
        }
        std::uint64_t result = 0;
        std::size_t definitions = 0;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            for (auto instruction = program.block(function.firstBlock + offset).firstInstruction;
                 instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next)
            {
                const auto& current = program.instruction(instruction);
                // StoreArrayElement.result is its input value, not a definition.
                if (current.result == value && current.opcode != IrOpcode::StoreArrayElement)
                {
                    if (++definitions != 1 || current.opcode != IrOpcode::LoadI32)
                    {
                        return 0;
                    }
                    if (isSignedIntegerType(program.registerType(value)))
                    {
                        if (current.immediate <= 0)
                        {
                            return 0;
                        }
                        result = static_cast<std::uint64_t>(current.immediate);
                    }
                    else
                    {
                        result = current.unsignedImmediate;
                    }
                }
            }
        }
        return result;
    }

    [[nodiscard]] bool admit(const TypedProgram& program, const IrFunction& function, const IrInstruction& value)
    {
        const auto first = owner(value.first);
        const auto result = owner(value.result);
        if (owner(value.second) != kNoOwner || owner(value.third) != kNoOwner)
        {
            return false;
        }
        switch (value.opcode)
        {
        case IrOpcode::MakeArray:
            if (result == kNoOwner || first != kNoOwner || value.argumentCount != 0)
            {
                return false;
            }
            entries_[group(result)].emptyOrigin = true;
            return true;
        case IrOpcode::Move:
            return (first == kNoOwner) == (result == kNoOwner);
        case IrOpcode::ArrayResize:
        {
            if (first == kNoOwner || result != kNoOwner)
            {
                return false;
            }
            const auto extent = constant(program, function, value.second);
            const auto type = program.arrayType(program.registerArrayType(value.first)).element.type;
            const std::uint32_t bytes = integerBitWidth(type) / 8;
            auto& root = entries_[group(first)];
            if (bytes == 0 || extent == 0 || extent > 256 / bytes || (root.capacity != 0 && root.capacity != extent))
            {
                return false;
            }
            root.capacity = extent;
            return true;
        }
        case IrOpcode::StoreArrayElement:
            if (firstStore_ == kInvalidIrRegister)
            {
                firstStore_ = value.first;
            }
            [[fallthrough]];
        case IrOpcode::LoadArrayElement:
        case IrOpcode::ArrayLength:
        case IrOpcode::ArrayCapacity:
            return first != kNoOwner && result == kNoOwner;
        case IrOpcode::EndValueLifetime:
            return result == kNoOwner;
        case IrOpcode::LoadI32:
        case IrOpcode::LoadBool:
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
        case IrOpcode::ConvertCharChecked:
        case IrOpcode::ValidateEnum:
        case IrOpcode::EqualI32:
        case IrOpcode::NotEqualI32:
        case IrOpcode::LessI32:
        case IrOpcode::LessEqualI32:
        case IrOpcode::GreaterI32:
        case IrOpcode::GreaterEqualI32:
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
        case IrOpcode::Assert:
        case IrOpcode::Return:
            return first == kNoOwner && result == kNoOwner;
        default:
            return false;
        }
    }
};

}
