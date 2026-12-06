#pragma once

#include "Compiler/TypedIR.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <stop_token>

namespace litrity::cpp_detail
{

// A closed scalar leaf may observe one immutable caller-owned fixed array.
// Entry-prefix copies are aliases only after the original parameter-copy
// validation. The emitter retains logical admission and every domain End.
class FixedReadOnlyParameterPlan
{
public:
    static constexpr std::size_t kMaximumRegisters = 64;
    static constexpr std::size_t kMaximumBlocks = 128;
    static constexpr std::size_t kMaximumInstructions = 1024;

    [[nodiscard]] bool
    prepare(const TypedProgram& program, IrFunctionId id, const std::stop_token& stop, bool enabled) noexcept
    {
        parameter_ = kInvalidIrRegister;
        parameterIndex_ = 0;
        sources_.fill(kInvalidIrRegister);
        const auto& function = program.function(id);
        first_ = function.firstRegister;
        count_ = function.registerCount;
        if (!enabled || function.kind != FunctionKind::Ordinary || function.parameterCount == 0 ||
            function.parameterCount > kMaximumRegisters || function.registerCount > kMaximumRegisters ||
            function.blockCount == 0 || function.blockCount > kMaximumBlocks ||
            (function.returnType != ValueType::Void && !scalar(function.returnType)) ||
            function.returnEnumType != kInvalidIrEnumId)
        {
            return !stop.stop_requested();
        }
        IrRegister candidate = kInvalidIrRegister;
        std::uint32_t candidateIndex = 0;
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto value = program.parameterRegister(function.parameterOffset + index);
            if (fixed(program, value) && candidate == kInvalidIrRegister)
            {
                candidate = value;
                candidateIndex = index;
            }
            else if (!scalarRegister(program, value))
            {
                return true;
            }
        }
        if (candidate == kInvalidIrRegister)
        {
            return !stop.stop_requested();
        }
        const auto array = program.registerArrayType(candidate);
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            const auto value = first_ + index;
            if (stop.stop_requested())
            {
                return false;
            }
            if (!scalarRegister(program, value) &&
                (!fixed(program, value) || program.registerArrayType(value) != array))
            {
                return true;
            }
        }

