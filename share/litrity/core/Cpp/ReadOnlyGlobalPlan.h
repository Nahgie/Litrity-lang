#pragma once

#include "Cpp/ReadOnlyCallPlan.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <stop_token>

namespace litrity::cpp_detail
{

// One unchanged global owns both snapshots throughout this closed invocation.
// Track their virtual retains through the CFG; preserve each original failure
// point, work charge and End observation without creating physical local owners.
class ReadOnlyGlobalPlan
{
public:
    static constexpr std::size_t kMaximumRegisters = 64;
    static constexpr std::size_t kMaximumBlocks = 16;
    static constexpr std::size_t kMaximumInstructions = 256;

    [[nodiscard]] bool prepare(const TypedProgram& program,
                               IrFunctionId id,
                               const ExecutionPlan& execution,
                               IrFunctionId entry,
                               const std::stop_token& stop,
                               bool enabled) noexcept
    {
        selected_ = false;
        repeated_ = false;
        targets_ = 0;
        extentLimits_.fill(0);
        global_ = kInvalidIrGlobalId;
        root_ = kInvalidIrRegister;
        copy_ = kInvalidIrRegister;
        load_ = kInvalidIrInstructionId;
        move_ = kInvalidIrInstructionId;
        const auto& function = program.function(id);
        firstBlock_ = function.firstBlock;
        firstRegister_ = function.firstRegister;
        IrBlockId loadBlock = kInvalidIrBlockId;
        if (!enabled || id == entry || function.isInitializer || function.kind != FunctionKind::Ordinary ||
            execution.framed(id) || function.registerCount > kMaximumRegisters || function.blockCount == 0 ||
            function.blockCount > kMaximumBlocks || function.entryBlock < function.firstBlock ||
            function.entryBlock - function.firstBlock >= function.blockCount ||
            (function.returnType != ValueType::Void && !scalar(function.returnType)))
        {
            return !stop.stop_requested();
        }
        IrArrayId array = kInvalidIrArrayId;
        std::uint32_t arrays = 0;
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto value = function.firstRegister + index;
            const auto type = program.registerType(value);
            if (type == ValueType::DynamicArray)
            {
                const auto candidate = program.registerArrayType(value);
                const auto& element = program.arrayType(candidate).element;
                if (++arrays > 2 || !isIntegerType(element.type) || element.enumType != kInvalidIrEnumId ||
                    (array != kInvalidIrArrayId && array != candidate))
                {
                    return true;
                }
                array = candidate;
            }
            else if (!scalar(type))
            {
                return true;
            }
        }
        if (arrays != 2)
        {
            return true;
        }
        const bool extentEnabled = program.integerOverflowMode() == IntegerOverflowMode::Wrapping;
        std::uint64_t defined = 0;
        std::uint64_t redefined = 0;
        std::array<std::uint64_t, kMaximumBlocks> lengthDefinitions{};
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            const auto parameter = program.parameterRegister(function.parameterOffset + index);
            if (!scalar(program.registerType(parameter)))
            {
                return !stop.stop_requested();
            }
            if (extentEnabled && local(function, parameter))
            {
                defined |= std::uint64_t{1} << (parameter - function.firstRegister);
            }
        }
        std::size_t visited = 0;
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            const auto blockId = function.firstBlock + block;
            if (!program.block(blockId).reachable)
            {
                return !stop.stop_requested();
            }
            for (auto instruction = program.block(blockId).firstInstruction; instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(instruction);
                if (++visited > kMaximumInstructions || value.argumentCount != 0)
                {
                    return true;
                }
                if (value.opcode != IrOpcode::LoadGlobal)
                {
                    continue;
                }
                // A second global ID could name the same backing. Never give
                // it a separate virtual count merely because the ID differs.
                if (load_ != kInvalidIrInstructionId || value.global >= program.globalCount() ||
                    program.globalType(value.global) != ValueType::DynamicArray ||
                    program.globalArrayType(value.global) != array || !local(function, value.result) ||
                    program.registerType(value.result) != ValueType::DynamicArray ||
                    value.next == kInvalidIrInstructionId)
                {
                    return true;
                }
                const auto& moved = program.instruction(value.next);
                if (moved.opcode != IrOpcode::Move || moved.first != value.result || moved.result == value.result ||
                    !local(function, moved.result) || program.registerType(moved.result) != ValueType::DynamicArray)
                {
                    return true;
                }
                global_ = value.global;
                root_ = value.result;
                copy_ = moved.result;
                load_ = instruction;
                loadBlock = blockId;
                move_ = value.next;
            }
        }
        if (load_ == kInvalidIrInstructionId)
        {
            return true;
        }
        constexpr std::uint8_t kUnknown = 255;
        std::array<std::uint8_t, kMaximumBlocks> incoming;
        incoming.fill(kUnknown);
        std::array<IrBlockId, kMaximumBlocks> pending{};
        std::array<std::uint16_t, kMaximumBlocks> successors{};
        incoming[function.entryBlock - function.firstBlock] = 0;
        pending[0] = function.entryBlock;
        std::size_t queued = 1;
        std::uint32_t rootEnds = 0;
        std::uint32_t copyEnds = 0;
        std::uint32_t returns = 0;
        const ReadOnlyCallPlan pure;
        for (std::size_t position = 0; position < queued; ++position)
        {
            const auto block = pending[position];
            auto live = incoming[block - function.firstBlock];
            bool terminated = false;
            bool hasOutgoingEdge = false;
            for (auto instruction = program.block(block).firstInstruction; instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(instruction);
                if (extentEnabled && local(function, value.result))
                {
                    const auto bit = std::uint64_t{1} << (value.result - function.firstRegister);
                    redefined |= defined & bit;
                    defined |= bit;
                }
                if (arrayValue(value.second) || arrayValue(value.third) ||
                    (arrayValue(value.result) && instruction != load_ && instruction != move_))
                {
                    return true;
                }
                if (instruction == load_)
                {
                    if (live != 0 || arrayValue(value.first))
                    {
                        return true;
                    }
                    live = 1;
                }
                else if (instruction == move_)
                {
                    if (live != 1)
                    {
                        return true;
                    }
                    live = 3;
                }
                else if (value.opcode == IrOpcode::EndValueLifetime && value.first == copy_)
                {
                    if (live != 3 || ++copyEnds != 1)
                    {
                        return true;
                    }
                    live = 1;
                }
                else if (value.opcode == IrOpcode::EndValueLifetime && value.first == root_)
                {
                    if (live != 1 || ++rootEnds != 1)
                    {
                        return true;
                    }
                    live = 0;
                }
                else if (value.opcode == IrOpcode::LoadArrayElement || value.opcode == IrOpcode::ArrayLength ||
                         value.opcode == IrOpcode::ArrayCapacity)
                {
                    if ((value.first == root_ && (live & 1U) == 0) || (value.first == copy_ && (live & 2U) == 0) ||
                        !arrayValue(value.first))
                    {
                        return true;
                    }
                    if (extentEnabled && !hasOutgoingEdge && value.opcode == IrOpcode::ArrayLength &&
                        local(function, value.result) && program.registerType(value.result) == ValueType::U64 &&
                        program.registerEnumType(value.result) == kInvalidIrEnumId)
                    {
                        lengthDefinitions[block - function.firstBlock] |= std::uint64_t{1}
                                                                          << (value.result - function.firstRegister);
                    }
                }
                else if (arrayValue(value.first) || !pure.preservesInstruction(program, value, instruction))
                {
                    return true;
                }
                if (value.opcode == IrOpcode::Jump || value.opcode == IrOpcode::JumpIfFalse)
                {
                    // A conditional edge may leave before later instructions.
                    // Only prior lengths execute on every outgoing path.
                    hasOutgoingEdge = true;
                    if (value.target < function.firstBlock || value.target - function.firstBlock >= function.blockCount)
                    {
                        return true;
                    }
                    const auto bit = static_cast<std::uint16_t>(1U << (value.target - function.firstBlock));
                    successors[block - function.firstBlock] |= bit;
                    targets_ |= bit;
                    auto& next = incoming[value.target - function.firstBlock];
                    if (next != kUnknown && next != live)
                    {
                        return true;
                    }
                    if (next == kUnknown)
                    {
                        next = live;
                        pending[queued++] = value.target;
                    }
                    terminated = value.opcode == IrOpcode::Jump;
                }
                if (value.opcode == IrOpcode::Return)
                {
                    if (live != 0)
                    {
                        return true;
                    }
                    ++returns;
                    terminated = true;
                }
                if (terminated && value.next != kInvalidIrInstructionId)
                {
                    return true;
                }
            }
            if (!terminated)
            {
                return true;
            }
        }
        selected_ = queued == function.blockCount && rootEnds == 1 && copyEnds == 1 && returns != 0;
        if (selected_)
        {
            // A continuation can repay its code size only when this same
            // snapshot construction is reachable again after its two Ends.
            const auto start = loadBlock - function.firstBlock;
            std::uint16_t reached = static_cast<std::uint16_t>(1U << start);
            pending[0] = loadBlock;
            queued = 1;
            for (std::size_t position = 0; position < queued && !repeated_; ++position)
            {
                if (stop.stop_requested())
                {
                    selected_ = false;
                    return false;
                }
                const auto edges = successors[pending[position] - function.firstBlock];
                for (std::uint32_t next = 0; next < function.blockCount; ++next)
                {
                    const auto bit = static_cast<std::uint16_t>(1U << next);
                    if ((edges & bit) == 0)
                    {
                        continue;
                    }
                    repeated_ |= next == start;
                    if ((reached & bit) == 0)
                    {
                        reached |= bit;
                        pending[queued++] = function.firstBlock + next;
                    }
                }
            }
        }
        if (selected_ && extentEnabled && !prepareExtents(function, successors, lengthDefinitions, redefined, stop))
        {
            selected_ = false;
            repeated_ = false;
            return false;
        }
        if (stop.stop_requested())
        {
            selected_ = false;
            repeated_ = false;
            return false;
        }
        return true;
    }

    [[nodiscard]] bool selected() const noexcept
    {
        return selected_;
    }

    [[nodiscard]] bool repeated() const noexcept
    {
        return selected_ && repeated_;
    }

    [[nodiscard]] bool targeted(IrBlockId block) const noexcept
    {
        return selected_ && block >= firstBlock_ && block - firstBlock_ < kMaximumBlocks &&
               (targets_ & static_cast<std::uint16_t>(1U << (block - firstBlock_))) != 0;
    }

    [[nodiscard]] bool borrowed(IrRegister value) const noexcept
    {
        return selected_ && arrayValue(value);
    }

    [[nodiscard]] bool boundedExtent(IrRegister array, IrRegister limit, IrBlockId header) const noexcept
    {
        return borrowed(array) && limit >= firstRegister_ && limit - firstRegister_ < kMaximumRegisters &&
               header >= firstBlock_ && header - firstBlock_ < kMaximumBlocks &&
               (extentLimits_[header - firstBlock_] & (std::uint64_t{1} << (limit - firstRegister_))) != 0;
    }

    [[nodiscard]] IrGlobalId global() const noexcept
    {
        return global_;
    }

    [[nodiscard]] bool loads(IrInstructionId instruction) const noexcept
    {
        return selected_ && instruction == load_;
    }

    [[nodiscard]] bool copies(IrInstructionId instruction) const noexcept
    {
        return selected_ && instruction == move_;
    }

