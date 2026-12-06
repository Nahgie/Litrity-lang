#include "Compiler/SemanticAnalyzer.h"
#include "Runtime/LibraryOperation.h"

#include <array>
#include <utility>

namespace litrity
{
SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerIntegerConversionCall(const Expr& call, const Expr& member)
{
    const auto target = [&]
    {
        const auto& owner = ast_.expr(member.first);
        if (owner.kind != ExprKind::Type)
        {
            return ValueType::Invalid;
        }
        switch (owner.operation)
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
        default:
            return ValueType::Invalid;
        }
    }();
    if (target == ValueType::Invalid || member.text != "tryFromExact")
    {
        error(DiagnosticCode::UnknownMethod, member.range, "unknown exact integer conversion");
        return {};
    }
    if (call.argumentCount != 2)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "exact integer conversion requires two arguments");
        return {};
    }
    std::array<TypedValue, 2> values;
    const auto release = [&]
    {
        for (auto& value : values)
        {
            releaseBorrow(value);
        }
    };
    auto argumentId = call.firstArgument;
    for (std::uint32_t index = 0; index < 2; ++index)
    {
        const auto& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for exact integer conversion");
            release();
            return {};
        }
        auto value = lowerExpr(argument.expression);
        bool valid = false;
        if (index == 0)
        {
            dereferenceInPlace(value, argument.range);
            valid = (isIntegerType(value.type) || isFloatingType(value.type)) && value.enumType == kInvalidIrEnumId;
            if (valid)
            {
                captureValue(value, argument.range);
                releaseBorrow(value);
                value.temporaryBorrow = false;
            }
        }
        else if (value.type == ValueType::Reference && value.referenceType < program_.referenceTypeCount())
        {
            const auto& reference = program_.referenceType(value.referenceType);
            valid =
                !reference.readOnly && reference.target.type == target && reference.target.enumType == kInvalidIrEnumId;
        }
        if (!valid)
        {
            if (value.type != ValueType::Invalid)
            {
                error(DiagnosticCode::TypeMismatch,
                      argument.range,
                      index == 0
                          ? "exact integer conversion requires an integer or floating input"
                          : "exact integer conversion requires a mutable output reference of the named integer type");
            }
            releaseBorrow(value);
            release();
            return {};
        }
        values[index] = std::move(value);
        argumentId = argument.next;
    }
    const std::array registers{values[0].reg, values[1].reg};
    const auto result = program_.addRegister(ValueType::Bool);
    program_.append(currentBlock_,
                    {.opcode = IrOpcode::LibraryCall,
                     .range = call.range,
                     .result = result,
                     .fieldIndex = static_cast<std::uint32_t>(runtime::LibraryOperation::IntegerTryFromExact),
                     .argumentOffset = program_.appendCallArguments(registers),
                     .argumentCount = 2});
    release();
    TypedValue resultValue{};
    resultValue.reg = result;
    resultValue.type = ValueType::Bool;
    return resultValue;
}
} // namespace litrity
