#pragma once

#include "Compiler/TypedIR.h"
#include "Cpp/StringValue.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <stop_token>

namespace litrity::cpp_detail
{

// These adjacent consumers can construct decimal text at its destination.
// Check every use so replacing a temporary cannot release an unrelated owner.
class IntegerStringAppendPlan
{
public:
    static constexpr std::size_t kMaximumRegions = 8;
    static constexpr std::size_t kMaximumBlocks = 128;
    static constexpr std::size_t kMaximumInstructions = 1024;

    struct Region
    {
        std::array<IrInstructionId, 3> instructions{};
        IrRegister temporary = kInvalidIrRegister;
        IrRegister literal = kInvalidIrRegister;
        bool valid = false;

        [[nodiscard]] bool
        permits(const IrInstruction& instruction, IrInstructionId id, IrRegister reg, unsigned position) const noexcept
        {
            if (reg == kInvalidIrRegister || (reg != temporary && reg != literal))
            {
                return true;
            }
            if (literal == kInvalidIrRegister)
            {
                return (id == instructions[0] && position == 0) || (id == instructions[1] && position == 2) ||
                       (id == instructions[2] && position == 1);
            }
            // The skipped writes can only produce inline decimal bytes or a static
            // literal. All End instructions, including their validity checks, remain.
            return (position == 0 && id == instructions[reg == temporary ? 0 : 1]) ||
                   (id == instructions[2] && position == (reg == temporary ? 1U : 2U)) ||
                   (instruction.opcode == IrOpcode::EndValueLifetime && position == 1);
        }
    };

    [[nodiscard]] bool
    prepare(const TypedProgram& program, IrFunctionId functionId, const std::stop_token& stop, bool enabled) noexcept
    {
        count_ = 0;
        const auto& function = program.function(functionId);
        if (!enabled || function.blockCount > kMaximumBlocks || function.parameterCount > kMaximumInstructions)
        {
            return !stop.stop_requested();
        }
        std::size_t visited = 0;
        std::size_t arrayAppends = 0;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const auto& block = program.block(function.firstBlock + offset);
            for (auto id = block.firstInstruction; id != kInvalidIrInstructionId; id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& instruction = program.instruction(id);
                if (++visited > kMaximumInstructions || instruction.argumentCount > kMaximumInstructions - visited)
                {
                    count_ = 0;
                    return true;
                }
                visited += instruction.argumentCount;
                if (block.reachable && arrayAppends < regions_.size() && instruction.opcode == IrOpcode::ScalarToString)
                {
                    const auto candidate = select(program, id);
                    if (candidate.valid)
                    {
                        if (count_ < regions_.size())
                        {
                            regions_[count_++] = candidate;
                        }
                        else if (candidate.literal == kInvalidIrRegister)
                        {
                            // Keep the existing array-append capacity in mixed functions.
                            const auto suffix = std::ranges::find_if(regions_,
                                                                     [](const Region& region)
                                                                     {
                                                                         return region.literal != kInvalidIrRegister;
                                                                     });
                            *suffix = candidate;
                        }
                        arrayAppends += candidate.literal == kInvalidIrRegister;
                    }
                }
            }
        }
        if (count_ == 0)
        {
            return !stop.stop_requested();
        }
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            exclude(program.parameterRegister(function.parameterOffset + index));
        }
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            for (auto id = program.block(function.firstBlock + offset).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& instruction = program.instruction(id);
                for (auto& candidate : std::span(regions_.data(), count_))
                {
                    candidate.valid = candidate.valid && candidate.permits(instruction, id, instruction.result, 0) &&
                                      candidate.permits(instruction, id, instruction.first, 1) &&
                                      candidate.permits(instruction, id, instruction.second, 2) &&
                                      candidate.permits(instruction, id, instruction.third, 3);
                }
                switch (instruction.opcode)
                {
                case IrOpcode::Call:
                case IrOpcode::NativeCall:
                case IrOpcode::HostCall:
                case IrOpcode::ConcatStrings:
                case IrOpcode::LibraryCall:
                case IrOpcode::FloatApproxEqual:
                case IrOpcode::MakeStruct:
                case IrOpcode::MakeArray:
                case IrOpcode::MakeMap:
                case IrOpcode::MakeContainer:
                case IrOpcode::ContainerCall:
                case IrOpcode::GeneratorCreate:
                case IrOpcode::CreateOperation:
                case IrOpcode::SpawnOperation:
                    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                    {
                        exclude(program.callArgument(instruction.argumentOffset + index));
                    }
                    break;
                default:
                    break;
                }
            }
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] const Region* region(IrInstructionId first) const noexcept
    {
        for (const auto& candidate : std::span(regions_.data(), count_))
        {
            if (candidate.valid && candidate.instructions[0] == first)
            {
                return &candidate;
            }
        }
        return nullptr;
    }

private:
    [[nodiscard]] static Region select(const TypedProgram& program, IrInstructionId first) noexcept
    {
        Region candidate;
        auto next = first;
        for (auto& id : candidate.instructions)
        {
            if (next == kInvalidIrInstructionId)
            {
                return {};
            }
            id = next;
            next = program.instruction(next).next;
        }
        const auto& convert = program.instruction(first);
        const auto& push = program.instruction(candidate.instructions[1]);
        const auto& end = program.instruction(candidate.instructions[2]);
        if (!isIntegerType(program.registerType(convert.first)) ||
            program.registerEnumType(convert.first) != kInvalidIrEnumId ||
            program.registerType(convert.result) != ValueType::String)
        {
            return {};
        }
        if (push.opcode == IrOpcode::LoadString && end.opcode == IrOpcode::ConcatString &&
            end.first == convert.result && end.second == push.result && end.first != end.second &&
            end.result != end.first && end.result != end.second &&
            program.stringConstant(push.stringConstant).size() < cpp_runtime::String::kInlineCapacity)
        {
            candidate.temporary = convert.result;
            candidate.literal = push.result;
            candidate.valid = true;
            return candidate;
        }
        if (push.opcode != IrOpcode::ArrayPush || push.second != convert.result ||
            end.opcode != IrOpcode::EndValueLifetime || end.first != convert.result ||
            program.registerType(push.first) != ValueType::DynamicArray)
        {
            return {};
        }
        const auto& array = program.arrayType(program.registerArrayType(push.first));
        if (!array.dynamic || array.element.type != ValueType::String)
        {
            return {};
        }
        candidate.temporary = convert.result;
        candidate.valid = true;
        return candidate;
    }

    void exclude(IrRegister value) noexcept
    {
        for (auto& candidate : std::span(regions_.data(), count_))
        {
            if (candidate.temporary == value || candidate.literal == value)
            {
                candidate.valid = false;
            }
        }
    }

    std::array<Region, kMaximumRegions> regions_{};
    std::size_t count_ = 0;
};

}
