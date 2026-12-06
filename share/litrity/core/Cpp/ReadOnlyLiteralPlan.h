#pragma once

#include "Cpp/ReadOnlyCallPlan.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <stop_token>

namespace litrity::cpp_detail
{

// One entry literal, its adjacent temporary copy/End, and a readonly surviving
// owner. Local backing never escapes; Metered and ineligible layouts keep the
// original dynamic construction. Capacity observations are deliberately excluded.
class ReadOnlyLiteralPlan
{
public:
    static constexpr std::size_t kMaximumRegisters = 64;
    static constexpr std::size_t kMaximumBlocks = 16;
    static constexpr std::size_t kMaximumInstructions = 256;

    struct Leaf
    {
        bool selected = false;
        bool local = false;
        std::uint32_t parameterIndex = 0;
        IrArrayId array = kInvalidIrArrayId;
    };

    [[nodiscard]] static bool leaf(const TypedProgram& program,
                                   IrFunctionId id,
                                   const ExecutionPlan& execution,
                                   IrFunctionId entry,
                                   const std::stop_token& stop,
                                   bool enabled,
                                   Leaf& result) noexcept
    {
        result = {};
        ReadOnlyParameterPlan plan;
        if (!ReadOnlyCallPlan::prepareLeaf(program, id, execution, entry, stop, enabled, plan))
        {
            return false;
        }
        if (plan.selected())
        {
            result.selected = true;
            result.local = plan.literalCompatible(program);
            result.parameterIndex = plan.parameterIndex();
            const auto parameter =
                program.parameterRegister(program.function(id).parameterOffset + result.parameterIndex);
            result.array = program.registerArrayType(parameter);
        }
        return true;
    }

