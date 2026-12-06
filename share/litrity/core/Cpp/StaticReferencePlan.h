#pragma once

#include "Compiler/TypedIR.h"

#include <array>
#include <memory_resource>
#include <stop_token>
#include <vector>

namespace litrity::cpp_detail
{

// A descriptor keeps its actual root and captured indices. This plan proves
// only the types of those steps; it never caches an element address or index.
// Multiple definitions, external roots and cycles retain runtime resolution.
class StaticReferencePlan
{
public:
    static constexpr std::size_t kMaximumSteps = 32;

    struct Path
    {
        IrRegister root = kInvalidIrRegister;
        std::array<IrInstructionId, kMaximumSteps> steps{};
        std::size_t size = 0;
    };

    explicit StaticReferencePlan(std::pmr::memory_resource* resource)
        : definitions_(0, resource)
    {
    }

    [[nodiscard]] bool
    prepare(const TypedProgram& program, IrFunctionId functionId, const std::stop_token& stop, bool enabled)
    {
        if (stop.stop_requested())
        {
            return false;
        }
        const auto& function = program.function(functionId);
        first_ = function.firstRegister;
        definitions_.clear();
        if (!enabled)
        {
            return true;
        }
        definitions_.resize(function.registerCount);
        const auto define = [&](IrRegister value, IrInstructionId instruction)
        {
            if (value >= first_ && value - first_ < definitions_.size() &&
                program.registerType(value) == ValueType::Reference)
            {
                auto& definition = definitions_[value - first_];
                definition.instruction = definition.seen ? kInvalidIrInstructionId : instruction;
                definition.seen = true;
            }
        };
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            define(program.parameterRegister(function.parameterOffset + index), kInvalidIrInstructionId);
        }
        for (std::uint32_t index = 0; index < function.blockCount; ++index)
        {
            const auto& block = program.block(function.firstBlock + index);
            if (!block.reachable)
            {
                continue;
            }
            for (auto id = block.firstInstruction; id != kInvalidIrInstructionId; id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& instruction = program.instruction(id);
                define(instruction.result, id);
                // These instructions also overwrite an operand. A reference
                // produced that way has no fixed local descriptor schema.
                if (instruction.opcode == IrOpcode::GeneratorNext)
                {
                    define(instruction.first, kInvalidIrInstructionId);
                }
            }
        }
        return true;
    }

    [[nodiscard]] IrInstructionId uniqueDefinition(IrRegister value) const noexcept
    {
        return value >= first_ && value - first_ < definitions_.size() ? definitions_[value - first_].instruction
                                                                       : kInvalidIrInstructionId;
    }

    [[nodiscard]] bool immediateContainerReceiver(const TypedProgram& program, IrRegister value) const noexcept
    {
        const auto id = uniqueDefinition(value);
        if (id == kInvalidIrInstructionId)
        {
            return false;
        }
        const auto& root = program.instruction(id);
        if (root.opcode != IrOpcode::MakeReference || root.global != kInvalidIrGlobalId ||
            root.first == kInvalidIrRegister || program.registerType(root.first) != ValueType::Container ||
            root.next == kInvalidIrInstructionId)
        {
            return false;
        }
        const auto& call = program.instruction(root.next);
        if (call.opcode != IrOpcode::ContainerCall || call.first != value || call.next == kInvalidIrInstructionId)
        {
            return false;
        }
        const auto& end = program.instruction(call.next);
        return end.opcode == IrOpcode::EndValueLifetime && end.first == value;
    }

    [[nodiscard]] Path path(const TypedProgram& program, IrRegister value) const noexcept
    {
        Path result;
        // At most one visit per register is useful. This also bounds Move-only
        // cycles without recursion or a per-query allocation/visited bitmap.
        for (std::size_t visited = 0; visited <= kMaximumSteps * 2; ++visited)
        {
            const auto id = uniqueDefinition(value);
            if (id == kInvalidIrInstructionId)
            {
                return {};
            }
            const auto& instruction = program.instruction(id);
            switch (instruction.opcode)
            {
            case IrOpcode::Move:
                value = instruction.first;
                continue;
            case IrOpcode::MakeReference:
                if (instruction.global != kInvalidIrGlobalId ||
                    program.registerType(instruction.first) == ValueType::Reference)
                {
                    return {};
                }
                result.root = instruction.first;
                break;
            case IrOpcode::ReferenceArrayElement:
            case IrOpcode::ReferenceStructField:
                if (result.size == result.steps.size())
                {
                    return {};
                }
                result.steps[result.size++] = id;
                if (program.registerType(instruction.first) == ValueType::Reference)
                {
                    value = instruction.first;
                    continue;
                }
                if (instruction.opcode != IrOpcode::ReferenceArrayElement)
                {
                    return {};
                }
                result.root = instruction.first;
                break;
            default:
                return {};
            }
            return result;
        }
        return {};
    }

    [[nodiscard]] IrInstructionId dequeEndpointLoad(const TypedProgram& program, IrRegister value) const noexcept
    {
        auto id = uniqueDefinition(value);
        if (id == kInvalidIrInstructionId)
        {
            return id;
        }
        if (program.instruction(id).opcode == IrOpcode::ReferenceContainerElement)
        {
            id = uniqueDefinition(program.instruction(id).first);
            if (id == kInvalidIrInstructionId)
            {
                return id;
            }
        }
        const auto& root = program.instruction(id);
        if (root.opcode != IrOpcode::MakeReference || root.global != kInvalidIrGlobalId ||
            root.first == kInvalidIrRegister || root.next == kInvalidIrInstructionId ||
            program.registerType(root.first) != ValueType::Container)
        {
            return kInvalidIrInstructionId;
        }
        const auto& type = program.containerType(program.registerContainerType(root.first));
        const auto& element = program.instruction(root.next);
        if (type.kind != ContainerKind::Deque || type.value.type != ValueType::I32 ||
            type.value.enumType != kInvalidIrEnumId || element.opcode != IrOpcode::ReferenceContainerElement ||
            element.first != root.result || (value != root.result && value != element.result) ||
            uniqueDefinition(element.result) != root.next ||
            (element.immediate != static_cast<std::int64_t>(ContainerProjection::Front) &&
             element.immediate != static_cast<std::int64_t>(ContainerProjection::Back)) ||
            element.next == kInvalidIrInstructionId)
        {
            return kInvalidIrInstructionId;
        }
        const auto& load = program.instruction(element.next);
        if (load.opcode != IrOpcode::LoadReference || load.first != element.result)
        {
            return kInvalidIrInstructionId;
        }
        // Descriptors may be elided only if both lifetimes end in this block
        // without any subsequent reference read, copy, store, call or branch.
        auto next = load.next;
        while (next != kInvalidIrInstructionId)
        {
            const auto& op = program.instruction(next);
            if (op.opcode == IrOpcode::EndValueLifetime && op.first == element.result &&
                op.next != kInvalidIrInstructionId)
            {
                const auto& end = program.instruction(op.next);
                return end.opcode == IrOpcode::EndValueLifetime && end.first == root.result ? element.next
                                                                                            : kInvalidIrInstructionId;
            }
            if ((op.opcode != IrOpcode::Move && op.opcode != IrOpcode::AddI32Checked) ||
                program.registerType(op.result) != ValueType::I32)
            {
                break;
            }
            next = op.next;
        }
        return kInvalidIrInstructionId;
    }

private:
    struct Definition
    {
        IrInstructionId instruction = kInvalidIrInstructionId;
        bool seen = false;
    };

    IrRegister first_ = kInvalidIrRegister;
    std::pmr::vector<Definition> definitions_;
};

}
