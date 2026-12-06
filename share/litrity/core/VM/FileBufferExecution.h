#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/FileStream.h"
#include "VM/ClosedLibraryValue.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeFileBuffer(const BytecodeProgram& program,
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
    if (!signature || signature->arguments != runtime::LibraryArguments::FileBuffer ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 2 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset)
    {
        return invalid("file buffer arguments are outside verified storage");
    }
    std::array<const VmValue*, 2> args{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("file buffer argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
    }
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    const bool mutation = operation == LibraryOperation::FileTrySetBufferCapacity;
    if (!mutation && operation != LibraryOperation::FileBufferCapacity)
    {
        return invalid("unknown file buffer operation");
    }
    // Prepare destination and the mutable Stream wrapper before any pending
    // external bytes can be flushed by a capacity change.
    const auto target = write(instruction.result, mutation ? ValueType::Bool : ValueType::U64);
    if (!target)
    {
        return std::unexpected(target.error());
    }
    const auto owner = resolve(*args[0], mutation);
    if (!owner)
    {
        return std::unexpected(owner.error());
    }
    try
    {
        if (mutation)
        {
            auto& stream = writableFileStream((*owner)->managed.closedLibrary(), memory);
            (*target)->scalar.setBoolean(stream.trySetBufferCapacity(args[1]->scalar.unsignedInteger(), checkpoint));
        }
        else
        {
            (*target)->scalar.setUnsignedInteger(readFileStream((*owner)->managed.closedLibrary()).bufferCapacity());
        }
        return {};
    }
    catch (runtime::stdlib::FileStreamArgumentError)
    {
        return std::unexpected(trap(
            RuntimeTrapKind::InvalidArgument, instruction.range, "file buffer operations require an open file stream"));
    }
}
} // namespace litrity::detail
