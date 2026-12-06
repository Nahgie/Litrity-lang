#pragma once

#include "Compiler/ClosedTextValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> timeUtilityDescriptor(runtime::LibraryOperation operation)
{
    using runtime::LibraryOperation;
    const ClosedTextType date{.type = ValueType::Struct,
                              .structure = runtime::LibraryStructKind::DateTime,
                              .reference = true,
                              .readOnly = true};
    ClosedTextDescriptor descriptor{.result = {.type = ValueType::Bool}};
    switch (operation)
    {
    case LibraryOperation::TimeTryRuntimeClockNanoseconds:
        descriptor.count = 1;
        descriptor.arguments = {ClosedTextType{.type = ValueType::U64, .reference = true}};
        break;
    case LibraryOperation::TimeTryFormatLocalized:
        descriptor.count = 4;
        descriptor.arguments = {date,
                                ClosedTextType{.type = ValueType::String},
                                ClosedTextType{.type = ValueType::String},
                                ClosedTextType{.type = ValueType::String, .reference = true}};
        break;
    case LibraryOperation::TimeTryFormat:
        descriptor.count = 4;
        descriptor.arguments = {date,
                                ClosedTextType{.type = ValueType::String},
                                ClosedTextType{.type = ValueType::I32},
                                ClosedTextType{.type = ValueType::String, .reference = true}};
        break;
    case LibraryOperation::TimeTryWeekday:
    case LibraryOperation::TimeTryDayOfYear:
        descriptor.count = 2;
        descriptor.arguments = {date, ClosedTextType{.type = ValueType::U32, .reference = true}};
        break;
    default:
        return std::nullopt;
    }
    return descriptor;
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool timeUtilitySignatureMatches(runtime::LibraryOperation operation,
                                               std::uint32_t count,
                                               const IrTypeMetadata& result,
                                               Argument argument,
                                               Reference reference,
                                               Array array,
                                               StructKind structKind,
                                               EnumKind enumKind)
{
    const auto descriptor = timeUtilityDescriptor(operation);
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
