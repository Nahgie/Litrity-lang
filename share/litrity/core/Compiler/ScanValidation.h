#pragma once

#include "Compiler/ClosedTextValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> scanDescriptor(runtime::LibraryOperation operation)
{
    using runtime::LibraryOperation;
    const ClosedTextType text{.type = ValueType::String};
    const ClosedTextType position{.type = ValueType::U64, .reference = true};
    ClosedTextDescriptor descriptor{.result = {.type = ValueType::Bool}, .arguments = {text, position}};
    switch (operation)
    {
    case LibraryOperation::ScanSkipSpace:
        descriptor.result = {.type = ValueType::Void};
        descriptor.count = 2;
        break;
    case LibraryOperation::ScanTryLiteral:
        descriptor.arguments[2] = text;
        descriptor.count = 3;
        break;
    case LibraryOperation::ScanTryInteger:
        descriptor.arguments[2] = {.type = ValueType::U32};
        descriptor.arguments[3] = {.reference = true, .category = ClosedTextCategory::Integer};
        descriptor.count = 4;
        break;
    case LibraryOperation::ScanTryNumber:
        descriptor.arguments[2] = {.reference = true, .category = ClosedTextCategory::Floating};
        descriptor.count = 3;
        break;
    case LibraryOperation::ScanTrySet:
        descriptor.arguments[2] = text;
        descriptor.arguments[3] = {.type = ValueType::Bool};
        descriptor.arguments[4] = {.type = ValueType::U64};
        descriptor.arguments[5] = {.type = ValueType::String, .reference = true};
        descriptor.count = 6;
        break;
    default:
        return std::nullopt;
    }
    return descriptor;
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool scanSignatureMatches(runtime::LibraryOperation operation,
                                        std::uint32_t count,
                                        const IrTypeMetadata& result,
                                        Argument argument,
                                        Reference reference,
                                        Array array,
                                        StructKind structKind,
                                        EnumKind enumKind)
{
    const auto descriptor = scanDescriptor(operation);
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
