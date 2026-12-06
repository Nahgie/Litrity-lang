#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/StandardLibrary/Binary.h"
#include "VM/ArrayAlgorithmExecution.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeBinary(const BytecodeProgram& program,
                                                             const BytecodeInstruction& instruction,
                                                             std::pmr::memory_resource*,
                                                             Read&& read,
                                                             Write&& write,
                                                             Resolve&& resolve,
                                                             Trap&& trap,
                                                             Checkpoint checkpoint)
{
    using namespace runtime::stdlib;
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::Binary ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 4 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("binary call metadata is outside verified storage");
    }
    std::array<const VmValue*, 4> arguments{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("binary argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        arguments[index] = *value;
    }
    const auto operation = static_cast<runtime::LibraryOperation>(instruction.fieldIndex);
    const auto action = binaryAction(operation);
    const auto boolean = [&](bool value) -> std::expected<void, RuntimeTrap>
    {
        const auto output = write(instruction.result, ValueType::Bool);
        if (!output)
        {
            return std::unexpected(output.error());
        }
        (*output)->scalar.setBoolean(value);
        return {};
    };
    const auto execute = [&]<class Scalar>() -> std::expected<void, RuntimeTrap>
    {
        const auto source = resolve(*arguments[0], false);
        if (!source)
        {
            return std::unexpected(source.error());
        }
        if ((*source)->type != ValueType::DynamicArray)
        {
            return invalid("binary input is not a byte array");
        }
        const auto* observed = array_algorithm_detail::values(**source, false);
        const auto size = observed ? observed->size() : 0;
        const auto bigEndian = binaryBigEndian(arguments[2]->scalar.unsignedInteger());
        if (!bigEndian.has_value())
        {
            return std::unexpected(
                trap(RuntimeTrapKind::InvalidArgument, instruction.range, "binary byte order is invalid"));
        }
        if (action == BinaryAction::Read)
        {
            const auto offset = arguments[1]->scalar.unsignedInteger();
            if (!binaryRange<Scalar>(size, offset))
            {
                return boolean(false);
            }
            checkpoint(sizeof(Scalar));
            Scalar value{};
            static_cast<void>(readBinary<Scalar>(
                size,
                [&](std::size_t index)
                {
                    return static_cast<std::uint8_t>((*observed)[index].scalar.unsignedInteger());
                },
                offset,
                *bigEndian,
                value));
            const auto destination = resolve(*arguments[3], true);
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            if constexpr (std::is_floating_point_v<Scalar>)
            {
                (*destination)->scalar.setFloating(value);
            }
            else if constexpr (std::is_signed_v<Scalar>)
            {
                (*destination)->scalar.setSignedInteger(value);
            }
            else
            {
                (*destination)->scalar.setUnsignedInteger(value);
            }
            return boolean(true);
        }
        const auto input = arguments[action == BinaryAction::Append ? 1 : 3]->scalar;
        Scalar scalar{};
        if constexpr (std::is_floating_point_v<Scalar>)
        {
            scalar = static_cast<Scalar>(input.floating());
        }
        else if constexpr (std::is_signed_v<Scalar>)
        {
            scalar = static_cast<Scalar>(input.signedInteger());
        }
        else
        {
            scalar = static_cast<Scalar>(input.unsignedInteger());
        }
        const auto offset =
            action == BinaryAction::Append ? static_cast<std::uint64_t>(size) : arguments[1]->scalar.unsignedInteger();
        if (action == BinaryAction::Write && !binaryRange<Scalar>(size, offset))
        {
            return boolean(false);
        }
        checkpoint(sizeof(Scalar));
        const auto destination = resolve(*arguments[0], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        if (action == BinaryAction::Write)
        {
            auto* values = array_algorithm_detail::values(**destination, true);
            if (!values)
            {
                return invalid("binary array storage disappeared");
            }
            static_cast<void>(writeBinary<Scalar>(
                values->size(),
                [&](std::size_t index, std::uint8_t byte)
                {
                    (*values)[index].scalar.setUnsignedInteger(byte);
                },
                offset,
                *bigEndian,
                scalar));
            return boolean(true);
        }
        auto& owner = (*destination)->dynamicArray();
        // A borrowed parent array can outlive the current execution's domain.
        // Preserve its allocator when replacing shared storage.
        auto* arrayMemory = owner ? owner->values.get_allocator().resource() : (*destination)->managed.resource();
        const auto maximum = std::min<std::size_t>(
            static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(VmValue),
            std::numeric_limits<std::uint64_t>::max());
        if (size > maximum || sizeof(Scalar) > maximum - size)
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                            "binary append exceeds array limit"};
        }
        const auto total = size + sizeof(Scalar);
        const auto capacity = owner ? owner->values.capacity() : 0;
        const auto growth = capacity + std::min(capacity / 2 + 1, maximum - std::min(capacity, maximum));
        const auto required = total > capacity ? std::max(total, growth) : total;
        std::shared_ptr<VmArrayStorage> replacement;
        auto* target = owner.get();
        if (!owner || owner.use_count() != 1)
        {
            replacement = std::allocate_shared<VmArrayStorage>(
                std::pmr::polymorphic_allocator<VmArrayStorage>(arrayMemory), arrayMemory);
            replacement->values.reserve(required);
            if (owner)
            {
                replacement->values.insert(replacement->values.end(), owner->values.begin(), owner->values.end());
            }
            target = replacement.get();
        }
        else
        {
            owner->values.reserve(required);
        }
        emitBinary(scalar,
                   *bigEndian,
                   [&](std::size_t, std::uint8_t byte)
                   {
                       VmValue element;
                       element.managed = VmManagedPayload(arrayMemory);
                       element.initialized = true;
                       element.type = ValueType::U8;
                       element.scalar.setUnsignedInteger(byte);
                       target->values.emplace_back(std::move(element));
                   });
        if (replacement)
        {
            owner = std::move(replacement);
        }
        const auto output = write(instruction.result, ValueType::U64);
        if (!output)
        {
            return std::unexpected(output.error());
        }
        (*output)->scalar.setUnsignedInteger(total);
        return {};
    };
    switch (binaryTypeIndex(operation))
    {
    case 0:
        return execute.template operator()<std::int8_t>();
    case 1:
        return execute.template operator()<std::int16_t>();
    case 2:
        return execute.template operator()<std::int32_t>();
    case 3:
        return execute.template operator()<std::int64_t>();
    case 4:
        return execute.template operator()<std::uint8_t>();
    case 5:
        return execute.template operator()<std::uint16_t>();
    case 6:
        return execute.template operator()<std::uint32_t>();
    case 7:
        return execute.template operator()<std::uint64_t>();
    case 8:
        return execute.template operator()<float>();
    case 9:
        return execute.template operator()<double>();
    default:
        return invalid("unknown binary operation");
    }
}
}
