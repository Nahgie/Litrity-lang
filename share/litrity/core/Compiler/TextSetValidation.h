#pragma once

#include "Compiler/ClosedTextValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> textSetDescriptor(runtime::LibraryOperation operation)
{
    using runtime::LibraryOperation;
    const ClosedTextType text{.type = ValueType::String};
    ClosedTextDescriptor descriptor{.result = {.type = ValueType::U64}, .arguments = {text, text}, .count = 2};
    switch (operation)
    {
    case LibraryOperation::TextSpanBytes:
    case LibraryOperation::TextSpanNotBytes:
    case LibraryOperation::TextSpanCodepoints:
    case LibraryOperation::TextSpanNotCodepoints:
        break;
    case LibraryOperation::TextFindAnyByte:
    case LibraryOperation::TextFindAnyCodepoint:
        descriptor.result = {.type = ValueType::Bool};
        descriptor.arguments[2] = {.type = ValueType::U64, .reference = true};
        descriptor.count = 3;
        break;
    case LibraryOperation::TextSplitAny:
        descriptor.result = {.type = ValueType::DynamicArray, .element = ValueType::String};
        break;
    default:
        return std::nullopt;
    }
    return descriptor;
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool textSetSignatureMatches(runtime::LibraryOperation operation,
                                           std::uint32_t count,
                                           const IrTypeMetadata& result,
                                           Argument argument,
                                           Reference reference,
                                           Array array,
                                           StructKind structKind,
                                           EnumKind enumKind)
{
    const auto descriptor = textSetDescriptor(operation);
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
