#pragma once

#include "Compiler/TypedIR.h"

#include <cstdint>

namespace litrity::detail
{
[[nodiscard]] constexpr bool validValueType(ValueType type) noexcept
{
    return type >= ValueType::Invalid && type <= ValueType::ContainerCursor;
}

// Callers validate table bounds and enum underlying types before this check.
// Keep it independent of table storage, diagnostic context and verifier budgets.
// Array storage kind is checked only after the required array sidecar is present.
[[nodiscard]] inline const char* typeMetadataShapeError(const IrTypeMetadata& metadata) noexcept
{
    const bool hasEnum = metadata.enumType != kInvalidIrEnumId;
    const bool hasStruct = metadata.structType != kInvalidIrStructId;
    const bool hasArray = metadata.arrayType != kInvalidIrArrayId;
    const bool hasContainer = metadata.containerType != kInvalidIrContainerId;
    const bool hasReference = metadata.referenceType != kInvalidIrReferenceId;
    const std::uint32_t sidecarCount = static_cast<std::uint32_t>(hasEnum) + static_cast<std::uint32_t>(hasStruct) +
                                       static_cast<std::uint32_t>(hasArray) + static_cast<std::uint32_t>(hasContainer) +
                                       static_cast<std::uint32_t>(hasReference);
    if (sidecarCount > 1U)
    {
        return " mixes incompatible nominal type metadata";
    }

    if (hasEnum)
    {
        return nullptr;
    }
    switch (metadata.type)
    {
    case ValueType::Struct:
        if (!hasStruct)
        {
            return " is missing struct type metadata";
        }
        break;
    case ValueType::FixedArray:
    case ValueType::DynamicArray:
        if (!hasArray)
        {
            return " is missing array type metadata";
        }
        break;
    case ValueType::Container:
    case ValueType::ContainerCursor:
        if (!hasContainer)
        {
            return " is missing container type metadata";
        }
        break;
    case ValueType::Reference:
        if (!hasReference)
        {
            return " is missing reference type metadata";
        }
        break;
    default:
        if (sidecarCount != 0U)
        {
            return " has metadata incompatible with its value type";
        }
        break;
    }
    return nullptr;
}

[[nodiscard]] inline bool ordinaryEnumValueFits(ValueType type, std::uint64_t value) noexcept
{
    if (isUnsignedIntegerType(type))
    {
        return value <= unsignedIntegerMaximum(type);
    }
    if (!isSignedIntegerType(type))
    {
        return false;
    }

    const std::uint64_t maximum = static_cast<std::uint64_t>(signedIntegerMaximum(type));
    const std::uint64_t signExtendedMinimum = static_cast<std::uint64_t>(signedIntegerMinimum(type));
    return value <= maximum || value >= signExtendedMinimum;
}

[[nodiscard]] inline bool flagsValueFits(ValueType type, std::uint64_t value) noexcept
{
    if (isUnsignedIntegerType(type))
    {
        return value <= unsignedIntegerMaximum(type);
    }
    return isSignedIntegerType(type) && value <= static_cast<std::uint64_t>(signedIntegerMaximum(type));
}

} // namespace litrity::detail
