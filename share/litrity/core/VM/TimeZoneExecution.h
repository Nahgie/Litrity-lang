#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/StandardLibrary/TimeZone.h"
#include "VM/ClosedLibraryValue.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeTimeZone(const BytecodeProgram& program,
                                                               const BytecodeInstruction& instruction,
                                                               std::pmr::memory_resource* memory,
                                                               Read&& read,
                                                               Write&& write,
                                                               Resolve&& resolve,
                                                               Trap&& trap,
                                                               Checkpoint checkpoint)
{
    namespace library = runtime::stdlib;
    using runtime::LibraryOperation;
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::TimeZone ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 4 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("timezone call metadata is outside verified storage");
    }
    std::array<const VmValue*, 4> args{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("timezone argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
    }
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    const bool factory = operation == LibraryOperation::TimeUtcZone;
    // Admission precedes any ref-output publication. The final bool store is total.
    const auto result = write(instruction.result, factory ? ValueType::Struct : ValueType::Bool);
    if (!result)
    {
        return std::unexpected(result.error());
    }
    const auto boolean = [&](bool value) -> std::expected<void, RuntimeTrap>
    {
        (*result)->scalar.setBoolean(value);
        return {};
    };
    if (factory)
    {
        checkpoint(1);
        auto prepared = makeTimeZone(memory, library::TimeZone::utc());
        (*result)->managed.closedLibrary() = std::move(prepared);
        return {};
    }
    if (operation == LibraryOperation::TimeTryZone || operation == LibraryOperation::TimeTrySystemZone)
    {
        const bool systemZone = operation == LibraryOperation::TimeTrySystemZone;
        if (!systemZone && !args[0]->stringValue())
        {
            return invalid("timezone name storage is invalid");
        }
        library::TimeZone zone;
        const bool found = systemZone ? library::trySystemZone(zone, checkpoint)
                                      : library::TimeZone::tryFind(*args[0]->stringValue(), zone, checkpoint);
        if (!found)
        {
            return boolean(false);
        }
        auto prepared = makeTimeZone(memory, zone);
        const auto output = resolve(*args[instruction.argumentCount - 1], true);
        if (!output)
        {
            return std::unexpected(output.error());
        }
        (*output)->managed.closedLibrary() = std::move(prepared);
        return boolean(true);
    }
    const auto owner = resolve(*args[1], false);
    if (!owner)
    {
        return std::unexpected(owner.error());
    }
    const auto zone = readTimeZone((*owner)->managed.closedLibrary());
    if (!zone.valid())
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidArgument, instruction.range, "invalid timezone value"));
    }
    if (operation == LibraryOperation::TimeTryLocal)
    {
        library::ZonedDateTime value;
        if (!library::tryLocalTime(args[0]->scalar.signedInteger(), zone, value, checkpoint))
        {
            return boolean(false);
        }
        const auto current = resolve(*args[2], false);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        const auto type = (*current)->structType;
        if (type >= program.structTypes.size() ||
            program.structTypes[type].libraryKind != runtime::LibraryStructKind::ZonedDateTime ||
            program.structTypes[type].fields.size() != 2)
        {
            return invalid("zoned DateTime schema is invalid");
        }
        const auto dateType = program.structTypes[type].fields[0].structType;
        if (dateType >= program.structTypes.size() ||
            program.structTypes[dateType].libraryKind != runtime::LibraryStructKind::DateTime ||
            program.structTypes[dateType].fields.size() != 7)
        {
            return invalid("nested DateTime schema is invalid");
        }
        VmValue prepared;
        prepared.managed = VmManagedPayload(memory);
        auto& fields = prepared.fields();
        fields.resize(2);
        fields[0].managed = VmManagedPayload(memory);
        fields[0].initialized = true;
        fields[0].type = ValueType::Struct;
        fields[0].structType = dateType;
        auto& date = fields[0].fields();
        date.resize(7);
        const std::array<std::uint32_t, 6> tail{value.local.month,
                                                value.local.day,
                                                value.local.hour,
                                                value.local.minute,
                                                value.local.second,
                                                value.local.millisecond};
        for (std::size_t index = 0; index < date.size(); ++index)
        {
            date[index].initialized = true;
            date[index].type = index == 0 ? ValueType::I32 : ValueType::U32;
            if (index == 0)
            {
                date[index].scalar.setSignedInteger(value.local.year);
            }
            else
            {
                date[index].scalar.setUnsignedInteger(tail[index - 1]);
            }
        }
        fields[1].initialized = true;
        fields[1].type = ValueType::I32;
        fields[1].scalar.setSignedInteger(value.offsetSeconds);
        const auto output = resolve(*args[2], true);
        if (!output)
        {
            return std::unexpected(output.error());
        }
        (*output)->managed = std::move(prepared.managed);
        return boolean(true);
    }
    if (operation != LibraryOperation::TimeTryUnixZone)
    {
        return invalid("timezone operation is invalid");
    }
    const auto policy = args[2]->scalar.unsignedInteger();
    if (policy > static_cast<std::uint32_t>(library::TimeOverlap::Later))
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidArgument, instruction.range, "invalid overlap policy"));
    }
    const auto input = resolve(*args[0], false);
    if (!input)
    {
        return std::unexpected(input.error());
    }
    const auto& fields = (*input)->fields();
    if (fields.size() != 7)
    {
        return invalid("DateTime does not contain seven fields");
    }
    for (std::size_t index = 0; index < fields.size(); ++index)
    {
        if (!fields[index].initialized || fields[index].type != (index == 0 ? ValueType::I32 : ValueType::U32))
        {
            return invalid("DateTime storage has an invalid field");
        }
    }
    const library::DateTime date{static_cast<std::int32_t>(fields[0].scalar.signedInteger()),
                                 static_cast<std::uint32_t>(fields[1].scalar.unsignedInteger()),
                                 static_cast<std::uint32_t>(fields[2].scalar.unsignedInteger()),
                                 static_cast<std::uint32_t>(fields[3].scalar.unsignedInteger()),
                                 static_cast<std::uint32_t>(fields[4].scalar.unsignedInteger()),
                                 static_cast<std::uint32_t>(fields[5].scalar.unsignedInteger()),
                                 static_cast<std::uint32_t>(fields[6].scalar.unsignedInteger())};
    std::int64_t value = 0;
    if (!library::tryUnixTime(date, zone, static_cast<library::TimeOverlap>(policy), value, checkpoint))
    {
        return boolean(false);
    }
    const auto output = resolve(*args[3], true);
    if (!output)
    {
        return std::unexpected(output.error());
    }
    (*output)->scalar.setSignedInteger(value);
    return boolean(true);
}
}
