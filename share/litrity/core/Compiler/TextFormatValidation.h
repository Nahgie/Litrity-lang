#pragma once

#include "Compiler/ClosedTextValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> textFormatDescriptor(runtime::LibraryOperation operation)
{
    using runtime::LibraryOperation;
    const ClosedTextType text{.type = ValueType::String};
    const ClosedTextType style{.type = ValueType::Struct,
                               .structure = runtime::LibraryStructKind::TextNumberStyle,
                               .reference = true,
                               .readOnly = true};
    ClosedTextDescriptor descriptor{.result = text};
    switch (operation)
    {
    case LibraryOperation::TextNumberStyle:
        descriptor.result = {.type = ValueType::Struct, .structure = runtime::LibraryStructKind::TextNumberStyle};
        break;
    case LibraryOperation::TextFormatIntegerStyle:
        descriptor.count = 3;
        descriptor.arguments = {
            ClosedTextType{.category = ClosedTextCategory::Integer}, ClosedTextType{.type = ValueType::U32}, style};
        break;
    case LibraryOperation::TextFormatFixedStyle:
    case LibraryOperation::TextFormatScientificStyle:
    case LibraryOperation::TextFormatGeneralStyle:
        descriptor.count = 3;
        descriptor.arguments = {
            ClosedTextType{.category = ClosedTextCategory::Floating}, ClosedTextType{.type = ValueType::U32}, style};
        break;
    case LibraryOperation::TextFormatHexStyle:
        descriptor.count = 2;
        descriptor.arguments = {ClosedTextType{.category = ClosedTextCategory::Floating}, style};
        break;
    case LibraryOperation::TextFormatString:
        descriptor.count = 5;
        descriptor.arguments = {
            text,
            ClosedTextType{.type = ValueType::U64},
            ClosedTextType{.type = ValueType::U64},
            ClosedTextType{.type = ValueType::U32, .enumeration = runtime::LibraryEnumKind::TextAlignment},
            ClosedTextType{.type = ValueType::Char}};
        break;
    default:
        return std::nullopt;
    }
    return descriptor;
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool textFormatSignatureMatches(runtime::LibraryOperation operation,
                                              std::uint32_t count,
                                              const IrTypeMetadata& result,
                                              Argument argument,
                                              Reference reference,
                                              Array array,
                                              StructKind structKind,
                                              EnumKind enumKind)
{
    const auto descriptor = textFormatDescriptor(operation);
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
