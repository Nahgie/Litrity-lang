#pragma once

#include "Runtime/LibraryType.h"

#include <string_view>

namespace litrity::cpp_detail
{
// The compiler owns these closed nominal identities and their public members;
// they have no source-module link record. The final NUL belongs to the member
// table, matching ordinary PublicNominalType::memberNames.
[[nodiscard]] inline std::string_view libraryEnumMemberNames(runtime::LibraryEnumKind kind) noexcept
{
    static constexpr char units[] = "Nanosecond\0Microsecond\0Millisecond\0Second\0Minute\0Hour\0Day\0";
    static constexpr char kinds[] = "Null\0Bool\0Number\0String\0Array\0Object\0";
    static constexpr char modes[] = "Read\0Write\0ReadWrite\0Append\0AppendReadWrite\0";
    static constexpr char orders[] = "LittleEndian\0BigEndian\0";
    static constexpr char statuses[] = "NotRead\0Data\0End\0IoError\0InvalidText\0";
    static constexpr char utf8Statuses[] = "Complete\0Incomplete\0Invalid\0";
    static constexpr char properties[] =
        "Alnum\0Alpha\0Blank\0Control\0Digit\0Graph\0Lower\0Print\0Punct\0Space\0Upper\0HexDigit\0";
    static constexpr char mappings[] = "Lower\0Upper\0";
    static constexpr char alignments[] = "Left\0Right\0Center\0";
    static constexpr char signs[] = "NegativeOnly\0Always\0Space\0";
    static constexpr char writeStatuses[] = "Complete\0IoError\0";
    static constexpr char strengths[] = "Primary\0Secondary\0Tertiary\0Identical\0";
    static constexpr char overlaps[] = "Reject\0Earlier\0Later\0";
    static constexpr char loadStatuses[] = "Complete\0Missing\0PermissionDenied\0InvalidPath\0InvalidText\0IoError\0";
    switch (kind)
    {
    case runtime::LibraryEnumKind::BinaryOrder:
        return {orders, sizeof(orders) - 1};
    case runtime::LibraryEnumKind::FileReadStatus:
        return {statuses, sizeof(statuses) - 1};
    case runtime::LibraryEnumKind::FileOpenMode:
        return {modes, sizeof(modes) - 1};
    case runtime::LibraryEnumKind::TimeUnit:
        return {units, sizeof(units) - 1};
    case runtime::LibraryEnumKind::JsonKind:
        return {kinds, sizeof(kinds) - 1};
    case runtime::LibraryEnumKind::Utf8Status:
        return {utf8Statuses, sizeof(utf8Statuses) - 1};
    case runtime::LibraryEnumKind::UnicodeProperty:
        return {properties, sizeof(properties) - 1};
    case runtime::LibraryEnumKind::UnicodeMapping:
        return {mappings, sizeof(mappings) - 1};
    case runtime::LibraryEnumKind::TextAlignment:
        return {alignments, sizeof(alignments) - 1};
    case runtime::LibraryEnumKind::TextSign:
        return {signs, sizeof(signs) - 1};
    case runtime::LibraryEnumKind::IoWriteStatus:
        return {writeStatuses, sizeof(writeStatuses) - 1};
    case runtime::LibraryEnumKind::CollationStrength:
        return {strengths, sizeof(strengths) - 1};
    case runtime::LibraryEnumKind::TimeOverlap:
        return {overlaps, sizeof(overlaps) - 1};
    case runtime::LibraryEnumKind::FileLoadStatus:
        return {loadStatuses, sizeof(loadStatuses) - 1};
    default:
        return {};
    }
}

[[nodiscard]] inline std::string_view libraryStructMemberNames(runtime::LibraryStructKind kind) noexcept
{
    static constexpr char date[] = "year\0month\0day\0hour\0minute\0second\0millisecond\0";
    static constexpr char row[] = "fields\0";
    static constexpr char complex[] = "real\0imaginary\0";
    static constexpr char numberStyle[] = "width\0alignment\0fill\0sign\0alternate\0zeroPad\0";
    static constexpr char writeResult[] = "status\0confirmedBytes\0exact\0";
    static constexpr char zonedDate[] = "local\0offsetSeconds\0";
    switch (kind)
    {
    case runtime::LibraryStructKind::DateTime:
        return {date, sizeof(date) - 1};
    case runtime::LibraryStructKind::CsvRow:
        return {row, sizeof(row) - 1};
    case runtime::LibraryStructKind::Complex32:
    case runtime::LibraryStructKind::Complex64:
        return {complex, sizeof(complex) - 1};
    case runtime::LibraryStructKind::TextNumberStyle:
        return {numberStyle, sizeof(numberStyle) - 1};
    case runtime::LibraryStructKind::IoWriteResult:
        return {writeResult, sizeof(writeResult) - 1};
    case runtime::LibraryStructKind::ZonedDateTime:
        return {zonedDate, sizeof(zonedDate) - 1};
    default:
        return {};
    }
}
}
