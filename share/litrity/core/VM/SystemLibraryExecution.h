#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/OperationFailure.h"
#include "Runtime/StandardLibrary/File.h"
#include "Runtime/StandardLibrary/Environment.h"
#include "Runtime/StandardLibrary/NumericParsing.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>
#include <expected>
#include <memory>
#include <memory_resource>
#include <string_view>
#include <type_traits>

namespace litrity::detail
{
namespace system_library_detail
{
template <class Number, class Checkpoint>
[[nodiscard]] std::expected<VmScalarPayload, runtime::stdlib::ParseError>
parseNumber(std::string_view text, std::uint32_t radix, Checkpoint checkpoint)
{
    const auto parsed = [&]
    {
        if constexpr (std::is_floating_point_v<Number>)
        {
            return runtime::stdlib::parseFloat<Number>(text, checkpoint);
        }
        else
        {
            return runtime::stdlib::parseInteger<Number>(text, radix, checkpoint);
        }
    }();
    if (!parsed)
    {
        return std::unexpected(parsed.error());
    }
    VmScalarPayload result;
    if constexpr (std::is_floating_point_v<Number>)
    {
        result.setFloating(*parsed);
    }
    else if constexpr (std::is_signed_v<Number>)
    {
        result.setSignedInteger(*parsed);
    }
    else
    {
        result.setUnsignedInteger(*parsed);
    }
    return result;
}

template <class Checkpoint>
[[nodiscard]] std::expected<VmScalarPayload, runtime::stdlib::ParseError>
parseScalar(ValueType type, std::string_view text, std::uint32_t radix, Checkpoint checkpoint)
{
    switch (type)
    {
    case ValueType::I8:
        return parseNumber<std::int8_t>(text, radix, checkpoint);
    case ValueType::I16:
        return parseNumber<std::int16_t>(text, radix, checkpoint);
    case ValueType::I32:
        return parseNumber<std::int32_t>(text, radix, checkpoint);
    case ValueType::I64:
        return parseNumber<std::int64_t>(text, radix, checkpoint);
    case ValueType::U8:
        return parseNumber<std::uint8_t>(text, radix, checkpoint);
    case ValueType::U16:
        return parseNumber<std::uint16_t>(text, radix, checkpoint);
    case ValueType::U32:
        return parseNumber<std::uint32_t>(text, radix, checkpoint);
    case ValueType::U64:
        return parseNumber<std::uint64_t>(text, radix, checkpoint);
    case ValueType::F32:
        return parseNumber<float>(text, radix, checkpoint);
    case ValueType::F64:
        return parseNumber<double>(text, radix, checkpoint);
    default:
        return std::unexpected(runtime::stdlib::ParseError::InternalFailure);
    }
}
}

// Read and Resolve are the VM's checked register/reference operations. Reference
// resolution for writing is deliberately delayed until a complete result exists.
template <class Read, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<bool, RuntimeTrap> executeSystemLibrary(const BytecodeProgram& program,
                                                                    const BytecodeInstruction& instruction,
                                                                    std::pmr::memory_resource* memory,
                                                                    Read&& read,
                                                                    Resolve&& resolve,
                                                                    Trap&& trap,
                                                                    Checkpoint checkpoint)
{
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    if (instruction.argumentCount > 3 || instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset)
    {
        return invalid("system library arguments are outside verified storage");
    }
    std::array<const VmValue*, 3> arguments{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("system library argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        arguments[index] = *value;
        if ((*value)->type == ValueType::String && !(*value)->stringValue())
        {
            return invalid("system library string storage is invalid");
        }
    }
    const auto operation = static_cast<runtime::LibraryOperation>(instruction.fieldIndex);
    const auto text = [&](std::uint32_t index) -> std::string_view
    {
        return *arguments[index]->stringValue();
    };
    if (operation == runtime::LibraryOperation::IoPrint || operation == runtime::LibraryOperation::IoPrintln)
    {
        return runtime::stdlib::standardStreams().printValidatedText(
            text(0), operation == runtime::LibraryOperation::IoPrintln, checkpoint);
    }
    const bool integer = operation == runtime::LibraryOperation::IntegerTryParse;
    if (integer || operation == runtime::LibraryOperation::FloatTryParse)
    {
        const auto* reference = arguments[integer ? 2U : 1U];
        if (reference == nullptr || reference->referenceType >= program.referenceTypes.size())
        {
            return invalid("numeric parsing output reference metadata is invalid");
        }
        const auto& metadata = program.referenceTypes[reference->referenceType];
        const auto parsed = system_library_detail::parseScalar(
            metadata.target.type,
            text(0),
            integer ? static_cast<std::uint32_t>(arguments[1]->scalar.unsignedInteger()) : 10,
            checkpoint);
        if (!parsed)
        {
            switch (parsed.error())
            {
            case runtime::stdlib::ParseError::InvalidText:
            case runtime::stdlib::ParseError::OutOfRange:
                return false;
            case runtime::stdlib::ParseError::InvalidArgument:
                return std::unexpected(
                    trap(RuntimeTrapKind::InvalidArgument, instruction.range, "integer radix must be 2 through 36"));
            case runtime::stdlib::ParseError::InternalFailure:
                throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                                "numeric parsing kernel failed"};
            }
        }
        const auto destination = resolve(*reference, true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->scalar = *parsed;
        return true;
    }

    if (operation == runtime::LibraryOperation::IoReadByte || operation == runtime::LibraryOperation::IoReadChar)
    {
        std::uint8_t byte = 0;
        std::uint32_t scalar = 0;
        const bool character = operation == runtime::LibraryOperation::IoReadChar;
        if (!(character ? runtime::stdlib::standardStreams().tryReadChar(scalar, checkpoint)
                        : runtime::stdlib::standardStreams().tryReadByte(byte, checkpoint)))
        {
            return false;
        }
        const auto destination = resolve(*arguments[0], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->scalar.setUnsignedInteger(character ? scalar : byte);
        return true;
    }
    if (operation == runtime::LibraryOperation::IoWriteByte)
    {
        return runtime::stdlib::standardStreams().tryWriteByte(
            static_cast<std::uint8_t>(arguments[0]->scalar.unsignedInteger()), checkpoint);
    }
    if (operation == runtime::LibraryOperation::FileWriteBytes ||
        operation == runtime::LibraryOperation::IoWriteChunk ||
        operation == runtime::LibraryOperation::IoTryWriteChunkBuffered)
    {
        const bool standardOutput = operation != runtime::LibraryOperation::FileWriteBytes;
        const auto source = resolve(*arguments[standardOutput ? 0 : 1], false);
        if (!source)
        {
            return std::unexpected(source.error());
        }
        const auto& array = (*source)->dynamicArray();
        const auto count = array ? array->values.size() : 0;
        const auto element = [&](std::size_t index)
        {
            return static_cast<std::uint8_t>(array->values[index].scalar.unsignedInteger());
        };
        if (operation == runtime::LibraryOperation::IoTryWriteChunkBuffered)
        {
            return runtime::stdlib::standardStreams().tryWriteElements<false>(count, element, checkpoint);
        }
        return standardOutput ? runtime::stdlib::standardStreams().tryWriteElements(count, element, checkpoint)
                              : runtime::stdlib::tryWriteElements(text(0), count, element, checkpoint);
    }
    if (operation == runtime::LibraryOperation::FileReadBytes ||
        operation == runtime::LibraryOperation::DirectoryList || operation == runtime::LibraryOperation::IoReadChunk)
    {
        std::pmr::vector<std::uint8_t> bytes(memory);
        std::pmr::vector<std::pmr::string> entries(memory);
        const bool listing = operation == runtime::LibraryOperation::DirectoryList;
        const bool standardInput = operation == runtime::LibraryOperation::IoReadChunk;
        if (!(listing         ? runtime::stdlib::tryListDirectory(text(0), entries, checkpoint)
              : standardInput ? runtime::stdlib::standardStreams().tryReadChunk(
                                    arguments[0]->scalar.unsignedInteger(), bytes, checkpoint)
                              : runtime::stdlib::tryReadBytes(text(0), bytes, checkpoint)))
        {
            return false;
        }
        const auto count = listing ? entries.size() : bytes.size();
        checkpoint(static_cast<std::uint64_t>(count));
        auto owned =
            std::allocate_shared<VmArrayStorage>(std::pmr::polymorphic_allocator<VmArrayStorage>(memory), memory);
        owned->values.reserve(count);
        for (std::size_t index = 0; index < count; ++index)
        {
            VmValue element;
            element.managed = VmManagedPayload(memory);
            element.initialized = true;
            if (listing)
            {
                element.type = ValueType::String;
                element.stringValue() = std::allocate_shared<const std::pmr::string>(
                    std::pmr::polymorphic_allocator<std::pmr::string>(memory), std::move(entries[index]));
            }
            else
            {
                element.type = ValueType::U8;
                element.scalar.setUnsignedInteger(bytes[index]);
            }
            owned->values.emplace_back(std::move(element));
        }
        const auto destination = resolve(*arguments[1], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->dynamicArray() = std::move(owned);
        return true;
    }

    if (operation == runtime::LibraryOperation::EnvironmentGet)
    {
        std::expected<bool, RuntimeTrap> result = false;
        static_cast<void>(runtime::stdlib::withEnvironment(
            text(0),
            memory,
            [&](std::string_view value)
            {
                auto owned = std::allocate_shared<const std::pmr::string>(
                    std::pmr::polymorphic_allocator<std::pmr::string>(memory), value);
                const auto destination = resolve(*arguments[1], true);
                if (!destination)
                {
                    result = std::unexpected(destination.error());
                    return;
                }
                (*destination)->stringValue() = std::move(owned);
                result = true;
            },
            checkpoint));
        return result;
    }
    std::pmr::string output(memory);
    std::uint32_t outputIndex = 3;
    bool succeeded = false;
    switch (operation)
    {
    case runtime::LibraryOperation::IoReadLine:
        outputIndex = 0;
        succeeded = runtime::stdlib::standardStreams().tryReadLine(output, checkpoint);
        break;
    case runtime::LibraryOperation::IoReadToken:
        outputIndex = 0;
        succeeded = runtime::stdlib::standardStreams().tryReadToken(output, checkpoint);
        break;
    case runtime::LibraryOperation::IoWrite:
    case runtime::LibraryOperation::IoWriteLine:
    case runtime::LibraryOperation::IoWriteError:
        return runtime::stdlib::standardStreams().tryWrite(text(0),
                                                           operation == runtime::LibraryOperation::IoWriteLine,
                                                           operation == runtime::LibraryOperation::IoWriteError,
                                                           checkpoint);
    case runtime::LibraryOperation::FileReadText:
        outputIndex = 1;
        succeeded = runtime::stdlib::tryReadText(text(0), output, checkpoint);
        break;
    case runtime::LibraryOperation::FileWriteText:
        return runtime::stdlib::tryWriteText(text(0), text(1), checkpoint);
    case runtime::LibraryOperation::PathJoin:
        outputIndex = 2;
        succeeded = runtime::stdlib::tryJoinPath(text(0), text(1), output, checkpoint);
        break;
    default:
        return invalid("unsupported system library operation");
    }
    if (!succeeded)
    {
        return false;
    }
    auto owned = std::allocate_shared<const std::pmr::string>(std::pmr::polymorphic_allocator<std::pmr::string>(memory),
                                                              std::move(output));
    const auto destination = resolve(*arguments[outputIndex], true);
    if (!destination)
    {
        return std::unexpected(destination.error());
    }
    (*destination)->stringValue() = std::move(owned);
    return true;
}
}
