#pragma once

#include "Compiler/TypedIR.h"

#include <array>
#include <span>
#include <string_view>

namespace litrity
{
struct LibraryEnumDescriptor
{
    runtime::LibraryEnumKind kind;
    std::string_view name;
    std::span<const std::string_view> members;
};

struct LibraryFieldDescriptor
{
    std::string_view name;
    ValueType type;
    runtime::LibraryEnumKind enumeration = runtime::LibraryEnumKind::None;
    runtime::LibraryStructKind structure = runtime::LibraryStructKind::None;
    ValueType element = ValueType::Invalid;
};

struct LibraryStructDescriptor
{
    runtime::LibraryStructKind kind;
    std::string_view name;
    std::span<const LibraryFieldDescriptor> fields;
};

namespace library_nominal_detail
{
inline constexpr std::string_view units[]{
    "Nanosecond", "Microsecond", "Millisecond", "Second", "Minute", "Hour", "Day"};
inline constexpr std::string_view kinds[]{"Null", "Bool", "Number", "String", "Array", "Object"};
inline constexpr std::string_view modes[]{"Read", "Write", "ReadWrite", "Append", "AppendReadWrite"};
inline constexpr std::string_view orders[]{"LittleEndian", "BigEndian"};
inline constexpr std::string_view readStatuses[]{"NotRead", "Data", "End", "IoError", "InvalidText"};
inline constexpr std::string_view utf8Statuses[]{"Complete", "Incomplete", "Invalid"};
inline constexpr std::string_view properties[]{
    "Alnum", "Alpha", "Blank", "Control", "Digit", "Graph", "Lower", "Print", "Punct", "Space", "Upper", "HexDigit"};
inline constexpr std::string_view mappings[]{"Lower", "Upper"};
inline constexpr std::string_view alignments[]{"Left", "Right", "Center"};
inline constexpr std::string_view signs[]{"NegativeOnly", "Always", "Space"};
inline constexpr std::string_view writeStatuses[]{"Complete", "IoError"};
inline constexpr std::string_view strengths[]{"Primary", "Secondary", "Tertiary", "Identical"};
inline constexpr std::string_view overlaps[]{"Reject", "Earlier", "Later"};
inline constexpr std::string_view loadStatuses[]{
    "Complete", "Missing", "PermissionDenied", "InvalidPath", "InvalidText", "IoError"};

inline constexpr LibraryFieldDescriptor dateFields[]{{"year", ValueType::I32},
                                                     {"month", ValueType::U32},
                                                     {"day", ValueType::U32},
                                                     {"hour", ValueType::U32},
                                                     {"minute", ValueType::U32},
                                                     {"second", ValueType::U32},
                                                     {"millisecond", ValueType::U32}};
inline constexpr LibraryFieldDescriptor rowFields[]{
    {.name = "fields", .type = ValueType::DynamicArray, .element = ValueType::String}};
inline constexpr LibraryFieldDescriptor complex32Fields[]{{"real", ValueType::F32}, {"imaginary", ValueType::F32}};
inline constexpr LibraryFieldDescriptor complex64Fields[]{{"real", ValueType::F64}, {"imaginary", ValueType::F64}};
inline constexpr LibraryFieldDescriptor numberStyleFields[]{
    {"width", ValueType::U64},
    {"alignment", ValueType::U32, runtime::LibraryEnumKind::TextAlignment},
    {"fill", ValueType::Char},
    {"sign", ValueType::U32, runtime::LibraryEnumKind::TextSign},
    {"alternate", ValueType::Bool},
    {"zeroPad", ValueType::Bool}};
inline constexpr LibraryFieldDescriptor writeResultFields[]{
    {"status", ValueType::U32, runtime::LibraryEnumKind::IoWriteStatus},
    {"confirmedBytes", ValueType::U64},
    {"exact", ValueType::Bool}};
inline constexpr LibraryFieldDescriptor zonedDateFields[]{
    {.name = "local", .type = ValueType::Struct, .structure = runtime::LibraryStructKind::DateTime},
    {"offsetSeconds", ValueType::I32}};
}

// Compiler-owned nominal identities have no source declaration. Both source
// declaration and editor candidates consume these exact names and field lists.
inline constexpr LibraryEnumDescriptor kLibraryEnums[]{
    {runtime::LibraryEnumKind::TimeUnit, "time.Unit", library_nominal_detail::units},
    {runtime::LibraryEnumKind::JsonKind, "json.Kind", library_nominal_detail::kinds},
    {runtime::LibraryEnumKind::FileOpenMode, "file.OpenMode", library_nominal_detail::modes},
    {runtime::LibraryEnumKind::BinaryOrder, "binary.Order", library_nominal_detail::orders},
    {runtime::LibraryEnumKind::FileReadStatus, "file.ReadStatus", library_nominal_detail::readStatuses},
    {runtime::LibraryEnumKind::Utf8Status, "text.Utf8Status", library_nominal_detail::utf8Statuses},
    {runtime::LibraryEnumKind::UnicodeProperty, "unicode.Property", library_nominal_detail::properties},
    {runtime::LibraryEnumKind::UnicodeMapping, "unicode.Mapping", library_nominal_detail::mappings},
    {runtime::LibraryEnumKind::TextAlignment, "text.Alignment", library_nominal_detail::alignments},
    {runtime::LibraryEnumKind::TextSign, "text.Sign", library_nominal_detail::signs},
    {runtime::LibraryEnumKind::IoWriteStatus, "io.WriteStatus", library_nominal_detail::writeStatuses},
    {runtime::LibraryEnumKind::CollationStrength, "collation.Strength", library_nominal_detail::strengths},
    {runtime::LibraryEnumKind::TimeOverlap, "time.Overlap", library_nominal_detail::overlaps},
    {runtime::LibraryEnumKind::FileLoadStatus, "file.LoadStatus", library_nominal_detail::loadStatuses},
};

inline constexpr LibraryStructDescriptor kLibraryStructs[]{
    {runtime::LibraryStructKind::RandomState, "random.State", {}},
    {runtime::LibraryStructKind::RegexPattern, "regex.Pattern", {}},
    {runtime::LibraryStructKind::JsonValue, "json.Value", {}},
    {runtime::LibraryStructKind::DateTime, "time.DateTime", library_nominal_detail::dateFields},
    {runtime::LibraryStructKind::CsvRow, "csv.Row", library_nominal_detail::rowFields},
    {runtime::LibraryStructKind::FileStream, "file.Stream", {}},
    {runtime::LibraryStructKind::Complex32, "complex.Complex32", library_nominal_detail::complex32Fields},
    {runtime::LibraryStructKind::Complex64, "complex.Complex64", library_nominal_detail::complex64Fields},
    {runtime::LibraryStructKind::TextNumberStyle, "text.NumberStyle", library_nominal_detail::numberStyleFields},
    {runtime::LibraryStructKind::IoWriteResult, "io.WriteResult", library_nominal_detail::writeResultFields},
    {runtime::LibraryStructKind::IoInput, "io.Input", {}},
    {runtime::LibraryStructKind::TimeZone, "time.Zone", {}},
    {runtime::LibraryStructKind::ZonedDateTime, "time.ZonedDateTime", library_nominal_detail::zonedDateFields},
};

[[nodiscard]] constexpr std::string_view libraryNominalScope(std::string_view name) noexcept
{
    return name.substr(0, name.find('.'));
}

[[nodiscard]] constexpr std::string_view libraryNominalName(runtime::LibraryEnumKind kind) noexcept
{
    for (const auto& item : kLibraryEnums)
    {
        if (item.kind == kind)
        {
            return item.name;
        }
    }
    return {};
}

[[nodiscard]] constexpr std::string_view libraryNominalName(runtime::LibraryStructKind kind) noexcept
{
    for (const auto& item : kLibraryStructs)
    {
        if (item.kind == kind)
        {
            return item.name;
        }
    }
    return {};
}
}
