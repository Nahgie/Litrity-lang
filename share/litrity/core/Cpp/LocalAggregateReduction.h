#pragma once

#include "Cpp/AffineI32.h"
#include "Cpp/LocalInlineArrayPlan.h"

#include <array>
#include <bitset>
#include <limits>

namespace litrity::cpp_detail
{

// Evaluate a confined array of plain records over a bounded, input-independent
// trace. The value parameter stays symbolic. A snapshot shares the table only
// while it is read-only. Every write requires a sole owner and a live field.
class LocalAggregateReduction
{
public:
    [[nodiscard]] static std::optional<AffineI32> select(const TypedProgram& program,
                                                         const IrFunction& fn,
                                                         const LocalInlineArrayPlan& local,
                                                         const std::stop_token& stop)
    {
        if (local.capacity() == 0 || local.capacity() > kElements || fn.registerCount > kRegisters ||
            fn.parameterCount != 1 || fn.returnType != ValueType::I32 || fn.returnEnumType != kInvalidIrEnumId)
        {
            return {};
        }
        const auto input = program.parameterRegister(fn.parameterOffset);
        const auto record = program.arrayType(local.arrayType()).element.structType;
        const auto& structure = program.structType(record);
        if (program.registerType(input) != ValueType::I32 || structure.fieldCount > kFields)
        {
            return {};
        }
        for (std::uint32_t i = 0; i < structure.fieldCount; ++i)
        {
            if (program.structFieldType(structure.fieldOffset + i).type != ValueType::I32)
            {
                return {};
            }
        }
        for (std::uint32_t i = 0; i < fn.registerCount; ++i)
        {
            const auto reg = fn.firstRegister + i;
            const auto type = program.registerType(reg);
            if (program.registerEnumType(reg) != kInvalidIrEnumId ||
                (type == ValueType::Struct && program.registerStructType(reg) != record) ||
                (type != ValueType::Struct && type != ValueType::Reference && type != ValueType::DynamicArray &&
                 type != ValueType::I32 && type != ValueType::U64 && type != ValueType::Bool))
            {
                return {};
            }
        }
        LocalAggregateReduction trace(
            program, fn.firstRegister, structure.fieldCount, static_cast<std::uint32_t>(local.capacity()));
        trace.scalar(input) = {1, 0};
        auto id = program.block(fn.entryBlock).firstInstruction;
        for (std::uint32_t steps = 0; id != kInvalidIrInstructionId && steps < 16384; ++steps)
        {
            if (steps % 128 == 0 && stop.stop_requested())
            {
                return {};
            }
            const auto& op = program.instruction(id);
            id = op.next;
            if (op.opcode == IrOpcode::Return)
            {
                return trace.written_ ? std::optional{trace.scalar(op.first)} : std::nullopt;
            }
            if (!trace.step(op, id))
            {
                return {};
            }
        }
        return {};
    }

private:
    static constexpr auto kRegisters = LocalInlineArrayPlan::kMaximumRegisters;
    static constexpr std::size_t kElements = 32;
    static constexpr std::size_t kFields = 8;
    using Record = std::array<AffineI32, kFields>;

    struct Path
    {
        IrRegister owner = kInvalidIrRegister;
        std::size_t element = kElements;
        std::size_t field = kFields;
    };

    const TypedProgram& program_;
    IrRegister first_;
    std::uint32_t fields_;
    std::uint32_t capacity_;
    std::array<AffineI32, kRegisters> scalars_{};
    std::array<Record, kRegisters> records_{};
    std::array<Record, kElements> elements_{};
    std::array<Path, kRegisters> paths_{};
    std::bitset<kRegisters> initialized_;
    std::bitset<kRegisters> owners_;
    std::size_t size_ = 0;
    bool written_ = false;

    LocalAggregateReduction(const TypedProgram& program, IrRegister first, std::uint32_t fields, std::uint32_t capacity)
        : program_(program)
        , first_(first)
        , fields_(fields)
        , capacity_(capacity)
    {
    }

    AffineI32& scalar(IrRegister reg)
    {
        return scalars_[reg - first_];
    }

    bool live(Path p) const
    {
        return p.owner != kInvalidIrRegister && owners_[p.owner - first_];
    }

    bool position(IrRegister reg) const
    {
        const auto value = scalars_[reg - first_];
        return value.coefficient == 0 && value.offset < size_;
    }