private:
    [[nodiscard]] bool prepareExtents(const IrFunction& function,
                                      const std::array<std::uint16_t, kMaximumBlocks>& successors,
                                      const std::array<std::uint64_t, kMaximumBlocks>& definitions,
                                      std::uint64_t redefined,
                                      const std::stop_token& stop) noexcept
    {
        std::uint64_t candidates = 0;
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            candidates |= definitions[block] & ~redefined;
        }
        if (candidates == 0)
        {
            return !stop.stop_requested();
        }
        std::array<std::uint16_t, kMaximumBlocks> predecessors{};
        std::array<std::uint16_t, kMaximumBlocks> dominators{};
        const auto all = static_cast<std::uint16_t>((std::uint32_t{1} << function.blockCount) - 1U);
        const auto entry = function.entryBlock - function.firstBlock;
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            dominators[block] = block == entry ? static_cast<std::uint16_t>(1U << block) : all;
            for (std::uint32_t next = 0; next < function.blockCount; ++next)
            {
                if ((successors[block] & static_cast<std::uint16_t>(1U << next)) != 0)
                {
                    predecessors[next] |= static_cast<std::uint16_t>(1U << block);
                }
            }
        }
        bool changed = true;
        while (changed)
        {
            changed = false;
            for (std::uint32_t block = 0; block < function.blockCount; ++block)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                if (block == entry)
                {
                    continue;
                }
                auto common = all;
                for (std::uint32_t previous = 0; previous < function.blockCount; ++previous)
                {
                    if ((predecessors[block] & static_cast<std::uint16_t>(1U << previous)) != 0)
                    {
                        common &= dominators[previous];
                    }
                }
                const auto current = static_cast<std::uint16_t>(common | (1U << block));
                changed |= current != dominators[block];
                dominators[block] = current;
            }
        }
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            for (std::uint32_t definition = 0; definition < function.blockCount; ++definition)
            {
                // Strict dominance proves the length exists on block entry;
                // do not assume an order for definitions in this same block.
                if (definition != block && (dominators[block] & static_cast<std::uint16_t>(1U << definition)) != 0)
                {
                    extentLimits_[block] |= definitions[definition] & candidates;
                }
            }
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] static bool local(const IrFunction& function, IrRegister value) noexcept
    {
        return value >= function.firstRegister && value - function.firstRegister < function.registerCount;
    }

    [[nodiscard]] static bool scalar(ValueType type) noexcept
    {
        return isIntegerType(type) || isFloatingType(type) || type == ValueType::Bool || type == ValueType::Char;
    }

    [[nodiscard]] bool arrayValue(IrRegister value) const noexcept
    {
        return value != kInvalidIrRegister && (value == root_ || value == copy_);
    }

    IrGlobalId global_ = kInvalidIrGlobalId;
    IrRegister root_ = kInvalidIrRegister;
    IrRegister copy_ = kInvalidIrRegister;
    IrInstructionId load_ = kInvalidIrInstructionId;
    IrInstructionId move_ = kInvalidIrInstructionId;
    IrBlockId firstBlock_ = kInvalidIrBlockId;
    IrRegister firstRegister_ = kInvalidIrRegister;
    std::array<std::uint64_t, kMaximumBlocks> extentLimits_{};
    std::uint16_t targets_ = 0;
    bool repeated_ = false;
    bool selected_ = false;
};
}
