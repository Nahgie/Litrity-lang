#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/StandardLibrary/Collation.h"
#include "Runtime/StandardLibrary/HostLocale.h"
#include "Runtime/StandardLibrary/HostNumber.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeCollation(const BytecodeProgram& program,
                                                                const BytecodeInstruction& instruction,
                                                                std::pmr::memory_resource* memory,
                                                                Read&& read,
                                                                Write&& write,
                                                                Resolve&& resolve,
                                                                Trap&& trap,
                                                                Checkpoint checkpoint)
{
    namespace library = runtime::stdlib;
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::Collation ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 4 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("collation call metadata is outside verified storage");
    }
    std::array<const VmValue*, 4> arguments{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("collation argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        arguments[index] = *value;
    }
    const auto operation = static_cast<runtime::LibraryOperation>(instruction.fieldIndex);
    if (operation == runtime::LibraryOperation::TextTryFormatNumberLocale ||
        operation == runtime::LibraryOperation::TextTryFormatMoneyLocale)
    {
        if (!arguments[2]->stringValue())
        {
            return invalid("numeric locale name storage is invalid");
        }
        const auto result = write(instruction.result, ValueType::Bool);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        std::pmr::string prepared(memory);
        const auto& name = *arguments[2]->stringValue();
        const bool success =
            operation == runtime::LibraryOperation::TextTryFormatNumberLocale
                ? library::tryFormatNumberLocale(arguments[0]->scalar.floating(),
                                                 static_cast<std::uint32_t>(arguments[1]->scalar.unsignedInteger()),
                                                 name,
                                                 prepared,
                                                 checkpoint)
                : library::tryFormatMoneyLocale(
                      arguments[0]->scalar.signedInteger(), arguments[1]->scalar.boolean(), name, prepared, checkpoint);
        if (success)
        {
            auto owned = std::allocate_shared<const std::pmr::string>(
                std::pmr::polymorphic_allocator<std::pmr::string>(memory), std::move(prepared));
            const auto output = resolve(*arguments[3], true);
            if (!output)
            {
                return std::unexpected(output.error());
            }
            (*output)->stringValue() = std::move(owned);
        }
        (*result)->scalar.setBoolean(success);
        return {};
    }
    if (operation == runtime::LibraryOperation::CollationTryCompareLocale)
    {
        if (!arguments[0]->stringValue() || !arguments[1]->stringValue() || !arguments[2]->stringValue())
        {
            return invalid("locale comparison string storage is invalid");
        }
        const auto result = write(instruction.result, ValueType::Bool);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        std::int32_t order = 0;
        const bool success = library::tryCompareLocale(*arguments[0]->stringValue(),
                                                       *arguments[1]->stringValue(),
                                                       *arguments[2]->stringValue(),
                                                       order,
                                                       memory,
                                                       checkpoint);
        if (success)
        {
            const auto output = resolve(*arguments[3], true);
            if (!output)
            {
                return std::unexpected(output.error());
            }
            (*output)->scalar.setSignedInteger(order);
        }
        (*result)->scalar.setBoolean(success);
        return {};
    }
    const bool compare =
        instruction.fieldIndex == static_cast<std::uint32_t>(runtime::LibraryOperation::CollationCompare);
    if (!arguments[0]->stringValue() || (compare && !arguments[1]->stringValue()))
    {
        return invalid("collation string storage is invalid");
    }
    const auto rawStrength = arguments[compare ? 2 : 1]->scalar.unsignedInteger();
    if (rawStrength > static_cast<std::uint32_t>(library::CollationStrength::Identical))
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidArgument, instruction.range, "invalid collation strength"));
    }
    const auto strength = static_cast<library::CollationStrength>(rawStrength);
    if (compare)
    {
        const auto value = library::compareCollation(
            *arguments[0]->stringValue(), *arguments[1]->stringValue(), strength, memory, checkpoint);
        if (!value)
        {
            return std::unexpected(
                trap(RuntimeTrapKind::InvalidArgument, instruction.range, "invalid collation input"));
        }
        const auto destination = write(instruction.result, ValueType::I32);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->scalar.setSignedInteger(*value);
        return {};
    }
    auto prepared = library::collation_detail::plan(*arguments[0]->stringValue(), strength, memory, checkpoint);
    if (!prepared)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidArgument, instruction.range, "invalid collation input"));
    }
    auto owned = std::allocate_shared<VmArrayStorage>(std::pmr::polymorphic_allocator<VmArrayStorage>(memory), memory);
    owned->values.reserve(library::collationKeySize(*prepared, strength, checkpoint));
    library::collationKeyTo(
        *prepared,
        strength,
        [&](std::uint8_t value)
        {
            VmValue element;
            element.managed = VmManagedPayload(memory);
            element.initialized = true;
            element.type = ValueType::U8;
            element.scalar.setUnsignedInteger(value);
            owned->values.emplace_back(std::move(element));
        },
        checkpoint);
    const auto destination = write(instruction.result, ValueType::DynamicArray);
    if (!destination)
    {
        return std::unexpected(destination.error());
    }
    (*destination)->dynamicArray() = std::move(owned);
    return {};
}
}
