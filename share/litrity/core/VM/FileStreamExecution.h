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
[[nodiscard]] std::expected<void, RuntimeTrap> executeFileStream(const BytecodeProgram& program,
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
    if (!signature || signature->arguments != runtime::LibraryArguments::FileStream ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 3 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("file stream arguments are outside verified storage");
    }
    std::array<const VmValue*, 3> args{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("file stream argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
        if ((*value)->type == ValueType::String && !(*value)->stringValue())
        {
            return invalid("file stream path storage is invalid");
        }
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
    try
    {
        if (operation == LibraryOperation::FileRemove)
        {
            return boolean(runtime::stdlib::tryRemove(*args[0]->stringValue(), checkpoint));
        }
        if (operation == LibraryOperation::FileRename)
        {
            return boolean(runtime::stdlib::tryRename(*args[0]->stringValue(), *args[1]->stringValue(), checkpoint));
        }
        if (operation == LibraryOperation::FileClosedStream)
        {
            auto value = makeFileStream(memory, {});
            const auto destination = write(instruction.result, ValueType::Struct);
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            (*destination)->managed.closedLibrary() = std::move(value);
            return {};
        }
        if (operation == LibraryOperation::FileStreamOpen || operation == LibraryOperation::FileStreamTemporary ||
            operation == LibraryOperation::FileCreateNew)
        {
            runtime::stdlib::FileStream stream;
            const bool success = [&]
            {
                if (operation == LibraryOperation::FileStreamTemporary)
                {
                    return runtime::stdlib::FileStream::tryTemporary(stream, checkpoint);
                }
                if (operation == LibraryOperation::FileCreateNew)
                {
                    return runtime::stdlib::FileStream::tryCreateNew(*args[0]->stringValue(), stream, checkpoint);
                }
                return runtime::stdlib::FileStream::tryOpen(
                    *args[0]->stringValue(),
                    static_cast<runtime::stdlib::FileOpenMode>(args[1]->scalar.unsignedInteger()),
                    stream,
                    checkpoint);
            }();
            if (!success)
            {
                return boolean(false);
            }
            auto value = makeFileStream(memory, std::move(stream));
            const auto destination = resolve(*args[instruction.argumentCount - 1], true);
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            (*destination)->managed.closedLibrary() = std::move(value);
            return boolean(true);
        }
        const auto source = resolve(*args[0], false);
        if (!source)
        {
            return std::unexpected(source.error());
        }
        const auto& observed = readFileStream((*source)->managed.closedLibrary());
        if (operation == LibraryOperation::FileStreamIsOpen)
        {
            return boolean(observed.isOpen());
        }
        if (operation == LibraryOperation::FileStreamLastReadStatus)
        {
            const auto destination = write(instruction.result, ValueType::U32);
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            (*destination)->scalar.setUnsignedInteger(static_cast<std::uint32_t>(observed.lastReadStatus()));
            return {};
        }
        if (operation == LibraryOperation::FileStreamTell || operation == LibraryOperation::FileStreamSize)
        {
            std::uint64_t position = 0;
            if (!(operation == LibraryOperation::FileStreamTell ? observed.tryTell(position)
                                                                : observed.trySize(position, checkpoint)))
            {
                return boolean(false);
            }
            const auto destination = resolve(*args[1], true);
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            (*destination)->scalar.setUnsignedInteger(position);
            return boolean(true);
        }
        const auto destination = resolve(*args[0], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        auto& stream = writableFileStream((*destination)->managed.closedLibrary(), memory);
        switch (operation)
        {
        case LibraryOperation::FileStreamSeek:
            return boolean(stream.trySeek(args[1]->scalar.unsignedInteger(), checkpoint));
        case LibraryOperation::FileStreamSeekRelative:
            return boolean(stream.trySeekRelative(args[1]->scalar.signedInteger(), checkpoint));
        case LibraryOperation::FileStreamSeekEnd:
            return boolean(stream.trySeekEnd(args[1]->scalar.signedInteger(), checkpoint));
        case LibraryOperation::FileStreamWriteText:
            return boolean(stream.tryWriteText(*args[1]->stringValue(), checkpoint));
        case LibraryOperation::FileStreamReadChar:
        {
            runtime::stdlib::FileStream::ReadTransaction publication(stream);
            std::uint32_t scalar = 0;
            if (!stream.tryReadChar(scalar, checkpoint))
            {
                publication.commit();
                return boolean(false);
            }
            const auto output = resolve(*args[1], true);
            if (!output)
            {
                return std::unexpected(output.error());
            }
            (*output)->scalar.setCharacter(scalar);
            publication.commit();
            return boolean(true);
        }
        case LibraryOperation::FileStreamReadLine:
        case LibraryOperation::FileStreamReadToken:
        {
            runtime::stdlib::FileStream::ReadTransaction publication(stream);
            std::pmr::string text(memory);
            const bool success = operation == LibraryOperation::FileStreamReadLine
                                     ? stream.tryReadLine(text, checkpoint)
                                     : stream.tryReadToken(text, checkpoint);
            if (!success)
            {
                publication.commit();
                return boolean(false);
            }
            auto owned = std::allocate_shared<const std::pmr::string>(
                std::pmr::polymorphic_allocator<std::pmr::string>(memory), std::move(text));
            const auto output = resolve(*args[1], true);
            if (!output)
            {
                return std::unexpected(output.error());
            }
            (*output)->stringValue() = std::move(owned);
            publication.commit();
            return boolean(true);
        }
        case LibraryOperation::FileStreamFlush:
            return boolean(stream.tryFlush(checkpoint));
        case LibraryOperation::FileStreamClose:
            return boolean(stream.tryClose(checkpoint));
        case LibraryOperation::FileStreamWrite:
        {
            const auto input = resolve(*args[1], false);
            if (!input)
            {
                return std::unexpected(input.error());
            }
            const auto& bytes = (*input)->dynamicArray();
            return boolean(stream.tryWriteElements(
                bytes ? bytes->values.size() : 0,
                [&](std::size_t index)
                {
                    return static_cast<std::uint8_t>(bytes->values[index].scalar.unsignedInteger());
                },
                checkpoint));
        }
        case LibraryOperation::FileStreamRead:
        {
            runtime::stdlib::FileStream::ReadTransaction publication(stream);
            std::pmr::vector<std::uint8_t> bytes(memory);
            if (!stream.tryReadBytes(args[1]->scalar.unsignedInteger(), bytes, checkpoint))
            {
                publication.commit();
                return boolean(false);
            }
            auto owned =
                std::allocate_shared<VmArrayStorage>(std::pmr::polymorphic_allocator<VmArrayStorage>(memory), memory);
            owned->values.reserve(bytes.size());
            for (const auto byte : bytes)
            {
                checkpoint(1);
                VmValue element;
                element.managed = VmManagedPayload(memory);
                element.initialized = true;
                element.type = ValueType::U8;
                element.scalar.setUnsignedInteger(byte);
                owned->values.emplace_back(std::move(element));
            }
            const auto output = resolve(*args[2], true);
            if (!output)
            {
                return std::unexpected(output.error());
            }
            (*output)->dynamicArray() = std::move(owned);
            publication.commit();
            return boolean(true);
        }
        default:
            return invalid("unknown file stream operation");
        }
    }
    catch (runtime::stdlib::FileStreamArgumentError)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidArgument,
                                    instruction.range,
                                    "file stream is closed or its mode or read count is invalid"));
    }
}
}
