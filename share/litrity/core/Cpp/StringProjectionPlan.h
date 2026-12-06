#pragma once

#include "Compiler/TypedIR.h"

#include <cstdint>
#include <array>
#include <optional>
#include <span>
#include <stop_token>

namespace litrity::cpp_detail
{

// Borrow during bounded string projections with no intervening ownership effects.
// The array snapshot or unchanged string owner outlives the original scratch Ends.
// A whole-function use check rejects any other definition, escape or observation.
class StringProjectionPlan
{
public:
    static constexpr std::size_t kMaximumRegions = 8;
    static constexpr std::size_t kMaximumInstructions = 1024;
    static constexpr std::size_t kMaximumBlocks = 128;

    struct Region
    {
        std::array<IrInstructionId, 3> instructions{};
        IrInstructionId valueEnd = kInvalidIrInstructionId;
        IrInstructionId viewEnd = kInvalidIrInstructionId;
        IrRegister value = kInvalidIrRegister;
        IrRegister view = kInvalidIrRegister;
        bool local = false;
        bool valid = false;
        bool cacheValidity = false;
        std::size_t cacheSlot = 0;
    };

    struct LiteralInitialization
    {
        IrInstructionId load = kInvalidIrInstructionId;
        IrInstructionId move = kInvalidIrInstructionId;
        IrInstructionId end = kInvalidIrInstructionId;
        IrRegister temporary = kInvalidIrRegister;
        IrRegister owner = kInvalidIrRegister;
        bool valid = false;
    };

