#pragma once

#include "Compiler/TypedIR.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <stop_token>
#include <vector>

namespace litrity::cpp_detail
{

[[nodiscard]] inline bool plainIntegerMap(const TypedProgram& program, IrContainerId id) noexcept
{
    if (id >= program.containerTypeCount())
    {
        return false;
    }
    const auto& type = program.containerType(id);
    return type.kind == ContainerKind::FlatMap && isIntegerType(type.key.type) &&
           (isIntegerType(type.value.type) || type.value.type == ValueType::Bool) &&
           type.key == IrTypeMetadata{.type = type.key.type} && type.value == IrTypeMetadata{.type = type.value.type};
}

// A verified ordinary frame owns each admitted map for its entire lifetime.
// Count every operand, including unreachable/auxiliary metadata, before making
// any omission. Per-register use lists keep the proof linear in IR size.
class LocalScalarMapPlan
{
public:
    explicit LocalScalarMapPlan(std::pmr::memory_resource* resource)
        : entries_(resource)
        , uses_(resource)
    {
    }

    [[nodiscard]] bool prepare(const TypedProgram& program, IrFunctionId id, const std::stop_token& stop, bool enabled)
    {
        entries_.clear();
        uses_.clear();
        const auto& function = program.function(id);
        first_ = function.firstRegister;
        if (stop.stop_requested())
        {
            return false;
        }
        if (!enabled || function.kind != FunctionKind::Ordinary || function.blockCount == 0 ||
            function.entryBlock < function.firstBlock ||
            function.entryBlock - function.firstBlock >= function.blockCount)
        {
            return true;
        }
        bool possible = false;
        for (std::uint32_t offset = 0; offset < function.registerCount; ++offset)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            possible |= scalarMap(program, first_ + offset);
        }
        if (!possible)
        {
            return true;
        }
        entries_.resize(function.registerCount);
        for (std::uint32_t offset = 0; offset < function.parameterCount; ++offset)
        {
            define(program.parameterRegister(function.parameterOffset + offset), kInvalidIrInstructionId);
        }
        bool incomingEntry = false;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const auto block = function.firstBlock + offset;
            for (auto instruction = program.block(block).firstInstruction; instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(instruction);
                incomingEntry |= value.target == function.entryBlock;
                define(value.result, instruction);
                // GeneratorNext also writes its first operand. Other implicit
                // outputs cannot pass the exact admitted operand roles below.
                if (value.opcode == IrOpcode::GeneratorNext)
                {
                    define(value.first, kInvalidIrInstructionId);
                }
                use(value.first, instruction, block, Role::First);
                use(value.second, instruction, block, Role::Other);
                use(value.third, instruction, block, Role::Other);
                for (std::uint32_t argument = 0; argument < value.argumentCount; ++argument)
                {
                    if (stop.stop_requested())
                    {
                        return false;
                    }
                    use(program.callArgument(value.argumentOffset + argument), instruction, block, Role::Other);
                }
            }
        }
        if (incomingEntry)
        {
            return true;
        }
        for (auto id = program.block(function.entryBlock).firstInstruction; id != kInvalidIrInstructionId;
             id = program.instruction(id).next)
        {
            if (stop.stop_requested())
            {
                entries_.clear();
                return false;
            }
            const auto& make = program.instruction(id);
            if (make.opcode != IrOpcode::MakeContainer || make.argumentCount != 0 ||
                make.next == kInvalidIrInstructionId || !scalarMap(program, make.result))
            {
                continue;
            }
            const auto& move = program.instruction(make.next);
            if (move.opcode != IrOpcode::Move || move.first != make.result || move.result == make.result ||
                move.next == kInvalidIrInstructionId ||
                metadata(program, move.result) != metadata(program, make.result))
            {
                continue;
            }
            const auto& end = program.instruction(move.next);
            auto* temporary = entry(make.result);
            auto* owner = entry(move.result);
            if (temporary == nullptr || owner == nullptr || temporary->definitions != 1 ||
                temporary->definition != id || owner->definitions != 1 || owner->definition != make.next ||
                end.opcode != IrOpcode::EndValueLifetime || end.first != make.result ||
                make.containerType != program.registerContainerType(make.result) ||
                !exactUses(make.result, make.next, move.next) || !admittedOwner(program, move.result, stop))
            {
                continue;
            }
            // Commit only after this owner's entire use set passes. Rejected
            // owners of the same nominal M# type retain their generic aliases.
            owner->selection = Selection::Owner;
            temporary->selection = Selection::Temporary;
            temporary->owner = move.result;
            for (auto index = owner->firstUse; index != kNoUse; index = uses_[index].next)
            {
                const auto& value = program.instruction(uses_[index].instruction);
                if (value.opcode == IrOpcode::MakeReference)
                {
                    auto& reference = *entry(value.result);
                    reference.selection = Selection::Descriptor;
                    reference.owner = move.result;
                }
            }
        }
        if (stop.stop_requested())
        {
            entries_.clear();
            return false;
        }
        return true;
    }

    [[nodiscard]] bool owns(IrRegister value) const noexcept
    {
        const auto* found = entry(value);
        return found != nullptr && found->selection == Selection::Owner;
    }

    [[nodiscard]] bool temporary(IrRegister value) const noexcept
    {
        const auto* found = entry(value);
        return found != nullptr && found->selection == Selection::Temporary;
    }

    [[nodiscard]] bool omitted(IrRegister value) const noexcept
    {
        const auto* found = entry(value);
        return found != nullptr &&
               (found->selection == Selection::Temporary || found->selection == Selection::Descriptor);
    }

    [[nodiscard]] IrRegister writeOwner(IrRegister value) const noexcept
    {
        const auto* found = entry(value);
        return found != nullptr && found->selection == Selection::Descriptor ? found->owner : kInvalidIrRegister;
    }

