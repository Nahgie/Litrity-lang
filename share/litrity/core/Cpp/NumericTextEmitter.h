#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"

namespace litrity::cpp_detail
{
template <class Writer> class NumericTextEmitter
{
public:
    explicit NumericTextEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emit(const IrInstruction& instruction)
    {
        using runtime::LibraryOperation;
        const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
        auto scalar = ValueType::I32;
        if (operation == LibraryOperation::IntegerTryParsePrefix ||
            operation == LibraryOperation::IntegerTryParseNumberPrefix ||
            operation == LibraryOperation::FloatTryParsePrefix ||
            operation == LibraryOperation::FloatTryParseNumberPrefix || operation == LibraryOperation::FloatTryParseHex)
        {
            const auto output = writer_.program_.callArgument(
                instruction.argumentOffset + (operation == LibraryOperation::IntegerTryParsePrefix ? 2 : 1));
            scalar = writer_.program_.referenceType(writer_.program_.registerReferenceType(output)).target.type;
        }
        writer_.append("    {\n        auto value = cpp_runtime::numericText<static_cast<runtime::LibraryOperation>(");
        writer_.number(instruction.fieldIndex);
        writer_.append("), ");
        writer_.type(scalar);
        writer_.append(">(\n            state.memory, ");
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
} // namespace litrity::cpp_detail
