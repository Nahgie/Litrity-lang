#pragma once

#include "Compiler/TypedIR.h"

#include <array>
#include <cstdint>
#include <limits>

namespace litrity
{
// Explicit .litb field mapping; never serialize a C++ enum's native layout.
inline constexpr std::array<ValueType, 24> kBytecodeValueTypes{ValueType::Invalid,
                                                               ValueType::Void,
                                                               ValueType::Bool,
                                                               ValueType::I8,
                                                               ValueType::I16,
                                                               ValueType::I32,
                                                               ValueType::I64,
                                                               ValueType::U8,
                                                               ValueType::U16,
                                                               ValueType::U32,
                                                               ValueType::U64,
                                                               ValueType::F32,
                                                               ValueType::F64,
                                                               ValueType::Char,
                                                               ValueType::String,
                                                               ValueType::StringBytesView,
                                                               ValueType::StringCodepointsView,
                                                               ValueType::Struct,
                                                               ValueType::FixedArray,
                                                               ValueType::DynamicArray,
                                                               ValueType::Container,
                                                               ValueType::Reference,
                                                               ValueType::StringGraphemesView,
                                                               ValueType::ContainerCursor};

inline std::uint32_t encodeBytecodeValueType(ValueType type) noexcept
{
    for (std::uint32_t index = 0; index < kBytecodeValueTypes.size(); ++index)
    {
        if (kBytecodeValueTypes[index] == type)
        {
            return index;
        }
    }
    return std::numeric_limits<std::uint32_t>::max();
}

inline bool decodeBytecodeValueType(std::uint32_t encoded, ValueType& type) noexcept
{
    if (encoded >= kBytecodeValueTypes.size())
    {
        return false;
    }
    type = kBytecodeValueTypes[encoded];
    return true;
}
}
