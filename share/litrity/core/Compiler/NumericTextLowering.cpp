#include "Compiler/SemanticAnalyzer.h"
#include "Compiler/PrintFieldSpec.h"
#include "Runtime/LibraryOperation.h"

#include <array>
#include <limits>
#include <span>
#include <utility>

namespace litrity
{
namespace
{
[[nodiscard]] ValueType numericTextTarget(TokenKind kind) noexcept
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

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerNumericTextCall(const Expr& call, const Expr& member)
{
    using runtime::LibraryOperation;
    const auto& owner = ast_.expr(member.first);
    const auto target = owner.kind == ExprKind::Type ? numericTextTarget(owner.operation) : ValueType::Invalid;
    auto operation = LibraryOperation::Count;
    if (target != ValueType::Invalid)
    {
        if (member.text == "tryParseHex" && isFloatingType(target))
        {
            operation = LibraryOperation::FloatTryParseHex;
        }
        else if (member.text == "tryParseNumberPrefix")
        {
            operation = isFloatingType(target) ? LibraryOperation::FloatTryParseNumberPrefix
                                               : LibraryOperation::IntegerTryParseNumberPrefix;
        }
        else if (member.text == "tryParsePrefix")
        {
            operation = isFloatingType(target) ? LibraryOperation::FloatTryParsePrefix
                                               : LibraryOperation::IntegerTryParsePrefix;
        }
    }
    else if (owner.kind != ExprKind::Type)
    {
        operation = runtime::findLibraryOperation(owner.text, member.text);
    }
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature || signature->arguments != runtime::LibraryArguments::NumericText)
    {
        error(DiagnosticCode::UnknownMethod, member.range, "unknown numeric text function");
        return {};
    }
    if (call.argumentCount != signature->argumentCount)
    {
        error(
            DiagnosticCode::ArgumentCountMismatch, call.range, "numeric text function has an incorrect argument count");
        return {};
    }
    const bool parsing = target != ValueType::Invalid;
    const bool integer =
        operation == LibraryOperation::TextFormatInteger || operation == LibraryOperation::IntegerTryParsePrefix;
    const std::uint32_t outputIndex = integer ? 2 : 1;
    std::array<TypedValue, 4> values;
    std::array<IrRegister, 4> registers{};
    const auto release = [&]
    {
        for (auto& value : values)
        {
            releaseBorrow(value);
        }
    };
    auto argumentId = call.firstArgument;
    for (std::uint32_t index = 0; index < call.argumentCount; ++index)
    {
        const auto& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for numeric text functions");
            release();
            return {};
        }
        const bool reference = parsing && index >= outputIndex;
        const auto expected = reference    ? (index == outputIndex ? target : ValueType::U64)
                              : index == 0 ? (parsing ? ValueType::String : ValueType::Invalid)
                                           : ValueType::U32;
        auto value = lowerExpr(argument.expression, reference ? ValueType::Invalid : expected);
        if (reference)
        {
            bool valid = value.type == ValueType::Reference && value.referenceType < program_.referenceTypeCount();
            if (valid)
            {
                const auto& metadata = program_.referenceType(value.referenceType);
                valid = !metadata.readOnly && metadata.target.type == expected &&
                        metadata.target.enumType == kInvalidIrEnumId;
            }
            if (!valid)
            {
                if (value.type != ValueType::Invalid)
                {
                    error(DiagnosticCode::TypeMismatch,
                          argument.range,
                          "numeric text output requires an explicit mutable reference with the exact target type");
                }
                releaseBorrow(value);
                release();
                return {};
            }
        }
        else
        {
            dereferenceInPlace(value, argument.range);
            if (expected != ValueType::Invalid)
            {
                convertImplicitInPlace(value, expected, argument.range);
            }
            const bool valid =
                value.enumType == kInvalidIrEnumId && (expected != ValueType::Invalid ? value.type == expected
                                                       : integer                      ? isIntegerType(value.type)
                                                                                      : isFloatingType(value.type));
            if (!valid)
            {
                if (value.type != ValueType::Invalid)
                {
                    error(DiagnosticCode::TypeMismatch, argument.range, "numeric text input has an incompatible type");
                }
                releaseBorrow(value);
                release();
                return {};
            }
            captureValue(value, argument.range);
            releaseBorrow(value);
            value.temporaryBorrow = false;
        }
        values[index] = std::move(value);
        registers[index] = values[index].reg;
        argumentId = argument.next;
    }
    if (integer && values[1].constantUnsigned && (*values[1].constantUnsigned < 2 || *values[1].constantUnsigned > 36))
    {
        error(DiagnosticCode::CompileTimeInvalidLibraryArgument, call.range, "integer radix must be between 2 and 36");
        release();
        return {};
    }
    const auto resultType = parsing ? ValueType::Bool : ValueType::String;
    const auto result = program_.addRegister(resultType);
    program_.append(currentBlock_,
                    {.opcode = IrOpcode::LibraryCall,
                     .range = call.range,
                     .result = result,
                     .fieldIndex = static_cast<std::uint32_t>(operation),
                     .argumentOffset = program_.appendCallArguments(std::span(registers).first(call.argumentCount)),
                     .argumentCount = call.argumentCount});
    release();
    return TypedValue{.reg = result, .type = resultType};
}

