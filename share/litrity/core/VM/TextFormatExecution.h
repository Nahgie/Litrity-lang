#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/TextFormat.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeTextFormat(const BytecodeProgram& program,
                                                                 const BytecodeInstruction& instruction,
                                                                 std::pmr::memory_resource* memory,
                                                                 Read&& read,
                                                                 Write&& write,
                                                                 Resolve&& resolve,
                                                                 Trap&& trap,
                                                                 Checkpoint checkpoint)
{
    using runtime::LibraryOperation;
    namespace format = runtime::stdlib;
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto failure = [&]
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidArgument, instruction.range, "invalid text format style"));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::TextFormat ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 5 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("text format arguments are outside verified storage");
    }
    std::array<const VmValue*, 5> args{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("text format argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
    }
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    if (operation == LibraryOperation::TextNumberStyle)
    {
        if (instruction.result >= program.registerStructTypes.size())
        {
            return invalid("number style result metadata is invalid");
        }
        const auto type = program.registerStructTypes[instruction.result];
        if (type >= program.structTypes.size() ||
            program.structTypes[type].libraryKind != runtime::LibraryStructKind::TextNumberStyle ||
            program.structTypes[type].fields.size() != 6)
        {
            return invalid("number style result schema is invalid");
        }
        VmValue prepared;
        prepared.managed = VmManagedPayload(memory);
        auto& fields = prepared.fields();
        fields.resize(6);
        for (std::size_t index = 0; index < fields.size(); ++index)
        {
            const auto& metadata = program.structTypes[type].fields[index];
            fields[index].type = metadata.type;
            fields[index].enumType = metadata.enumType;
            fields[index].initialized = true;
        }
        fields[0].scalar.setUnsignedInteger(0);
        fields[1].scalar.setUnsignedInteger(1);
        fields[2].scalar.setCharacter(0x20);
        fields[3].scalar.setUnsignedInteger(0);
        fields[4].scalar.setBoolean(false);
        fields[5].scalar.setBoolean(false);
        const auto target = write(instruction.result, ValueType::Struct);
        if (!target)
        {
            return std::unexpected(target.error());
        }
        (*target)->managed = std::move(prepared.managed);
        return {};
    }
    const auto publish = [&](std::pmr::string value) -> std::expected<void, RuntimeTrap>
    {
        auto owned = std::allocate_shared<const std::pmr::string>(
            std::pmr::polymorphic_allocator<std::pmr::string>(memory), std::move(value));
        const auto target = write(instruction.result, ValueType::String);
        if (!target)
        {
            return std::unexpected(target.error());
        }
        (*target)->stringValue() = std::move(owned);
        return {};
    };
    const auto publishPlan = [&](const auto& plan) -> std::expected<void, RuntimeTrap>
    {
        if (!plan)
        {
            return failure();
        }
        return publish(format::text_detail::create(plan->layout.bytes,
                                                   memory,
                                                   [&](std::span<char> target)
                                                   {
                                                       format::formattedTextTo(target, *plan, checkpoint);
                                                   }));
    };
    if (operation == LibraryOperation::TextFormatString)
    {
        if (!args[0]->stringValue())
        {
            return invalid("text format input storage is invalid");
        }
        const auto input = std::string_view(*args[0]->stringValue());
        const auto plan =
            format::planStringFormat(input,
                                     args[1]->scalar.unsignedInteger(),
                                     args[2]->scalar.unsignedInteger(),
                                     static_cast<format::TextAlignment>(args[3]->scalar.unsignedInteger()),
                                     args[4]->scalar.character(),
                                     checkpoint,
                                     true);
        if (!plan)
        {
            return failure();
        }
        if (plan->inputBytes == input.size() && plan->layout.leftBytes == 0 && plan->layout.rightBytes == 0)
        {
            auto owned = args[0]->stringValue();
            const auto target = write(instruction.result, ValueType::String);
            if (!target)
            {
                return std::unexpected(target.error());
            }
            (*target)->stringValue() = std::move(owned);
            return {};
        }
        return publish(format::text_detail::create(plan->layout.bytes,
                                                   memory,
                                                   [&](std::span<char> target)
                                                   {
                                                       format::formattedTextTo(target, *plan, input, checkpoint);
                                                   }));
    }
    const auto& operand = *args[operation == LibraryOperation::TextFormatHexStyle ? 1 : 2];
    if (operation == LibraryOperation::TextFormatIntegerStyle && operand.type == ValueType::U64)
    {
        const auto radix = static_cast<std::uint32_t>(args[1]->scalar.unsignedInteger());
        const auto number = isSignedIntegerType(args[0]->type)
                                ? format::integerText(args[0]->scalar.signedInteger(), radix)
                                : format::integerText(args[0]->scalar.unsignedInteger(), radix);
        if (!number)
        {
            return failure();
        }
        const auto length = format::zeroPaddedIntegerSize(*number, operand.scalar.unsignedInteger());
        return publish(format::text_detail::create(length,
                                                   memory,
                                                   [&](std::span<char> target)
                                                   {
                                                       format::writeZeroPaddedInteger(target, *number, checkpoint);
                                                   }));
    }
    const auto source = resolve(operand, false);
    if (!source)
    {
        return std::unexpected(source.error());
    }
    const auto& fields = (*source)->fields();
    constexpr std::array<ValueType, 6> types{
        ValueType::U64, ValueType::U32, ValueType::Char, ValueType::U32, ValueType::Bool, ValueType::Bool};
    if (fields.size() != types.size())
    {
        return invalid("number style storage does not contain six fields");
    }
    for (std::size_t index = 0; index < fields.size(); ++index)
    {
        if (!fields[index].initialized || fields[index].type != types[index])
        {
            return invalid("number style storage contains an invalid field");
        }
    }
    const format::NumberStyle style{fields[0].scalar.unsignedInteger(),
                                    static_cast<format::TextAlignment>(fields[1].scalar.unsignedInteger()),
                                    fields[2].scalar.character(),
                                    static_cast<format::TextSign>(fields[3].scalar.unsignedInteger()),
                                    fields[4].scalar.boolean(),
                                    fields[5].scalar.boolean()};
    const auto execute = [&]<class Number>() -> std::expected<void, RuntimeTrap>
    {
        if constexpr (std::is_floating_point_v<Number>)
        {
            const auto value = static_cast<Number>(args[0]->scalar.floating());
            if (operation == LibraryOperation::TextFormatHexStyle)
            {
                return publishPlan(format::planHexFormat(value, style));
            }
            const auto kind = operation == LibraryOperation::TextFormatFixedStyle ? format::DecimalFormat::Fixed
                              : operation == LibraryOperation::TextFormatScientificStyle
                                  ? format::DecimalFormat::Scientific
                                  : format::DecimalFormat::General;
            return publishPlan(format::planDecimalFormat(
                value, static_cast<std::uint32_t>(args[1]->scalar.unsignedInteger()), kind, style));
        }
        else
        {
            const auto value = [&]
            {
                if constexpr (std::is_signed_v<Number>)
                {
                    return static_cast<Number>(args[0]->scalar.signedInteger());
                }
                else
                {
                    return static_cast<Number>(args[0]->scalar.unsignedInteger());
                }
            }();
            return publishPlan(
                format::planIntegerFormat(value, static_cast<std::uint32_t>(args[1]->scalar.unsignedInteger()), style));
        }
    };
    switch (args[0]->type)
    {
    case ValueType::I8:
        return execute.template operator()<std::int8_t>();
    case ValueType::I16:
        return execute.template operator()<std::int16_t>();
    case ValueType::I32:
        return execute.template operator()<std::int32_t>();
    case ValueType::I64:
        return execute.template operator()<std::int64_t>();
    case ValueType::U8:
        return execute.template operator()<std::uint8_t>();
    case ValueType::U16:
        return execute.template operator()<std::uint16_t>();
    case ValueType::U32:
        return execute.template operator()<std::uint32_t>();
    case ValueType::U64:
        return execute.template operator()<std::uint64_t>();
    case ValueType::F32:
        return execute.template operator()<float>();
    case ValueType::F64:
        return execute.template operator()<double>();
    default:
        return invalid("text format scalar type is invalid");
    }
}
} // namespace litrity::detail
