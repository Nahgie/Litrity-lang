#pragma once

#include "Compiler/TypedIR.h"

#include <cstddef>
#include <cstdint>
#include <stop_token>

namespace litrity::cpp_detail
{

// Borrow one caller-owned scalar array only through a closed leaf body. Another
// managed parameter/copy could observe the omitted retain at saturation, even
// without mutation. The original parameter failure and domain Ends remain.
class ReadOnlyParameterPlan
{
public:
    static constexpr std::size_t kMaximumRegisters = 64;
    static constexpr std::size_t kMaximumInstructions = 64;

    [[nodiscard]] bool
    prepare(const TypedProgram& program, IrFunctionId id, const std::stop_token& stop, bool enabled) noexcept
    {
        parameter_ = kInvalidIrRegister;
        parameterIndex_ = 0;
        capacityRead_ = false;
        const auto& function = program.function(id);
        if (!enabled || function.blockCount != 1 || function.parameterCount == 0 ||
            function.parameterCount > kMaximumRegisters || function.registerCount > kMaximumRegisters ||
            (function.returnType != ValueType::Void && !scalar(function.returnType)))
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
            const auto parameter = program.parameterRegister(function.parameterOffset + index);
            const auto type = program.registerType(parameter);
            if (type == ValueType::DynamicArray && candidate == kInvalidIrRegister &&
                scalar(program.arrayType(program.registerArrayType(parameter)).element.type))
            {
                candidate = parameter;
                candidateIndex = index;
            }
            else if (!scalar(type))
            {
                return true;
            }
        }
        if (candidate == kInvalidIrRegister)
        {
            return true;
        }
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            const auto value = function.firstRegister + index;
            if (stop.stop_requested())
            {
                return false;
            }
            if (value != candidate && !scalar(program.registerType(value)))
            {
                return true;
            }
        }
        std::size_t visited = 0;
        bool read = false;
        bool ended = false;
        bool returned = false;
        bool capacityRead = false;
        for (auto instruction = program.block(function.entryBlock).firstInstruction;
             instruction != kInvalidIrInstructionId;
             instruction = program.instruction(instruction).next)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto& value = program.instruction(instruction);
            if (++visited > kMaximumInstructions || returned || value.argumentCount != 0 || value.result == candidate ||
                value.second == candidate || value.third == candidate)
            {
                return true;
            }
            if (value.first == candidate)
            {
                if (ended)
                {
                    return true;
                }
                switch (value.opcode)
                {
                case IrOpcode::LoadArrayElement:
                case IrOpcode::ArrayLength:
                case IrOpcode::ArrayCapacity:
                    capacityRead |= value.opcode == IrOpcode::ArrayCapacity;
                    read = true;
                    break;
                case IrOpcode::EndValueLifetime:
                    ended = true;
                    break;
                default:
                    return true;
                }
            }
            else if (!pure(value.opcode))
            {
                return true;
            }
            returned = value.opcode == IrOpcode::Return;
        }
        if (read && ended && returned)
        {
            parameter_ = candidate;
            parameterIndex_ = candidateIndex;
            capacityRead_ = capacityRead;
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] bool borrowed(IrRegister value) const noexcept
    {
        return parameter_ != kInvalidIrRegister && value == parameter_;
    }

    [[nodiscard]] bool selected() const noexcept
    {
        return parameter_ != kInvalidIrRegister;
    }

    [[nodiscard]] std::uint32_t parameterIndex() const noexcept
    {
        return parameterIndex_;
    }

    [[nodiscard]] bool literalCompatible(const TypedProgram& program) const noexcept
    {
        if (!selected() || capacityRead_ || program.integerOverflowMode() != IntegerOverflowMode::Wrapping)
        {
            return false;
        }
        const auto& element = program.arrayType(program.registerArrayType(parameter_)).element;
        return isIntegerType(element.type) && element.enumType == kInvalidIrEnumId;
    }

private:
    [[nodiscard]] static bool scalar(ValueType type) noexcept
    {
        return isIntegerType(type) || isFloatingType(type) || type == ValueType::Bool || type == ValueType::Char;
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
        case IrOpcode::EndValueLifetime:
        case IrOpcode::Return:
            return true;
        default:
            return false;
        }
    }

    IrRegister parameter_ = kInvalidIrRegister;
    std::uint32_t parameterIndex_ = 0;
    bool capacityRead_ = false;
};

}
