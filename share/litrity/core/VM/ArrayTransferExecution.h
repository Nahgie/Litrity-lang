#pragma once

#include "Runtime/ArrayTransfer.h"
#include "Runtime/OperationFailure.h"
#include "VM/ArrayAlgorithmExecution.h"
#include "VM/VirtualMachine.h"

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeArrayTransfer(const BytecodeProgram& program,
                                                                    const BytecodeInstruction& instruction,
                                                                    std::pmr::memory_resource*,
                                                                    Read&& read,
                                                                    Write&&,
                                                                    Resolve&& resolve,
                                                                    Trap&& trap,
                                                                    Checkpoint checkpoint)
{
    using runtime::LibraryOperation;
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto bounds = [&]
    {
        return std::unexpected(
            trap(RuntimeTrapKind::ArrayBounds, instruction.range, "array transfer range is invalid"));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::ArrayTransfer ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 5 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset)
    {
        return invalid("array transfer metadata is outside verified storage");
    }
    std::array<const VmValue*, 5> arguments{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("array transfer argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        arguments[index] = *value;
    }
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    const auto observed = resolve(*arguments[0], false);
    if (!observed)
    {
        return std::unexpected(observed.error());
    }
    const auto* existing = array_algorithm_detail::values(**observed, false);
    const auto size = existing ? existing->size() : 0;
    if (operation == LibraryOperation::ArrayInsert)
    {
        const auto position = arguments[1]->scalar.unsignedInteger();
        if (!runtime::arrayTransferRange(size, position, 0))
        {
            return bounds();
        }
        if ((*observed)->type != ValueType::DynamicArray)
        {
            return invalid("insert receiver is not a dynamic array");
        }
        checkpoint(1);
        const auto destination = resolve(*arguments[0], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        auto& owner = (*destination)->dynamicArray();
        auto* resource = owner ? owner->values.get_allocator().resource() : (*destination)->managed.resource();
        const auto maximum = std::min<std::size_t>(
            static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(VmValue),
            std::numeric_limits<std::uint64_t>::max());
        if (size >= maximum)
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                            "array insert exceeds array limit"};
        }
        const auto capacity = owner ? owner->values.capacity() : 0;
        const auto grown = capacity + std::min(capacity / 2 + 1, maximum - std::min(capacity, maximum));
        const auto required = size + 1 > capacity ? std::max(size + 1, grown) : size + 1;
        const auto at = static_cast<std::size_t>(position);
        if (!owner || owner.use_count() != 1)
        {
            auto replacement = std::allocate_shared<VmArrayStorage>(
                std::pmr::polymorphic_allocator<VmArrayStorage>(resource), resource);
            replacement->values.reserve(required);
            for (std::size_t index = 0; index <= size; ++index)
            {
                checkpoint(1);
                replacement->values.emplace_back(
                    index == at ? *arguments[2] : owner->values[index - static_cast<std::size_t>(index > at)]);
            }
            owner = std::move(replacement);
            return {};
        }
        // Clone the captured value before changing the vector, then transfer
        // existing owners by move. A failed clone cannot leave a shifted array.
        VmValue inserted = *arguments[2];
        owner->values.reserve(required);
        auto& values = owner->values;
        if (at == size)
        {
            values.emplace_back(std::move(inserted));
            return {};
        }
        values.emplace_back(std::move(values.back()));
        for (auto index = size - 1; index > at; --index)
        {
            checkpoint(1);
            values[index] = std::move(values[index - 1]);
        }
        values[at] = std::move(inserted);
        return {};
    }
    const bool external = operation == LibraryOperation::ArrayCopyFrom;
    if (!external && operation != LibraryOperation::ArrayCopyWithin)
    {
        return invalid("unknown array transfer operation");
    }
    const std::uint32_t first = external ? 2 : 1;
    const auto to = arguments[first]->scalar.unsignedInteger();
    const auto from = arguments[first + 1]->scalar.unsignedInteger();
    const auto count = arguments[first + 2]->scalar.unsignedInteger();
    const auto source = external ? resolve(*arguments[1], false) : observed;
    if (!source)
    {
        return std::unexpected(source.error());
    }
    const auto* sourceValues = array_algorithm_detail::values(**source, false);
    const auto sourceSize = sourceValues ? sourceValues->size() : 0;
    if (!runtime::arrayTransferRange(size, to, count) || !runtime::arrayTransferRange(sourceSize, from, count))
    {
        return bounds();
    }
    if (count == 0 || (!external && to == from))
    {
        return {};
    }
    checkpoint(0);
    const auto destination = resolve(*arguments[0], true);
    if (!destination)
    {
        return std::unexpected(destination.error());
    }
    auto* values = array_algorithm_detail::values(**destination, true);
    const auto currentSource = external ? resolve(*arguments[1], false) : destination;
    if (!currentSource)
    {
        return std::unexpected(currentSource.error());
    }
    sourceValues = array_algorithm_detail::values(**currentSource, false);
    if (!values || !sourceValues)
    {
        return invalid("array transfer storage disappeared");
    }
    const auto copied = runtime::copyArrayRange(
        static_cast<std::size_t>(to),
        static_cast<std::size_t>(from),
        static_cast<std::size_t>(count),
        !external,
        [&](std::size_t target, std::size_t index) -> std::expected<void, DiagnosticCode>
        {
            (*values)[target] = (*sourceValues)[index];
            return {};
        },
        checkpoint);
    return copied ? std::expected<void, RuntimeTrap>{} : invalid("array transfer failed its verified element contract");
}
}
