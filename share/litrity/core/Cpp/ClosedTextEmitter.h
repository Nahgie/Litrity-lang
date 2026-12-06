#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"

namespace litrity::cpp_detail
{
template <class Writer> class ClosedTextEmitter
{
public:
    explicit ClosedTextEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emit(const IrInstruction& instruction)
    {
        writer_.append("    {\n        auto value = cpp_runtime::closedText<static_cast<runtime::LibraryOperation>(");
        writer_.number(instruction.fieldIndex);
        writer_.append(")>(\n            state.memory, ");
        writer_.reg(instruction.result);
        writer_.append(",\n            [&state](std::uint64_t amount)\n            {\n"
                       "                cpp_runtime::libraryCheckpoint<Metered>(state, amount);\n            }");
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            writer_.append(",\n            ");
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
        }
        writer_.append(")");
        writer_.finishStatus();
    }

private:
    Writer& writer_;
};
}
