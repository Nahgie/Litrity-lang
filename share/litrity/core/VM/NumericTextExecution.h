#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/OperationFailure.h"
#include "Runtime/StandardLibrary/NumericText.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeNumericText(const BytecodeProgram& program,
                                                                  const BytecodeInstruction& instruction,
                                                                  std::pmr::memory_resource* memory,
                                                                  Read&& read,
                                                                  Write&& write,
                                                                  Resolve&& resolve,
                                                                  Trap&& trap,
                                                                  Checkpoint checkpoint)
{
    using runtime::LibraryOperation;
    namespace numeric = runtime::stdlib;
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::NumericText ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 4 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("numeric text call is outside verified storage");
    }
    std::array<const VmValue*, 4> args{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("numeric text argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
        if ((*value)->type == ValueType::String && !(*value)->stringValue())
        {
            return invalid("numeric text string storage is invalid");
        }
    }
    const auto boolean = [&](bool value) -> std::expected<void, RuntimeTrap>
    {
        const auto destination = write(instruction.result, ValueType::Bool);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->scalar.setBoolean(value);
        return {};
    };
    const auto publish = [&](std::pmr::string value) -> std::expected<void, RuntimeTrap>
    {
        auto owned = std::allocate_shared<const std::pmr::string>(
            std::pmr::polymorphic_allocator<std::pmr::string>(memory), std::move(value));
        const auto destination = write(instruction.result, ValueType::String);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->stringValue() = std::move(owned);
        return {};
    };
    const auto parseFailure = [&](numeric::ParseError error) -> std::expected<void, RuntimeTrap>
    {
        switch (error)
        {
        case numeric::ParseError::InvalidText:
        case numeric::ParseError::OutOfRange:
            return boolean(false);
        case numeric::ParseError::InvalidArgument:
            return std::unexpected(
                trap(RuntimeTrapKind::InvalidArgument, instruction.range, "integer radix must be 2 through 36"));
        case numeric::ParseError::InternalFailure:
            throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                            "numeric text conversion failed"};
        }
        return invalid("numeric text kernel reported an invalid failure");
    };
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    const bool parsing = operation == LibraryOperation::IntegerTryParsePrefix ||
                         operation == LibraryOperation::IntegerTryParseNumberPrefix ||
                         operation == LibraryOperation::FloatTryParsePrefix ||
                         operation == LibraryOperation::FloatTryParseNumberPrefix ||
                         operation == LibraryOperation::FloatTryParseHex;
    const std::uint32_t output = operation == LibraryOperation::IntegerTryParsePrefix ? 2 : 1;
    auto scalarType = args[0]->type;
    if (parsing)
    {
        if (args[output]->referenceType >= program.referenceTypes.size())
        {
            return invalid("numeric text output reference metadata is invalid");
        }
        scalarType = program.referenceTypes[args[output]->referenceType].target.type;
    }
    const auto execute = [&]<class Number>() -> std::expected<void, RuntimeTrap>
    {
        if (parsing)
        {
            const auto parsed = [&]() -> std::expected<numeric::ParsedPrefix<Number>, numeric::ParseError>
            {
                const auto input = std::string_view(*args[0]->stringValue());
                if constexpr (std::is_floating_point_v<Number>)
                {
                    if (operation == LibraryOperation::FloatTryParseHex)
                    {
                        const auto value = numeric::parseHexFloat<Number>(input, checkpoint);
                        return value ? std::expected<numeric::ParsedPrefix<Number>, numeric::ParseError>{{*value, 0}}
                                     : std::unexpected(value.error());
                    }
                    if (operation == LibraryOperation::FloatTryParseNumberPrefix)
                    {
                        return numeric::parseNumberPrefix<Number>(input, checkpoint);
                    }
                    return numeric::parseFloatPrefix<Number>(input, checkpoint);
                }
                else
                {
                    if (operation == LibraryOperation::IntegerTryParseNumberPrefix)
                    {
                        return numeric::parseIntegerNumberPrefix<Number>(input, checkpoint);
                    }
                    return numeric::parseIntegerPrefix<Number>(
                        input, static_cast<std::uint32_t>(args[1]->scalar.unsignedInteger()), checkpoint);
                }
            }();
            if (!parsed)
            {
                return parseFailure(parsed.error());
            }
            const auto destination = resolve(*args[output], true);
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            if constexpr (std::is_floating_point_v<Number>)
            {
                (*destination)->scalar.setFloating(parsed->value);
            }
            else if constexpr (std::is_signed_v<Number>)
            {
                (*destination)->scalar.setSignedInteger(parsed->value);
            }
            else
            {
                (*destination)->scalar.setUnsignedInteger(parsed->value);
            }
            if (operation != LibraryOperation::FloatTryParseHex)
            {
                const auto consumed = resolve(*args[output + 1], true);
                if (!consumed)
                {
                    return std::unexpected(consumed.error());
                }
                (*consumed)->scalar.setUnsignedInteger(parsed->consumed);
            }
            return boolean(true);
        }
        numeric::NumericText shortText;
        if constexpr (std::is_floating_point_v<Number>)
        {
            const auto value = static_cast<Number>(args[0]->scalar.floating());
            if (operation != LibraryOperation::TextFormatHex)
            {
                const auto converted =
                    operation == LibraryOperation::TextFormatGeneral
                        ? numeric::generalText(value, static_cast<std::uint32_t>(args[1]->scalar.unsignedInteger()))
                        : numeric::decimalText(value,
                                               static_cast<std::uint32_t>(args[1]->scalar.unsignedInteger()),
                                               operation == LibraryOperation::TextFormatScientific);
                return publish(numeric::text_detail::create(numeric::decimalTextSize(converted),
                                                            memory,
                                                            [&](std::span<char> destination)
                                                            {
                                                                numeric::decimalTextTo(
                                                                    destination, converted, checkpoint);
                                                            }));
            }
            shortText = numeric::hexadecimalText(value);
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
            const auto converted =
                numeric::integerText(value, static_cast<std::uint32_t>(args[1]->scalar.unsignedInteger()));
            if (!converted)
            {
                return parseFailure(converted.error());
            }
            shortText = *converted;
        }
        return publish(numeric::text_detail::create(shortText.length,
                                                    memory,
                                                    [&](std::span<char> destination)
                                                    {
                                                        numeric::text_detail::copy(
                                                            destination, shortText.view(), checkpoint);
                                                    }));
    };
    switch (scalarType)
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
        return invalid("numeric text scalar type is invalid");
    }
}
} // namespace litrity::detail
