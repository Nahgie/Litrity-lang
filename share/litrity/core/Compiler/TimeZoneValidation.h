#pragma once

#include "Compiler/ClosedTextValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> timeZoneDescriptor(runtime::LibraryOperation operation)
{
    using runtime::LibraryStructKind;
    using runtime::LibraryEnumKind;
    using runtime::LibraryOperation;
    const ClosedTextType zone{.type = ValueType::Struct, .structure = LibraryStructKind::TimeZone};
    const ClosedTextType readZone{
        .type = ValueType::Struct, .structure = LibraryStructKind::TimeZone, .reference = true, .readOnly = true};
    ClosedTextDescriptor descriptor{.result = {.type = ValueType::Bool}};
    switch (operation)
    {
    case LibraryOperation::TimeUtcZone:
        descriptor.result = zone;
        break;
    case LibraryOperation::TimeTryZone:
        descriptor.count = 2;
        descriptor.arguments = {
            ClosedTextType{.type = ValueType::String},
            ClosedTextType{.type = ValueType::Struct, .structure = LibraryStructKind::TimeZone, .reference = true}};
        break;
    case LibraryOperation::TimeTrySystemZone:
        descriptor.count = 1;
        descriptor.arguments = {
            ClosedTextType{.type = ValueType::Struct, .structure = LibraryStructKind::TimeZone, .reference = true}};
        break;
    case LibraryOperation::TimeTryLocal:
        descriptor.count = 3;
        descriptor.arguments = {ClosedTextType{.type = ValueType::I64},
                                readZone,
                                ClosedTextType{.type = ValueType::Struct,
                                               .structure = LibraryStructKind::ZonedDateTime,
                                               .reference = true}};
        break;
    case LibraryOperation::TimeTryUnixZone:
        descriptor.count = 4;
        descriptor.arguments = {ClosedTextType{.type = ValueType::Struct,
                                               .structure = LibraryStructKind::DateTime,
                                               .reference = true,
                                               .readOnly = true},
                                readZone,
                                ClosedTextType{.type = ValueType::U32, .enumeration = LibraryEnumKind::TimeOverlap},
                                ClosedTextType{.type = ValueType::I64, .reference = true}};
        break;
    default:
        return std::nullopt;
    }
    return descriptor;
}
}
