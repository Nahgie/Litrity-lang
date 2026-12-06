#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/OperationFailure.h"
#include "Runtime/StandardLibrary/Scan.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeScan(const BytecodeProgram& program,
                                                           const BytecodeInstruction& instruction,
                                                           std::pmr::memory_resource* memory,
                                                           Read&& read,
                                                           Write&& write,
                                                           Resolve&& resolve,
                                                           Trap&& trap,
                                                           Checkpoint checkpoint)
{
    using runtime::LibraryOperation;
    namespace scan = runtime::stdlib;
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::Scan ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 6 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset)
    {
        return invalid("scan arguments are outside verified storage");
    }
    std::array<const VmValue*, 6> args{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("scan argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
    }
    if (!args[0]->stringValue())
    {
        return invalid("scan input string storage is invalid");
    }
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    const auto input = std::string_view(*args[0]->stringValue());
    const auto positionSource = resolve(*args[1], false);
    if (!positionSource)
    {
        return std::unexpected(positionSource.error());
    }
    if (!(*positionSource)->initialized || (*positionSource)->type != ValueType::U64)
    {
        return invalid("scan position is not an initialized u64");
    }
    const auto position = (*positionSource)->scalar.unsignedInteger();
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
    const auto failure = [&](scan::ParseError error) -> std::expected<void, RuntimeTrap>
    {
        if (error == scan::ParseError::InvalidText || error == scan::ParseError::OutOfRange)
        {
            return boolean(false);
        }
        if (error == scan::ParseError::InvalidArgument)
        {
            return std::unexpected(trap(RuntimeTrapKind::InvalidArgument,
                                        instruction.range,
                                        "scan position, radix or maximum scalar count is invalid"));
        }
        throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure, "scan conversion failed"};
    };
    const auto commit =
        [&](std::uint64_t next, std::uint32_t output, auto&& publish) -> std::expected<void, RuntimeTrap>
    {
        checkpoint(0);
        if (output == 0 && next == position)
        {
            return operation == LibraryOperation::ScanSkipSpace ? std::expected<void, RuntimeTrap>{} : boolean(true);
        }
        // Detach every writable path before changing any language value. A
        // second COW traversal can relocate a first leaf, so reacquire afterward.
        const auto preparedPosition = resolve(*args[1], true);
        if (!preparedPosition)
        {
            return std::unexpected(preparedPosition.error());
        }
        if (output != 0)
        {
            const auto preparedOutput = resolve(*args[output], true);
            if (!preparedOutput)
            {
                return std::unexpected(preparedOutput.error());
            }
        }
        const auto targetPosition = resolve(*args[1], false);
        if (!targetPosition)
        {
            return std::unexpected(targetPosition.error());
        }
        VmValue* targetOutput = nullptr;
        if (output != 0)
        {
            const auto resolved = resolve(*args[output], false);
            if (!resolved)
            {
                return std::unexpected(resolved.error());
            }
            targetOutput = *resolved;
        }
        VmValue* result = nullptr;
        if (operation != LibraryOperation::ScanSkipSpace)
        {
            const auto destination = write(instruction.result, ValueType::Bool);
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            result = *destination;
        }
        publish(targetOutput);
        (*targetPosition)->scalar.setUnsignedInteger(next);
        if (result)
        {
            result->scalar.setBoolean(true);
        }
        return {};
    };
    if (operation == LibraryOperation::ScanSkipSpace || operation == LibraryOperation::ScanTryLiteral)
    {
        if (operation == LibraryOperation::ScanTryLiteral && !args[2]->stringValue())
        {
            return invalid("scan literal string storage is invalid");
        }
        const auto next = operation == LibraryOperation::ScanSkipSpace
                              ? scan::scanSkipSpace(input, position, checkpoint)
                              : scan::scanLiteral(input, position, *args[2]->stringValue(), checkpoint);
        return next ? commit(*next,
                             0,
                             [](VmValue*) noexcept
                             {
                             })
                    : failure(next.error());
    }
    if (operation == LibraryOperation::ScanTrySet)
    {
        if (!args[2]->stringValue())
        {
            return invalid("scan set string storage is invalid");
        }
        const auto next = scan::scanSet(input,
                                        position,
                                        *args[2]->stringValue(),
                                        args[3]->scalar.boolean(),
                                        args[4]->scalar.unsignedInteger(),
                                        memory,
                                        checkpoint);
        if (!next)
        {
            return failure(next.error());
        }
        auto text = scan::text_detail::create(
            static_cast<std::size_t>(*next - position),
            memory,
            [&](std::span<char> target)
            {
                scan::text_detail::copy(
                    target, input.substr(static_cast<std::size_t>(position), target.size()), checkpoint);
            });
        auto owned = std::allocate_shared<const std::pmr::string>(
            std::pmr::polymorphic_allocator<std::pmr::string>(memory), std::move(text));
        return commit(*next,
                      5,
                      [&](VmValue* target) noexcept
                      {
                          target->stringValue() = std::move(owned);
                      });
    }
    if (operation != LibraryOperation::ScanTryInteger && operation != LibraryOperation::ScanTryNumber)
    {
        return invalid("unknown scan operation");
    }
    const std::uint32_t output = operation == LibraryOperation::ScanTryInteger ? 3 : 2;
    if (args[output]->referenceType >= program.referenceTypes.size())
    {
        return invalid("scan numeric output reference metadata is invalid");
    }
    const auto outputType = program.referenceTypes[args[output]->referenceType].target.type;
    if (!(operation == LibraryOperation::ScanTryInteger ? isIntegerType(outputType) : isFloatingType(outputType)))
    {
        return invalid("scan numeric output does not match its operation");
    }
    const auto execute = [&]<class Number>() -> std::expected<void, RuntimeTrap>
    {
        const auto parsed = [&]
        {
            if constexpr (std::is_floating_point_v<Number>)
            {
                return scan::scanNumber<Number>(input, position, checkpoint);
            }
            else
            {
                return scan::scanInteger<Number>(
                    input, position, static_cast<std::uint32_t>(args[2]->scalar.unsignedInteger()), checkpoint);
            }
        }();
        if (!parsed)
        {
            return failure(parsed.error());
        }
        return commit(parsed->position,
                      output,
                      [&](VmValue* target) noexcept
                      {
                          if constexpr (std::is_floating_point_v<Number>)
                          {
                              target->scalar.setFloating(parsed->value);
                          }
                          else if constexpr (std::is_signed_v<Number>)
                          {
                              target->scalar.setSignedInteger(parsed->value);
                          }
                          else
                          {
                              target->scalar.setUnsignedInteger(parsed->value);
                          }
                      });
    };
    switch (outputType)
    {
    case ValueType::I8:
        return execute.template operator()<std::int8_t>();
    case ValueType::I16:
        return execute.template operator()<std::int16_t>();
    case ValueType::I32:
        return execute.template operator()<std::int32_t>();
    case ValueType::I64:
        return execute.template operator()<std::int64_t>();
    case ValueType::U8:
        return execute.template operator()<std::uint8_t>();
    case ValueType::U16:
        return execute.template operator()<std::uint16_t>();
    case ValueType::U32:
        return execute.template operator()<std::uint32_t>();
    case ValueType::U64:
        return execute.template operator()<std::uint64_t>();
    case ValueType::F32:
        return execute.template operator()<float>();
    case ValueType::F64:
        return execute.template operator()<double>();
    default:
        return invalid("scan numeric output type is invalid");
    }
}
}
