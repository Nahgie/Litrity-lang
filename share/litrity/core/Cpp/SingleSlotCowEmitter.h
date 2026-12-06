#pragma once

#include "Cpp/BoundedCowArrayPlan.h"

namespace litrity::cpp_detail
{

// Borrow the original until a private copy dies in this straight-line block.
// Reads before the write and at all other indices use the original. Capture
// the written index and value at the store, before any scalar can be changed.
template <typename Writer> class SingleSlotCowEmitter
{
public:
    explicit SingleSlotCowEmitter(Writer& writer)
        : w_(writer)
    {
    }

    void emit(IrInstructionId first)
    {
        const auto& move = w_.program_.instruction(first);
        if (move.opcode != IrOpcode::Move || move.first == move.result ||
            w_.boundedCowArrays_.capacity(move.first) == 0)
        {
            return;
        }
        const auto end = findEnd(move);
        if (end == kInvalidIrInstructionId)
        {
            return;
        }
        const auto instruction = w_.instruction_;
        const auto range = w_.range_;
        w_.append("    if constexpr (!Metered)\n    {\n        if (state.memory.permitsBoundedLocalReserve() && ");
        w_.reg(move.result);
        w_.append(".size() == 0)\n        {\n            const auto cowOriginal = ");
        w_.reg(move.first);
        w_.append(".guardedReadElements(state.memory);\n            if (!cowOriginal.empty())\n            {\n");
        bool written = false;
        for (auto id = move.next; id != end; id = w_.program_.instruction(id).next)
        {
            const auto& op = w_.program_.instruction(id);
            w_.instruction_ = id;
            w_.range_ = op.range;
            if (op.opcode != IrOpcode::LoadArrayElement && op.opcode != IrOpcode::StoreArrayElement)
            {
                const auto start = w_.output_.size();
                w_.emitInstruction(op);
                w_.indentOutput(start, true, 3);
                continue;
            }
            w_.append("                {\n                    const auto position = cpp_runtime::arraySize(");
            w_.reg(op.second);
            w_.append(");\n                    if (!position || *position >= cowOriginal.size())\n"
                      "                    {\n                        return ");
            w_.failure("DiagnosticCode::BoundsViolation", "                            ");
            w_.append(";\n                    }\n");
            if (op.opcode == IrOpcode::StoreArrayElement)
            {
                w_.append(
                    "                }\n                [[maybe_unused]] const auto cowPosition = static_cast<std::size_t>(");
                w_.reg(op.second);
                w_.append(");\n                [[maybe_unused]] const auto cowValue = ");
                w_.reg(op.result);
                w_.append(";\n");
                written = true;
            }
            else
            {
                w_.append("                    ");
                w_.reg(op.result);
                w_.append(" = ");
                if (op.first == move.result && written)
                {
                    w_.append("*position == cowPosition ? cowValue : ");
                }
                w_.append("cowOriginal.data()[*position].value;\n                }\n");
            }
        }
        w_.append("                goto ");
        w_.blockLabel(w_.program_.instruction(w_.program_.instruction(end).next).target);
        w_.append(";\n            }\n        }\n    }\n");
        w_.instruction_ = instruction;
        w_.range_ = range;
    }

private:
    IrInstructionId findEnd(const IrInstruction& move) const
    {
        bool written = false;
        std::uint32_t length = 0;
        for (auto id = move.next; id != kInvalidIrInstructionId && ++length <= 64;
             id = w_.program_.instruction(id).next)
        {
            const auto& op = w_.program_.instruction(id);
            switch (op.opcode)
            {
            case IrOpcode::EndValueLifetime:
                if (op.first == move.result && written && op.next != kInvalidIrInstructionId)
                {
                    const auto& jump = w_.program_.instruction(op.next);
                    if (jump.opcode == IrOpcode::Jump && jump.next == kInvalidIrInstructionId)
                    {
                        return id;
                    }
                }
                return kInvalidIrInstructionId;
            case IrOpcode::LoadArrayElement:
                if (op.first != move.first && op.first != move.result)
                {
                    return kInvalidIrInstructionId;
                }
                break;
            case IrOpcode::StoreArrayElement:
                if (written || op.first != move.result)
                {
                    return kInvalidIrInstructionId;
                }
                written = true;
                break;
            case IrOpcode::Move:
                if (w_.program_.registerType(op.result) == ValueType::DynamicArray)
                {
                    return kInvalidIrInstructionId;
                }
                break;
            case IrOpcode::LoadI32:
            case IrOpcode::AddI32Checked:
            case IrOpcode::SubtractI32Checked:
            case IrOpcode::MultiplyI32Checked:
            case IrOpcode::RemainderI32Checked:
                break;
            default:
                return kInvalidIrInstructionId;
            }
        }
        return kInvalidIrInstructionId;
    }

    Writer& w_;
};
}
