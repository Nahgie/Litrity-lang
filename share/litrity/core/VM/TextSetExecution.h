#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/TextSet.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeTextSet(const BytecodeProgram& program,
                                                              const BytecodeInstruction& instruction,
                                                              std::pmr::memory_resource* memory,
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
    if (!signature || signature->arguments != runtime::LibraryArguments::TextSet ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 3 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("text-set arguments are outside verified storage");
    }
    std::array<const VmValue*, 3> args{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("text-set argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
        if (index < 2 && ((*value)->type != ValueType::String || !(*value)->stringValue()))
        {
            return invalid("text-set string storage is invalid");
        }
    }
    const auto& inputOwner = args[0]->stringValue();
    const auto input = std::string_view(*inputOwner);
    const auto characters = std::string_view(*args[1]->stringValue());
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    if (operation == LibraryOperation::TextFindAnyByte || operation == LibraryOperation::TextFindAnyCodepoint)
    {
        std::uint64_t offset = 0;
        const bool found = operation == LibraryOperation::TextFindAnyByte
                               ? text::tryFindAnyByte(input, characters, offset, checkpoint)
                               : text::tryFindAnyCodepoint(input, characters, offset, memory, checkpoint);
        if (found)
        {
            const auto destination = resolve(*args[2], true);
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            (*destination)->scalar.setUnsignedInteger(offset);
        }
        const auto destination = write(instruction.result, ValueType::Bool);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->scalar.setBoolean(found);
        return {};
    }
    if (operation == LibraryOperation::TextSplitAny)
    {
        // VM arrays always carry storage, including the empty value. Generated
        // C++'s null empty-array representation is private to that backend.
        auto owned =
            std::allocate_shared<VmArrayStorage>(std::pmr::polymorphic_allocator<VmArrayStorage>(memory), memory);
        if (!input.empty())
        {
            text::text_set_detail::ScalarSet set(characters, memory, checkpoint);
            std::size_t count = 0;
            if (characters.empty())
            {
                count = 1;
            }
            else
            {
                text::text_set_detail::forEachToken(
                    input,
                    set,
                    [&](std::size_t, std::size_t)
                    {
                        ++count;
                    },
                    checkpoint);
            }
            if (count != 0)
            {
                owned->values.reserve(count);
                const auto emit = [&](std::size_t start, std::size_t size)
                {
                    VmValue element;
                    element.managed = VmManagedPayload(memory);
                    element.initialized = true;
                    element.type = ValueType::String;
                    if (start == 0 && size == input.size())
                    {
                        element.stringValue() = inputOwner;
                    }
                    else
                    {
                        auto value = text::text_detail::create(size,
                                                               memory,
                                                               [&](std::span<char> output)
                                                               {
                                                                   text::text_detail::copy(
                                                                       output, input.substr(start, size), checkpoint);
                                                               });
                        element.stringValue() = std::allocate_shared<const std::pmr::string>(
                            std::pmr::polymorphic_allocator<std::pmr::string>(memory), std::move(value));
                    }
                    owned->values.emplace_back(std::move(element));
                };
                if (characters.empty())
                {
                    emit(0, input.size());
                }
                else
                {
                    text::text_set_detail::forEachToken(input, set, emit, checkpoint);
                }
            }
        }
        const auto destination = write(instruction.result, ValueType::DynamicArray);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->dynamicArray() = std::move(owned);
        return {};
    }
    std::uint64_t result = 0;
    switch (operation)
    {
    case LibraryOperation::TextSpanBytes:
        result = text::spanBytes(input, characters, checkpoint);
        break;
    case LibraryOperation::TextSpanNotBytes:
        result = text::spanNotBytes(input, characters, checkpoint);
        break;
    case LibraryOperation::TextSpanCodepoints:
        result = text::spanCodepoints(input, characters, memory, checkpoint);
        break;
    case LibraryOperation::TextSpanNotCodepoints:
        result = text::spanNotCodepoints(input, characters, memory, checkpoint);
        break;
    default:
        return invalid("unknown text-set operation");
    }
    const auto destination = write(instruction.result, ValueType::U64);
    if (!destination)
    {
        return std::unexpected(destination.error());
    }
    (*destination)->scalar.setUnsignedInteger(result);
    return {};
}
}
