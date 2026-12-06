#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/StandardLibrary/CharacterDescriptor.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>
#include <limits>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeCharacterDescriptor(const BytecodeProgram& program,
                                                                          const BytecodeInstruction& instruction,
                                                                          std::pmr::memory_resource*,
                                                                          Read&& read,
                                                                          Write&& write,
                                                                          Resolve&& resolve,
                                                                          Trap&& trap,
                                                                          Checkpoint checkpoint)
{
    using runtime::LibraryOperation;
    namespace text = runtime::stdlib;
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::CharacterDescriptor ||
        instruction.argumentCount != 2 || instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("character descriptor call is outside verified storage");
    }
    std::array<const VmValue*, 2> args{};
    for (std::uint32_t index = 0; index < args.size(); ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("character descriptor argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
    }
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    if (operation == LibraryOperation::UnicodeTryProperty || operation == LibraryOperation::UnicodeTryMapping)
    {
        if (!args[0]->stringValue())
        {
            return invalid("character descriptor name storage is invalid");
        }
        const auto found = [&]() -> std::optional<std::uint32_t>
        {
            if (operation == LibraryOperation::UnicodeTryProperty)
            {
                const auto property = text::findCharacterProperty(*args[0]->stringValue(), checkpoint);
                return property ? std::optional(static_cast<std::uint32_t>(*property)) : std::nullopt;
            }
            const auto mapping = text::findCharacterMapping(*args[0]->stringValue(), checkpoint);
            return mapping ? std::optional(static_cast<std::uint32_t>(*mapping)) : std::nullopt;
        }();
        const auto result = write(instruction.result, ValueType::Bool);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        if (!found)
        {
            (*result)->scalar.setBoolean(false);
            return {};
        }
        const auto output = resolve(*args[1], true);
        if (!output)
        {
            return std::unexpected(output.error());
        }
        (*output)->scalar.setUnsignedInteger(*found);
        (*result)->scalar.setBoolean(true);
        return {};
    }
    const auto scalar = args[0]->scalar.unsignedInteger();
    const auto descriptor = args[1]->scalar.unsignedInteger();
    if (!unicode::isScalar(scalar) || descriptor > std::numeric_limits<std::uint32_t>::max())
    {
        return invalid("character descriptor scalar storage is invalid");
    }
    const bool mapping = operation == LibraryOperation::UnicodeMap || operation == LibraryOperation::AsciiMap;
    if (mapping)
    {
        const auto value = text::mapCharacterDescriptor(static_cast<std::uint32_t>(scalar),
                                                        static_cast<std::uint32_t>(descriptor),
                                                        operation == LibraryOperation::AsciiMap);
        if (!value)
        {
            return std::unexpected(
                trap(RuntimeTrapKind::InvalidArgument, instruction.range, "invalid character mapping"));
        }
        const auto result = write(instruction.result, ValueType::Char);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        (*result)->scalar.setUnsignedInteger(*value);
        return {};
    }
    const auto value = text::testCharacterDescriptor(static_cast<std::uint32_t>(scalar),
                                                     static_cast<std::uint32_t>(descriptor),
                                                     operation == LibraryOperation::AsciiTest);
    if (!value)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidArgument, instruction.range, "invalid character property"));
    }
    const auto result = write(instruction.result, ValueType::Bool);
    if (!result)
    {
        return std::unexpected(result.error());
    }
    (*result)->scalar.setBoolean(*value);
    return {};
}
} // namespace litrity::detail
