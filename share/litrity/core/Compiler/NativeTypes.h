#pragma once

#include "Compiler/TypedIR.h"
#include <cstdint>

namespace litrity
{
[[nodiscard]] constexpr ValueType nativeValueType(interop::NativeValueType type) noexcept
{
    using enum interop::NativeValueType;
    switch (type)
    {
    case Void:
        return ValueType::Void;
    case Bool:
        return ValueType::Bool;
    case I8:
        return ValueType::I8;
    case I16:
        return ValueType::I16;
    case I32:
        return ValueType::I32;
    case I64:
        return ValueType::I64;
    case U8:
        return ValueType::U8;
    case U16:
        return ValueType::U16;
    case U32:
        return ValueType::U32;
    case U64:
        return ValueType::U64;
    case F32:
        return ValueType::F32;
    case F64:
        return ValueType::F64;
    case Utf8CString:
    case Utf8Text:
    case Utf16CString:
    case Utf16Text:
    case WideCString:
    case WideText:
        return ValueType::String;
    }
    return interop::nativeBorrowedType(type) ? ValueType::Reference : ValueType::Invalid;
}

[[nodiscard]] constexpr interop::NativeValueType nativeScalarValueType(ValueType type) noexcept
{
    for (std::uint32_t i = 0; i <= static_cast<std::uint32_t>(interop::NativeValueType::F64); ++i)
    {
        if (nativeValueType(static_cast<interop::NativeValueType>(i)) == type)
        {
            return static_cast<interop::NativeValueType>(i);
        }
    }
    return static_cast<interop::NativeValueType>(255);
}

template <class Reference, class Array = IrArrayType>
[[nodiscard]] constexpr bool
nativeReferenceMatches(interop::NativeValueType type, const Reference& reference, const Array* array = nullptr) noexcept
{
    const auto& target = reference.target;
    if (interop::nativeBufferType(type))
    {
        if (!array || reference.readOnly != interop::nativeBorrowedReadOnly(type) ||
            target.type != (array->dynamic ? ValueType::DynamicArray : ValueType::FixedArray) ||
            target.enumType != kInvalidIrEnumId || target.structType != kInvalidIrStructId ||
            target.containerType != kInvalidIrContainerId || target.referenceType != kInvalidIrReferenceId)
        {
            return false;
        }
        const auto& element = array->element;
        return element.type == nativeValueType(interop::nativeReferenceValueType(type)) &&
               element.enumType == kInvalidIrEnumId && element.structType == kInvalidIrStructId &&
               element.arrayType == kInvalidIrArrayId && element.containerType == kInvalidIrContainerId &&
               element.referenceType == kInvalidIrReferenceId;
    }
    return interop::nativeReferenceType(type) && reference.readOnly == interop::nativeReferenceReadOnly(type) &&
           target.type == nativeValueType(interop::nativeReferenceValueType(type)) &&
           target.enumType == kInvalidIrEnumId && target.structType == kInvalidIrStructId &&
           target.arrayType == kInvalidIrArrayId && target.containerType == kInvalidIrContainerId &&
           target.referenceType == kInvalidIrReferenceId;
}
}
