#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/UnicodeCore.h"

namespace litrity::cpp_detail
{
template <class Writer> class SystemLibraryEmitter
{
public:
    explicit SystemLibraryEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emit(const IrInstruction& instruction)
    {
        const auto operation = static_cast<runtime::LibraryOperation>(instruction.fieldIndex);
        const auto argument = [&](std::uint32_t index)
        {
            return writer_.program_.callArgument(instruction.argumentOffset + index);
        };
        writer_.append("    {\n        auto value = cpp_runtime::");
        switch (operation)
        {
        case runtime::LibraryOperation::IntegerTryParse:
        case runtime::LibraryOperation::FloatTryParse:
        {
            const bool integer = operation == runtime::LibraryOperation::IntegerTryParse;
            const auto output = argument(integer ? 2U : 1U);
            const auto type =
                writer_.program_.referenceType(writer_.program_.registerReferenceType(output)).target.type;
            writer_.append(integer ? "systemParseInteger<" : "systemParseFloat<");
            writer_.type(type);
            writer_.append(">(state.memory, ");
            break;
        }
        case runtime::LibraryOperation::IoReadLine:
            writer_.append("systemReadLine(state.memory, ");
            break;
        case runtime::LibraryOperation::IoReadToken:
            writer_.append("systemReadToken(state.memory, ");
            break;
        case runtime::LibraryOperation::IoReadByte:
            writer_.append("systemReadScalar<std::uint8_t>(state.memory, ");
            break;
        case runtime::LibraryOperation::IoReadChar:
            writer_.append("systemReadScalar<std::uint32_t>(state.memory, ");
            break;
        case runtime::LibraryOperation::IoReadChunk:
            writer_.append("systemReadChunk(state.memory, ");
            break;
        case runtime::LibraryOperation::IoWriteByte:
            writer_.append("systemWriteByte(");
            break;
        case runtime::LibraryOperation::IoWriteChunk:
            writer_.append("systemWriteChunk(");
            break;
        case runtime::LibraryOperation::IoTryWriteChunkBuffered:
            writer_.append("systemWriteChunk<false>(");
            break;
        case runtime::LibraryOperation::IoWrite:
        case runtime::LibraryOperation::IoWriteLine:
        case runtime::LibraryOperation::IoWriteError:
            writer_.append("systemWrite(");
            break;
        case runtime::LibraryOperation::IoPrint:
        case runtime::LibraryOperation::IoPrintln:
            writer_.append("systemPrint<Metered>(state,");
            break;
        case runtime::LibraryOperation::FileReadText:
            writer_.append("systemReadText(state.memory, ");
            break;
        case runtime::LibraryOperation::EnvironmentGet:
            writer_.append("systemGetEnvironment(state.memory, ");
            break;
        case runtime::LibraryOperation::FileWriteText:
            writer_.append("systemWriteText(");
            break;
        case runtime::LibraryOperation::PathJoin:
            writer_.append("systemJoinPath(state.memory, ");
            break;
        case runtime::LibraryOperation::FileReadBytes:
            writer_.append("systemReadBytes(state.memory, ");
            break;
        case runtime::LibraryOperation::FileWriteBytes:
            writer_.append("systemWriteBytes(");
            break;
        case runtime::LibraryOperation::DirectoryList:
            writer_.append("systemListDirectory(state.memory, ");
            break;
        default:
            writer_.unsupported("unsupported system library operation");
            return;
        }
        writer_.append("\n            ");
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (index != 0)
            {
                writer_.append(",\n            ");
            }
            writer_.reg(argument(index));
        }
        switch (operation)
        {
        case runtime::LibraryOperation::IoWrite:
            writer_.append(", false, false");
            break;
        case runtime::LibraryOperation::IoWriteLine:
            writer_.append(", true, false");
            break;
        case runtime::LibraryOperation::IoWriteError:
            writer_.append(", false, true");
            break;
        case runtime::LibraryOperation::IoPrint:
        case runtime::LibraryOperation::IoPrintln:
            writer_.append(operation == runtime::LibraryOperation::IoPrintln ? ", true" : ", false");
            appendLiteralFormat(argument(0));
            writer_.append(")");
            writer_.finishValue(instruction.result);
            return;
        default:
            break;
        }
        writer_.append(",\n            [&state](std::uint64_t amount)\n            {\n"
                       "                cpp_runtime::libraryCheckpoint<Metered>(state, amount);\n            })");
        writer_.finishValue(instruction.result);
    }

private:
    void appendLiteralFormat(IrRegister text)
    {
        auto literal = writer_.printLiterals_.literal(text);
        if (literal == kInvalidIrStringId && writer_.instruction_ != 0 &&
            writer_.instruction_ != kInvalidIrInstructionId)
        {
            const auto& load = writer_.program_.instruction(writer_.instruction_ - 1);
            if (load.next == writer_.instruction_ && load.opcode == IrOpcode::LoadString && load.result == text)
            {
                literal = load.stringConstant;
            }
        }
        if (literal == kInvalidIrStringId)
        {
            return;
        }
        constexpr std::size_t maximum = 64;
        const auto bytes = writer_.program_.stringConstant(literal);
        if (bytes.size() > maximum || unicode::asciiPrefixLength(bytes) == bytes.size() ||
            bytes.find_first_of("{}") != std::string_view::npos)
        {
            return;
        }
        // An explicit length preserves embedded NUL.
        writer_.append(",\n            std::format_string<>{");
        writer_.stringViewLiteral(bytes);
        writer_.append("}");
    }

    Writer& writer_;
};
}
