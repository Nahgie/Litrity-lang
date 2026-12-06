#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/File.h"
#include "VM/ClosedLibraryValue.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeStreamResult(const BytecodeProgram& program,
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
    if (!signature || signature->arguments != runtime::LibraryArguments::StreamResult ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 2 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerStructTypes.size())
    {
        return invalid("stream result arguments are outside verified storage");
    }
    std::array<const VmValue*, 2> args{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("stream result argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
    }
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    if (operation == LibraryOperation::IoTryWriteBuffered || operation == LibraryOperation::IoTryFlush)
    {
        const auto target = write(instruction.result, ValueType::Bool);
        if (!target)
        {
            return std::unexpected(target.error());
        }
        auto& streams = runtime::stdlib::standardStreams();
        if (operation == LibraryOperation::IoTryFlush)
        {
            (*target)->scalar.setBoolean(streams.tryFlush(checkpoint));
        }
        else
        {
            if (!args[0]->stringValue())
            {
                return invalid("buffered output text storage is invalid");
            }
            (*target)->scalar.setBoolean(streams.tryWrite<false>(*args[0]->stringValue(), false, false, checkpoint));
        }
        return {};
    }
    if (operation == LibraryOperation::FileReadTextStatus)
    {
        const auto target = write(instruction.result, ValueType::U32);
        if (!target)
        {
            return std::unexpected(target.error());
        }
        if (!args[0]->stringValue())
        {
            return invalid("file path text storage is invalid");
        }
        std::pmr::string text(memory);
        const auto status = runtime::stdlib::readTextStatus(*args[0]->stringValue(), text, checkpoint);
        if (status == runtime::stdlib::FileLoadStatus::Complete)
        {
            auto owned = std::allocate_shared<const std::pmr::string>(
                std::pmr::polymorphic_allocator<std::pmr::string>(memory), std::move(text));
            const auto destination = resolve(*args[1], true);
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            (*destination)->stringValue() = std::move(owned);
        }
        (*target)->scalar.setUnsignedInteger(static_cast<std::uint32_t>(status));
        return {};
    }
    const auto type = program.registerStructTypes[instruction.result];
    if (type >= program.structTypes.size() ||
        program.structTypes[type].libraryKind != runtime::LibraryStructKind::IoWriteResult ||
        program.structTypes[type].fields.size() != 3)
    {
        return invalid("stream result schema is invalid");
    }
    VmValue prepared;
    prepared.managed = VmManagedPayload(memory);
    auto& fields = prepared.fields();
    fields.resize(3);
    for (std::size_t index = 0; index < fields.size(); ++index)
    {
        const auto& metadata = program.structTypes[type].fields[index];
        fields[index].type = metadata.type;
        fields[index].enumType = metadata.enumType;
        fields[index].initialized = true;
    }
    // Resolve destination storage before the write so output allocation failure
    // cannot follow an otherwise completed external effect.
    const auto target = write(instruction.result, ValueType::Struct);
    if (!target)
    {
        return std::unexpected(target.error());
    }
    try
    {
        const auto written = [&]() -> std::expected<runtime::stdlib::WriteResult, RuntimeTrap>
        {
            const bool file = operation == LibraryOperation::FileWriteChunkResult ||
                              operation == LibraryOperation::FileWriteTextResult;
            runtime::stdlib::FileStream* stream = nullptr;
            if (file)
            {
                const auto owner = resolve(*args[0], true);
                if (!owner)
                {
                    return std::unexpected(owner.error());
                }
                stream = &writableFileStream((*owner)->managed.closedLibrary(), memory);
            }
            if (operation == LibraryOperation::FileWriteChunkResult ||
                operation == LibraryOperation::IoWriteChunkResult)
            {
                const auto input = resolve(*args[file ? 1 : 0], false);
                if (!input)
                {
                    return std::unexpected(input.error());
                }
                const auto& bytes = (*input)->dynamicArray();
                const auto count = bytes ? bytes->values.size() : 0;
                const auto element = [&](std::size_t index)
                {
                    return static_cast<std::uint8_t>(bytes->values[index].scalar.unsignedInteger());
                };
                return file ? stream->writeElementsResult(count, element, checkpoint)
                            : runtime::stdlib::standardStreams().writeElementsResult(count, element, checkpoint);
            }
            const auto* text = args[file ? 1 : 0];
            if (!text->stringValue())
            {
                return invalid("stream result text input storage is invalid");
            }
            if (file)
            {
                return stream->writeTextResult(*text->stringValue(), checkpoint);
            }
            return runtime::stdlib::standardStreams().writeTextResult(
                *text->stringValue(), operation == LibraryOperation::IoWriteErrorResult, checkpoint);
        }();
        if (!written)
        {
            return std::unexpected(written.error());
        }
        fields[0].scalar.setUnsignedInteger(static_cast<std::uint32_t>(written->status));
        fields[1].scalar.setUnsignedInteger(written->confirmedBytes);
        fields[2].scalar.setBoolean(written->exact);
        (*target)->managed = std::move(prepared.managed);
        return {};
    }
    catch (runtime::stdlib::FileStreamArgumentError)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidArgument,
                                    instruction.range,
                                    "stream result requires an open writable file stream"));
    }
}
} // namespace litrity::detail
