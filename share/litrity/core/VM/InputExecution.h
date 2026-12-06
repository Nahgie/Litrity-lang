#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/LibraryOperation.h"
#include "VM/ClosedLibraryValue.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeInput(const BytecodeProgram& program,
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
    if (!signature || signature->arguments != runtime::LibraryArguments::Input ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 3 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        (signature->result != runtime::LibraryResult::Void && instruction.result >= program.registerTypes.size()))
    {
        return invalid("input call is outside verified storage");
    }
    std::array<const VmValue*, 3> args{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("input argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
    }
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    try
    {
        if (operation == LibraryOperation::IoStandardInput || operation == LibraryOperation::FileInput)
        {
            runtime::stdlib::Input value;
            if (operation == LibraryOperation::IoStandardInput)
            {
                value = runtime::stdlib::Input::standard();
            }
            else
            {
                const auto source = resolve(*args[0], false);
                if (!source)
                {
                    return std::unexpected(source.error());
                }
                value = runtime::stdlib::Input::file(readFileStream((*source)->managed.closedLibrary()));
            }
            checkpoint(1);
            auto owned = makeInput(memory, std::move(value));
            const auto target = write(instruction.result, ValueType::Struct);
            if (!target)
            {
                return std::unexpected(target.error());
            }
            (*target)->managed.closedLibrary() = std::move(owned);
            return {};
        }
        // Every writable parent path is detached before consuming input. Once
        // detached, reacquire leaves so sibling field paths cannot invalidate us.
        const auto preparedInput = resolve(*args[0], true);
        if (!preparedInput)
        {
            return std::unexpected(preparedInput.error());
        }
        if (operation == LibraryOperation::IoPushByte)
        {
            auto& input = writableInput((*preparedInput)->managed.closedLibrary(), memory);
            input.pushByte(static_cast<std::uint8_t>(args[1]->scalar.unsignedInteger()), memory, checkpoint);
            return {};
        }
        const auto outputIndex = operation == LibraryOperation::IoInputReadChunk ? 2U : 1U;
        const auto preparedOutput = resolve(*args[outputIndex], true);
        if (!preparedOutput)
        {
            return std::unexpected(preparedOutput.error());
        }
        const auto inputTarget = resolve(*args[0], false);
        const auto outputTarget = resolve(*args[outputIndex], false);
        const auto resultTarget = write(instruction.result, ValueType::Bool);
        if (!inputTarget)
        {
            return std::unexpected(inputTarget.error());
        }
        if (!outputTarget)
        {
            return std::unexpected(outputTarget.error());
        }
        if (!resultTarget)
        {
            return std::unexpected(resultTarget.error());
        }
        auto& input = writableInput((*inputTarget)->managed.closedLibrary(), memory);
        runtime::stdlib::Input::ReadTransaction publication(input);
        bool success = false;
        switch (operation)
        {
        case LibraryOperation::IoInputReadByte:
        {
            std::uint8_t value = 0;
            success = input.tryReadByte(value, checkpoint);
            if (success)
            {
                (*outputTarget)->scalar.setUnsignedInteger(value);
            }
            break;
        }
        case LibraryOperation::IoInputReadChar:
        {
            std::uint32_t value = 0;
            success = input.tryReadChar(value, checkpoint);
            if (success)
            {
                (*outputTarget)->scalar.setCharacter(value);
            }
            break;
        }
        case LibraryOperation::IoInputReadLine:
        case LibraryOperation::IoInputReadToken:
        {
            std::pmr::string text(memory);
            success = operation == LibraryOperation::IoInputReadLine ? input.tryReadLine(text, checkpoint)
                                                                     : input.tryReadToken(text, checkpoint);
            if (success)
            {
                auto owned = std::allocate_shared<const std::pmr::string>(
                    std::pmr::polymorphic_allocator<std::pmr::string>(memory), std::move(text));
                (*outputTarget)->stringValue() = std::move(owned);
            }
            break;
        }
        case LibraryOperation::IoInputReadChunk:
        {
            std::pmr::vector<std::uint8_t> bytes(memory);
            success = input.tryReadChunk(args[1]->scalar.unsignedInteger(), bytes, checkpoint);
            if (success)
            {
                auto owned = std::allocate_shared<VmArrayStorage>(
                    std::pmr::polymorphic_allocator<VmArrayStorage>(memory), memory);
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
                (*outputTarget)->dynamicArray() = std::move(owned);
            }
            break;
        }
        default:
            return invalid("unknown input operation");
        }
        (*resultTarget)->scalar.setBoolean(success);
        publication.commit();
        return {};
    }
    catch (runtime::stdlib::FileStreamArgumentError)
    {
        return std::unexpected(
            trap(RuntimeTrapKind::InvalidArgument, instruction.range, "input file is closed or is not readable"));
    }
}
}
