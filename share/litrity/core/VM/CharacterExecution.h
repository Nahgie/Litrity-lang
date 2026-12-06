#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/CharacterFunctions.h"
#include "Runtime/UnicodeCore.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

namespace litrity::detail
{
template <class Read, class Write, class Trap>
[[nodiscard]] std::expected<void, RuntimeTrap> executeCharacter(
    const BytecodeProgram& program, const BytecodeInstruction& instruction, Read&& read, Write&& write, Trap&& trap)
{
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::Character || instruction.argumentCount != 1 ||
        instruction.argumentOffset >= program.callArguments.size() ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("character call is outside verified storage");
    }
    const auto argument = program.callArguments[instruction.argumentOffset];
    if (argument >= program.registerTypes.size() || program.registerTypes[argument] != ValueType::Char)
    {
        return invalid("character argument has invalid storage or type");
    }
    const auto value = read(argument, ValueType::Char);
    if (!value)
    {
        return std::unexpected(value.error());
    }
    const auto scalar = (*value)->scalar.unsignedInteger();
    if (!unicode::isScalar(scalar))
    {
        return invalid("character argument is not a Unicode scalar");
    }
    const auto operation = static_cast<runtime::LibraryOperation>(instruction.fieldIndex);
    const bool mapping = runtime::characterMapping(operation);
    const auto destination = write(instruction.result, mapping ? ValueType::Char : ValueType::Bool);
    if (!destination)
    {
        return std::unexpected(destination.error());
    }
    if (mapping)
    {
        (*destination)->scalar.setUnsignedInteger(runtime::characterMap(operation, static_cast<std::uint32_t>(scalar)));
    }
    else
    {
        (*destination)->scalar.setBoolean(runtime::characterPredicate(operation, static_cast<std::uint32_t>(scalar)));
    }
    return {};
}
}
