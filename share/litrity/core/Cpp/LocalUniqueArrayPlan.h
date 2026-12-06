#pragma once

#include <cstdint>

#include "Cpp/BoundedCowArrayPlan.h"

#include <bitset>

namespace litrity::cpp_detail
{

// One empty owner group is initialized once. Only the resize owner may become
// nonempty; every copy precedes initialization and every later use is dominated
// by it. Looping scalar mutations are allowed, but owner creation cannot repeat.
class LocalUniqueArrayPlan
{
public:
    static constexpr std::size_t kMaximumBlocks = 128;
    static constexpr std::size_t kMaximumInstructions = 1024;
    static constexpr std::size_t kMaximumRegisters = 64;

    [[nodiscard]] bool prepare(const TypedProgram& program,
                               IrFunctionId id,
                               const BoundedCowArrayPlan& bounded,
                               const std::stop_token& stop,
                               bool enabled) noexcept
    {
        capacity_ = 0;
        array_ = kInvalidIrArrayId;
        count_ = 0;
        const auto& function = program.function(id);
        if (!enabled || program.integerOverflowMode() != IntegerOverflowMode::Wrapping ||
            function.kind != FunctionKind::Ordinary || function.registerCount > kMaximumRegisters ||
            function.blockCount == 0 || function.blockCount > kMaximumBlocks ||
            (function.returnType != ValueType::Void && !scalar(function.returnType)))
        {
            return !stop.stop_requested();
        }
        for (std::uint32_t offset = 0; offset < function.registerCount; ++offset)
        {
            const std::uint32_t value = function.firstRegister + offset;
            if (program.registerType(value) == ValueType::DynamicArray)
            {
                const auto type = program.registerArrayType(value);
                if (bounded.capacity(value) == 0 || (array_ != kInvalidIrArrayId && array_ != type))
                {
                    return reject(stop);
                }
                array_ = type;
            }
            else if (!scalar(program.registerType(value)))
            {
                return reject(stop);
            }
        }
        if (array_ == kInvalidIrArrayId)
        {
            return !stop.stop_requested();
        }
        for (std::uint32_t offset = 0; offset < function.parameterCount; ++offset)
        {
            if (owner(program, program.parameterRegister(function.parameterOffset + offset)))
            {
                return reject(stop);
            }
        }
        const Node* origin = nullptr;
        const Node* resize = nullptr;
        std::array<const Node*, kMaximumRegisters> definitions{};
        std::array<std::bitset<kMaximumBlocks>, kMaximumBlocks> predecessors{};
        std::array<std::bitset<kMaximumBlocks>, kMaximumBlocks> reachable{};
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const std::uint32_t block = function.firstBlock + offset;
            if (!program.block(block).reachable)
            {
                return reject(stop);
            }
            std::uint32_t position = 0;
            for (auto instruction = program.block(block).firstInstruction; instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next, ++position)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(instruction);
                if (count_ == nodes_.size() || value.argumentCount != 0 || !admitted(program, value))
                {
                    return reject(stop);
                }
                auto* node = &nodes_[count_++];
                *node = {instruction, offset, position};
                if (owner(program, value.result))
                {
                    const std::uint32_t index = value.result - function.firstRegister;
                    if (index >= function.registerCount || definitions[index] != nullptr)
                    {
                        return reject(stop);
                    }
                    definitions[index] = node;
                }
                if (value.opcode == IrOpcode::MakeArray)
                {
                    if (origin != nullptr)
                    {
                        return reject(stop);
                    }
                    origin = node;
                }
                if (value.opcode == IrOpcode::ArrayResize)
                {
                    if (resize != nullptr)
                    {
                        return reject(stop);
                    }
                    resize = node;
                }
                if (value.opcode == IrOpcode::Jump || value.opcode == IrOpcode::JumpIfFalse)
                {
                    if (value.target < function.firstBlock || value.target - function.firstBlock >= function.blockCount)
                    {
                        return reject(stop);
                    }
                    const std::uint32_t target = value.target - function.firstBlock;
                    reachable[offset].set(target);
                    predecessors[target].set(offset);
                }
            }
        }
        if (origin == nullptr || resize == nullptr)
        {
            return reject(stop);
        }
        for (std::uint32_t via = 0; via < function.blockCount; ++via)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            for (std::uint32_t from = 0; from < function.blockCount; ++from)
            {
                if (reachable[from].test(via))
                {
                    reachable[from] |= reachable[via];
                }
            }
        }
        std::array<std::bitset<kMaximumBlocks>, kMaximumBlocks> dominators{};
        const std::uint32_t entry = function.entryBlock - function.firstBlock;
        if (entry >= function.blockCount)
        {
            return reject(stop);
        }
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            dominators[block].set();
        }
        dominators[entry].reset();
        dominators[entry].set(entry);
        for (std::uint32_t pass = 0; pass < function.blockCount; ++pass)
        {
            bool changed = false;
            for (std::uint32_t block = 0; block < function.blockCount; ++block)
            {
                if (block == entry)
                {
                    continue;
                }
                if (predecessors[block].none())
                {
                    return reject(stop);
                }
                auto result = dominators[block];
                result.set();
                for (std::uint32_t previous = 0; previous < function.blockCount; ++previous)
                {
                    if (predecessors[block].test(previous))
                    {
                        result &= dominators[previous];
                    }
                }
                result.set(block);
                changed |= dominators[block] != result;
                dominators[block] = result;
            }
            if (!changed)
            {
                break;
            }
        }
        const auto dominates = [&](const Node& first, const Node& second)
        {
            return first.block == second.block ? first.position <= second.position
                                               : dominators[second.block].test(first.block);
        };
        const auto canReach = [&](const Node& first, const Node& second)
        {
            return (first.block == second.block && first.position < second.position) ||
                   reachable[first.block].test(second.block);
        };
        const auto root = program.instruction(resize->instruction).first;
        const auto extent = bounded.capacity(root);
        const std::uint32_t bytes = integerBitWidth(program.arrayType(array_).element.type) / 8;
        if (bytes == 0 || extent == 0 || extent > 256 / bytes || !dominates(*origin, *resize) ||
            reachable[origin->block].test(origin->block) || reachable[resize->block].test(resize->block))
        {
            return reject(stop);
        }
        // A finite definition chain proves every empty owner belongs to this
        // origin, without depending on union-find capacity facts for identity.
        for (std::uint32_t offset = 0; offset < function.registerCount; ++offset)
        {
            std::uint32_t value = function.firstRegister + offset;
            if (!owner(program, value))
            {
                continue;
            }
            bool connected = false;
            for (std::uint32_t step = 0; step < function.registerCount; ++step)
            {
                if (value < function.firstRegister || value - function.firstRegister >= function.registerCount)
                {
                    return reject(stop);
                }
                const auto* definition = definitions[value - function.firstRegister];
                if (definition == nullptr || reachable[definition->block].test(definition->block) ||
                    !dominates(*definition, *resize))
                {
                    return reject(stop);
                }
                if (definition == origin)
                {
                    connected = true;
                    break;
                }
                const auto& copy = program.instruction(definition->instruction);
                if (copy.opcode != IrOpcode::Move || !owner(program, copy.first))
                {
                    return reject(stop);
                }
                if (copy.first < function.firstRegister ||
                    copy.first - function.firstRegister >= function.registerCount)
                {
                    return reject(stop);
                }
                const auto* source = definitions[copy.first - function.firstRegister];
                if (source == nullptr || !dominates(*source, *definition))
                {
                    return reject(stop);
                }
                value = copy.first;
            }
            if (!connected)
            {
                return reject(stop);
            }
        }
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto& node = nodes_[index];
            const auto& value = program.instruction(node.instruction);
            if (arrayUse(value.opcode))
            {
                if (value.first != root || !dominates(*resize, node))
                {
                    return reject(stop);
                }
            }
            if (value.opcode == IrOpcode::EndValueLifetime && value.first == root)
            {
                if (!dominates(*resize, node))
                {
                    return reject(stop);
                }
                for (std::size_t next = 0; next < count_; ++next)
                {
                    const auto& use = program.instruction(nodes_[next].instruction);
                    if (arrayUse(use.opcode) && canReach(node, nodes_[next]))
                    {
                        return reject(stop);
                    }
                }
            }
        }
        capacity_ = extent;
        first_ = function.firstRegister;
        registers_ = function.registerCount;
        return !stop.stop_requested();
    }

    [[nodiscard]] std::uint64_t capacity(const TypedProgram& program, IrRegister value) const noexcept
    {
        return capacity_ != 0 && value >= first_ && value - first_ < registers_ && owner(program, value) ? capacity_
                                                                                                         : 0;
    }

    [[nodiscard]] std::uint64_t capacity() const noexcept
    {
        return capacity_;
    }

    [[nodiscard]] IrArrayId arrayType() const noexcept
    {
        return array_;
    }

