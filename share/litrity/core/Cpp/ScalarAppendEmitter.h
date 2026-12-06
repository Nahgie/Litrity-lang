#pragma once

#include "Cpp/ScalarAppendPlan.h"
#include "Cpp/ScalarReferenceLoopEmitter.h"

namespace litrity::cpp_detail
{

template <typename Writer> class ScalarAppendEmitter
{
public:
    explicit ScalarAppendEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    [[nodiscard]] IrInstructionId emit()
    {
        const auto* region = writer_.scalarAppends_.region(writer_.instruction_);
        if (region == nullptr)
        {
            return kInvalidIrInstructionId;
        }
        const auto& program = writer_.program_;
        const auto& make = program.instruction(region->instructions[0]);
        // The caller already applied MakeStruct's default-deny invalidation.
        // Keep the same holders and logical frame admission on both branches.
        writer_.append("    if constexpr (!Metered)\n    {\n");
        writer_.append(
            "        // Guarded scalar append: complete local constructor, original fallback and guarded Ends.\n");
        for (std::uint32_t index = 0; index < make.argumentCount; ++index)
        {
            writer_.append("        const auto appendField");
            writer_.number(index);
            writer_.append(" = ");
            writer_.reg(program.callArgument(make.argumentOffset + index));
            writer_.append(";\n");
        }
        writer_.append(writer_.exclusiveInlineBody_ ? "        if ((Exclusive || state.memory.exclusivelyValid()) && "
                                                    : "        if (state.memory.exclusivelyValid() && ");
        writer_.reg(region->array);
        writer_.append(".ownsStorage(state.memory) &&\n            ");
        writer_.reg(region->array);
        writer_.append(".referenceCount() == 1 && ");
        writer_.reg(region->array);
        writer_.append(".size() < ");
        writer_.reg(region->array);
        writer_.append(".capacity())\n        {\n");
        exclusiveScalarEnd(region->instructions[2]);
        const auto begin = writer_.output_.size();
        writer_.range_ = program.instruction(region->instructions[3]).range;
        writer_.append("    const auto appendSlot = ");
        writer_.reg(region->array);
        writer_.append(".appendConstruct();\n    if (!appendSlot)\n    {\n        return ");
        writer_.failure("appendSlot.error()");
        writer_.append(";\n    }\n");
        // size < capacity proves size < maximumSize through InlineArray's
        // allocation invariant. The real T and each field still begin their
        // lifetimes normally. Publishing size first is safe only for the
        // statically total, nonallocating plain-integer fill admitted above.
        writer_.range_ = make.range;
        writer_.append("    {\n        const auto value = (*appendSlot)->initializeScalars(\n");
        for (std::uint32_t index = 0; index < make.argumentCount; ++index)
        {
            writer_.append("            appendField");
            writer_.number(index);
            writer_.append(index + 1 == make.argumentCount ? ")" : ",\n");
        }
        writer_.finishStatus();
        writer_.indentOutput(begin, true, 2);
        exclusiveScalarEnd(region->instructions[4]);
        writer_.append("            goto scalarAppendDone");
        writer_.number(region->instructions[0]);
        writer_.append(";\n        }\n    }\n");
        for (std::size_t index = 0; index < region->instructions.size(); ++index)
        {
            original(region->instructions[index], index != 0);
        }
        writer_.append("scalarAppendDone");
        writer_.number(region->instructions[0]);
        writer_.append(":;\n");
        return region->instructions.back();
    }

private:
    void exclusiveScalarEnd(IrInstructionId id)
    {
        const auto& instruction = writer_.program_.instruction(id);
        writer_.instruction_ = id;
        writer_.range_ = instruction.range;
        const auto first = writer_.output_.size();
        ScalarReferenceLoopEmitter<Writer>(writer_).invalidate(instruction);
        // This branch has exclusive validity. Its only operations are checked
        // spare-slot construction and total primitive lifetime starts/stores:
        // no allocation, callback, alias escape, domain effect or managed
        // cleanup can invalidate that fact. Retain the original lifetime and
        // cache/epoch effects; only its redundant memory observation is absent.
        writer_.append("    // Exclusive scalar append End: original lifetime and cache effects.\n");
        writer_.emitEndLifetimeState(instruction.first);
        writer_.indentOutput(first, true, 2);
    }

    void original(IrInstructionId id, bool invalidate)
    {
        writer_.instruction_ = id;
        if (invalidate)
        {
            ScalarReferenceLoopEmitter<Writer>(writer_).invalidate(writer_.program_.instruction(id));
        }
        writer_.emitInstruction(writer_.program_.instruction(id));
    }

    Writer& writer_;
};

}
