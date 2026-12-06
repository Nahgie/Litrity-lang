#pragma once

#include "Compiler/ClosedTextValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> textUtilityDescriptor(runtime::LibraryOperation operation)
{
    using runtime::LibraryOperation;
    const ClosedTextType text{.type = ValueType::String};
    ClosedTextDescriptor descriptor{.result = text};
    switch (operation)
    {
    case LibraryOperation::TextRepeat:
        descriptor.arguments = {text, ClosedTextType{.type = ValueType::U64}};
        descriptor.count = 2;
        break;
    case LibraryOperation::TextRepeatSeparated:
        descriptor.arguments = {text, ClosedTextType{.type = ValueType::U64}, text};
        descriptor.count = 3;
        break;
    case LibraryOperation::TextJoin:
        descriptor.arguments = {
            ClosedTextType{
                .type = ValueType::DynamicArray, .element = ValueType::String, .reference = true, .readOnly = true},
            text};
        descriptor.count = 2;
        break;
    case LibraryOperation::TextReverseCodepoints:
        descriptor.arguments = {text};
        descriptor.count = 1;
        break;
    case LibraryOperation::TextEncodeUtf8:
        descriptor.arguments = {text};
        descriptor.count = 1;
        descriptor.result = {.type = ValueType::DynamicArray, .element = ValueType::U8};
        break;
    case LibraryOperation::TextTryDecodeUtf8:
        descriptor.arguments = {
            ClosedTextType{
                .type = ValueType::DynamicArray, .element = ValueType::U8, .reference = true, .readOnly = true},
            ClosedTextType{.type = ValueType::String, .reference = true}};
        descriptor.count = 2;
        descriptor.result = {.type = ValueType::Bool};
        break;
    case LibraryOperation::TextTryByteOffset:
    case LibraryOperation::TextTryCodepointOffset:
        descriptor.arguments = {
            text, ClosedTextType{.type = ValueType::U64}, ClosedTextType{.type = ValueType::U64, .reference = true}};
        descriptor.count = 3;
        descriptor.result = {.type = ValueType::Bool};
        break;
    default:
        return std::nullopt;
    }
    return descriptor;
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool textUtilitySignatureMatches(runtime::LibraryOperation operation,
                                               std::uint32_t count,
                                               const IrTypeMetadata& result,
                                               Argument argument,
                                               Reference reference,
                                               Array array,
                                               StructKind structKind,
                                               EnumKind enumKind)
{
    const auto descriptor = textUtilityDescriptor(operation);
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
} // namespace litrity::detail
