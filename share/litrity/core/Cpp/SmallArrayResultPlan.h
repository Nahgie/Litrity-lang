#pragma once

#include "Compiler/TypedIR.h"

#include <array>
#include <optional>

namespace litrity::cpp_detail
{
// Interpret one bounded path under an input guard. The empty case finds the
// zero extent and requires a zero result. For a certified local singleton the
// extent is supplied and the result must be an unchanged input parameter.
// The caller separately proves admission, frame, storage and work policies.
[[nodiscard]] inline std::optional<std::size_t>
tryArrayPathResult(const TypedProgram& program, IrFunctionId id, std::optional<std::size_t> singletonExtent)
{
    const auto& function = program.function(id);
    constexpr std::size_t maximumRegisters = 64;
    constexpr std::size_t maximumSteps = 256;
    if (function.kind != FunctionKind::Ordinary || !isIntegerType(function.returnType) ||
        function.returnEnumType != kInvalidIrEnumId || function.registerCount > maximumRegisters)
    {
        return std::nullopt;
    }
    enum class Kind : std::uint8_t
    {
        Unknown,
        Parameter,
        Zero,
        One,
    };

    struct Fact
    {
        Kind kind = Kind::Unknown;
        std::size_t parameter = 0;
        // -1 is a scalar. An array of length one carries its element's fact.
        int length = -1;
    };

    std::array<Fact, maximumRegisters> facts{};
    const auto reg = [&](IrRegister r) -> Fact&
    {
        return facts[r - function.firstRegister];
    };
    for (std::uint32_t offset = 0; offset < function.registerCount; ++offset)
    {
        const auto r = function.firstRegister + offset;
        const auto type = program.registerType(r);
        if (type == ValueType::DynamicArray)
        {
            const auto& element = program.arrayType(program.registerArrayType(r)).element;
            if (!isIntegerType(element.type) || element.enumType != kInvalidIrEnumId)
            {
                return std::nullopt;
            }
        }
        else if ((!isIntegerType(type) && type != ValueType::Bool) || program.registerEnumType(r) != kInvalidIrEnumId)
        {
            return std::nullopt;
        }
    }
    for (std::uint32_t index = 0; index < function.parameterCount; ++index)
    {
        const auto r = program.parameterRegister(function.parameterOffset + index);
        if (!isIntegerType(program.registerType(r)))
        {
            return std::nullopt;
        }
        reg(r) = {Kind::Parameter, index};
    }
    auto guard = singletonExtent;
    const auto scalar = [&](IrRegister r)
    {
        auto value = reg(r);
        if (value.kind == Kind::Parameter && guard == value.parameter)
        {
            value.kind = singletonExtent ? Kind::One : Kind::Zero;
        }
        return value;
    };
    // Verified IR supplies typed, function-local operands and explicit jumps.
    auto cursor = program.block(function.entryBlock).firstInstruction;
    for (std::size_t step = 0; step < maximumSteps && cursor != kInvalidIrInstructionId; ++step)
    {
        const auto& op = program.instruction(cursor);
        cursor = op.next;
        switch (op.opcode)
        {
        case IrOpcode::MakeArray:
            if (op.argumentCount != 0 || program.registerType(op.result) != ValueType::DynamicArray)
            {
                return std::nullopt;
            }
            reg(op.result) = {Kind::Unknown, 0, 0};
            break;
        case IrOpcode::Move:
            reg(op.result) = reg(op.first);
            break;
        case IrOpcode::EndValueLifetime:
            reg(op.first) = {};
            break;
        case IrOpcode::ArrayReserve:
            if (reg(op.first).length != 0)
            {
                return std::nullopt;
            }
            if (!guard && reg(op.second).kind == Kind::Parameter)
            {
                guard = reg(op.second).parameter;
            }
            if (scalar(op.second).kind != Kind::Zero && !(singletonExtent && scalar(op.second).kind == Kind::One))
            {
                return std::nullopt;
            }
            break;
        case IrOpcode::LoadI32:
        {
            const auto word = isUnsignedIntegerType(program.registerType(op.result))
                                  ? op.unsignedImmediate
                                  : static_cast<std::uint64_t>(op.immediate);
            reg(op.result) = {word == 0 ? Kind::Zero : (word == 1 ? Kind::One : Kind::Unknown)};
            break;
        }
        case IrOpcode::ArrayLength:
            if (reg(op.first).length < 0)
            {
                return std::nullopt;
            }
            reg(op.result) = {reg(op.first).length == 0 ? Kind::Zero : Kind::One};
            break;
        case IrOpcode::ArrayPush:
            if (!singletonExtent || reg(op.first).length != 0)
            {
                return std::nullopt;
            }
            reg(op.first) = scalar(op.second);
            reg(op.first).length = 1;
            break;
        case IrOpcode::LoadArrayElement:
            if (reg(op.first).length != 1 || scalar(op.second).kind != Kind::Zero)
            {
                return std::nullopt;
            }
            reg(op.result) = reg(op.first);
            reg(op.result).length = -1;
            break;
        case IrOpcode::BitwiseXorI32:
        case IrOpcode::AddI32Checked:
            if (scalar(op.first).kind == Kind::Zero)
            {
                reg(op.result) = scalar(op.second);
            }
            else if (scalar(op.second).kind == Kind::Zero)
            {
                reg(op.result) = scalar(op.first);
            }
            else
            {
                return std::nullopt;
            }
            break;
        case IrOpcode::MultiplyI32Checked:
            if (scalar(op.first).kind != Kind::Zero && scalar(op.second).kind != Kind::Zero)
            {
                return std::nullopt;
            }
            reg(op.result) = {Kind::Zero};
            break;
        case IrOpcode::LessI32:
        {
            const auto left = scalar(op.first).kind;
            const auto right = scalar(op.second).kind;
            if ((left != Kind::Zero && left != Kind::One) || (right != Kind::Zero && right != Kind::One))
            {
                return std::nullopt;
            }
            reg(op.result) = {left == Kind::Zero && right == Kind::One ? Kind::One : Kind::Zero};
            break;
        }
        case IrOpcode::JumpIfFalse:
            if (reg(op.first).kind == Kind::One)
            {
                break;
            }
            if (reg(op.first).kind != Kind::Zero)
            {
                return std::nullopt;
            }
            [[fallthrough]];
        case IrOpcode::Jump:
            cursor = program.block(op.target).firstInstruction;
            break;
        case IrOpcode::Return:
        {
            const auto result = scalar(op.first);
            if (singletonExtent)
            {
                return result.kind == Kind::Parameter ? std::optional{result.parameter} : std::nullopt;
            }
            return result.kind == Kind::Zero ? guard : std::nullopt;
        }
        default:
            return std::nullopt;
        }
    }
    return std::nullopt;
}

[[nodiscard]] inline std::optional<std::size_t> tryEmptyArrayZeroResult(const TypedProgram& program, IrFunctionId id)
{
    return tryArrayPathResult(program, id, std::nullopt);
}
}
