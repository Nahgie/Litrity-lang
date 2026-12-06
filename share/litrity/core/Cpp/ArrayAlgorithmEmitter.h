#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"

namespace litrity::cpp_detail
{
template <typename Writer> class ArrayAlgorithmEmitter
{
public:
    explicit ArrayAlgorithmEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emit(const IrInstruction& instruction)
    {
        const auto& signature = *runtime::librarySignature(instruction.fieldIndex);
        writer_.append(
            "    {\n        auto value = cpp_runtime::arrayAlgorithm<\n            static_cast<runtime::LibraryOperation>(");
        writer_.number(instruction.fieldIndex);
        writer_.append(writer_.program_.integerOverflowMode() == IntegerOverflowMode::Wrapping
                           ? "U), true>(\n            state.memory,\n            "
                           : "U), false>(\n            state.memory,\n            ");
        writer_.reg(writer_.program_.callArgument(instruction.argumentOffset));
        writer_.append(",\n            [&state](std::uint64_t amount)\n            {\n"
                       "                cpp_runtime::libraryCheckpoint<Metered>(state, amount);\n            }");
        for (std::uint32_t index = 1; index < instruction.argumentCount; ++index)
        {
            writer_.append(",\n            ");
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
        }
        writer_.append(")");
        if (signature.result == runtime::LibraryResult::Void)
        {
            writer_.finishStatus();
        }
        else
        {
            writer_.finishValue(instruction.result);
        }
    }

private:
    Writer& writer_;
};
}