private:
    static constexpr std::size_t kNoUse = std::numeric_limits<std::size_t>::max();
    enum class Role : std::uint8_t
    {
        First,
        Other
    };
    enum class Selection : std::uint8_t
    {
        None,
        Owner,
        Temporary,
        Descriptor
    };

    struct Entry
    {
        std::size_t firstUse = kNoUse;
        IrInstructionId definition = kInvalidIrInstructionId;
        IrRegister owner = kInvalidIrRegister;
        std::uint8_t definitions = 0;
        Selection selection = Selection::None;
    };

    struct Use
    {
        std::size_t next;
        IrInstructionId instruction;
        IrBlockId block;
        Role role;
    };

    IrRegister first_ = kInvalidIrRegister;
    std::pmr::vector<Entry> entries_;
    std::pmr::vector<Use> uses_;

    [[nodiscard]] Entry* entry(IrRegister value) noexcept
    {
        return value >= first_ && value - first_ < entries_.size() ? &entries_[value - first_] : nullptr;
    }

    [[nodiscard]] const Entry* entry(IrRegister value) const noexcept
    {
        return value >= first_ && value - first_ < entries_.size() ? &entries_[value - first_] : nullptr;
    }

    void define(IrRegister value, IrInstructionId instruction) noexcept
    {
        if (auto* found = entry(value))
        {
            found->definition = instruction;
            if (found->definitions < 2)
            {
                ++found->definitions;
            }
        }
    }

    void use(IrRegister value, IrInstructionId instruction, IrBlockId block, Role role)
    {
        if (auto* found = entry(value))
        {
            uses_.push_back({found->firstUse, instruction, block, role});
            found->firstUse = uses_.size() - 1;
        }
    }

    [[nodiscard]] static IrTypeMetadata metadata(const TypedProgram& program, IrRegister value)
    {
        return program.registerMetadata(value);
    }

    [[nodiscard]] static bool scalarMap(const TypedProgram& program, IrRegister value)
    {
        if (value == kInvalidIrRegister || program.registerType(value) != ValueType::Container)
        {
            return false;
        }
        return plainIntegerMap(program, program.registerContainerType(value));
    }

    [[nodiscard]] bool exactUses(IrRegister value, IrInstructionId first, IrInstructionId second) const noexcept
    {
        const auto* found = entry(value);
        bool sawFirst = false;
        bool sawSecond = false;
        for (auto index = found->firstUse; index != kNoUse; index = uses_[index].next)
        {
            const auto& use = uses_[index];
            if (use.role != Role::First)
            {
                return false;
            }
            if (use.instruction == first && !sawFirst)
            {
                sawFirst = true;
            }
            else if (use.instruction == second && !sawSecond)
            {
                sawSecond = true;
            }
            else
            {
                return false;
            }
        }
        return sawFirst && sawSecond;
    }

    [[nodiscard]] bool
    admittedReference(const TypedProgram& program, const IrInstruction& reference, IrRegister owner) const
    {
        const auto* found = entry(reference.result);
        if (found == nullptr || found->definitions != 1 || reference.referenceRole != ReferenceRole::Locator ||
            reference.global != kInvalidIrGlobalId || reference.first != owner ||
            reference.second != kInvalidIrRegister || reference.third != kInvalidIrRegister ||
            reference.argumentCount != 0 || reference.next == kInvalidIrInstructionId ||
            program.registerType(reference.result) != ValueType::Reference ||
            reference.referenceType != program.registerReferenceType(reference.result))
        {
            return false;
        }
        const auto& type = program.referenceType(reference.referenceType);
        const auto& write = program.instruction(reference.next);
        if (type.readOnly || type.target != metadata(program, owner) || write.opcode != IrOpcode::ContainerCall ||
            write.unsignedImmediate != static_cast<std::uint64_t>(ContainerOperation::Write) ||
            write.first != reference.result || write.containerType != program.registerContainerType(owner) ||
            write.result != kInvalidIrRegister || write.argumentCount != 2 || write.next == kInvalidIrInstructionId)
        {
            return false;
        }
        const auto& container = program.containerType(write.containerType);
        const auto& end = program.instruction(write.next);
        return metadata(program, program.callArgument(write.argumentOffset)) == container.key &&
               metadata(program, program.callArgument(write.argumentOffset + 1)) == container.value &&
               end.opcode == IrOpcode::EndValueLifetime && end.first == reference.result &&
               exactUses(reference.result, reference.next, write.next);
    }

    [[nodiscard]] bool admittedOwner(const TypedProgram& program, IrRegister owner, const std::stop_token& stop) const
    {
        const auto& container = program.containerType(program.registerContainerType(owner));
        bool ended = false;
        for (auto index = entry(owner)->firstUse; index != kNoUse; index = uses_[index].next)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto& use = uses_[index];
            const auto& value = program.instruction(use.instruction);
            if (use.role != Role::First || !program.block(use.block).reachable)
            {
                return false;
            }
            if (value.opcode == IrOpcode::EndValueLifetime && !ended)
            {
                ended = true;
            }
            else if (value.opcode == IrOpcode::MakeReference && admittedReference(program, value, owner))
            {
            }
            else if (value.opcode == IrOpcode::ContainerCall &&
                     value.containerType == program.registerContainerType(owner))
            {
                const auto operation = static_cast<ContainerOperation>(value.unsignedImmediate);
                if (operation == ContainerOperation::Read && value.argumentCount == 1 &&
                    metadata(program, value.result) == container.value &&
                    metadata(program, program.callArgument(value.argumentOffset)) == container.key)
                {
                    continue;
                }
                if (operation == ContainerOperation::Length && value.argumentCount == 0 &&
                    program.registerType(value.result) == ValueType::U64)
                {
                    continue;
                }
                return false;
            }
            else
            {
                return false;
            }
        }
        return ended;
    }
};

} // namespace litrity::cpp_detail