    bool step(const IrInstruction& op, IrInstructionId& next)
    {
        const auto dest = op.result - first_;
        const auto src = op.first - first_;
        switch (op.opcode)
        {
        case IrOpcode::JumpIfFalse:
            if (scalar(op.first).coefficient != 0)
            {
                return false;
            }
            if (scalar(op.first).offset != 0)
            {
                return true;
            }
            [[fallthrough]];
        case IrOpcode::Jump:
            next = program_.block(op.target).firstInstruction;
            return true;
        case IrOpcode::LoadI32:
            if (program_.registerType(op.result) == ValueType::U64 &&
                op.unsignedImmediate > std::numeric_limits<std::uint32_t>::max())
            {
                return false;
            }
            scalar(op.result) = {0,
                                 program_.registerType(op.result) == ValueType::U64
                                     ? static_cast<std::uint32_t>(op.unsignedImmediate)
                                     : static_cast<std::uint32_t>(op.immediate)};
            return true;
        case IrOpcode::Move:
            switch (program_.registerType(op.result))
            {
            case ValueType::Struct:
                if (!initialized_[src])
                {
                    return false;
                }
                records_[dest] = records_[src];
                initialized_.set(dest);
                break;
            case ValueType::DynamicArray:
                if (owners_[dest])
                {
                    return false;
                }
                owners_[dest] = owners_[src];
                break;
            case ValueType::Reference:
                return false;
            default:
                scalar(op.result) = scalar(op.first);
                break;
            }
            return true;
        case IrOpcode::MakeArray:
            return op.argumentCount == 0 && !owners_[dest];
        case IrOpcode::ArrayReserve:
            if (owners_.any() || size_ != 0 || scalar(op.second).coefficient != 0 ||
                scalar(op.second).offset != capacity_)
            {
                return false;
            }
            owners_.set(src);
            return true;
        case IrOpcode::MakeStruct:
            if (op.argumentCount != fields_)
            {
                return false;
            }
            for (std::uint32_t i = 0; i < fields_; ++i)
            {
                records_[dest][i] = scalar(program_.callArgument(op.argumentOffset + i));
            }
            initialized_.set(dest);
            return true;
        case IrOpcode::ArrayPush:
            if (!owners_[src] || owners_.count() != 1 || size_ >= capacity_ || !initialized_[op.second - first_])
            {
                return false;
            }
            elements_[size_++] = records_[op.second - first_];
            return true;
        case IrOpcode::ArrayLength:
            if (program_.registerType(op.first) == ValueType::Reference)
            {
                if (!live(paths_[src]) || paths_[src].element != kElements)
                {
                    return false;
                }
                scalar(op.result) = {0, static_cast<std::uint32_t>(size_)};
            }
            else
            {
                scalar(op.result) = {0, owners_[src] ? static_cast<std::uint32_t>(size_) : 0U};
            }
            return true;
        case IrOpcode::LoadArrayElement:
            if (!owners_[src] || !position(op.second))
            {
                return false;
            }
            records_[dest] = elements_[scalar(op.second).offset];
            initialized_.set(dest);
            return true;
        case IrOpcode::LoadStructField:
            if (!initialized_[src] || op.fieldIndex >= fields_)
            {
                return false;
            }
            scalar(op.result) = records_[src][op.fieldIndex];
            return true;
        case IrOpcode::EndValueLifetime:
            owners_.reset(src);
            initialized_.reset(src);
            paths_[src] = {};
            return true;
        case IrOpcode::MakeReference:
            if (op.global != kInvalidIrGlobalId || !owners_[src])
            {
                return false;
            }
            paths_[dest] = Path{op.first};
            return true;
        case IrOpcode::ReferenceArrayElement:
            if (!live(paths_[src]) || paths_[src].element != kElements || !position(op.second))
            {
                return false;
            }
            paths_[dest] = {paths_[src].owner, scalar(op.second).offset};
            return true;
        case IrOpcode::ReferenceStructField:
        case IrOpcode::LoadReferenceFieldPath:
        case IrOpcode::LoadReference:
        case IrOpcode::StoreReference:
            return field(op, paths_[src]);
        case IrOpcode::AddI32Checked:
        case IrOpcode::SubtractI32Checked:
        case IrOpcode::MultiplyI32Checked:
        case IrOpcode::LessI32:
        case IrOpcode::RemainderI32Checked:
            return arithmetic(op);
        default:
            return false;
        }
    }

    bool field(const IrInstruction& op, Path path)
    {
        if (!live(path) || path.element >= size_)
        {
            return false;
        }
        if (op.opcode == IrOpcode::ReferenceStructField || op.opcode == IrOpcode::LoadReferenceFieldPath)
        {
            if (path.field != kFields || (op.opcode == IrOpcode::LoadReferenceFieldPath && op.argumentCount != 1))
            {
                return false;
            }
            path.field = op.opcode == IrOpcode::ReferenceStructField
                             ? op.fieldIndex
                             : program_.fieldPathStep(op.argumentOffset).fieldIndex;
        }
        if (path.field >= fields_)
        {
            return false;
        }
        auto& value = elements_[path.element][path.field];
        if (op.opcode == IrOpcode::ReferenceStructField)
        {
            paths_[op.result - first_] = path;
        }
        else if (op.opcode == IrOpcode::StoreReference)
        {
            if (owners_.count() != 1)
            {
                return false;
            }
            value = scalar(op.second);
            written_ = true;
        }
        else
        {
            scalar(op.result) = value;
        }
        return true;
    }

    bool arithmetic(const IrInstruction& op)
    {
        const auto left = scalar(op.first);
        const auto right = scalar(op.second);
        if (program_.registerType(op.first) == ValueType::U64)
        {
            // Generated foreach indices are u64. Keep only values exactly
            // representable in this bounded model, including the latch.
            if (left.coefficient != 0 || right.coefficient != 0)
            {
                return false;
            }
            if (op.opcode == IrOpcode::LessI32)
            {
                scalar(op.result) = {0, static_cast<std::uint32_t>(left.offset < right.offset)};
                return true;
            }
            if (op.opcode != IrOpcode::AddI32Checked ||
                left.offset > std::numeric_limits<std::uint32_t>::max() - right.offset)
            {
                return false;
            }
        }
        const auto value = AffineI32::binary(op.opcode, left, right);
        if (!value)
        {
            return false;
        }
        scalar(op.result) = *value;
        return true;
    }
};
}
