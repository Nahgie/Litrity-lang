#pragma once

#include "Compiler/TypedIR.h"

#include <cstdint>
#include <array>
#include <span>
#include <stop_token>

namespace litrity::cpp_detail
{

// Only one complete, effect-free scalar constructor/copy/append sequence is
// replaced. No loop induction, frame layout, allocation or borrow is removed.
class ScalarAppendPlan
{
public:
    static constexpr std::size_t kMaximumRegions = 8;
    static constexpr std::size_t kMaximumBlocks = 128;
    static constexpr std::size_t kMaximumInstructions = 1024;

    struct Region
    {
        std::array<IrInstructionId, 5> instructions{};
        IrRegister source = kInvalidIrRegister;
        IrRegister copy = kInvalidIrRegister;
        IrRegister array = kInvalidIrRegister;
        bool valid = false;
    };

    [[nodiscard]] bool
    prepare(const TypedProgram& program, IrFunctionId functionId, const std::stop_token& stop, bool enabled) noexcept
    {
        count_ = 0;
        const auto& function = program.function(functionId);
        if (!enabled || program.integerOverflowMode() != IntegerOverflowMode::Wrapping ||
            function.blockCount > kMaximumBlocks || function.parameterCount > kMaximumInstructions)
        {
            return !stop.stop_requested();
        }
        std::size_t visited = 0;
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
                if (block.reachable && count_ < regions_.size() && instruction.opcode == IrOpcode::MakeStruct)
                {
                    auto region = select(program, id);
                    if (region.valid)
                    {
                        regions_[count_++] = region;
                    }
                }
            }
        }
        // At most eight regions share this single bounded use-set pass. Raw
        // operand fields are checked conservatively, including implicit output
        // positions; the argument-table opcodes match the verifier's transport.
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
                const auto& value = program.instruction(id);
                for (auto& region : std::span(regions_.data(), count_))
                {
                    const auto allowed = [&](IrRegister operand, std::uint32_t position)
                    {
                        if (operand == region.source)
                        {
                            return (id == region.instructions[0] && position == 0) ||
                                   (id == region.instructions[1] && position == 1) ||
                                   (id == region.instructions[2] && position == 1);
                        }
                        if (operand == region.copy)
                        {
                            return (id == region.instructions[1] && position == 0) ||
                                   (id == region.instructions[3] && position == 2) ||
                                   (id == region.instructions[4] && position == 1);
                        }
                        return true;
                    };
                    region.valid = region.valid && allowed(value.result, 0) && allowed(value.first, 1) &&
                                   allowed(value.second, 2) && allowed(value.third, 3);
                }
                switch (value.opcode)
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
                    for (std::uint32_t index = 0; index < value.argumentCount; ++index)
                    {
                        exclude(program.callArgument(value.argumentOffset + index));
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
        for (const auto& value : std::span(regions_.data(), count_))
        {
            if (value.valid && value.instructions[0] == first)
            {
                return &value;
            }
        }
        return nullptr;
    }

private:
    [[nodiscard]] static bool plainInteger(ValueType type) noexcept
    {
        switch (type)
        {
        case ValueType::I8:
        case ValueType::I16:
        case ValueType::I32:
        case ValueType::I64:
        case ValueType::U8:
        case ValueType::U16:
        case ValueType::U32:
        case ValueType::U64:
            return true;
        default:
            return false;
        }
    }

    [[nodiscard]] static Region select(const TypedProgram& program, IrInstructionId first) noexcept
    {
        Region region;
        auto next = first;
        for (auto& id : region.instructions)
        {
            if (next == kInvalidIrInstructionId)
            {
                return {};
            }
            id = next;
            next = program.instruction(next).next;
        }
        const auto& make = program.instruction(first);
        const auto& move = program.instruction(region.instructions[1]);
        const auto& sourceEnd = program.instruction(region.instructions[2]);
        const auto& push = program.instruction(region.instructions[3]);
        const auto& copyEnd = program.instruction(region.instructions[4]);
        if (move.opcode != IrOpcode::Move || move.first != make.result || move.result == make.result ||
            sourceEnd.opcode != IrOpcode::EndValueLifetime || sourceEnd.first != make.result ||
            push.opcode != IrOpcode::ArrayPush || push.second != move.result ||
            copyEnd.opcode != IrOpcode::EndValueLifetime || copyEnd.first != move.result ||
            program.registerType(make.result) != ValueType::Struct ||
            program.registerType(move.result) != ValueType::Struct ||
            program.registerStructType(move.result) != program.registerStructType(make.result) ||
            program.registerType(push.first) != ValueType::DynamicArray)
        {
            return {};
        }
        const auto structureId = program.registerStructType(make.result);
        const auto& structure = program.structType(structureId);
        const auto& array = program.arrayType(program.registerArrayType(push.first));
        if (!array.dynamic || array.element.type != ValueType::Struct || array.element.structType != structureId ||
            structure.hostObject.kind != interop::HostObjectKind::None || structure.fieldCount == 0 ||
            structure.fieldCount > 32 || make.argumentCount != structure.fieldCount)
        {
            return {};
        }
        for (std::uint32_t index = 0; index < structure.fieldCount; ++index)
        {
            const auto& field = program.structFieldType(structure.fieldOffset + index);
            const auto argument = program.callArgument(make.argumentOffset + index);
            if (!plainInteger(field.type) || field.enumType != kInvalidIrEnumId ||
                program.registerType(argument) != field.type || program.registerEnumType(argument) != kInvalidIrEnumId)
            {
                return {};
            }
        }
        region.source = make.result;
        region.copy = move.result;
        region.array = push.first;
        region.valid = true;
        return region;
    }

    void exclude(IrRegister value) noexcept
    {
        for (auto& region : std::span(regions_.data(), count_))
        {
            if (value == region.source || value == region.copy)
            {
                region.valid = false;
            }
        }
    }

    std::array<Region, kMaximumRegions> regions_{};
    std::size_t count_ = 0;
};

}
