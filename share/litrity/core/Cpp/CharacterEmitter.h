#pragma once

#include "Compiler/TypedIR.h"

namespace litrity::cpp_detail
{
template <class Writer> class CharacterEmitter
{
public:
    explicit CharacterEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emit(const IrInstruction& instruction)
    {
        writer_.append("    ");
        writer_.reg(instruction.result);
        writer_.append(" = runtime::character<static_cast<runtime::LibraryOperation>(");
        writer_.number(instruction.fieldIndex);
        writer_.append(")>(");
        writer_.reg(writer_.program_.callArgument(instruction.argumentOffset));
        writer_.append(");\n");
    }

private:
    Writer& writer_;
};
}
