#pragma once

#include "Compiler/ClosedTextValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> utf8PrefixDescriptor(runtime::LibraryOperation operation)
{
    if (operation != runtime::LibraryOperation::TextDecodeUtf8Prefix)
    {
        return std::nullopt;
    }
    return ClosedTextDescriptor{.result = {.type = ValueType::U32, .enumeration = runtime::LibraryEnumKind::Utf8Status},
                                .arguments = {ClosedTextType{.type = ValueType::DynamicArray,
                                                             .element = ValueType::U8,
                                                             .reference = true,
                                                             .readOnly = true},
                                              ClosedTextType{.type = ValueType::U64},
                                              ClosedTextType{.type = ValueType::Bool},
                                              ClosedTextType{.type = ValueType::String, .reference = true},
                                              ClosedTextType{.type = ValueType::U64, .reference = true}},
                                .count = 5};
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool utf8PrefixSignatureMatches(runtime::LibraryOperation operation,
                                              std::uint32_t count,
                                              const IrTypeMetadata& result,
                                              Argument argument,
                                              Reference reference,
                                              Array array,
                                              StructKind structKind,
                                              EnumKind enumKind)
{
    const auto descriptor = utf8PrefixDescriptor(operation);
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
