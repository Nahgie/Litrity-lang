#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/IntegerConversion.h"
#include "Runtime/LibraryOperation.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap>
[[nodiscard]] std::expected<void, RuntimeTrap> executeIntegerConversion(const BytecodeProgram& program,
                                                                        const BytecodeInstruction& instruction,
                                                                        Read&& read,
                                                                        Write&& write,
                                                                        Resolve&& resolve,
                                                                        Trap&& trap)
{
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    if (instruction.fieldIndex != static_cast<std::uint32_t>(runtime::LibraryOperation::IntegerTryFromExact) ||
        instruction.argumentCount != 2 || instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("exact integer conversion is outside verified storage");
    }
    std::array<const VmValue*, 2> arguments{};
    for (std::uint32_t index = 0; index < 2; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("exact integer conversion argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        arguments[index] = *value;
    }
    if ((!isIntegerType(arguments[0]->type) && !isFloatingType(arguments[0]->type)) ||
        arguments[1]->type != ValueType::Reference || arguments[1]->referenceType >= program.referenceTypes.size())
    {
        return invalid("exact integer conversion payload metadata is invalid");
    }
    const auto execute = [&]<class Integer>() -> std::expected<void, RuntimeTrap>
    {
        Integer converted{};
        const bool success = isFloatingType(arguments[0]->type)
                                 ? runtime::tryConvertIntegerExact(arguments[0]->scalar.floating(), converted)
                             : isUnsignedIntegerType(arguments[0]->type)
                                 ? runtime::tryConvertIntegerExact(arguments[0]->scalar.unsignedInteger(), converted)
                                 : runtime::tryConvertIntegerExact(arguments[0]->scalar.signedInteger(), converted);
        if (success)
        {
            const auto output = resolve(*arguments[1], true);
            if (!output)
            {
                return std::unexpected(output.error());
            }
            if constexpr (std::is_signed_v<Integer>)
            {
                (*output)->scalar.setSignedInteger(converted);
            }
            else
            {
                (*output)->scalar.setUnsignedInteger(converted);
            }
        }
        const auto result = write(instruction.result, ValueType::Bool);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        (*result)->scalar.setBoolean(success);
        return {};
    };
    switch (program.referenceTypes[arguments[1]->referenceType].target.type)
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
    default:
        return invalid("exact integer conversion output type is invalid");
    }
}
} // namespace litrity::detail
