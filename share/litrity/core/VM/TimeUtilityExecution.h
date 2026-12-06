#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/TimeUtility.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeTimeUtility(const BytecodeProgram& program,
                                                                  const BytecodeInstruction& instruction,
                                                                  std::pmr::memory_resource* memory,
                                                                  Read&& read,
                                                                  Write&& write,
                                                                  Resolve&& resolve,
                                                                  Trap&& trap,
                                                                  Checkpoint checkpoint)
{
    using runtime::LibraryOperation;
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::TimeUtility ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 4 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("calendar arguments are outside verified storage");
    }
    std::array<const VmValue*, 4> args{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("calendar argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
    }
    const auto boolean = [&](bool value) -> std::expected<void, RuntimeTrap>
    {
        const auto target = write(instruction.result, ValueType::Bool);
        if (!target)
        {
            return std::unexpected(target.error());
        }
        (*target)->scalar.setBoolean(value);
        return {};
    };
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    if (operation == LibraryOperation::TimeTryRuntimeClockNanoseconds)
    {
        checkpoint(1);
        std::uint64_t clockValue = 0;
        if (!runtime::stdlib::tryRuntimeClockNanoseconds(clockValue))
        {
            return boolean(false);
        }
        const auto destination = resolve(*args[0], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->scalar.setUnsignedInteger(clockValue);
        return boolean(true);
    }
    const auto source = resolve(*args[0], false);
    if (!source)
    {
        return std::unexpected(source.error());
    }
    const auto& fields = (*source)->fields();
    if (fields.size() != 7)
    {
        return invalid("DateTime storage does not contain seven fields");
    }
    for (std::size_t index = 0; index < fields.size(); ++index)
    {
        if (!fields[index].initialized || fields[index].type != (index == 0 ? ValueType::I32 : ValueType::U32))
        {
            return invalid("DateTime storage has an invalid field");
        }
    }
    const runtime::stdlib::DateTime date{static_cast<std::int32_t>(fields[0].scalar.signedInteger()),
                                         static_cast<std::uint32_t>(fields[1].scalar.unsignedInteger()),
                                         static_cast<std::uint32_t>(fields[2].scalar.unsignedInteger()),
                                         static_cast<std::uint32_t>(fields[3].scalar.unsignedInteger()),
                                         static_cast<std::uint32_t>(fields[4].scalar.unsignedInteger()),
                                         static_cast<std::uint32_t>(fields[5].scalar.unsignedInteger()),
                                         static_cast<std::uint32_t>(fields[6].scalar.unsignedInteger())};
    if (operation == LibraryOperation::TimeTryFormat || operation == LibraryOperation::TimeTryFormatLocalized)
    {
        const bool localized = operation == LibraryOperation::TimeTryFormatLocalized;
        if (!args[1]->stringValue() || (localized && !args[2]->stringValue()))
        {
            return invalid("calendar format storage is invalid");
        }
        std::pmr::string text(memory);
        const bool success =
            localized ? runtime::stdlib::tryFormatLocalized(
                            date, *args[1]->stringValue(), *args[2]->stringValue(), text, checkpoint)
                      : runtime::stdlib::tryFormatTime(date,
                                                       *args[1]->stringValue(),
                                                       static_cast<std::int32_t>(args[2]->scalar.signedInteger()),
                                                       text,
                                                       checkpoint);
        if (!success)
        {
            return boolean(false);
        }
        auto owned = std::allocate_shared<const std::pmr::string>(
            std::pmr::polymorphic_allocator<std::pmr::string>(memory), std::move(text));
        const auto destination = resolve(*args[3], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->stringValue() = std::move(owned);
        return boolean(true);
    }
    std::uint32_t output = 0;
    if (!(operation == LibraryOperation::TimeTryWeekday ? runtime::stdlib::tryWeekday(date, output)
                                                        : runtime::stdlib::tryDayOfYear(date, output)))
    {
        return boolean(false);
    }
    const auto destination = resolve(*args[1], true);
    if (!destination)
    {
        return std::unexpected(destination.error());
    }
    (*destination)->scalar.setUnsignedInteger(output);
    return boolean(true);
}
}
