#pragma once

#include "Compiler/TypedIR.h"

namespace litrity::cpp_detail
{
template <class Writer> class IntegerConversionEmitter
{
public:
    explicit IntegerConversionEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emit(const IrInstruction& instruction)
    {
        const auto input = writer_.program_.callArgument(instruction.argumentOffset);
        const auto output = writer_.program_.callArgument(instruction.argumentOffset + 1);
        if (writer_.projectedReference(output))
        {
            writer_.append("    {\n        auto value = cpp_runtime::writeScalarOnSuccess(state.memory,\n            ");
            writer_.reg(output);
            writer_.append(", [&](auto& output) noexcept -> std::expected<bool, DiagnosticCode>\n"
                           "            {\n                return cpp_runtime::integerTryFromExact(");
            writer_.reg(input);
            writer_.append(", output);\n            })");
            writer_.finishValue(instruction.result);
        }
        else
        {
            writer_.append("    ");
            writer_.reg(instruction.result);
            writer_.append(" = cpp_runtime::integerTryFromExact(");
            writer_.reg(input);
            writer_.append(", *");
            writer_.reg(output);
            writer_.append(");\n");
        }
    }

private:
    Writer& writer_;
};
} // namespace litrity::cpp_detail