private:
    struct Node
    {
        IrInstructionId instruction;
        std::uint32_t block;
        std::uint32_t position;
    };

    std::array<Node, kMaximumInstructions> nodes_;
    std::size_t count_ = 0;
    std::uint64_t capacity_ = 0;
    IrArrayId array_ = kInvalidIrArrayId;
    IrRegister first_ = kInvalidIrRegister;
    std::uint32_t registers_ = 0;

    [[nodiscard]] bool reject(const std::stop_token& stop) noexcept
    {
        capacity_ = 0;
        array_ = kInvalidIrArrayId;
        return !stop.stop_requested();
    }

    [[nodiscard]] static bool scalar(ValueType type) noexcept
    {
        return isIntegerType(type) || type == ValueType::Bool || type == ValueType::Char;
    }

    [[nodiscard]] static bool owner(const TypedProgram& program, IrRegister value) noexcept
    {
        return value != kInvalidIrRegister && program.registerType(value) == ValueType::DynamicArray;
    }

    [[nodiscard]] static bool arrayUse(IrOpcode opcode) noexcept
    {
        return opcode == IrOpcode::ArrayResize || opcode == IrOpcode::LoadArrayElement ||
               opcode == IrOpcode::StoreArrayElement || opcode == IrOpcode::ArrayLength ||
               opcode == IrOpcode::ArrayCapacity;
    }

    [[nodiscard]] static bool admitted(const TypedProgram& program, const IrInstruction& value) noexcept
    {
        // BoundedCowArrayPlan has already checked the scalar opcode whitelist,
        // integer widths, fixed extent and absence of calls/references/escape.
        if (value.opcode == IrOpcode::MakeArray)
        {
            return owner(program, value.result) && value.argumentCount == 0;
        }
        if (owner(program, value.result))
        {
            return value.opcode == IrOpcode::Move && owner(program, value.first);
        }
        return true;
    }
};

}
