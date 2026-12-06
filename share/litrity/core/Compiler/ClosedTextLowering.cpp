#include "Compiler/ClosedTextValidation.h"
#include "Compiler/FileStreamValidation.h"
#include "Compiler/TextUtilityValidation.h"
#include "Compiler/TextSetValidation.h"
#include "Compiler/TimeUtilityValidation.h"
#include "Compiler/BinaryValidation.h"
#include "Compiler/CharacterValidation.h"
#include "Compiler/ExtendedLibraryValidation.h"
#include "Compiler/SemanticAnalyzer.h"

#include <array>
#include <span>
#include <utility>

namespace litrity
{
SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerClosedTextCall(const Expr& call, const Expr& member, TypedValue receiver)
{
    std::string_view scope = ast_.expr(member.first).text;
    const bool hasReceiver = receiver.type != ValueType::Invalid;
    if (hasReceiver)
    {
        scope = receiver.structType == libraryStruct(runtime::LibraryStructKind::RegexPattern) ? "regex.Pattern"
                                                                                               : "json.Value";
    }
    else if (scope == "Pattern")
    {
        scope = "regex.Pattern";
    }
    const auto operation = [&]
    {
        const auto matched = runtime::findLibraryOperation(
            scope, member.text, call.argumentCount + static_cast<std::uint32_t>(hasReceiver));
        return matched != runtime::LibraryOperation::Count ? matched
                                                           : runtime::findLibraryOperation(scope, member.text);
    }();
    return lowerClosedTextCall(call, member, std::move(receiver), operation);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerClosedTextCall(const Expr& call,
                                                                   const Expr& member,
                                                                   TypedValue&& receiver,
                                                                   runtime::LibraryOperation operation)
{
    const bool hasReceiver = receiver.type != ValueType::Invalid;
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    const auto scope = signature ? signature->scope : std::string_view{};
    const auto descriptor = signature && runtime::extendedLibraryArguments(signature->arguments)
                                ? detail::extendedLibraryDescriptor(operation)
                            : scope == "file" ? detail::fileStreamDescriptor(operation)
                            : scope == "time" ? detail::timeUtilityDescriptor(operation)
                            : scope == "text" && signature && signature->arguments == runtime::LibraryArguments::TextSet
                                ? detail::textSetDescriptor(operation)
                            : scope == "text"                        ? detail::textUtilityDescriptor(operation)
                            : scope == "binary"                      ? detail::binaryDescriptor(operation)
                            : scope == "ascii" || scope == "unicode" ? detail::characterDescriptor(operation)
                                                                     : detail::closedTextDescriptor(operation);
    if (!descriptor || descriptor->receiver != hasReceiver)
    {
        error(DiagnosticCode::UnknownMethod, member.range, "unknown closed library function");
        releaseBorrow(receiver);
        return {};
    }
    if (call.argumentCount + static_cast<std::uint32_t>(hasReceiver) != descriptor->count)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "library function has an incorrect argument count");
        releaseBorrow(receiver);
        return {};
    }
    std::array<TypedValue, 6> values;
    std::array<IrRegister, 6> registers{};
    const auto release = [&]
    {
        for (auto& value : values)
        {
            releaseBorrow(value);
        }
    };
    const auto metadata = [](const TypedValue& value)
    {
        return IrTypeMetadata{.type = value.type,
                              .enumType = value.enumType,
                              .structType = value.structType,
                              .arrayType = value.arrayType,
                              .containerType = value.containerType,
                              .referenceType = value.referenceType};
    };
    const auto matches = [&](const TypedValue& value, detail::ClosedTextType expected)
    {
        return detail::closedTextTypeMatches(
            metadata(value),
            expected,
            [&](IrReferenceId id) -> const IrReferenceType*
            {
                return id < program_.referenceTypeCount() ? &program_.referenceType(id) : nullptr;
            },
            [&](IrArrayId id) -> const IrArrayType*
            {
                return id < program_.arrayTypeCount() ? &program_.arrayType(id) : nullptr;
            },
            [&](IrStructId id)
            {
                return id < program_.structTypeCount() ? program_.structType(id).libraryKind
                                                       : runtime::LibraryStructKind::None;
            },
            [&](IrEnumId id)
            {
                return id < program_.enumTypeCount() ? program_.enumType(id).libraryKind
                                                     : runtime::LibraryEnumKind::None;
            });
    };
    if (hasReceiver)
    {
        if (!matches(receiver, descriptor->arguments[0]))
        {
            error(DiagnosticCode::TypeMismatch, member.range, "closed library receiver has an incompatible type");
            releaseBorrow(receiver);
            return {};
        }
        captureValue(receiver, member.range);
        releaseBorrow(receiver);
        receiver.temporaryBorrow = false;
        registers[0] = receiver.reg;
        values[0] = std::move(receiver);
    }
    auto argumentId = call.firstArgument;
    for (std::uint32_t index = hasReceiver ? 1U : 0U; index < descriptor->count; ++index)
    {
        const auto& argument = ast_.argument(argumentId);
        const auto expected = descriptor->arguments[index];
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for library functions");
            release();
            return {};
        }
        auto value = lowerExpr(argument.expression, expected.reference ? ValueType::Invalid : expected.type);
        if (!expected.reference)
        {
            dereferenceInPlace(value, argument.range);
            if (expected.enumeration == runtime::LibraryEnumKind::None &&
                expected.category == detail::ClosedTextCategory::Exact)
            {
                convertImplicitInPlace(value, expected.type, argument.range);
            }
        }
        if (!matches(value, expected))
        {
            if (value.type != ValueType::Invalid)
            {
                error(DiagnosticCode::TypeMismatch,
                      argument.range,
                      "library argument has an incompatible type or reference mutability");
            }
            releaseBorrow(value);
            release();
            return {};
        }
        if (!expected.reference)
        {
            captureValue(value, argument.range);
            releaseBorrow(value);
            value.temporaryBorrow = false;
        }
        registers[index] = value.reg;
        values[index] = std::move(value);
        argumentId = argument.next;
    }
    if (operation == runtime::LibraryOperation::FileStreamRead && values[1].constantUnsigned == 0)
    {
        error(DiagnosticCode::CompileTimeInvalidLibraryArgument, call.range, "file read count must be positive");
        release();
        return {};
    }
    const auto radixIndex = operation == runtime::LibraryOperation::TextFormatIntegerStyle ? 1U : 2U;
    if ((operation == runtime::LibraryOperation::TextFormatIntegerStyle ||
         operation == runtime::LibraryOperation::ScanTryInteger) &&
        values[radixIndex].constantUnsigned &&
        (*values[radixIndex].constantUnsigned < 2 || *values[radixIndex].constantUnsigned > 36))
    {
        error(DiagnosticCode::CompileTimeInvalidLibraryArgument, call.range, "integer radix must be between 2 and 36");
        release();
        return {};
    }
    if (operation == runtime::LibraryOperation::ScanTrySet && values[4].constantUnsigned == 0)
    {
        error(DiagnosticCode::CompileTimeInvalidLibraryArgument,
              call.range,
              "scan maximum scalar count must be positive");
        release();
        return {};
    }
    const auto resultType = descriptor->result.type;
    const auto structure = descriptor->result.structure == runtime::LibraryStructKind::None
                               ? kInvalidIrStructId
                               : libraryStruct(descriptor->result.structure);
    const auto enumeration = descriptor->result.enumeration != runtime::LibraryEnumKind::None
                                 ? libraryEnum(descriptor->result.enumeration)
                                 : kInvalidIrEnumId;
    IrArrayId array = kInvalidIrArrayId;
    if (resultType == ValueType::DynamicArray)
    {
        const IrTypeMetadata element{.type = descriptor->result.element};
        for (const auto& candidate : arrays_)
        {
            if (candidate.dynamic && candidate.element == element)
            {
                array = candidate.irArray;
                break;
            }
        }
        if (array == kInvalidIrArrayId)
        {
            array = program_.addArrayType(element, 0, true);
            arrays_.push_back({.irArray = array, .type = ValueType::DynamicArray, .element = element, .dynamic = true});
        }
    }
    const auto result =
        resultType == ValueType::Void
            ? kInvalidIrRegister
            : program_.addRegister(
                  resultType, structure, array, kInvalidIrContainerId, kInvalidIrReferenceId, enumeration);
    program_.append(currentBlock_,
                    {.opcode = IrOpcode::LibraryCall,
                     .range = call.range,
                     .result = result,
                     .fieldIndex = static_cast<std::uint32_t>(operation),
                     .argumentOffset = program_.appendCallArguments(std::span(registers).first(descriptor->count)),
                     .argumentCount = descriptor->count});
    release();
    return TypedValue{
        .reg = result, .type = resultType, .enumType = enumeration, .structType = structure, .arrayType = array};
}
}
