#include "Compiler/SemanticAnalyzer.h"
#include "Runtime/LibraryOperation.h"

#include <array>
#include <span>
#include <string>
#include <utility>

namespace litrity
{
namespace
{
[[nodiscard]] ValueType parsingTarget(TokenKind kind) noexcept
{
    switch (kind)
    {
    case TokenKind::KwI8:
        return ValueType::I8;
    case TokenKind::KwI16:
        return ValueType::I16;
    case TokenKind::KwI32:
        return ValueType::I32;
    case TokenKind::KwI64:
        return ValueType::I64;
    case TokenKind::KwU8:
        return ValueType::U8;
    case TokenKind::KwU16:
        return ValueType::U16;
    case TokenKind::KwU32:
        return ValueType::U32;
    case TokenKind::KwU64:
        return ValueType::U64;
    case TokenKind::KwF32:
        return ValueType::F32;
    case TokenKind::KwF64:
        return ValueType::F64;
    default:
        return ValueType::Invalid;
    }
}
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerSystemLibraryCall(const Expr& call, const Expr& member)
{
    const auto& owner = ast_.expr(member.first);
    ValueType outputType = ValueType::Invalid;
    runtime::LibraryOperation operation = runtime::LibraryOperation::Count;
    if (owner.kind == ExprKind::Type)
    {
        outputType = parsingTarget(owner.operation);
        if (member.text != "tryParse" || outputType == ValueType::Invalid)
        {
            error(DiagnosticCode::UnknownMethod, member.range, "unknown numeric type library function");
            return {};
        }
        operation = isFloatingType(outputType) ? runtime::LibraryOperation::FloatTryParse
                                               : runtime::LibraryOperation::IntegerTryParse;
    }
    else
    {
        operation = runtime::findLibraryOperation(owner.text, member.text);
    }

    std::array<ValueType, 3> expected{ValueType::String, ValueType::String, ValueType::String};
    std::uint32_t count = 0;
    std::uint32_t outputIndex = 3;
    bool readOnly = false;
    ValueType elementType = ValueType::Invalid;
    switch (operation)
    {
    case runtime::LibraryOperation::IoPrint:
    case runtime::LibraryOperation::IoPrintln:
    {
        auto text = lowerPrintText(call, operation == runtime::LibraryOperation::IoPrintln);
        if (text.type != ValueType::String)
        {
            return {};
        }
        const auto result = program_.addRegister(ValueType::Bool);
        program_.append(currentBlock_,
                        {.opcode = IrOpcode::LibraryCall,
                         .range = call.range,
                         .result = result,
                         .fieldIndex = static_cast<std::uint32_t>(operation),
                         .argumentOffset = program_.appendCallArguments({text.reg}),
                         .argumentCount = 1});
        releaseBorrow(text);
        return TypedValue{.reg = result, .type = ValueType::Bool};
    }
    case runtime::LibraryOperation::IntegerTryParse:
        count = 3;
        expected[1] = ValueType::U32;
        outputIndex = 2;
        break;
    case runtime::LibraryOperation::FloatTryParse:
        count = 2;
        outputIndex = 1;
        break;
    case runtime::LibraryOperation::IoReadLine:
    case runtime::LibraryOperation::IoReadToken:
        count = 1;
        outputIndex = 0;
        outputType = ValueType::String;
        break;
    case runtime::LibraryOperation::IoReadByte:
    case runtime::LibraryOperation::IoReadChar:
        count = 1;
        outputIndex = 0;
        outputType = operation == runtime::LibraryOperation::IoReadByte ? ValueType::U8 : ValueType::Char;
        break;
    case runtime::LibraryOperation::IoReadChunk:
        count = 2;
        expected[0] = ValueType::U64;
        outputIndex = 1;
        outputType = ValueType::DynamicArray;
        elementType = ValueType::U8;
        break;
    case runtime::LibraryOperation::IoWriteByte:
        count = 1;
        expected[0] = ValueType::U8;
        break;
    case runtime::LibraryOperation::IoWriteChunk:
    case runtime::LibraryOperation::IoTryWriteChunkBuffered:
        count = 1;
        outputIndex = 0;
        outputType = ValueType::DynamicArray;
        elementType = ValueType::U8;
        readOnly = true;
        break;
    case runtime::LibraryOperation::IoWrite:
    case runtime::LibraryOperation::IoWriteLine:
    case runtime::LibraryOperation::IoWriteError:
        count = 1;
        break;
    case runtime::LibraryOperation::FileReadText:
    case runtime::LibraryOperation::EnvironmentGet:
        count = 2;
        outputIndex = 1;
        outputType = ValueType::String;
        break;
    case runtime::LibraryOperation::FileWriteText:
        count = 2;
        break;
    case runtime::LibraryOperation::FileReadBytes:
    case runtime::LibraryOperation::FileWriteBytes:
    case runtime::LibraryOperation::DirectoryList:
        count = 2;
        outputIndex = 1;
        outputType = ValueType::DynamicArray;
        elementType = operation == runtime::LibraryOperation::DirectoryList ? ValueType::String : ValueType::U8;
        readOnly = operation == runtime::LibraryOperation::FileWriteBytes;
        break;
    case runtime::LibraryOperation::PathJoin:
        count = 3;
        outputIndex = 2;
        outputType = ValueType::String;
        break;
    default:
        error(DiagnosticCode::UnknownMethod,
              member.range,
              "unknown system library function '" + std::string(member.text) + "'");
        return {};
    }
    if (call.argumentCount != count)
    {
        error(DiagnosticCode::ArgumentCountMismatch,
              call.range,
              "system library function has an incorrect argument count");
        return {};
    }

    std::array<TypedValue, 3> values;
    std::array<IrRegister, 3> registers{};
    auto argumentId = call.firstArgument;
    for (std::uint32_t index = 0; index < count; ++index)
    {
        const auto& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for system library functions");
            return {};
        }
        auto value = lowerExpr(argument.expression, index == outputIndex ? ValueType::Invalid : expected[index]);
        if (index == outputIndex)
        {
            if (value.type != ValueType::Reference || value.referenceType >= program_.referenceTypeCount())
            {
                if (value.type != ValueType::Invalid)
                {
                    error(DiagnosticCode::TypeMismatch,
                          argument.range,
                          readOnly ? "library input requires an explicit const ref"
                                   : "library output requires an explicit mutable ref");
                }
                releaseBorrow(value);
                return {};
            }
            const auto& reference = program_.referenceType(value.referenceType);
            if (reference.readOnly != readOnly || reference.target.type != outputType ||
                reference.target.enumType != kInvalidIrEnumId)
            {
                error(DiagnosticCode::TypeMismatch,
                      argument.range,
                      std::string(readOnly ? "library input requires const ref "
                                           : "library output requires mutable ref ") +
                          std::string(valueTypeName(outputType)));
                releaseBorrow(value);
                return {};
            }
            if (elementType != ValueType::Invalid)
            {
                if (reference.target.arrayType >= program_.arrayTypeCount())
                {
                    error(DiagnosticCode::TypeMismatch, argument.range, "library array reference has an invalid type");
                    releaseBorrow(value);
                    return {};
                }
                const auto& array = program_.arrayType(reference.target.arrayType);
                if (!array.dynamic || array.element.type != elementType || array.element.enumType != kInvalidIrEnumId)
                {
                    error(DiagnosticCode::TypeMismatch,
                          argument.range,
                          "library function requires a dynamic array of " + std::string(valueTypeName(elementType)));
                    releaseBorrow(value);
                    return {};
                }
            }
        }
        else
        {
            dereferenceInPlace(value, argument.range);
            convertImplicitInPlace(value, expected[index], argument.range);
            if (value.type == ValueType::Invalid)
            {
                releaseBorrow(value);
                return {};
            }
            if (operation == runtime::LibraryOperation::IntegerTryParse && index == 1 && value.constantUnsigned &&
                (*value.constantUnsigned < 2 || *value.constantUnsigned > 36))
            {
                error(DiagnosticCode::CompileTimeInvalidLibraryArgument,
                      argument.range,
                      "integer radix must be 2 through 36");
                releaseBorrow(value);
                return {};
            }
            // Freeze each input before evaluating a later argument or obtaining
            // an output borrow that may designate that same original variable.
            captureValue(value, argument.range);
            releaseBorrow(value);
            value.temporaryBorrow = false;
        }
        registers[index] = value.reg;
        values[index] = std::move(value);
        argumentId = argument.next;
    }
    const auto result = program_.addRegister(ValueType::Bool);
    program_.append(currentBlock_,
                    {.opcode = IrOpcode::LibraryCall,
                     .range = call.range,
                     .result = result,
                     .fieldIndex = static_cast<std::uint32_t>(operation),
                     .argumentOffset = program_.appendCallArguments(std::span(registers).first(count)),
                     .argumentCount = count});
    if (outputIndex < count)
    {
        releaseBorrow(values[outputIndex]);
    }
    return TypedValue{.reg = result, .type = ValueType::Bool};
}
}