        std::array<IrRegister, kMaximumRegisters> aliases;
        aliases.fill(kInvalidIrRegister);
        aliases[candidate - first_] = candidate;
        bool prefix = true;
        std::size_t prefixInstructions = 0;
        const auto& entry = program.block(function.entryBlock);
        for (auto id = entry.firstInstruction; id != kInvalidIrInstructionId; id = program.instruction(id).next)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto& value = program.instruction(id);
            if (++prefixInstructions > kMaximumInstructions)
            {
                return true;
            }
            if (isArray(program, value.result))
            {
                if (!prefix || value.opcode != IrOpcode::Move || value.result == candidate || !contains(value.first) ||
                    aliases[value.first - first_] != candidate || aliases[value.result - first_] != kInvalidIrRegister)
                {
                    return true;
                }
                aliases[value.result - first_] = candidate;
            }
            prefix &= value.opcode != IrOpcode::Jump && value.opcode != IrOpcode::JumpIfFalse &&
                      value.opcode != IrOpcode::Return &&
                      !(value.opcode == IrOpcode::EndValueLifetime && isArray(program, value.first));
        }

        std::array<std::uint8_t, kMaximumRegisters> definitions{};
        std::size_t visited = 0;
        bool read = false;
        bool returned = false;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const auto blockId = function.firstBlock + offset;
            const auto& block = program.block(blockId);
            if (!block.reachable)
            {
                return !stop.stop_requested();
            }
            bool endedArrays = false;
            for (auto cursor = block.firstInstruction; cursor != kInvalidIrInstructionId;
                 cursor = program.instruction(cursor).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(cursor);
                if (++visited > kMaximumInstructions || value.argumentCount != 0 || isArray(program, value.second) ||
                    isArray(program, value.third))
                {
                    return true;
                }
                if (endedArrays && (value.opcode == IrOpcode::Jump || value.opcode == IrOpcode::JumpIfFalse ||
                                    isArray(program, value.result) ||
                                    (isArray(program, value.first) && value.opcode != IrOpcode::EndValueLifetime)))
                {
                    // Array Ends are a terminal scalar-return suffix. No
                    // later path may read or revive an ended owner or alias.
                    return true;
                }
                if ((value.opcode == IrOpcode::Jump || value.opcode == IrOpcode::JumpIfFalse) &&
                    value.target == function.entryBlock)
                {
                    // The once-only alias prefix must dominate every use and
                    // must never execute again after an owner's End.
                    return true;
                }
                if (isArray(program, value.result))
                {
                    if (blockId != function.entryBlock || value.opcode != IrOpcode::Move || value.result == candidate ||
                        ++definitions[value.result - first_] != 1 || aliases[value.result - first_] != candidate)
                    {
                        return true;
                    }
                }
                if (isArray(program, value.first))
                {
                    if (aliases[value.first - first_] != candidate)
                    {
                        return true;
                    }
                    switch (value.opcode)
                    {
                    case IrOpcode::Move:
                        if (!isArray(program, value.result))
                        {
                            return true;
                        }
                        break;
                    case IrOpcode::LoadArrayElement:
                    case IrOpcode::ArrayLength:
                        read = true;
                        break;
                    case IrOpcode::EndValueLifetime:
                        endedArrays = true;
                        break;
                    default:
                        return true;
                    }
                }
                else if (!pure(value.opcode))
                {
                    return true;
                }
                returned |= value.opcode == IrOpcode::Return;
            }
        }
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            const auto value = first_ + index;
            if (isArray(program, value) &&
                (aliases[index] != candidate || (value != candidate && definitions[index] != 1)))
            {
                return !stop.stop_requested();
            }
        }
        if (read && returned && !stop.stop_requested())
        {
            parameter_ = candidate;
            parameterIndex_ = candidateIndex;
            sources_ = aliases;
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] bool selected() const noexcept
    {
        return parameter_ != kInvalidIrRegister;
    }

    [[nodiscard]] IrRegister parameter() const noexcept
    {
        return parameter_;
    }

    [[nodiscard]] std::uint32_t parameterIndex() const noexcept
    {
        return parameterIndex_;
    }

    [[nodiscard]] bool borrowed(IrRegister value) const noexcept
    {
        return source(value) != kInvalidIrRegister;
    }

    [[nodiscard]] IrRegister source(IrRegister value) const noexcept
    {
        return selected() && contains(value) ? sources_[value - first_] : kInvalidIrRegister;
    }

private:
    [[nodiscard]] bool contains(IrRegister value) const noexcept
    {
        return value >= first_ && value - first_ < count_;
    }

    [[nodiscard]] bool isArray(const TypedProgram& program, IrRegister value) const noexcept
    {
        return contains(value) && program.registerType(value) == ValueType::FixedArray;
    }

    [[nodiscard]] static bool scalar(ValueType type) noexcept
    {
        return isIntegerType(type) || isFloatingType(type) || type == ValueType::Bool || type == ValueType::Char;
    }

    [[nodiscard]] static bool scalarRegister(const TypedProgram& program, IrRegister value) noexcept
    {
        return scalar(program.registerType(value)) && program.registerEnumType(value) == kInvalidIrEnumId;
    }

    [[nodiscard]] static bool fixed(const TypedProgram& program, IrRegister value) noexcept
    {
        if (program.registerType(value) != ValueType::FixedArray)
        {
            return false;
        }
        const auto& array = program.arrayType(program.registerArrayType(value));
        return !array.dynamic && scalar(array.element.type) && array.element.enumType == kInvalidIrEnumId;
    }

    [[nodiscard]] static bool pure(IrOpcode opcode) noexcept
    {
        switch (opcode)
        {
        case IrOpcode::LoadI32:
        case IrOpcode::LoadBool:
        case IrOpcode::LoadFloat:
        case IrOpcode::LoadChar:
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
        case IrOpcode::ConvertNumericChecked:
        case IrOpcode::ConvertCharChecked:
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
        case IrOpcode::EndValueLifetime:
        case IrOpcode::Return:
            return true;
        default:
            return false;
        }
    }

    IrRegister first_ = kInvalidIrRegister;
    std::uint32_t count_ = 0;
    IrRegister parameter_ = kInvalidIrRegister;
    std::uint32_t parameterIndex_ = 0;
    std::array<IrRegister, kMaximumRegisters> sources_{};
};

}
