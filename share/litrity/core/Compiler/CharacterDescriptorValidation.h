#pragma once

#include "Compiler/ClosedTextValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor>
extendedCharacterDescriptor(runtime::LibraryOperation operation)
{
    using runtime::LibraryOperation;
    using runtime::LibraryEnumKind;
    ClosedTextDescriptor descriptor{.result = {.type = ValueType::Bool}, .count = 2};
    switch (operation)
    {
    case LibraryOperation::UnicodeTryProperty:
    case LibraryOperation::UnicodeTryMapping:
        descriptor.arguments = {ClosedTextType{.type = ValueType::String},
                                ClosedTextType{.type = ValueType::U32,
                                               .reference = true,
                                               .enumeration = operation == LibraryOperation::UnicodeTryProperty
                                                                  ? LibraryEnumKind::UnicodeProperty
                                                                  : LibraryEnumKind::UnicodeMapping}};
        break;
    case LibraryOperation::UnicodeTest:
    case LibraryOperation::AsciiTest:
        descriptor.arguments = {
            ClosedTextType{.type = ValueType::Char},
            ClosedTextType{.type = ValueType::U32, .enumeration = LibraryEnumKind::UnicodeProperty}};
        break;
    case LibraryOperation::UnicodeMap:
    case LibraryOperation::AsciiMap:
        descriptor.arguments = {ClosedTextType{.type = ValueType::Char},
                                ClosedTextType{.type = ValueType::U32, .enumeration = LibraryEnumKind::UnicodeMapping}};
        descriptor.result.type = ValueType::Char;
        break;
    default:
        return std::nullopt;
    }
    return descriptor;
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool characterDescriptorSignatureMatches(runtime::LibraryOperation operation,
                                                       std::uint32_t count,
                                                       const IrTypeMetadata& result,
                                                       Argument argument,
                                                       Reference reference,
                                                       Array array,
                                                       StructKind structKind,
                                                       EnumKind enumKind)
{
    const auto descriptor = extendedCharacterDescriptor(operation);
    return descriptor && count == 2 &&
           closedTextTypeMatches(result, descriptor->result, reference, array, structKind, enumKind) &&
           closedTextTypeMatches(argument(0), descriptor->arguments[0], reference, array, structKind, enumKind) &&
           closedTextTypeMatches(argument(1), descriptor->arguments[1], reference, array, structKind, enumKind);
}
} // namespace litrity::detail
