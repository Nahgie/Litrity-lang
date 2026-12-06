#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/OperationFailure.h"
#include "Runtime/StandardLibrary/Text.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeTextUtility(const BytecodeProgram& program,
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
    if (!signature || signature->arguments != runtime::LibraryArguments::TextUtility ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 3 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("text utility arguments are outside verified storage");
    }
    std::array<const VmValue*, 3> args{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("text utility argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
        if ((*value)->type == ValueType::String && !(*value)->stringValue())
        {
            return invalid("text utility string storage is invalid");
        }
    }
    const auto boolean = [&](bool value) -> std::expected<void, RuntimeTrap>
    {
        const auto destination = write(instruction.result, ValueType::Bool);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->scalar.setBoolean(value);
        return {};
    };
    const auto publish = [&](std::shared_ptr<const std::pmr::string> value) -> std::expected<void, RuntimeTrap>
    {
        const auto destination = write(instruction.result, ValueType::String);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->stringValue() = std::move(value);
        return {};
    };
    const auto own = [&](std::pmr::string value)
    {
        return std::allocate_shared<const std::pmr::string>(std::pmr::polymorphic_allocator<std::pmr::string>(memory),
                                                            std::move(value));
    };
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    switch (operation)
    {
    case LibraryOperation::TextTryByteOffset:
    case LibraryOperation::TextTryCodepointOffset:
    {
        std::uint64_t offset = 0;
        const bool found =
            operation == LibraryOperation::TextTryByteOffset
                ? text::tryByteOffset(*args[0]->stringValue(), args[1]->scalar.unsignedInteger(), offset, checkpoint)
                : text::tryCodepointOffset(
                      *args[0]->stringValue(), args[1]->scalar.unsignedInteger(), offset, checkpoint);
        if (!found)
        {
            return boolean(false);
        }
        const auto destination = resolve(*args[2], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->scalar.setUnsignedInteger(offset);
        return boolean(true);
    }
    case LibraryOperation::TextRepeat:
    {
        const auto& input = args[0]->stringValue();
        const auto count = args[1]->scalar.unsignedInteger();
        if (count == 1 || input->empty())
        {
            return publish(input);
        }
        return publish(own(text::repeatText(*input, count, memory, checkpoint)));
    }
    case LibraryOperation::TextRepeatSeparated:
    {
        const auto& input = args[0]->stringValue();
        const auto count = args[1]->scalar.unsignedInteger();
        const auto& separator = args[2]->stringValue();
        if (count == 1 || (input->empty() && (count == 0 || separator->empty())))
        {
            return publish(input);
        }
        if (input->empty() && count == 2)
        {
            return publish(separator);
        }
        return publish(own(text::repeatSeparatedText(*input, count, *separator, memory, checkpoint)));
    }
    case LibraryOperation::TextReverseCodepoints:
    {
        const auto& input = args[0]->stringValue();
        return input->size() <= 1 ? publish(input) : publish(own(text::reverseCodepoints(*input, memory, checkpoint)));
    }
    case LibraryOperation::TextEncodeUtf8:
    {
        const auto& input = *args[0]->stringValue();
        auto owned =
            std::allocate_shared<VmArrayStorage>(std::pmr::polymorphic_allocator<VmArrayStorage>(memory), memory);
        owned->values.reserve(input.size());
        for (std::size_t start = 0; start < input.size();)
        {
            const auto count = std::min(text::text_detail::kWorkChunk, input.size() - start);
            checkpoint(static_cast<std::uint64_t>(count));
            for (std::size_t index = start; index < start + count; ++index)
            {
                VmValue element;
                element.managed = VmManagedPayload(memory);
                element.initialized = true;
                element.type = ValueType::U8;
                element.scalar.setUnsignedInteger(static_cast<std::uint8_t>(input[index]));
                owned->values.emplace_back(std::move(element));
            }
            start += count;
        }
        const auto destination = write(instruction.result, ValueType::DynamicArray);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->dynamicArray() = std::move(owned);
        return {};
    }
    case LibraryOperation::TextJoin:
    case LibraryOperation::TextTryDecodeUtf8:
    {
        const auto input = resolve(*args[0], false);
        if (!input)
        {
            return std::unexpected(input.error());
        }
        const auto& array = (*input)->dynamicArray();
        const auto count = array ? array->values.size() : 0;
        if (operation == LibraryOperation::TextJoin)
        {
            if (count == 1)
            {
                if (!array->values[0].stringValue())
                {
                    return invalid("text join string element storage is invalid");
                }
                return publish(array->values[0].stringValue());
            }
            const auto element = [&](std::size_t index) -> std::string_view
            {
                if (!array->values[index].stringValue())
                {
                    throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                                    "text join string element storage is invalid"};
                }
                return *array->values[index].stringValue();
            };
            return publish(own(text::joinText(count, element, *args[1]->stringValue(), memory, checkpoint)));
        }
        const auto element = [&](std::size_t index)
        {
            return static_cast<std::uint8_t>(array->values[index].scalar.unsignedInteger());
        };
        if (!text::validUtf8Bytes(count, element, checkpoint))
        {
            return boolean(false);
        }
        auto value = text::text_detail::create(count,
                                               memory,
                                               [&](std::span<char> destination)
                                               {
                                                   text::decodeUtf8BytesTo(destination, element, checkpoint);
                                               });
        auto owned = own(std::move(value));
        const auto destination = resolve(*args[1], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->stringValue() = std::move(owned);
        return boolean(true);
    }
    default:
        return invalid("unknown text utility operation");
    }
}
} // namespace litrity::detail
