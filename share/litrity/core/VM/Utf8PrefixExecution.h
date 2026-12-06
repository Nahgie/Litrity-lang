#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/Utf8Prefix.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeUtf8Prefix(const BytecodeProgram& program,
                                                                 const BytecodeInstruction& instruction,
                                                                 std::pmr::memory_resource* memory,
                                                                 Read&& read,
                                                                 Write&& write,
                                                                 Resolve&& resolve,
                                                                 Trap&& trap,
                                                                 Checkpoint checkpoint)
{
    namespace text = runtime::stdlib;
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::Utf8Prefix ||
        instruction.fieldIndex != static_cast<std::uint32_t>(runtime::LibraryOperation::TextDecodeUtf8Prefix) ||
        instruction.argumentCount != 5 || instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("UTF-8 prefix call is outside verified storage");
    }
    std::array<const VmValue*, 5> args{};
    for (std::uint32_t index = 0; index < args.size(); ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("UTF-8 prefix argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
    }
    const auto input = resolve(*args[0], false);
    if (!input)
    {
        return std::unexpected(input.error());
    }
    const auto& array = (*input)->dynamicArray();
    const auto count = array ? array->values.size() : 0;
    const auto element = [&](std::size_t index)
    {
        return static_cast<std::uint8_t>(array->values[index].scalar.unsignedInteger());
    };
    const auto fromByte = args[1]->scalar.unsignedInteger();
    const auto plan = text::planUtf8Prefix(count, fromByte, args[2]->scalar.boolean(), element, checkpoint);
    if (!plan)
    {
        return std::unexpected(
            trap(RuntimeTrapKind::InvalidArgument, instruction.range, "UTF-8 start exceeds the byte array length"));
    }
    const auto result = write(instruction.result, ValueType::U32);
    if (!result)
    {
        return std::unexpected(result.error());
    }
    if (plan->status == text::Utf8Status::Invalid)
    {
        (*result)->scalar.setUnsignedInteger(static_cast<std::uint32_t>(plan->status));
        return {};
    }
    auto value = text::text_detail::create(
        plan->consumed,
        memory,
        [&](std::span<char> destination)
        {
            text::utf8PrefixTo(destination, static_cast<std::size_t>(fromByte), element, checkpoint);
        });
    auto owned = std::allocate_shared<const std::pmr::string>(std::pmr::polymorphic_allocator<std::pmr::string>(memory),
                                                              std::move(value));
    // Both paths must finish COW preparation before either value is changed.
    // Verified disjoint borrows keep their prepared leaves stable through commit.
    const auto output = resolve(*args[3], true);
    if (!output)
    {
        return std::unexpected(output.error());
    }
    const auto consumed = resolve(*args[4], true);
    if (!consumed)
    {
        return std::unexpected(consumed.error());
    }
    (*output)->stringValue() = std::move(owned);
    (*consumed)->scalar.setUnsignedInteger(static_cast<std::uint64_t>(plan->consumed));
    (*result)->scalar.setUnsignedInteger(static_cast<std::uint32_t>(plan->status));
    return {};
}
} // namespace litrity::detail