    [[nodiscard]] bool prepare(const TypedProgram& program,
                               IrFunctionId id,
                               const ExecutionPlan& execution,
                               const ReadOnlyCallPlan& calls,
                               IrFunctionId entry,
                               const std::stop_token& stop,
                               bool enabled) noexcept
    {
        selected_ = false;
        temporary_ = kInvalidIrRegister;
        owner_ = kInvalidIrRegister;
        creation_ = kInvalidIrInstructionId;
        array_ = kInvalidIrArrayId;
        const auto& function = program.function(id);
        if (!enabled || !calls.enabled() || program.integerOverflowMode() != IntegerOverflowMode::Wrapping ||
            function.kind != FunctionKind::Ordinary || function.isInitializer || execution.framed(id) ||
            function.registerCount > kMaximumRegisters || function.blockCount == 0 ||
            function.blockCount > kMaximumBlocks || function.entryBlock != function.firstBlock ||
            (function.returnType != ValueType::Void && !scalar(function.returnType)))
        {
            return !stop.stop_requested();
        }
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
                const auto array = program.registerArrayType(value);
                const auto& element = program.arrayType(array).element;
                if (++arrays > 2 || !isIntegerType(element.type) || element.enumType != kInvalidIrEnumId ||
                    (array_ != kInvalidIrArrayId && array_ != array))
                {
                    return true;
                }
                array_ = array;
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
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            if (!scalar(program.registerType(program.parameterRegister(function.parameterOffset + index))))
            {
                return !stop.stop_requested();
            }
        }
        IrInstructionId copy = kInvalidIrInstructionId;
        IrInstructionId temporaryEnd = kInvalidIrInstructionId;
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
                if (++visited > kMaximumInstructions || value.argumentCount > kMaximumInstructions - visited)
                {
                    return true;
                }
                visited += value.argumentCount;
                if (value.opcode == IrOpcode::MakeArray)
                {
                    if (creation_ != kInvalidIrInstructionId || blockId != function.entryBlock ||
                        value.argumentCount != 1 || value.argumentOffset >= program.callArgumentCount() ||
                        value.next == kInvalidIrInstructionId)
                    {
                        return true;
                    }
                    const auto fill = program.callArgument(value.argumentOffset);
                    if (program.registerType(fill) != program.arrayType(array_).element.type ||
                        program.registerEnumType(fill) != kInvalidIrEnumId)
                    {
                        return true;
                    }
                    const auto& moved = program.instruction(value.next);
                    if (moved.opcode != IrOpcode::Move || moved.first != value.result || moved.result == value.result ||
                        moved.next == kInvalidIrInstructionId ||
                        program.registerType(value.result) != ValueType::DynamicArray ||
                        program.registerType(moved.result) != ValueType::DynamicArray)
                    {
                        return true;
                    }
                    const auto& ended = program.instruction(moved.next);
                    if (ended.opcode != IrOpcode::EndValueLifetime || ended.first != value.result)
                    {
                        return true;
                    }
                    creation_ = instruction;
                    temporary_ = value.result;
                    owner_ = moved.result;
                    copy = value.next;
                    temporaryEnd = moved.next;
                }
            }
        }
        if (creation_ == kInvalidIrInstructionId)
        {
            return true;
        }

        // Each block has exactly one incoming ownership state. The entry cannot
        // repeat, and every read/return is checked at its original instruction.
        // Error exits unwind views before their backing, including before End.
        constexpr std::uint8_t kUnknown = 255;
        std::array<std::uint8_t, kMaximumBlocks> incoming;
        incoming.fill(kUnknown);
        std::array<IrBlockId, kMaximumBlocks> pending{};
        std::size_t queued = 1;
        incoming[0] = 0;
        pending[0] = function.entryBlock;
        std::uint32_t ownerEnds = 0;
        std::uint32_t returns = 0;
        for (std::size_t position = 0; position < queued; ++position)
        {
            const auto block = pending[position];
            auto live = incoming[block - function.firstBlock];
            bool terminated = false;
            for (auto instruction = program.block(block).firstInstruction; instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(instruction);
                if (arrayValue(value.second) || arrayValue(value.third) ||
                    (arrayValue(value.result) && instruction != creation_ && instruction != copy))
                {
                    return true;
                }
                if (instruction == creation_)
                {
                    if (live != 0)
                    {
                        return true;
                    }
                    live = 1;
                }
                else if (instruction == copy)
                {
                    if (live != 1 || value.argumentCount != 0)
                    {
                        return true;
                    }
                    live = 3;
                }
                else if (instruction == temporaryEnd)
                {
                    if (live != 3 || value.argumentCount != 0)
                    {
                        return true;
                    }
                    live = 2;
                }
                else if (value.opcode == IrOpcode::EndValueLifetime && value.first == owner_)
                {
                    if (live != 2 || value.argumentCount != 0 || ++ownerEnds != 1)
                    {
                        return true;
                    }
                    live = 0;
                }
                else if (value.opcode == IrOpcode::Call)
                {
                    Leaf leafInfo;
                    if (live != 2 || !calls.call(instruction))
                    {
                        return true;
                    }
                    if (!leaf(program, value.callee, execution, entry, stop, enabled, leafInfo))
                    {
                        return false;
                    }
                    if (!leafInfo.local || leafInfo.array != array_ || leafInfo.parameterIndex >= value.argumentCount ||
                        program.callArgument(value.argumentOffset + leafInfo.parameterIndex) != owner_)
                    {
                        return true;
                    }
                    for (std::uint32_t argument = 0; argument < value.argumentCount; ++argument)
                    {
                        if (argument != leafInfo.parameterIndex &&
                            !scalar(program.registerType(program.callArgument(value.argumentOffset + argument))))
                        {
                            return true;
                        }
                    }
                }
                else if (value.opcode == IrOpcode::LoadArrayElement || value.opcode == IrOpcode::ArrayLength)
                {
                    if (live != 2 || value.first != owner_ || value.argumentCount != 0)
                    {
                        return true;
                    }
                }
                else if (arrayValue(value.first) || !calls.preservesInstruction(program, value, instruction))
                {
                    return true;
                }
                if (value.opcode == IrOpcode::Jump || value.opcode == IrOpcode::JumpIfFalse)
                {
                    if (value.target <= function.entryBlock ||
                        value.target - function.firstBlock >= function.blockCount)
                    {
                        return true;
                    }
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
        selected_ = queued == function.blockCount && ownerEnds == 1 && returns != 0;
        if (stop.stop_requested())
        {
            selected_ = false;
            return false;
        }
        return true;
    }

    [[nodiscard]] bool selected() const noexcept
    {
        return selected_;
    }

    [[nodiscard]] bool owns(IrRegister value) const noexcept
    {
        return selected_ && arrayValue(value);
    }

    [[nodiscard]] bool creates(IrInstructionId instruction) const noexcept
    {
        return selected_ && creation_ == instruction;
    }

    [[nodiscard]] IrArrayId arrayType() const noexcept
    {
        return array_;
    }

private:
    [[nodiscard]] bool arrayValue(IrRegister value) const noexcept
    {
        return value != kInvalidIrRegister && (value == temporary_ || value == owner_);
    }

    [[nodiscard]] static bool scalar(ValueType type) noexcept
    {
        return isIntegerType(type) || isFloatingType(type) || type == ValueType::Bool || type == ValueType::Char;
    }

    IrRegister temporary_ = kInvalidIrRegister;
    IrRegister owner_ = kInvalidIrRegister;
    IrInstructionId creation_ = kInvalidIrInstructionId;
    IrArrayId array_ = kInvalidIrArrayId;
    bool selected_ = false;
};
}
