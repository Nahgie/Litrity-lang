#pragma once

#include "Cpp/IntegerStringAppendPlan.h"
#include "Cpp/ScalarReferenceLoopEmitter.h"

namespace litrity::cpp_detail
{

template <typename Writer> class IntegerStringAppendEmitter
{
public:
    explicit IntegerStringAppendEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    [[nodiscard]] IrInstructionId emit()
    {
        const auto* region = writer_.integerStringAppends_.region(writer_.instruction_);
        if (region == nullptr)
        {
            return kInvalidIrInstructionId;
        }
        const auto& program = writer_.program_;
        const auto& convert = program.instruction(region->instructions[0]);
        if (region->literal != kInvalidIrRegister)
        {
            const auto& literal = program.instruction(region->instructions[1]);
            const auto& join = program.instruction(region->instructions[2]);
            invalidate(region->instructions[1]);
            invalidate(region->instructions[2]);
            writer_.range_ = join.range;
            writer_.append("    {\n        auto value = cpp_runtime::joinPrintFields(state.memory, ");
            writer_.reg(join.result);
            writer_.append(",\n            ");
            writer_.reg(convert.first);
            writer_.append(", cpp_runtime::PrintLiteral{");
            writer_.escapedStringLiteral(program.stringConstant(literal.stringConstant));
            writer_.append("})");
            writer_.finishStatus();
            return region->instructions[2];
        }
        const auto& push = program.instruction(region->instructions[1]);
        writer_.append("    if constexpr (!Metered)\n    {\n");
        writer_.append("        // Construct a dead integer-string temporary in the final array element.\n");
        writer_.append("        if (");
        writer_.reg(push.first);
        writer_.append(".tryAppendInteger(state.memory, ");
        writer_.reg(convert.first);
        writer_.append("))\n        {\n");
        const auto begin = writer_.output_.size();
        invalidate(region->instructions[1]);
        invalidate(region->instructions[2]);
        writer_.indentOutput(begin, true, 2);
        writer_.append("            goto integerStringAppendEnd");
        writer_.number(region->instructions[0]);
        writer_.append(";\n        }\n    }\n");
        // The caller already emitted the conversion's invalidations. A declined
        // guard changes no state, so each original failure retains its location.
        writer_.instruction_ = region->instructions[0];
        writer_.emitInstruction(convert);
        invalidate(region->instructions[1]);
        writer_.emitInstruction(push);
        invalidate(region->instructions[2]);
        writer_.emitInstruction(program.instruction(region->instructions[2]));
        // A successful gate proves exclusive validity across a total operation
        // with no callback or domain effect. The scratch remains empty, so its
        // End cannot release storage or change that validity. Preserve both
        // instructions' cache invalidations above, but skip this empty teardown.
        writer_.append("integerStringAppendEnd");
        writer_.number(region->instructions[0]);
        writer_.append(":;\n");
        return region->instructions[2];
    }

private:
    void invalidate(IrInstructionId id)
    {
        writer_.instruction_ = id;
        const auto& instruction = writer_.program_.instruction(id);
        ScalarReferenceLoopEmitter<Writer>(writer_).invalidate(instruction);
        if (writer_.readOnlyCalls_.enabled() &&
            !writer_.readOnlyCalls_.preservesInstruction(writer_.program_, instruction, id))
        {
            writer_.append("    readonlyExclusiveValid = false;\n");
        }
    }

    Writer& writer_;
};

}
