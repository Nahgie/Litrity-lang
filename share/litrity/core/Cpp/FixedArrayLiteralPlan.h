#pragma once

#include "Compiler/TypedIR.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <stop_token>

namespace litrity::cpp_detail
{

// Integer literals used only to construct fixed arrays need no mutable native
// register. Keep their original IR/work/logical-frame costs; substitute the exact
// typed constant only at construction. Address-taking and all other uses veto it.
class FixedArrayLiteralPlan
{
public:
    static constexpr std::size_t kMaximumRegisters = 1024;
    static constexpr std::size_t kMaximumBlocks = 128;
    static constexpr std::size_t kMaximumInstructions = 4096;

    [[nodiscard]] bool
    prepare(const TypedProgram& program, IrFunctionId id, const std::stop_token& stop, bool enabled) noexcept
    {
        count_ = 0;
        size_ = 0;
        const auto& function = program.function(id);
        first_ = function.firstRegister;
        if (!enabled || function.registerCount > kMaximumRegisters || function.blockCount > kMaximumBlocks)
        {
            return !stop.stop_requested();
        }
        bool fixed = false;
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            fixed |= program.registerType(first_ + index) == ValueType::FixedArray;
        }
        if (!fixed)
        {
            return !stop.stop_requested();
        }
        size_ = function.registerCount;
        for (std::size_t index = 0; index < size_; ++index)
        {
            entries_[index] = {};
        }
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            reject(program.parameterRegister(function.parameterOffset + index));
        }
        std::size_t visited = 0;
        for (std::uint32_t index = 0; index < function.blockCount; ++index)
        {
            const auto& block = program.block(function.firstBlock + index);
            for (auto cursor = block.firstInstruction; cursor != kInvalidIrInstructionId;
                 cursor = program.instruction(cursor).next)
            {
                if (stop.stop_requested())
                {
                    size_ = 0;
                    return false;
                }
                const auto& value = program.instruction(cursor);
                if (++visited > kMaximumInstructions || value.argumentCount > kMaximumInstructions - visited)
                {
                    size_ = 0;
                    return true;
                }
                visited += value.argumentCount;
                if (auto* result = entry(value.result))
                {
                    if (result->load == kInvalidIrInstructionId && value.opcode == IrOpcode::LoadI32 &&
                        isIntegerType(program.registerType(value.result)) &&
                        program.registerEnumType(value.result) == kInvalidIrEnumId)
                    {
                        result->load = cursor;
                    }
                    else
                    {
                        result->rejected = true;
                    }
                }
                reject(value.first);
                reject(value.second);
                reject(value.third);
                if (value.argumentCount == 0)
                {
                    continue;
                }
                switch (value.opcode)
                {
                case IrOpcode::MakeArray:
                case IrOpcode::MakeStruct:
                case IrOpcode::MakeMap:
                case IrOpcode::Call:
                case IrOpcode::NativeCall:
                case IrOpcode::HostCall:
                case IrOpcode::LibraryCall:
                case IrOpcode::ConcatStrings:
                case IrOpcode::FloatApproxEqual:
                case IrOpcode::MakeContainer:
                case IrOpcode::ContainerCall:
                case IrOpcode::GeneratorCreate:
                case IrOpcode::CreateOperation:
                case IrOpcode::SpawnOperation:
                    break;
                default:
                    // Other argument fields may encode paths/tasks, not registers.
                    // Preserve that function instead of interpreting another table.
                    size_ = 0;
                    return true;
                }
                const bool construction =
                    value.opcode == IrOpcode::MakeArray && program.registerType(value.result) == ValueType::FixedArray;
                for (std::uint32_t argument = 0; argument < value.argumentCount; ++argument)
                {
                    if (auto* used = entry(program.callArgument(value.argumentOffset + argument)))
                    {
                        used->used |= construction;
                        used->rejected |= !construction;
                    }
                }
            }
        }
        for (std::size_t index = 0; index < size_; ++index)
        {
            const auto& value = entries_[index];
            count_ += value.load != kInvalidIrInstructionId && value.used && !value.rejected;
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] IrInstructionId load(IrRegister value) const noexcept
    {
        if (value < first_ || value - first_ >= size_)
        {
            return kInvalidIrInstructionId;
        }
        const auto& selected = entries_[value - first_];
        return selected.used && !selected.rejected ? selected.load : kInvalidIrInstructionId;
    }

    [[nodiscard]] std::uint32_t count() const noexcept
    {
        return count_;
    }

private:
    struct Entry
    {
        IrInstructionId load = kInvalidIrInstructionId;
        bool rejected = false;
        bool used = false;
    };

    [[nodiscard]] Entry* entry(IrRegister value) noexcept
    {
        return value >= first_ && value - first_ < size_ ? &entries_[value - first_] : nullptr;
    }

    void reject(IrRegister value) noexcept
    {
        if (auto* selected = entry(value))
        {
            selected->rejected = true;
        }
    }

    std::array<Entry, kMaximumRegisters> entries_;
    IrRegister first_ = kInvalidIrRegister;
    std::size_t size_ = 0;
    std::uint32_t count_ = 0;
};

}
