#pragma once

#include "Cpp/ReadOnlyScalarLoopPlan.h"
#include "Cpp/ScalarAppendLoopPlan.h"

#include <cstdint>
#include <bitset>
#include <optional>

namespace litrity::cpp_detail
{

// One local owner group is built once, then only observed. Every back edge is
// a proved scalar append/read loop; removing those edges must leave a DAG.
class LocalAppendArrayPlan
{
public:
    static constexpr std::size_t kMaximumBlocks = 128;
    static constexpr std::size_t kMaximumRegisters = 64;
    static constexpr std::size_t kMaximumInstructions = 1024;
    static constexpr std::size_t kMaximumLocalBytes = 512;

    [[nodiscard]] bool prepare(const TypedProgram& program,
                               IrFunctionId id,
                               const ScalarAppendLoopPlan& appends,
                               const ReadOnlyScalarLoopPlan& reads,
                               const std::stop_token& stop,
                               bool enabled) noexcept
    {
        capacity_ = 0;
        extentParameter_.reset();
        privateReserve_ = kInvalidIrInstructionId;
        array_ = kInvalidIrArrayId;
        transferCount_ = 0;
        const auto& function = program.function(id);
        if (!enabled || program.integerOverflowMode() != IntegerOverflowMode::Wrapping ||
            function.kind != FunctionKind::Ordinary || function.blockCount > kMaximumBlocks ||
            function.registerCount > kMaximumRegisters ||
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
                const auto& element = program.arrayType(type).element;
                if (!isIntegerType(element.type) || element.enumType != kInvalidIrEnumId ||
                    (array_ != kInvalidIrArrayId && array_ != type))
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
            return true;
        }
        for (std::uint32_t offset = 0; offset < function.parameterCount; ++offset)
        {
            if (owner(program, program.parameterRegister(function.parameterOffset + offset)))
            {
                return reject(stop);
            }
        }
        count_ = 0;
        const Node* origin = nullptr;
        const Node* reserve = nullptr;
        const Node* push = nullptr;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const std::uint32_t block = function.firstBlock + offset;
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
                const auto* node = &nodes_[count_++];
                nodes_[count_ - 1] = {instruction, offset, position};
                if (value.opcode == IrOpcode::MakeArray)
                {
                    if (origin != nullptr)
                    {
                        return reject(stop);
                    }
                    origin = node;
                }
                if (value.opcode == IrOpcode::ArrayReserve)
                {
                    if (reserve != nullptr)
                    {
                        return reject(stop);
                    }
                    reserve = node;
                }
                if (value.opcode == IrOpcode::ArrayPush)
                {
                    if (push != nullptr)
                    {
                        return reject(stop);
                    }
                    push = node;
                }
            }
        }
        if (origin == nullptr || reserve == nullptr || push == nullptr)
        {
            return reject(stop);
        }
        const auto* loop = appends.body(function.firstBlock + push->block);
        if (loop == nullptr || loop->push != push->instruction)
        {
            return reject(stop);
        }
        const auto& reservation = program.instruction(reserve->instruction);
        const auto extent = constant(program, function, reservation.second);
        const auto bound = constant(program, function, loop->bound);
        const std::uint32_t bytes = integerBitWidth(program.arrayType(array_).element.type) / 8;
        const bool bounded =
            extent && *extent != 0 && bytes != 0 && *extent <= 256 / bytes && bound && *bound <= *extent;
        const bool runtimeExtent = !extent && reservation.second == loop->bound;
        if ((!bounded && !runtimeExtent) || reservation.first != program.instruction(push->instruction).first ||
            !nonnegativeCounter(program, function, *loop))
        {
            return reject(stop);
        }
        std::array<std::bitset<kMaximumBlocks>, kMaximumBlocks> predecessors{};
        std::array<std::bitset<kMaximumBlocks>, kMaximumBlocks> successors{};
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto& node = nodes_[index];
            const auto& value = program.instruction(node.instruction);
            if (value.opcode == IrOpcode::Jump || value.opcode == IrOpcode::JumpIfFalse)
            {
                if (value.target < function.firstBlock || value.target - function.firstBlock >= function.blockCount)
                {
                    return reject(stop);
                }
                const std::uint32_t target = value.target - function.firstBlock;
                predecessors[target].set(node.block);
                successors[node.block].set(target);
            }
        }
        std::array<std::bitset<kMaximumBlocks>, kMaximumBlocks> dominators{};
        const std::uint32_t entry = function.entryBlock - function.firstBlock;
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            if (!program.block(function.firstBlock + block).reachable)
            {
                return reject(stop);
            }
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
                std::bitset<kMaximumBlocks> result;
                result.set();
                if (predecessors[block].none())
                {
                    return reject(stop);
                }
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
        const Node header{kInvalidIrInstructionId, loop->header - function.firstBlock, 0};
        if (!dominates(*origin, *reserve) || !dominates(*reserve, header))
        {
            return reject(stop);
        }
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto& node = nodes_[index];
            const auto& value = program.instruction(node.instruction);
            if ((value.opcode == IrOpcode::Move || value.opcode == IrOpcode::EndValueLifetime) &&
                owner(program, value.first) && !dominates(node, *reserve) &&
                !dominators[node.block].test(loop->exit - function.firstBlock))
            {
                // No owner replacement, destruction or snapshot during build.
                return reject(stop);
            }
        }
        // Last-use selection needs the original edges, including every loop.
        auto acyclicSuccessors = successors;
        acyclicSuccessors[loop->latch - function.firstBlock].reset(loop->header - function.firstBlock);
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            if (const auto* read = reads.body(function.firstBlock + offset))
            {
                acyclicSuccessors[read->latch - function.firstBlock].reset(read->header - function.firstBlock);
            }
        }
        std::bitset<kMaximumBlocks> removed;
        for (std::uint32_t pass = 0; pass < function.blockCount; ++pass)
        {
            bool progress = false;
            for (std::uint32_t block = 0; block < function.blockCount; ++block)
            {
                if (removed.test(block))
                {
                    continue;
                }
                bool incoming = false;
                for (std::uint32_t previous = 0; previous < function.blockCount; ++previous)
                {
                    incoming |= !removed.test(previous) && acyclicSuccessors[previous].test(block);
                }
                if (!incoming)
                {
                    removed.set(block);
                    progress = true;
                }
            }
            if (!progress)
            {
                break;
            }
        }
        if (removed.count() != function.blockCount)
        {
            return reject(stop);
        }
        if (runtimeExtent)
        {
            // The sole empty origin and reserve precede every push, and the
            // reserve cannot repeat. No reference, parameter, call or global
            // exposes this receiver, including during allocator callbacks.
            privateReserve_ = reserve->instruction;
            // The by-value extent must still denote the same count at every
            // iteration. Vector capacity may exceed its request on a conforming
            // host, so preserve the ordinary representation if observed.
            for (std::size_t index = 0; index < count_; ++index)
            {
                const auto& value = program.instruction(nodes_[index].instruction);
                if (value.result == reservation.second || value.opcode == IrOpcode::ArrayCapacity ||
                    (value.opcode == IrOpcode::EndValueLifetime && value.first == reservation.second))
                {
                    return !stop.stop_requested();
                }
            }
            for (std::uint32_t index = 0; index < function.parameterCount; ++index)
            {
                if (program.parameterRegister(function.parameterOffset + index) == reservation.second)
                {
                    extentParameter_ = index;
                    break;
                }
            }
            if (!extentParameter_)
            {
                return !stop.stop_requested();
            }
        }
        for (std::size_t index = 0; index < count_; ++index)
        {
            if (stop.stop_requested())
            {
                return reject(stop);
            }
            const auto& node = nodes_[index];
            const auto& value = program.instruction(node.instruction);
            if (value.opcode == IrOpcode::Move && owner(program, value.first) && owner(program, value.result) &&
                value.first != value.result && dominators[node.block].test(loop->exit - function.firstBlock) &&
                uniqueDestination(program, node) && sourceEndsOnly(program, function, node, successors, stop))
            {
                // Array parameters were rejected above. A uniquely defined
                // destination starts empty, and no selected Move can repeat.
                // At most 64 registers and one clone temporary can own this
                // backing; its reference count cannot saturate std::size_t.
                if (transferCount_ == transfers_.size())
                {
                    break;
                }
                transfers_[transferCount_++] = node.instruction;
            }
        }
        capacity_ = runtimeExtent ? 256 / bytes : *extent;
        first_ = function.firstRegister;
        registers_ = function.registerCount;
        if (stop.stop_requested())
        {
            return reject(stop);
        }
        return true;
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

    [[nodiscard]] bool runtimeBacking() const noexcept
    {
        return extentParameter_.has_value();
    }

    [[nodiscard]] std::optional<std::uint32_t> extentParameter() const noexcept
    {
        return extentParameter_;
    }

    [[nodiscard]] IrArrayId arrayType() const noexcept
    {
        return array_;
    }

    [[nodiscard]] bool privateReserve(IrInstructionId instruction) const noexcept
    {
        return instruction == privateReserve_ && instruction != kInvalidIrInstructionId;
    }

    [[nodiscard]] bool transfers(IrInstructionId instruction) const noexcept
    {
        for (std::size_t index = 0; capacity_ != 0 && index < transferCount_; ++index)
        {
            if (transfers_[index] == instruction)
            {
                return true;
            }
        }
        return false;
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
    std::array<IrInstructionId, kMaximumRegisters> transfers_;
    std::size_t transferCount_ = 0;
    std::uint64_t capacity_ = 0;
    std::optional<std::uint32_t> extentParameter_;
    IrInstructionId privateReserve_ = kInvalidIrInstructionId;
    IrArrayId array_ = kInvalidIrArrayId;
    IrRegister first_ = 0;
    std::uint32_t registers_ = 0;

    [[nodiscard]] bool uniqueDestination(const TypedProgram& program, const Node& move) const noexcept
    {
        const auto destination = program.instruction(move.instruction).result;
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto& value = program.instruction(nodes_[index].instruction);
            if ((nodes_[index].instruction != move.instruction && value.result == destination) ||
                (value.first == destination &&
                 (value.opcode == IrOpcode::ArrayReserve || value.opcode == IrOpcode::ArrayPush)))
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool sourceEndsOnly(const TypedProgram& program,
                                      const IrFunction& function,
                                      const Node& move,
                                      const std::array<std::bitset<kMaximumBlocks>, kMaximumBlocks>& successors,
                                      const std::stop_token& stop) const noexcept
    {
        std::bitset<kMaximumBlocks> reached;
        std::array<std::uint32_t, kMaximumBlocks> pending;
        std::size_t pendingCount = 0;
        const auto enqueue = [&](std::uint32_t block)
        {
            for (std::uint32_t next = 0; next < function.blockCount; ++next)
            {
                if (successors[block].test(next) && !reached.test(next))
                {
                    reached.set(next);
                    pending[pendingCount++] = next;
                }
            }
        };
        enqueue(move.block);
        for (std::size_t index = 0; index < pendingCount; ++index)
        {
            if (stop.stop_requested() || pending[index] == move.block)
            {
                return false;
            }
            enqueue(pending[index]);
        }
        const auto source = program.instruction(move.instruction).first;
        for (std::size_t index = 0; index < count_; ++index)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto& node = nodes_[index];
            if (!reached.test(node.block) && (node.block != move.block || node.position <= move.position))
            {
                continue;
            }
            const auto& value = program.instruction(node.instruction);
            if (value.result == source || value.second == source || value.third == source ||
                (value.first == source && value.opcode != IrOpcode::EndValueLifetime))
            {
                return false;
            }
        }
        // The admitted instructions have no argument table or references to
        // owner registers. End still resets the moved-from object and observes
        // domain validity at its original failure location.
        return true;
    }

    [[nodiscard]] bool reject(const std::stop_token& stop) noexcept
    {
        capacity_ = 0;
        extentParameter_.reset();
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

    [[nodiscard]] std::optional<std::uint64_t> constant(const TypedProgram& program,
                                                        const IrFunction& function,
                                                        IrRegister value,
                                                        std::uint32_t depth = 0) const noexcept
    {
        if (depth == 8)
        {
            return {};
        }
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            if (program.parameterRegister(function.parameterOffset + index) == value)
            {
                return {};
            }
        }
        const IrInstruction* definition = nullptr;
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto& current = program.instruction(nodes_[index].instruction);
            if (current.result == value)
            {
                if (definition != nullptr)
                {
                    return {};
                }
                definition = &current;
            }
        }
        if (definition == nullptr)
        {
            return {};
        }
        if (definition->opcode == IrOpcode::Move)
        {
            return constant(program, function, definition->first, depth + 1);
        }
        if (definition->opcode != IrOpcode::LoadI32 ||
            (isSignedIntegerType(program.registerType(value)) && definition->immediate < 0))
        {
            return {};
        }
        return isSignedIntegerType(program.registerType(value)) ? static_cast<std::uint64_t>(definition->immediate)
                                                                : definition->unsignedImmediate;
    }

    [[nodiscard]] bool nonnegativeCounter(const TypedProgram& program,
                                          const IrFunction& function,
                                          const ScalarAppendLoopPlan::Loop& loop) const noexcept
    {
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            if (program.parameterRegister(function.parameterOffset + index) == loop.counter)
            {
                return false;
            }
        }
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto& node = nodes_[index];
            const auto& current = program.instruction(node.instruction);
            if (current.result != loop.counter || node.block + function.firstBlock == loop.latch)
            {
                continue;
            }
            if (current.opcode == IrOpcode::LoadI32 &&
                (!isSignedIntegerType(program.registerType(loop.counter)) || current.immediate >= 0))
            {
                continue;
            }
            if (current.opcode == IrOpcode::Move && constant(program, function, current.first))
            {
                continue;
            }
            return false;
        }
        return true;
    }

    [[nodiscard]] static bool admitted(const TypedProgram& program, const IrInstruction& value) noexcept
    {
        const auto first = owner(program, value.first);
        const auto result = owner(program, value.result);
        if (owner(program, value.second) || owner(program, value.third))
        {
            return false;
        }
        switch (value.opcode)
        {
        case IrOpcode::MakeArray:
            return result && !first;
        case IrOpcode::Move:
            return first == result;
        case IrOpcode::ArrayReserve:
        case IrOpcode::ArrayPush:
        case IrOpcode::LoadArrayElement:
        case IrOpcode::ArrayLength:
        case IrOpcode::ArrayCapacity:
            return first && !result;
        case IrOpcode::EndValueLifetime:
            return !result;
        case IrOpcode::LoadI32:
        case IrOpcode::LoadBool:
        case IrOpcode::LoadChar:
        case IrOpcode::AddI32Checked:
        case IrOpcode::SubtractI32Checked:
        case IrOpcode::MultiplyI32Checked:
        case IrOpcode::DivideI32Checked:
        case IrOpcode::RemainderI32Checked:
        case IrOpcode::NegateI32Checked:
        case IrOpcode::BitwiseAndI32:
        case IrOpcode::BitwiseOrI32:
        case IrOpcode::BitwiseXorI32:
        case IrOpcode::BitwiseNotI32:
        case IrOpcode::ShiftLeftChecked:
        case IrOpcode::ShiftRightChecked:
        case IrOpcode::ConvertIntegerChecked:
        case IrOpcode::ConvertCharChecked:
        case IrOpcode::ValidateEnum:
        case IrOpcode::EqualI32:
        case IrOpcode::NotEqualI32:
        case IrOpcode::LessI32:
        case IrOpcode::LessEqualI32:
        case IrOpcode::GreaterI32:
        case IrOpcode::GreaterEqualI32:
        case IrOpcode::EqualChar:
        case IrOpcode::NotEqualChar:
        case IrOpcode::LessChar:
        case IrOpcode::LessEqualChar:
        case IrOpcode::GreaterChar:
        case IrOpcode::GreaterEqualChar:
        case IrOpcode::EqualBool:
        case IrOpcode::NotEqualBool:
        case IrOpcode::NotBool:
        case IrOpcode::Jump:
        case IrOpcode::JumpIfFalse:
        case IrOpcode::Assert:
        case IrOpcode::Return:
            return !first && !result;
        default:
            return false;
        }
    }
};

}
