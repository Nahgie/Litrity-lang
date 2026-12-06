#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"

#include <array>
#include <optional>

namespace litrity::detail
{
enum class ClosedTextCategory : std::uint8_t
{
    Exact,
    Integer,
    Floating,
};

struct ClosedTextType
{
    ValueType type = ValueType::Invalid;
    runtime::LibraryStructKind structure = runtime::LibraryStructKind::None;
    ValueType element = ValueType::Invalid;
    runtime::LibraryStructKind elementStructure = runtime::LibraryStructKind::None;
    bool reference = false;
    bool readOnly = false;
    runtime::LibraryEnumKind enumeration = runtime::LibraryEnumKind::None;
    ClosedTextCategory category = ClosedTextCategory::Exact;
};

struct ClosedTextDescriptor
{
    ClosedTextType result;
    std::array<ClosedTextType, 6> arguments{};
    std::uint32_t count = 0;
    bool receiver = false;
};

[[nodiscard]] inline std::optional<ClosedTextDescriptor> closedTextDescriptor(runtime::LibraryOperation operation)
{
    using runtime::LibraryOperation;
    using runtime::LibraryStructKind;
    const ClosedTextType text{.type = ValueType::String};
    const ClosedTextType boolean{.type = ValueType::Bool};
    const ClosedTextType index{.type = ValueType::U64};
    const ClosedTextType pattern{.type = ValueType::Struct, .structure = LibraryStructKind::RegexPattern};
    const ClosedTextType json{.type = ValueType::Struct, .structure = LibraryStructKind::JsonValue};
    const auto ref = [](ClosedTextType type, bool readOnly = false)
    {
        type.reference = true;
        type.readOnly = readOnly;
        return type;
    };
    const auto array = [&](ClosedTextType element, bool readOnly)
    {
        return ClosedTextType{.type = ValueType::DynamicArray,
                              .element = element.type,
                              .elementStructure = element.structure,
                              .reference = true,
                              .readOnly = readOnly};
    };
    ClosedTextDescriptor descriptor{.result = boolean};
    switch (operation)
    {
    case LibraryOperation::RegexEmpty:
        descriptor.result = pattern;
        break;
    case LibraryOperation::RegexTryCompile:
        descriptor.arguments = {text, ref(pattern)};
        descriptor.count = 2;
        break;
    case LibraryOperation::RegexMatches:
        descriptor.arguments = {pattern, text};
        descriptor.count = 2;
        descriptor.receiver = true;
        break;
    case LibraryOperation::RegexTryFind:
        descriptor.arguments = {pattern, text, index, ref(index), ref(index)};
        descriptor.count = 5;
        descriptor.receiver = true;
        break;
    case LibraryOperation::RegexReplaceAll:
        descriptor.arguments = {pattern, text, text};
        descriptor.count = 3;
        descriptor.result = text;
        descriptor.receiver = true;
        break;
    case LibraryOperation::JsonNull:
        descriptor.result = json;
        break;
    case LibraryOperation::JsonTryParse:
        descriptor.arguments = {text, ref(json)};
        descriptor.count = 2;
        break;
    case LibraryOperation::JsonFromBool:
    case LibraryOperation::JsonFromString:
    case LibraryOperation::JsonFromI64:
    case LibraryOperation::JsonFromU64:
        descriptor.arguments[0].type = operation == LibraryOperation::JsonFromBool     ? ValueType::Bool
                                       : operation == LibraryOperation::JsonFromString ? ValueType::String
                                       : operation == LibraryOperation::JsonFromI64    ? ValueType::I64
                                                                                       : ValueType::U64;
        descriptor.count = 1;
        descriptor.result = json;
        break;
    case LibraryOperation::JsonTryFromF32:
    case LibraryOperation::JsonTryFromF64:
        descriptor.arguments = {
            ClosedTextType{.type = operation == LibraryOperation::JsonTryFromF32 ? ValueType::F32 : ValueType::F64},
            ref(json)};
        descriptor.count = 2;
        break;
    case LibraryOperation::JsonArray:
        descriptor.arguments = {array(json, true)};
        descriptor.count = 1;
        descriptor.result = json;
        break;
    case LibraryOperation::JsonObject:
        descriptor.arguments = {array(text, true), array(json, true)};
        descriptor.count = 2;
        descriptor.result = json;
        break;
    case LibraryOperation::JsonKind:
        descriptor.arguments = {json};
        descriptor.count = 1;
        descriptor.receiver = true;
        descriptor.result = {.type = ValueType::U32, .enumeration = runtime::LibraryEnumKind::JsonKind};
        break;
    case LibraryOperation::JsonTryGetMember:
        descriptor.arguments = {json, text, ref(json)};
        descriptor.count = 3;
        descriptor.receiver = true;
        break;
    case LibraryOperation::JsonTryGetKey:
        descriptor.arguments = {json, index, ref(text)};
        descriptor.count = 3;
        descriptor.receiver = true;
        break;
    case LibraryOperation::JsonTryGetIndex:
        descriptor.arguments = {json, index, ref(json)};
        descriptor.count = 3;
        descriptor.receiver = true;
        break;
    case LibraryOperation::JsonTryGetBool:
    case LibraryOperation::JsonTryGetString:
    case LibraryOperation::JsonTryGetI64:
    case LibraryOperation::JsonTryGetU64:
    case LibraryOperation::JsonTryGetF32:
    case LibraryOperation::JsonTryGetF64:
    case LibraryOperation::JsonTryGetNumberText:
    case LibraryOperation::JsonTryGetLength:
    {
        const auto type =
            operation == LibraryOperation::JsonTryGetBool ? ValueType::Bool
            : (operation == LibraryOperation::JsonTryGetString || operation == LibraryOperation::JsonTryGetNumberText)
                ? ValueType::String
            : operation == LibraryOperation::JsonTryGetI64 ? ValueType::I64
            : operation == LibraryOperation::JsonTryGetF32 ? ValueType::F32
            : operation == LibraryOperation::JsonTryGetF64 ? ValueType::F64
                                                           : ValueType::U64;
        descriptor.arguments = {json, ref(ClosedTextType{.type = type})};
        descriptor.count = 2;
        descriptor.receiver = true;
        break;
    }
    case LibraryOperation::JsonToText:
        descriptor.arguments = {json};
        descriptor.count = 1;
        descriptor.result = text;
        descriptor.receiver = true;
        break;
    case LibraryOperation::CsvTryParse:
        descriptor.arguments = {
            text, array(ClosedTextType{.type = ValueType::Struct, .structure = LibraryStructKind::CsvRow}, false)};
        descriptor.count = 2;
        break;
    case LibraryOperation::CsvToText:
        descriptor.arguments = {
            array(ClosedTextType{.type = ValueType::Struct, .structure = LibraryStructKind::CsvRow}, true)};
        descriptor.count = 1;
        descriptor.result = text;
        break;
    default:
        return std::nullopt;
    }
    return descriptor;
}

template <class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool closedTextTypeMatches(const IrTypeMetadata& actual,
                                         ClosedTextType expected,
                                         Reference reference,
                                         Array array,
                                         StructKind structKind,
                                         EnumKind enumKind)
{
    if (!expected.reference && expected.type == ValueType::Void)
    {
        return actual == IrTypeMetadata{} || actual == IrTypeMetadata{.type = ValueType::Void};
    }
    const IrTypeMetadata* type = &actual;
    if (expected.reference)
    {
        if (type->type != ValueType::Reference || type->enumType != kInvalidIrEnumId ||
            type->structType != kInvalidIrStructId || type->arrayType != kInvalidIrArrayId ||
            type->containerType != kInvalidIrContainerId)
        {
            return false;
        }
        const auto* metadata = reference(type->referenceType);
        if (!metadata || metadata->readOnly != expected.readOnly)
        {
            return false;
        }
        type = &metadata->target;
    }
    const bool scalarMatches = expected.category == ClosedTextCategory::Integer    ? isIntegerType(type->type)
                               : expected.category == ClosedTextCategory::Floating ? isFloatingType(type->type)
                                                                                   : type->type == expected.type;
    if (!scalarMatches || type->referenceType != kInvalidIrReferenceId || type->containerType != kInvalidIrContainerId)
    {
        return false;
    }
    if (expected.enumeration != runtime::LibraryEnumKind::None)
    {
        if (type->enumType == kInvalidIrEnumId || enumKind(type->enumType) != expected.enumeration)
        {
            return false;
        }
    }
    else if (type->enumType != kInvalidIrEnumId)
    {
        return false;
    }
    if (expected.structure != runtime::LibraryStructKind::None)
    {
        if (type->structType == kInvalidIrStructId || structKind(type->structType) != expected.structure)
        {
            return false;
        }
    }
    else if (type->structType != kInvalidIrStructId)
    {
        return false;
    }
    if (expected.element != ValueType::Invalid)
    {
        const auto* metadata = array(type->arrayType);
        if (!metadata || !metadata->dynamic)
        {
            return false;
        }
        const auto& element = metadata->element;
        return element.type == expected.element && element.enumType == kInvalidIrEnumId &&
               element.referenceType == kInvalidIrReferenceId && element.arrayType == kInvalidIrArrayId &&
               element.containerType == kInvalidIrContainerId &&
               (expected.elementStructure == runtime::LibraryStructKind::None
                    ? element.structType == kInvalidIrStructId
                    : element.structType != kInvalidIrStructId &&
                          structKind(element.structType) == expected.elementStructure);
    }
    return type->arrayType == kInvalidIrArrayId;
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool closedTextSignatureMatches(runtime::LibraryOperation operation,
                                              std::uint32_t count,
                                              const IrTypeMetadata& result,
                                              Argument argument,
                                              Reference reference,
                                              Array array,
                                              StructKind structKind,
                                              EnumKind enumKind)
{
    const auto descriptor = closedTextDescriptor(operation);
    if (!descriptor || descriptor->count != count ||
        !closedTextTypeMatches(result, descriptor->result, reference, array, structKind, enumKind))
    {
        return false;
    }
    for (std::uint32_t index = 0; index < count; ++index)
    {
        if (!closedTextTypeMatches(
                argument(index), descriptor->arguments[index], reference, array, structKind, enumKind))
        {
            return false;
        }
    }
    return true;
}
}