    [[nodiscard]] bool
    prepare(const TypedProgram& program, IrFunctionId functionId, const std::stop_token& stop, bool enabled) noexcept
    {
        count_ = 0;
        borrowedParameter_ = kInvalidIrRegister;
        appendOwner_ = kInvalidIrRegister;
        cacheValidity_ = false;
        cachedOwners_.fill(kInvalidIrRegister);
        cachedOwnerCount_ = 0;
        preservesMemory_.fill(false);
        literal_ = {};
        const auto& function = program.function(functionId);
        firstBlock_ = function.firstBlock;
        if (!enabled || function.blockCount > kMaximumBlocks || function.parameterCount > kMaximumInstructions ||
            function.registerCount > kMaximumInstructions)
        {
            return !stop.stop_requested();
        }
        bool hasUnitView = false;
        bool hasString = false;
        for (std::uint32_t offset = 0; offset < function.registerCount; ++offset)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto type = program.registerType(function.firstRegister + offset);
            hasUnitView |= type == ValueType::StringBytesView || type == ValueType::StringCodepointsView;
            hasString |= type == ValueType::String;
        }
        if (hasString && program.integerOverflowMode() == IntegerOverflowMode::Wrapping &&
            !prepareAppend(program, function, stop))
        {
            return false;
        }
        if (!hasUnitView)
        {
            return true;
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
                if (block.reachable && count_ < regions_.size() &&
                    (instruction.opcode == IrOpcode::LoadArrayElement ||
                     instruction.opcode == IrOpcode::MakeStringBytesView ||
                     instruction.opcode == IrOpcode::MakeStringCodepointsView))
                {
                    // An adjacent array region already consumes this same view.
                    // Do not spend another bounded slot on an overlapping proof.
                    if (instruction.opcode == IrOpcode::MakeStringBytesView && count_ != 0 &&
                        regions_[count_ - 1].instructions[1] == id)
                    {
                        continue;
                    }
                    auto region = instruction.opcode == IrOpcode::LoadArrayElement ? select(program, id)
                                                                                   : selectLocal(program, id);
                    if (region.valid)
                    {
                        regions_[count_++] = region;
                    }
                }
            }
        }
        literal_ = selectLiteral(program, function.entryBlock);
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            const auto parameter = program.parameterRegister(function.parameterOffset + index);
            exclude(parameter);
            if (parameter == literal_.owner)
            {
                literal_.valid = false;
            }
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
                if (literal_.valid)
                {
                    const auto allowed = [&](IrRegister operand, std::uint32_t position)
                    {
                        return operand != literal_.temporary || (id == literal_.load && position == 0) ||
                               (id == literal_.move && position == 1) || (id == literal_.end && position == 1);
                    };
                    // Direct construction happens once after frame admission. An
                    // edge back to entry would require the original assignment.
                    literal_.valid = instruction.target != function.entryBlock && allowed(instruction.result, 0) &&
                                     allowed(instruction.first, 1) && allowed(instruction.second, 2) &&
                                     allowed(instruction.third, 3);
                }
                for (auto& region : std::span(regions_.data(), count_))
                {
                    const auto allowed = [&](IrRegister operand, std::uint32_t position)
                    {
                        if (region.value != kInvalidIrRegister && operand == region.value)
                        {
                            return (id == region.instructions[0] && position == 0) ||
                                   (id == region.instructions[1] && position == 1) ||
                                   (id == region.valueEnd && position == 1);
                        }
                        if (operand == region.view)
                        {
                            return (id == region.instructions[region.local ? 0 : 1] && position == 0) ||
                                   (id == region.instructions[2] && position == 1) ||
                                   (id == region.viewEnd && position == 1);
                        }
                        return true;
                    };
                    region.valid = region.valid && allowed(instruction.result, 0) && allowed(instruction.first, 1) &&
                                   allowed(instruction.second, 2) && allowed(instruction.third, 3);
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
        // Retain an exclusive validity observation only across blocks consisting
        // entirely of scalar work and proven local borrows. Every other block
        // clears the observation before any instruction or specialized loop.
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            bool preserves = true;
            for (auto id = program.block(function.firstBlock + offset).firstInstruction; id != kInvalidIrInstructionId;)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                if (const auto* borrowed = region(id); borrowed != nullptr && borrowed->local)
                {
                    id = program.instruction(borrowed->viewEnd).next;
                }
                else
                {
                    const auto& instruction = program.instruction(id);
                    preserves &= scalarControl(program, instruction);
                    id = instruction.next;
                }
            }
            preservesMemory_[offset] = preserves;
            if (preserves)
            {
                for (auto id = program.block(function.firstBlock + offset).firstInstruction;
                     id != kInvalidIrInstructionId;
                     id = program.instruction(id).next)
                {
                    for (auto& borrowed : std::span(regions_.data(), count_))
                    {
                        if (borrowed.valid && borrowed.local && borrowed.instructions[0] == id)
                        {
                            borrowed.cacheValidity = true;
                            const auto owner = program.instruction(borrowed.instructions[0]).first;
                            std::size_t slot = 0;
                            while (slot < cachedOwnerCount_ && cachedOwners_[slot] != owner)
                            {
                                ++slot;
                            }
                            if (slot == cachedOwnerCount_)
                            {
                                cachedOwners_[cachedOwnerCount_++] = owner;
                            }
                            borrowed.cacheSlot = slot;
                            cacheValidity_ = true;
                        }
                    }
                }
            }
        }
        borrowedParameter_ = selectLengthParameter(program, function);
        return !stop.stop_requested();
    }

    [[nodiscard]] IrRegister borrowedParameter() const noexcept
    {
        return borrowedParameter_;
    }

    [[nodiscard]] IrRegister appendOwner() const noexcept
    {
        return appendOwner_;
    }

    [[nodiscard]] bool preservesAppend(IrBlockId block) const noexcept
    {
        return block >= firstBlock_ && block - firstBlock_ < appendBlocks_.size() && appendBlocks_[block - firstBlock_];
    }

    struct AppendAssignment
    {
        IrRegister owner;
        IrRegister suffix;
        IrInstructionId end;
    };

    [[nodiscard]] static std::optional<AppendAssignment>
    appendAssignment(const TypedProgram& program, IrInstructionId id, const IrInstruction* literal) noexcept
    {
        const auto& concat = program.instruction(id);
        const bool pair = concat.opcode == IrOpcode::ConcatString;
        if ((!pair && (concat.opcode != IrOpcode::ConcatStrings || concat.argumentCount != 2)) ||
            concat.next == kInvalidIrInstructionId)
        {
            return std::nullopt;
        }
        const auto left = pair ? concat.first : program.callArgument(concat.argumentOffset);
        const auto right = pair ? concat.second : program.callArgument(concat.argumentOffset + 1);
        const auto& move = program.instruction(concat.next);
        if (move.opcode != IrOpcode::Move || move.first != concat.result || move.result != left ||
            concat.result == left || concat.result == right || move.next == kInvalidIrInstructionId)
        {
            return std::nullopt;
        }
        const auto& end = program.instruction(move.next);
        if (end.opcode != IrOpcode::EndValueLifetime || end.first != concat.result)
        {
            return std::nullopt;
        }
        if (literal && (literal->result != right || right == left || end.next == kInvalidIrInstructionId ||
                        program.instruction(end.next).opcode != IrOpcode::EndValueLifetime ||
                        program.instruction(end.next).first != right ||
                        program.integerOverflowMode() != IntegerOverflowMode::Wrapping))
        {
            return std::nullopt;
        }
        return AppendAssignment{left, right, move.next};
    }

    [[nodiscard]] bool cachesValidity() const noexcept
    {
        return cacheValidity_;
    }

    [[nodiscard]] bool omitted(IrRegister value) const noexcept
    {
        if (literal_.valid && literal_.temporary == value)
        {
            return true;
        }
        for (const auto& region : std::span(regions_.data(), count_))
        {
            if (region.valid && region.local && region.view == value)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] const LiteralInitialization* literalInitialization() const noexcept
    {
        return literal_.valid ? &literal_ : nullptr;
    }

    [[nodiscard]] std::size_t cachedOwnerCount() const noexcept
    {
        return cachedOwnerCount_;
    }

    [[nodiscard]] bool preservesMemory(IrBlockId block) const noexcept
    {
        return block >= firstBlock_ && block - firstBlock_ < preservesMemory_.size() &&
               preservesMemory_[block - firstBlock_];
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
    [[nodiscard]] bool
    prepareAppend(const TypedProgram& program, const IrFunction& function, const std::stop_token& stop) noexcept
    {
        IrRegister owner = kInvalidIrRegister;
        bool backwardJump = false;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const auto id = function.firstBlock + offset;
            const auto& block = program.block(id);
            if (!block.reachable || block.lastInstruction == kInvalidIrInstructionId)
            {
                continue;
            }
            const auto& last = program.instruction(block.lastInstruction);
            backwardJump |= last.opcode == IrOpcode::Jump && last.target <= id;
            if (owner == kInvalidIrRegister)
            {
                owner = isolatedAppendOwner(program, block);
            }
        }
        if (!backwardJump || owner == kInvalidIrRegister)
        {
            return !stop.stop_requested();
        }

        // These register types exclude aggregate, reference and container loop emitters
        // that could bypass an intermediate block. Ordinary calls invalidate at block entry.
        for (std::uint32_t offset = 0; offset < function.registerCount; ++offset)
        {
            const auto type = program.registerType(function.firstRegister + offset);
            if (!isIntegerType(type) && type != ValueType::Bool && type != ValueType::String &&
                type != ValueType::StringBytesView)
            {
                return !stop.stop_requested();
            }
        }
        std::size_t visited = 0;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const auto& block = program.block(function.firstBlock + offset);
            bool preserves = true;
            if (isolatedAppendOwner(program, block) != owner)
            {
                for (auto id = block.firstInstruction; id != kInvalidIrInstructionId; id = program.instruction(id).next)
                {
                    if (++visited > kMaximumInstructions || stop.stop_requested())
                    {
                        return !stop.stop_requested();
                    }
                    if (!scalarControl(program, program.instruction(id)))
                    {
                        preserves = false;
                        break;
                    }
                }
            }
            appendBlocks_[offset] = preserves;
        }
        appendOwner_ = owner;
        return !stop.stop_requested();
    }

    [[nodiscard]] static IrRegister isolatedAppendOwner(const TypedProgram& program, const IrBlock& block) noexcept
    {
        if (block.firstInstruction == kInvalidIrInstructionId)
        {
            return kInvalidIrRegister;
        }
        const auto& literal = program.instruction(block.firstInstruction);
        if (literal.opcode != IrOpcode::LoadString || literal.next == kInvalidIrInstructionId)
        {
            return kInvalidIrRegister;
        }
        const auto selected = appendAssignment(program, literal.next, &literal);
        if (!selected)
        {
            return kInvalidIrRegister;
        }
        const auto suffixEnd = program.instruction(selected->end).next;
        return program.instruction(suffixEnd).next == block.lastInstruction &&
                       program.instruction(block.lastInstruction).opcode == IrOpcode::Jump
                   ? selected->owner
                   : kInvalidIrRegister;
    }

    [[nodiscard]] static LiteralInitialization selectLiteral(const TypedProgram& program, IrBlockId entry) noexcept
    {
        const auto& block = program.block(entry);
        if (!block.reachable || block.firstInstruction == kInvalidIrInstructionId)
        {
            return {};
        }
        const auto& load = program.instruction(block.firstInstruction);
        if (load.opcode != IrOpcode::LoadString || load.next == kInvalidIrInstructionId)
        {
            return {};
        }
        const auto& move = program.instruction(load.next);
        if (move.opcode != IrOpcode::Move || load.result == kInvalidIrRegister || move.result == kInvalidIrRegister ||
            move.first != load.result || move.result == load.result || move.next == kInvalidIrInstructionId ||
            program.registerType(load.result) != ValueType::String ||
            program.registerType(move.result) != ValueType::String)
        {
            return {};
        }
        const auto& end = program.instruction(move.next);
        if (end.opcode != IrOpcode::EndValueLifetime || end.first != load.result)
        {
            return {};
        }
        // Only this entry prefix is eligible, with whole-function temporary use
        // validation below. The owner may be reassigned normally after the prefix.
        return {block.firstInstruction, load.next, move.next, load.result, move.result, true};
    }

    [[nodiscard]] static bool scalarControl(const TypedProgram& program, const IrInstruction& value) noexcept
    {
        if (scalarOnly(program, value))
        {
            return true;
        }
        const auto scalar = [&](IrRegister reg)
        {
            return reg == kInvalidIrRegister || isIntegerType(program.registerType(reg)) ||
                   program.registerType(reg) == ValueType::Bool;
        };
        if (!scalar(value.result) || !scalar(value.first) || !scalar(value.second) || !scalar(value.third))
        {
            return false;
        }
        switch (value.opcode)
        {
        case IrOpcode::LoadBool:
        case IrOpcode::Move:
        case IrOpcode::EqualI32:
        case IrOpcode::NotEqualI32:
        case IrOpcode::LessI32:
        case IrOpcode::LessEqualI32:
        case IrOpcode::GreaterI32:
        case IrOpcode::GreaterEqualI32:
        case IrOpcode::EqualBool:
        case IrOpcode::NotEqualBool:
        case IrOpcode::NotBool:
        case IrOpcode::EndValueLifetime:
        case IrOpcode::Jump:
        case IrOpcode::JumpIfFalse:
            return true;
        default:
            return false;
        }
    }

    // A sole argument outlives a closed length query. Neither transient retain
    // is observable between entry, view creation, the two Ends and return.
    [[nodiscard]] IrRegister selectLengthParameter(const TypedProgram& program, const IrFunction& function) const
    {
        if (function.parameterCount != 1 || function.blockCount != 1)
        {
            return kInvalidIrRegister;
        }
        const auto entry = program.block(function.entryBlock).firstInstruction;
        const auto* projection = region(entry);
        if (!projection || !projection->local || program.instruction(entry).next != projection->instructions[2])
        {
            return kInvalidIrRegister;
        }
        const auto parameter = program.parameterRegister(function.parameterOffset);
        const auto& query = program.instruction(projection->instructions[2]);
        const auto endId = program.instruction(projection->viewEnd).next;
        if (program.instruction(entry).first != parameter || query.opcode != IrOpcode::StringViewLength ||
            query.next != projection->viewEnd || endId == kInvalidIrInstructionId)
        {
            return kInvalidIrRegister;
        }
        const auto& end = program.instruction(endId);
        if (end.opcode != IrOpcode::EndValueLifetime || end.first != parameter || end.next == kInvalidIrInstructionId)
        {
            return kInvalidIrRegister;
        }
        const auto& result = program.instruction(end.next);
        return result.opcode == IrOpcode::Return && result.first == query.result &&
                       result.next == kInvalidIrInstructionId
                   ? parameter
                   : kInvalidIrRegister;
    }

    [[nodiscard]] static Region selectLocal(const TypedProgram& program, IrInstructionId first) noexcept
    {
        const auto& view = program.instruction(first);
        const auto unit = program.registerType(view.result);
        if (program.registerType(view.first) != ValueType::String ||
            (unit != ValueType::StringBytesView && unit != ValueType::StringCodepointsView))
        {
            return {};
        }
        Region result;
        result.instructions = {first, kInvalidIrInstructionId, kInvalidIrInstructionId};
        result.view = view.result;
        result.local = true;
        auto current = view.next;
        for (std::size_t visited = 0; current != kInvalidIrInstructionId && visited < 32; ++visited)
        {
            const auto& instruction = program.instruction(current);
            const bool length = instruction.opcode == IrOpcode::StringViewLength &&
                                instruction.result != kInvalidIrRegister &&
                                program.registerType(instruction.result) == ValueType::U64;
            const bool index =
                unit == ValueType::StringBytesView && instruction.opcode == IrOpcode::StringViewIndex &&
                instruction.result != kInvalidIrRegister && program.registerType(instruction.result) == ValueType::U8 &&
                instruction.second != kInvalidIrRegister && isIntegerType(program.registerType(instruction.second));
            if ((length || index) && instruction.first == result.view &&
                result.instructions[2] == kInvalidIrInstructionId)
            {
                result.instructions[2] = current;
            }
            else if (instruction.opcode == IrOpcode::EndValueLifetime && instruction.first == result.view)
            {
                result.viewEnd = current;
                result.valid = result.instructions[2] != kInvalidIrInstructionId;
                return result;
            }
            else if (!scalarOnly(program, instruction))
            {
                // In particular, no owner reassignment/End, call, reference access,
                // branch, second view or allocating operation can span the borrow.
                return {};
            }
            current = instruction.next;
        }
        return {};
    }

    [[nodiscard]] static bool scalarOnly(const TypedProgram& program, const IrInstruction& value) noexcept
    {
        const auto integer = [&](IrRegister reg)
        {
            return reg == kInvalidIrRegister || isIntegerType(program.registerType(reg));
        };
        if (!integer(value.result) || !integer(value.first) || !integer(value.second) || !integer(value.third))
        {
            return false;
        }
        switch (value.opcode)
        {
        case IrOpcode::LoadI32:
        case IrOpcode::Move:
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
        case IrOpcode::ConvertIntegerChecked:
        case IrOpcode::ConvertNumericChecked:
            return true;
        default:
            return false;
        }
    }

    [[nodiscard]] static Region select(const TypedProgram& program, IrInstructionId first) noexcept
    {
        Region result;
        auto current = first;
        for (auto& instruction : result.instructions)
        {
            if (current == kInvalidIrInstructionId)
            {
                return {};
            }
            instruction = current;
            current = program.instruction(current).next;
        }
        const auto& load = program.instruction(first);
        const auto& view = program.instruction(result.instructions[1]);
        const auto& length = program.instruction(result.instructions[2]);
        if (program.registerType(load.result) != ValueType::String ||
            (program.registerType(load.first) != ValueType::DynamicArray &&
             program.registerType(load.first) != ValueType::FixedArray) ||
            view.opcode != IrOpcode::MakeStringBytesView || view.first != load.result ||
            program.registerType(view.result) != ValueType::StringBytesView ||
            length.opcode != IrOpcode::StringViewLength || length.first != view.result ||
            program.registerType(length.result) != ValueType::U64)
        {
            return {};
        }
        result.value = load.result;
        result.view = view.result;
        for (std::size_t visited = 0; current != kInvalidIrInstructionId && visited < 32; ++visited)
        {
            const auto& instruction = program.instruction(current);
            if (instruction.opcode == IrOpcode::EndValueLifetime && instruction.first == result.value &&
                result.valueEnd == kInvalidIrInstructionId)
            {
                result.valueEnd = current;
            }
            else if (instruction.opcode == IrOpcode::EndValueLifetime && instruction.first == result.view &&
                     result.viewEnd == kInvalidIrInstructionId)
            {
                result.viewEnd = current;
            }
            else if (!scalarOnly(program, instruction))
            {
                return {};
            }
            if (result.valueEnd != kInvalidIrInstructionId && result.viewEnd != kInvalidIrInstructionId)
            {
                result.valid = true;
                return result;
            }
            current = instruction.next;
        }
        return {};
    }

    void exclude(IrRegister value) noexcept
    {
        if (value == literal_.temporary)
        {
            literal_.valid = false;
        }
        for (auto& region : std::span(regions_.data(), count_))
        {
            if (value == region.value || value == region.view)
            {
                region.valid = false;
            }
        }
    }

    std::array<Region, kMaximumRegions> regions_{};
    std::size_t count_ = 0;
    std::array<bool, kMaximumBlocks> preservesMemory_{};
    IrBlockId firstBlock_ = 0;
    std::array<bool, kMaximumBlocks> appendBlocks_{};
    IrRegister appendOwner_ = kInvalidIrRegister;
    IrRegister borrowedParameter_ = kInvalidIrRegister;
    bool cacheValidity_ = false;
    std::array<IrRegister, kMaximumRegions> cachedOwners_{};
    std::size_t cachedOwnerCount_ = 0;
    LiteralInitialization literal_;
};

}
