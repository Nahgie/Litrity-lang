#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/OperationFailure.h"
#include "Runtime/StandardLibrary/Time.h"
#include "VM/ClosedLibraryValue.h"
#include "VM/ArrayAlgorithmExecution.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>
#include <expected>
#include <string_view>

namespace litrity::detail
{
template <typename Read, typename Write, typename Resolve, typename Trap, typename Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeClosedNumeric(const BytecodeProgram& program,
                                                                    const BytecodeInstruction& instruction,
                                                                    std::pmr::memory_resource* memory,
                                                                    runtime::stdlib::MonotonicClock& clock,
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
    if (!signature || signature->arguments != runtime::LibraryArguments::ClosedNumeric ||
        instruction.argumentCount != signature->argumentCount ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset)
    {
        return invalid("closed numeric arguments are outside verified storage");
    }
    std::array<const VmValue*, runtime::kMaxLibraryArity> arguments;
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("closed numeric argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        arguments[index] = *value;
    }
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    const auto scalar = [&](VmScalarPayload value) -> std::expected<void, RuntimeTrap>
    {
        const auto destination = write(instruction.result, program.registerTypes[instruction.result]);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->scalar = value;
        return {};
    };
    const auto boolean = [&](bool value) -> std::expected<void, RuntimeTrap>
    {
        VmScalarPayload payload;
        payload.setBoolean(value);
        return scalar(payload);
    };
    const auto integerOutput = [&](std::uint32_t index, std::int64_t value) -> std::expected<void, RuntimeTrap>
    {
        const auto destination = resolve(*arguments[index], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->scalar.setSignedInteger(value);
        return boolean(true);
    };
    switch (operation)
    {
    case LibraryOperation::ArrayShuffle:
    {
        const auto input = resolve(*arguments[0], false);
        const auto random = resolve(*arguments[1], false);
        if (!input || !random)
        {
            return std::unexpected(!input ? input.error() : random.error());
        }
        static_cast<void>(readRandom((*random)->managed.closedLibrary()));
        const auto* values = array_algorithm_detail::values(**input, false);
        if (!values)
        {
            return (*input)->type == ValueType::DynamicArray
                       ? std::expected<void, RuntimeTrap>{}
                       : std::expected<void, RuntimeTrap>{invalid("shuffle array storage is invalid")};
        }
        if (values->size() < 2)
        {
            return {};
        }
        const auto destination = resolve(*arguments[0], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        auto* storage = array_algorithm_detail::values(**destination, true);
        if (!storage)
        {
            return invalid("shuffle array storage disappeared");
        }
        const auto randomDestination = resolve(*arguments[1], true);
        if (!randomDestination)
        {
            return std::unexpected(randomDestination.error());
        }
        auto& state = writableRandom((*randomDestination)->managed.closedLibrary(), memory);
        for (std::size_t count = storage->size(); count > 1; --count)
        {
            const auto selected = state.uniformU64(0, static_cast<std::uint64_t>(count - 1), checkpoint);
            if (!selected)
            {
                return invalid("shuffle range was rejected");
            }
            checkpoint(2);
            const auto other = static_cast<std::size_t>(*selected);
            if (other != count - 1)
            {
                using std::swap;
                swap((*storage)[count - 1], (*storage)[other]);
            }
        }
        return {};
    }
    case LibraryOperation::TimeMonotonicNanoseconds:
    {
        const auto value = clock.nanoseconds();
        if (!value)
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                            "monotonic clock range exhausted"};
        }
        VmScalarPayload payload;
        payload.setUnsignedInteger(*value);
        return scalar(payload);
    }
    case LibraryOperation::TimeTryUnixMilliseconds:
    {
        std::int64_t value = 0;
        return runtime::stdlib::tryUnixMilliseconds(value) ? integerOutput(0, value) : boolean(false);
    }
    case LibraryOperation::TimeTryConvert:
    {
        std::int64_t value = 0;
        const bool succeeded = runtime::stdlib::tryConvertTime(
            arguments[0]->scalar.signedInteger(),
            static_cast<runtime::stdlib::TimeUnit>(arguments[1]->scalar.unsignedInteger()),
            static_cast<runtime::stdlib::TimeUnit>(arguments[2]->scalar.unsignedInteger()),
            value);
        return succeeded ? integerOutput(3, value) : boolean(false);
    }
    case LibraryOperation::TimeTryFromUnixMilliseconds:
    case LibraryOperation::TimeTryNormalizeCalendar:
    {
        runtime::stdlib::DateTime value;
        const auto input = [&](std::size_t index)
        {
            return static_cast<std::int32_t>(arguments[index]->scalar.signedInteger());
        };
        const bool converted =
            operation == LibraryOperation::TimeTryFromUnixMilliseconds
                ? runtime::stdlib::tryFromUnixMilliseconds(arguments[0]->scalar.signedInteger(), input(1), value)
                : runtime::stdlib::tryNormalizeCalendar(
                      input(0), input(1), input(2), input(3), input(4), input(5), input(6), value);
        if (!converted)
        {
            return boolean(false);
        }
        VmValue prepared;
        prepared.managed = VmManagedPayload(memory);
        auto& fields = prepared.fields();
        fields.resize(7);
        const std::array<std::uint32_t, 6> tail{
            value.month, value.day, value.hour, value.minute, value.second, value.millisecond};
        for (std::size_t index = 0; index < fields.size(); ++index)
        {
            fields[index].type = index == 0 ? ValueType::I32 : ValueType::U32;
            fields[index].initialized = true;
            if (index == 0)
            {
                fields[index].scalar.setSignedInteger(value.year);
            }
            else
            {
                fields[index].scalar.setUnsignedInteger(tail[index - 1]);
            }
        }
        const auto destination = resolve(*arguments[instruction.argumentCount - 1], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->managed = std::move(prepared.managed);
        return boolean(true);
    }
    case LibraryOperation::TimeTryToUnixMilliseconds:
    {
        const auto source = resolve(*arguments[0], false);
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
        std::int64_t value = 0;
        const bool succeeded = runtime::stdlib::tryToUnixMilliseconds(
            date, static_cast<std::int32_t>(arguments[1]->scalar.signedInteger()), value);
        return succeeded ? integerOutput(2, value) : boolean(false);
    }
    case LibraryOperation::RandomSeed:
    {
        auto value = makeRandomState(memory, arguments[0]->scalar.unsignedInteger());
        const auto destination = write(instruction.result, ValueType::Struct);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->managed.closedLibrary() = std::move(value);
        return {};
    }
    case LibraryOperation::RandomNextU64:
    case LibraryOperation::RandomUniformU64:
    case LibraryOperation::RandomUniformI64:
    case LibraryOperation::RandomUniformF32:
    case LibraryOperation::RandomUniformF64:
    {
        const auto source = resolve(*arguments[0], false);
        if (!source)
        {
            return std::unexpected(source.error());
        }
        static_cast<void>(readRandom((*source)->managed.closedLibrary()));
        const bool signedRange = operation == LibraryOperation::RandomUniformI64;
        const bool range = signedRange || operation == LibraryOperation::RandomUniformU64;
        if (range)
        {
            const bool reversed = signedRange
                                      ? arguments[1]->scalar.signedInteger() > arguments[2]->scalar.signedInteger()
                                      : arguments[1]->scalar.unsignedInteger() > arguments[2]->scalar.unsignedInteger();
            if (reversed)
            {
                return std::unexpected(trap(
                    RuntimeTrapKind::InvalidArgument, instruction.range, "random lower bound exceeds upper bound"));
            }
            if (arguments[1]->scalar.unsignedInteger() == arguments[2]->scalar.unsignedInteger())
            {
                return scalar(arguments[1]->scalar);
            }
        }
        const auto destination = resolve(*arguments[0], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        auto& state = writableRandom((*destination)->managed.closedLibrary(), memory);
        VmScalarPayload payload;
        if (range)
        {
            if (signedRange)
            {
                const auto value = state.uniformI64(
                    arguments[1]->scalar.signedInteger(), arguments[2]->scalar.signedInteger(), checkpoint);
                if (!value)
                {
                    return invalid("validated random signed range was rejected");
                }
                payload.setSignedInteger(*value);
            }
            else
            {
                const auto value = state.uniformU64(
                    arguments[1]->scalar.unsignedInteger(), arguments[2]->scalar.unsignedInteger(), checkpoint);
                if (!value)
                {
                    return invalid("validated random unsigned range was rejected");
                }
                payload.setUnsignedInteger(*value);
            }
        }
        else
        {
            checkpoint(1);
            if (operation == LibraryOperation::RandomNextU64)
            {
                payload.setUnsignedInteger(state.nextU64());
            }
            else if (operation == LibraryOperation::RandomUniformF32)
            {
                payload.setFloating(state.uniformF32());
            }
            else
            {
                payload.setFloating(state.uniformF64());
            }
        }
        return scalar(payload);
    }
    default:
        return invalid("unsupported closed numeric operation");
    }
}
} // namespace litrity::detail
