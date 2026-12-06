#pragma once

#include "Compiler/TypedIR.h"

namespace litrity::cpp_detail
{
template <typename Writer> class TryMathEmitter
{
public:
    explicit TryMathEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emit(const IrInstruction& instruction)
    {
        writer_.append("    {\n        auto value = cpp_runtime::tryMath<static_cast<runtime::LibraryOperation>(");
        writer_.number(instruction.fieldIndex);
        writer_.append("U)>(\n            ");
        writer_.append(writer_.hasManaged_ ? "state.memory" : "nullptr");
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            writer_.append(",\n            ");
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
        }
        if (instruction.fieldIndex == static_cast<std::uint32_t>(runtime::LibraryOperation::MathTryPow))
        {
            writer_.append(",\n            cpp_runtime::mathEvaluationContext<Metered>(state)");
        }
        writer_.append(")");
        writer_.finishValue(instruction.result);
    }

private:
    Writer& writer_;
};
} // namespace litrity::cpp_detail
