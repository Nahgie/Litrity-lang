#pragma once

#include "Cpp/BoundedCowArrayPlan.h"
#include "Cpp/AffineI32.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>

namespace litrity::cpp_detail
{

// Interpret a bounded, input-independent access trace over one private i32
// array. Scalar data may depend on the argument. A live copy reads through to
// the original except at its one written slot. Mutable aliases, unknown control
// or indices, and operations that could trap decline the whole reduction.
class SingleSlotCowReduction
{
public:
    using Affine = AffineI32;

    static std::optional<Affine> select(const TypedProgram& program,
                                        const IrFunction& function,
                                        const BoundedCowArrayPlan& owners,
                                        const std::stop_token& stop)
    {
        if (owners.firstStore() == kInvalidIrRegister || function.registerCount > kRegisters ||
            function.returnType != ValueType::I32 || function.returnEnumType != kInvalidIrEnumId ||
            function.parameterCount != 1)
        {
            return {};
        }
        const auto input = program.parameterRegister(function.parameterOffset);
        if (program.registerType(input) != ValueType::I32 || program.registerEnumType(input) != kInvalidIrEnumId)
        {
            return {};
        }
        for (std::uint32_t n = 0; n < function.registerCount; ++n)
        {
            const auto reg = function.firstRegister + n;
            const auto type = program.registerType(reg);
            if (type == ValueType::DynamicArray)
            {
                if (owners.capacity(reg) == 0 ||
                    program.arrayType(program.registerArrayType(reg)).element.type != ValueType::I32)
                {
                    return {};
                }
            }
            else if ((type != ValueType::I32 && type != ValueType::Bool) ||
                     program.registerEnumType(reg) != kInvalidIrEnumId)
            {
                return {};
            }
        }
        SingleSlotCowReduction evaluation(program, function.firstRegister);
        evaluation.scalar(input) = {1, 0};
        auto id = program.block(function.entryBlock).firstInstruction;
        for (std::uint32_t steps = 0; steps < 8192 && id != kInvalidIrInstructionId; ++steps)
        {
            if (steps % 128 == 0 && stop.stop_requested())
            {
                return {};
            }
            const auto& op = program.instruction(id);
            id = op.next;
            if (op.opcode == IrOpcode::Return)
            {
                return evaluation.modified_ ? std::optional{evaluation.scalar(op.first)} : std::nullopt;
            }
            if (!evaluation.step(op, id))
            {
                return {};
            }
        }
        return {};
    }

private:
    static constexpr std::size_t kRegisters = 96;
    static constexpr std::size_t kElements = 64;
    const TypedProgram& program_;
    IrRegister first_;
    std::array<Affine, kRegisters> scalars_{};
    std::array<Affine, kElements> elements_{};
    std::uint32_t size_ = 0;
    IrRegister owner_ = kInvalidIrRegister;
    IrRegister copy_ = kInvalidIrRegister;
    std::optional<std::uint32_t> changed_;
    Affine replacement_;
    bool modified_ = false;

    SingleSlotCowReduction(const TypedProgram& program, IrRegister first)
        : program_(program)
        , first_(first)
    {
    }

    Affine& scalar(IrRegister reg)
    {
        return scalars_[reg - first_];
    }

    bool live(IrRegister reg) const
    {
        return reg == owner_ || reg == copy_;
    }

    bool arrayStep(const IrInstruction& op)
    {
        switch (op.opcode)
        {
        case IrOpcode::MakeArray:
            return !live(op.result);
        case IrOpcode::Move:
            if (live(op.result))
            {
                return false;
            }
            if (!live(op.first))
            {
                return true; // Both slots are empty.
            }
            if (op.first != owner_ || copy_ != kInvalidIrRegister)
            {
                return false;
            }
            copy_ = op.result;
            changed_.reset();
            return true;
        case IrOpcode::EndValueLifetime:
            if (op.first == copy_)
            {
                copy_ = kInvalidIrRegister;
                changed_.reset();
            }
            else if (op.first == owner_)
            {
                if (copy_ != kInvalidIrRegister)
                {
                    return false;
                }
                owner_ = kInvalidIrRegister;
                size_ = 0;
            }
            return true;
        case IrOpcode::ArrayResize:
        {
            const auto extent = scalar(op.second);
            if (owner_ != kInvalidIrRegister || extent.coefficient != 0 || extent.offset == 0 ||
                extent.offset > kElements || op.third == kInvalidIrRegister)
            {
                return false;
            }
            size_ = extent.offset;
            owner_ = op.first;
            std::fill_n(elements_.begin(), size_, scalar(op.third));
            return true;
        }
        case IrOpcode::LoadArrayElement:
        case IrOpcode::StoreArrayElement:
        {
            const auto index = scalar(op.second);
            if (!live(op.first) || index.coefficient != 0 || index.offset >= size_)
            {
                return false;
            }
            if (op.opcode == IrOpcode::LoadArrayElement)
            {
                scalar(op.result) =
                    op.first == copy_ && changed_ == index.offset ? replacement_ : elements_[index.offset];
            }
            else if (op.first == copy_ && (!changed_ || *changed_ == index.offset))
            {
                changed_ = index.offset;
                replacement_ = scalar(op.result);
                modified_ = true;
            }
            else if (op.first == owner_ && copy_ == kInvalidIrRegister)
            {
                elements_[index.offset] = scalar(op.result);
            }
            else
            {
                return false;
            }
            return true;
        }
        default:
            return false;
        }
    }

    bool step(const IrInstruction& op, IrInstructionId& next)
    {
        if (op.opcode == IrOpcode::Jump || op.opcode == IrOpcode::JumpIfFalse)
        {
            if (op.opcode == IrOpcode::JumpIfFalse)
            {
                const auto condition = scalar(op.first);
                if (condition.coefficient != 0)
                {
                    return false;
                }
                if (condition.offset != 0)
                {
                    return true;
                }
            }
            next = program_.block(op.target).firstInstruction;
            return true;
        }
        if (op.opcode == IrOpcode::Move && program_.registerType(op.result) != ValueType::DynamicArray)
        {
            scalar(op.result) = scalar(op.first);
            return true;
        }
        if (op.opcode == IrOpcode::LoadI32)
        {
            scalar(op.result) = {0, static_cast<std::uint32_t>(op.immediate)};
            return true;
        }
        if (op.opcode != IrOpcode::AddI32Checked && op.opcode != IrOpcode::SubtractI32Checked &&
            op.opcode != IrOpcode::MultiplyI32Checked && op.opcode != IrOpcode::RemainderI32Checked &&
            op.opcode != IrOpcode::LessI32)
        {
            return arrayStep(op);
        }
        const auto value = Affine::binary(op.opcode, scalar(op.first), scalar(op.second));
        if (!value)
        {
            return false;
        }
        scalar(op.result) = *value;
        return true;
    }
};

}
