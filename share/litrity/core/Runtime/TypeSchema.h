#pragma once

#include "Compiler/PublicInterface.h"

#include <algorithm>
#include <span>

namespace litrity::runtime
{
// Shared type-only records. No bytecode, instruction IDs, execution state,
// runtime object layout or on-disk/native C structure layout is implied.
struct EnumType
{
    ValueType underlyingType = ValueType::Invalid;
    ResourceVector<std::uint64_t> values;
    std::uint64_t knownBits = 0;
    bool isFlags = false;
    LibraryEnumKind libraryKind = LibraryEnumKind::None;

    [[nodiscard]] bool containsValue(std::uint64_t value) const noexcept
    {
        if (isFlags)
        {
            return (value & ~knownBits) == 0;
        }
        // Probe the ordinal in a zero-based domain. The equality check also handles holes and reordering.
        if (!values.empty() && values.front() == 0 && value < values.size() &&
            values[static_cast<std::size_t>(value)] == value)
        {
            return true;
        }
        return std::find(values.begin(), values.end(), value) != values.end();
    }
};

struct StructType
{
    ResourceVector<IrTypeMetadata> fields;
    interop::HostObjectType hostObject;
    LibraryStructKind libraryKind = LibraryStructKind::None;
};

using ArrayType = IrArrayType;
using ContainerType = IrContainerType;
using ReferenceType = IrReferenceType;

struct TypeSchemaView
{
    std::span<const EnumType> enumTypes;
    std::span<const StructType> structTypes;
    std::span<const ArrayType> arrayTypes;
    std::span<const ContainerType> containerTypes;
    std::span<const ReferenceType> referenceTypes;
    std::span<const PublicNominalType> nominalTypes;
};

struct TypeSchema
{
    explicit TypeSchema(std::pmr::memory_resource* resource)
        : enumTypes(ResourceAllocator<EnumType>{resource})
        , structTypes(ResourceAllocator<StructType>{resource})
        , arrayTypes(ResourceAllocator<ArrayType>{resource})
        , containerTypes(ResourceAllocator<ContainerType>{resource})
        , referenceTypes(ResourceAllocator<ReferenceType>{resource})
        , nominalTypes(ResourceAllocator<PublicNominalType>{resource})
    {
    }

    ResourceVector<EnumType> enumTypes;
    ResourceVector<StructType> structTypes;
    ResourceVector<ArrayType> arrayTypes;
    ResourceVector<ContainerType> containerTypes;
    ResourceVector<ReferenceType> referenceTypes;
    ResourceVector<PublicNominalType> nominalTypes;

    [[nodiscard]] TypeSchemaView view() const noexcept
    {
        return {enumTypes, structTypes, arrayTypes, containerTypes, referenceTypes, nominalTypes};
    }
};

// Deep-copy verified metadata through the destination owner, including all
// nested fields, enum domains and names. No source/program lifetime is retained.
[[nodiscard]] std::expected<TypeSchema, PublicInterfaceError>
cloneTypeSchema(TypeSchemaView source, std::pmr::memory_resource* resource) noexcept;

// Used only with independently verified, immutable schemas. IDs may differ
// between instances/backends; nominal identity and complete type shape must
// agree. Comparison is bounded, allocation-free and never throws.
[[nodiscard]] std::expected<bool, PublicInterfaceError>
compatibleTypes(TypeSchemaView source, IrTypeMetadata from, TypeSchemaView target, IrTypeMetadata to) noexcept;
}