// The literal field is resolved once. The VM and generated C++ then execute the
// same typed text operations that an explicit text.format* call would use.
SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerPrintField(TypedValue value, std::string_view specification, SourceRange range)
{
    using runtime::LibraryOperation;
    using runtime::stdlib::TextAlignment;
    if (specification.empty() || value.type == ValueType::Invalid)
    {
        return lowerStringConversion(std::move(value), range, false);
    }
    const auto spec = parsePrintFieldSpec(specification);
    if (!spec)
    {
        error(DiagnosticCode::MalformedFormatTemplate, range, "invalid print field format");
        return {};
    }
    const auto call = [&](LibraryOperation operation, std::span<const IrRegister> arguments)
    {
        const auto result = program_.addRegister(ValueType::String);
        program_.append(currentBlock_,
                        {.opcode = IrOpcode::LibraryCall,
                         .range = range,
                         .result = result,
                         .fieldIndex = static_cast<std::uint32_t>(operation),
                         .argumentOffset = program_.appendCallArguments(arguments),
                         .argumentCount = static_cast<std::uint32_t>(arguments.size())});
        return TypedValue{.reg = result, .type = ValueType::String};
    };
    const auto incompatible = [&]() -> TypedValue
    {
        error(DiagnosticCode::TypeMismatch, range, "print field format is incompatible with its value");
        return {};
    };
    const bool integer = value.enumType == kInvalidIrEnumId && isIntegerType(value.type);
    const bool floating = isFloatingType(value.type);
    const auto alignment = spec->alignment.value_or(integer || floating ? TextAlignment::Right : TextAlignment::Left);
    const auto emitAlignment = [&]
    {
        return emitUnsignedInteger(std::to_underlying(alignment),
                                   ValueType::U32,
                                   range,
                                   libraryEnum(runtime::LibraryEnumKind::TextAlignment))
            .reg;
    };
    const bool numericStyle = spec->signSpecified || spec->alternate || spec->zeroPad;
    // With only a width, keep the ordinary shortest scalar spelling (including floats).
    if ((!integer && !floating) || (!numericStyle && !spec->precision && spec->presentation == 0))
    {
        if (numericStyle || (spec->presentation != 0 && spec->presentation != 's') ||
            (spec->precision && value.type != ValueType::String))
        {
            return incompatible();
        }
        const bool needsLayout = spec->precision.has_value() || spec->width != 0;
        value = lowerStringConversion(std::move(value), range, needsLayout);
        if (value.type == ValueType::Invalid || !needsLayout)
        {
            return value;
        }
        const std::uint64_t limit = spec->precision ? *spec->precision : std::numeric_limits<std::uint64_t>::max();
        const std::array arguments{value.reg,
                                   emitUnsignedInteger(limit, ValueType::U64, range).reg,
                                   emitUnsignedInteger(spec->width, ValueType::U64, range).reg,
                                   emitAlignment(),
                                   emitChar(spec->fill, range).reg};
        return call(LibraryOperation::TextFormatString, arguments);
    }
    LibraryOperation plain;
    LibraryOperation styled;
    std::uint32_t parameter;
    if (integer)
    {
        if (spec->precision)
        {
            return incompatible();
        }
        switch (spec->presentation)
        {
        case 0:
        case 'd':
            if (spec->alternate)
            {
                return incompatible();
            }
            parameter = 10;
            break;
        case 'b':
            parameter = 2;
            break;
        case 'o':
            parameter = 8;
            break;
        case 'x':
            parameter = 16;
            break;
        default:
            return incompatible();
        }
        plain = LibraryOperation::TextFormatInteger;
        styled = LibraryOperation::TextFormatIntegerStyle;
    }
    else
    {
        parameter = spec->precision.value_or(6);
        switch (spec->presentation)
        {
        case 0:
        case 'g':
            plain = LibraryOperation::TextFormatGeneral;
            styled = LibraryOperation::TextFormatGeneralStyle;
            break;
        case 'f':
            plain = LibraryOperation::TextFormatFixed;
            styled = LibraryOperation::TextFormatFixedStyle;
            break;
        case 'e':
            plain = LibraryOperation::TextFormatScientific;
            styled = LibraryOperation::TextFormatScientificStyle;
            break;
        default:
            return incompatible();
        }
    }
    const std::array arguments{value.reg, emitUnsignedInteger(parameter, ValueType::U32, range).reg};
    if (integer && spec->zeroPad && !spec->signSpecified && !spec->alternate && !spec->alignment)
    {
        const auto width = emitUnsignedInteger(spec->width, ValueType::U64, range);
        return call(styled, std::array{arguments[0], arguments[1], width.reg});
    }
    if (spec->width == 0 && !numericStyle)
    {
        return call(plain, arguments);
    }
    const auto sign = emitUnsignedInteger(
        std::to_underlying(spec->sign), ValueType::U32, range, libraryEnum(runtime::LibraryEnumKind::TextSign));
    const std::array fields{emitUnsignedInteger(spec->width, ValueType::U64, range).reg,
                            emitAlignment(),
                            emitChar(spec->fill, range).reg,
                            sign.reg,
                            emitBool(spec->alternate, range).reg,
                            emitBool(spec->zeroPad && !spec->alignment, range).reg};
    const auto type = libraryStruct(runtime::LibraryStructKind::TextNumberStyle);
    const auto style = program_.addRegister(ValueType::Struct, type);
    program_.append(currentBlock_,
                    {.opcode = IrOpcode::MakeStruct,
                     .range = range,
                     .result = style,
                     .structType = type,
                     .argumentOffset = program_.appendCallArguments(fields),
                     .argumentCount = static_cast<std::uint32_t>(fields.size())});
    const auto reference = program_.addReferenceType({.type = ValueType::Struct, .structType = type}, true);
    const auto reg = program_.addRegister(
        ValueType::Reference, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, reference);
    program_.append(
        currentBlock_,
        {.opcode = IrOpcode::MakeReference, .range = range, .result = reg, .first = style, .referenceType = reference});
    return call(styled, std::array{arguments[0], arguments[1], reg});
}
} // namespace litrity
