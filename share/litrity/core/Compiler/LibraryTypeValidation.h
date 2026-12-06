#pragma once

#include "Compiler/TypedIR.h"

#include <cstddef>
#include <cstdint>

namespace litrity::detail
{
template <typename Value>
[[nodiscard]] bool libraryEnumSchemaMatches(runtime::LibraryEnumKind kind,
                                            ValueType underlying,
                                            bool flags,
                                            std::uint64_t knownBits,
                                            std::size_t count,
                                            Value value)
{
    if (!runtime::validLibraryEnumKind(kind))
    {
        return false;
    }
    if (kind == runtime::LibraryEnumKind::None)
    {
        return true;
    }
    const std::size_t expected = [&]() -> std::size_t
    {
        using runtime::LibraryEnumKind;
        switch (kind)
        {
        case LibraryEnumKind::TimeUnit:
            return 7;
        case LibraryEnumKind::JsonKind:
        case LibraryEnumKind::FileLoadStatus:
            return 6;
        case LibraryEnumKind::FileOpenMode:
        case LibraryEnumKind::FileReadStatus:
            return 5;
        case LibraryEnumKind::BinaryOrder:
        case LibraryEnumKind::UnicodeMapping:
        case LibraryEnumKind::IoWriteStatus:
            return 2;
        case LibraryEnumKind::Utf8Status:
        case LibraryEnumKind::TextAlignment:
        case LibraryEnumKind::TextSign:
        case LibraryEnumKind::TimeOverlap:
            return 3;
        case LibraryEnumKind::CollationStrength:
            return 4;
        case LibraryEnumKind::UnicodeProperty:
            return 12;
        default:
            return 0;
        }
    }();
    if (underlying != ValueType::U32 || flags || knownBits != 0 || count != expected)
    {
        return false;
    }
    for (std::size_t index = 0; index < expected; ++index)
    {
        if (value(index) != index)
        {
            return false;
        }
    }
    return true;
}

template <typename Field, typename Array, typename EnumKind, typename StructKind>
[[nodiscard]] bool libraryStructSchemaMatches(runtime::LibraryStructKind kind,
                                              interop::HostObjectType hostObject,
                                              std::size_t count,
                                              Field field,
                                              Array array,
                                              EnumKind enumKind,
                                              StructKind structKind)
{
    if (!runtime::validLibraryStructKind(kind))
    {
        return false;
    }
    if (kind == runtime::LibraryStructKind::None)
    {
        return true;
    }
    if (hostObject != interop::HostObjectType{})
    {
        return false;
    }
    if (runtime::opaqueLibraryStruct(kind))
    {
        return count == 0;
    }
    if (kind == runtime::LibraryStructKind::DateTime)
    {
        if (count != 7)
        {
            return false;
        }
        for (std::size_t index = 0; index < count; ++index)
        {
            if (field(index) != IrTypeMetadata{.type = index == 0 ? ValueType::I32 : ValueType::U32})
            {
                return false;
            }
        }
        return true;
    }
    if (kind == runtime::LibraryStructKind::Complex32 || kind == runtime::LibraryStructKind::Complex64)
    {
        const auto scalar = kind == runtime::LibraryStructKind::Complex32 ? ValueType::F32 : ValueType::F64;
        return count == 2 && field(0) == IrTypeMetadata{.type = scalar} && field(1) == IrTypeMetadata{.type = scalar};
    }
    if (kind == runtime::LibraryStructKind::ZonedDateTime)
    {
        if (count != 2)
        {
            return false;
        }
        const auto local = field(0);
        return local.structType != kInvalidIrStructId &&
               structKind(local.structType) == runtime::LibraryStructKind::DateTime &&
               local == IrTypeMetadata{.type = ValueType::Struct, .structType = local.structType} &&
               field(1) == IrTypeMetadata{.type = ValueType::I32};
    }
    const auto enumField = [&](std::size_t index, runtime::LibraryEnumKind expected)
    {
        const auto actual = field(index);
        return actual.enumType != kInvalidIrEnumId && enumKind(actual.enumType) == expected &&
               actual == IrTypeMetadata{.type = ValueType::U32, .enumType = actual.enumType};
    };
    if (kind == runtime::LibraryStructKind::TextNumberStyle)
    {
        return count == 6 && field(0) == IrTypeMetadata{.type = ValueType::U64} &&
               enumField(1, runtime::LibraryEnumKind::TextAlignment) &&
               field(2) == IrTypeMetadata{.type = ValueType::Char} &&
               enumField(3, runtime::LibraryEnumKind::TextSign) &&
               field(4) == IrTypeMetadata{.type = ValueType::Bool} &&
               field(5) == IrTypeMetadata{.type = ValueType::Bool};
    }
    if (kind == runtime::LibraryStructKind::IoWriteResult)
    {
        return count == 3 && enumField(0, runtime::LibraryEnumKind::IoWriteStatus) &&
               field(1) == IrTypeMetadata{.type = ValueType::U64} &&
               field(2) == IrTypeMetadata{.type = ValueType::Bool};
    }
    if (kind != runtime::LibraryStructKind::CsvRow)
    {
        return false;
    }
    if (count != 1)
    {
        return false;
    }
    const auto cells = field(0);
    if (cells != IrTypeMetadata{.type = ValueType::DynamicArray, .arrayType = cells.arrayType})
    {
        return false;
    }
    const auto* descriptor = array(cells.arrayType);
    return descriptor && descriptor->dynamic && descriptor->length == 0 &&
           descriptor->element == IrTypeMetadata{.type = ValueType::String};
}
}
