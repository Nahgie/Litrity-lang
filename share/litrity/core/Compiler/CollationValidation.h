#pragma once

#include "Compiler/ClosedTextValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> collationDescriptor(runtime::LibraryOperation operation)
{
    const ClosedTextType strength{.type = ValueType::U32, .enumeration = runtime::LibraryEnumKind::CollationStrength};
    const ClosedTextType text{.type = ValueType::String};
    if (operation == runtime::LibraryOperation::TextTryFormatNumberLocale ||
        operation == runtime::LibraryOperation::TextTryFormatMoneyLocale)
    {
        const bool numeric = operation == runtime::LibraryOperation::TextTryFormatNumberLocale;
        return ClosedTextDescriptor{.result = {.type = ValueType::Bool},
                                    .arguments = {ClosedTextType{.type = numeric ? ValueType::F64 : ValueType::I64},
                                                  ClosedTextType{.type = numeric ? ValueType::U32 : ValueType::Bool},
                                                  text,
                                                  ClosedTextType{.type = ValueType::String, .reference = true}},
                                    .count = 4};
    }
    if (operation == runtime::LibraryOperation::CollationTryCompareLocale)
    {
        return ClosedTextDescriptor{.result = {.type = ValueType::Bool},
                                    .arguments = {text, text, text, {.type = ValueType::I32, .reference = true}},
                                    .count = 4};
    }
    if (operation == runtime::LibraryOperation::CollationCompare)
    {
        return ClosedTextDescriptor{
            .result = {.type = ValueType::I32}, .arguments = {text, text, strength}, .count = 3};
    }
    if (operation == runtime::LibraryOperation::CollationKey)
    {
        return ClosedTextDescriptor{.result = {.type = ValueType::DynamicArray, .element = ValueType::U8},
                                    .arguments = {text, strength},
                                    .count = 2};
    }
    return std::nullopt;
}
}
