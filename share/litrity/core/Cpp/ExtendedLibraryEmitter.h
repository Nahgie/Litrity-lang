#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"

namespace litrity::cpp_detail
{
template <class Writer> class ExtendedLibraryEmitter
{
public:
    explicit ExtendedLibraryEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emit(const IrInstruction& instruction)
    {
        const auto& signature = *runtime::librarySignature(instruction.fieldIndex);
        const auto arguments = signature.arguments;
        const auto helper =
            arguments == runtime::LibraryArguments::Utf8Prefix            ? "utf8Prefix"
            : arguments == runtime::LibraryArguments::CharacterDescriptor ? "characterDescriptor"
            : arguments == runtime::LibraryArguments::TextFormat          ? "textFormat"
            : arguments == runtime::LibraryArguments::Scan                ? "scan"
            : arguments == runtime::LibraryArguments::StreamResult
                ? (signature.result == runtime::LibraryResult::Struct ? "streamResult" : "streamControl")
            : arguments == runtime::LibraryArguments::FileBuffer ? "fileBuffer"
            : arguments == runtime::LibraryArguments::Collation  ? "collation"
            : arguments == runtime::LibraryArguments::TimeZone   ? "timeZone"
                                                                 : "input";
        writer_.append("    {\n");
        if (instruction.result == kInvalidIrRegister)
        {
            writer_.append("        bool ignoredResult = false;\n");
        }
        writer_.append("        auto value = cpp_runtime::");
        writer_.append(helper);
        writer_.append("<static_cast<runtime::LibraryOperation>(");
        writer_.number(instruction.fieldIndex);
        writer_.append(")");
        if (arguments == runtime::LibraryArguments::Scan)
        {
            const auto operation = static_cast<runtime::LibraryOperation>(instruction.fieldIndex);
            auto scalar = ValueType::I32;
            if (operation == runtime::LibraryOperation::ScanTryInteger ||
                operation == runtime::LibraryOperation::ScanTryNumber)
            {
                const auto output = writer_.program_.callArgument(
                    instruction.argumentOffset + (operation == runtime::LibraryOperation::ScanTryInteger ? 3 : 2));
                scalar = writer_.program_.referenceType(writer_.program_.registerReferenceType(output)).target.type;
            }
            writer_.append(", ");
            writer_.type(scalar);
        }
        writer_.append(">(\n            state.memory, ");
        if (instruction.result == kInvalidIrRegister)
        {
            writer_.append("ignoredResult");
        }
        else
        {
            writer_.reg(instruction.result);
        }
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
