#pragma once

#include <cstdint>
#include <string_view>

namespace litrity::runtime
{
enum class LibraryStructKind : std::uint32_t
{
    None,
    RandomState,
    RegexPattern,
    JsonValue,
    DateTime,
    CsvRow,
    FileStream,
    Complex32,
    Complex64,
    TextNumberStyle,
    IoWriteResult,
    IoInput,
    TimeZone,
    ZonedDateTime,
    Count,
};

enum class LibraryEnumKind : std::uint32_t
{
    None,
    TimeUnit,
    JsonKind,
    FileOpenMode,
    BinaryOrder,
    FileReadStatus,
    Utf8Status,
    UnicodeProperty,
    UnicodeMapping,
    TextAlignment,
    TextSign,
    IoWriteStatus,
    CollationStrength,
    TimeOverlap,
    FileLoadStatus,
    Count,
};

[[nodiscard]] constexpr bool validLibraryStructKind(LibraryStructKind kind) noexcept
{
    return kind < LibraryStructKind::Count;
}

[[nodiscard]] constexpr bool validLibraryEnumKind(LibraryEnumKind kind) noexcept
{
    return kind < LibraryEnumKind::Count;
}

[[nodiscard]] constexpr bool opaqueLibraryStruct(LibraryStructKind kind) noexcept
{
    return kind == LibraryStructKind::RandomState || kind == LibraryStructKind::RegexPattern ||
           kind == LibraryStructKind::JsonValue || kind == LibraryStructKind::FileStream ||
           kind == LibraryStructKind::IoInput || kind == LibraryStructKind::TimeZone;
}

[[nodiscard]] constexpr std::string_view libraryStructToken(LibraryStructKind kind) noexcept
{
    switch (kind)
    {
    case LibraryStructKind::RandomState:
        return "lib_s1";
    case LibraryStructKind::RegexPattern:
        return "lib_s2";
    case LibraryStructKind::JsonValue:
        return "lib_s3";
    case LibraryStructKind::DateTime:
        return "lib_s4";
    case LibraryStructKind::CsvRow:
        return "lib_s5";
    case LibraryStructKind::FileStream:
        return "lib_s6";
    case LibraryStructKind::Complex32:
        return "lib_s7";
    case LibraryStructKind::Complex64:
        return "lib_s8";
    case LibraryStructKind::TextNumberStyle:
        return "lib_s9";
    case LibraryStructKind::IoWriteResult:
        return "lib_s10";
    case LibraryStructKind::IoInput:
        return "lib_s11";
    case LibraryStructKind::TimeZone:
        return "lib_s12";
    case LibraryStructKind::ZonedDateTime:
        return "lib_s13";
    default:
        return {};
    }
}

[[nodiscard]] constexpr std::string_view libraryEnumToken(LibraryEnumKind kind) noexcept
{
    switch (kind)
    {
    case LibraryEnumKind::TimeUnit:
        return "lib_e1";
    case LibraryEnumKind::JsonKind:
        return "lib_e2";
    case LibraryEnumKind::FileOpenMode:
        return "lib_e3";
    case LibraryEnumKind::BinaryOrder:
        return "lib_e4";
    case LibraryEnumKind::FileReadStatus:
        return "lib_e5";
    case LibraryEnumKind::Utf8Status:
        return "lib_e6";
    case LibraryEnumKind::UnicodeProperty:
        return "lib_e7";
    case LibraryEnumKind::UnicodeMapping:
        return "lib_e8";
    case LibraryEnumKind::TextAlignment:
        return "lib_e9";
    case LibraryEnumKind::TextSign:
        return "lib_e10";
    case LibraryEnumKind::IoWriteStatus:
        return "lib_e11";
    case LibraryEnumKind::CollationStrength:
        return "lib_e12";
    case LibraryEnumKind::TimeOverlap:
        return "lib_e13";
    case LibraryEnumKind::FileLoadStatus:
        return "lib_e14";
    default:
        return {};
    }
}
}
