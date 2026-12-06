#include <cstdint>
#include "Runtime/PhysicalSize.h"
#include "Runtime/TypeSchema.h"

#include <algorithm>
#include <array>
#include <new>
#include <stdexcept>

namespace litrity::runtime
{
namespace
{
// Keep the runtime independent of the compiler's TypedProgram implementation.
bool integerType(ValueType type) noexcept
{
    switch (type)
    {
    case ValueType::I8:
    case ValueType::U8:
    case ValueType::I16:
    case ValueType::U16:
    case ValueType::I32:
    case ValueType::U32:
    case ValueType::I64:
    case ValueType::U64:
        return true;
    default:
        return false;
    }
}

bool floatingType(ValueType type) noexcept
{
    return type == ValueType::F32 || type == ValueType::F64;
}

bool exact(IrTypeMetadata a, IrTypeMetadata b) noexcept
{
    return a.type == b.type && a.enumType == b.enumType && a.structType == b.structType && a.arrayType == b.arrayType &&
           a.containerType == b.containerType && a.referenceType == b.referenceType;
}

struct Budget
{
    std::uint64_t remaining = std::uint64_t{1024} * 1024U;
    bool exceeded = false;
};

bool charge(Budget& budget, std::size_t count = 1) noexcept
{
    if (count > budget.remaining)
    {
        budget.exceeded = true;
        return false;
    }
    budget.remaining -= static_cast<std::uint64_t>(count);
    return true;
}

const PublicNominalType* nominal(const TypeSchemaView& program, IrTypeMetadata type, Budget& work)
{
    for (const auto& item : program.nominalTypes)
    {
        if (!charge(work))
        {
            return nullptr;
        }
        if ((item.kind == PublicNominalKind::Struct && item.typeId == type.structType) ||
            (item.kind != PublicNominalKind::Struct && item.typeId == type.enumType))
        {
            return &item;
        }
    }
    return nullptr;
}

struct TypePair
{
    IrTypeMetadata from;
    IrTypeMetadata to;
};

bool validType(const TypeSchemaView& schema, IrTypeMetadata type) noexcept
{
    IrTypeMetadata expected{.type = type.type};
    if (type.enumType != kInvalidIrEnumId)
    {
        expected.enumType = type.enumType;
        return type == expected && type.enumType < schema.enumTypes.size() && integerType(type.type) &&
               schema.enumTypes[type.enumType].underlyingType == type.type;
    }
    switch (type.type)
    {
    case ValueType::Struct:
        expected.structType = type.structType;
        return type == expected && type.structType < schema.structTypes.size();
    case ValueType::FixedArray:
    case ValueType::DynamicArray:
    {
        expected.arrayType = type.arrayType;
        if (type != expected || type.arrayType >= schema.arrayTypes.size())
        {
            return false;
        }
        const auto& array = schema.arrayTypes[type.arrayType];
        return array.dynamic == (type.type == ValueType::DynamicArray) &&
               (array.dynamic ? array.length == 0 : array.length != 0);
    }
    case ValueType::Container:
    {
        expected.containerType = type.containerType;
        if (type != expected || type.containerType >= schema.containerTypes.size())
        {
            return false;
        }
        const auto& container = schema.containerTypes[type.containerType];
        return isValidContainerKind(container.kind) &&
               (isMapContainerKind(container.kind) || container.key == IrTypeMetadata{});
    }
    default:
        return type == expected &&
               (type.type == ValueType::Void || type.type == ValueType::Bool || integerType(type.type) ||
                floatingType(type.type) || type.type == ValueType::Char || type.type == ValueType::String);
    }
}

bool compatible(const TypeSchemaView& source,
                IrTypeMetadata from,
                const TypeSchemaView& target,
                IrTypeMetadata to,
                std::array<TypePair, 128>& active,
                std::size_t depth,
                Budget& work)
{
    if (!charge(work))
    {
        return false;
    }
    if (depth >= active.size())
    {
        work.exceeded = true;
        return false;
    }
    if (!validType(source, from) || !validType(target, to))
    {
        return false;
    }
    if (from.type != to.type || from.referenceType != kInvalidIrReferenceId ||
        to.referenceType != kInvalidIrReferenceId)
    {
        return false;
    }
    const bool fromNominal = from.enumType != kInvalidIrEnumId || from.structType != kInvalidIrStructId;
    const bool toNominal = to.enumType != kInvalidIrEnumId || to.structType != kInvalidIrStructId;
    if (fromNominal != toNominal)
    {
        return false;
    }
    bool libraryNominal = false;
    if (fromNominal)
    {
        if (from.enumType != kInvalidIrEnumId)
        {
            const auto a = source.enumTypes[from.enumType].libraryKind;
            const auto b = target.enumTypes[to.enumType].libraryKind;
            if (a != b)
            {
                return false;
            }
            libraryNominal = a != LibraryEnumKind::None;
        }
        else
        {
            const auto a = source.structTypes[from.structType].libraryKind;
            const auto b = target.structTypes[to.structType].libraryKind;
            if (a != b)
            {
                return false;
            }
            libraryNominal = a != LibraryStructKind::None;
        }
    }
    if (fromNominal && !libraryNominal)
    {
        const auto* a = nominal(source, from, work);
        const auto* b = nominal(target, to, work);
        if (!a || !b || !charge(work, a->provider.size()) || !charge(work, a->module.size()) ||
            !charge(work, a->name.size()) || !charge(work, a->memberNames.size()))
        {
            return false;
        }
        if (!a || !b || a->kind != b->kind || a->provider != b->provider || a->module != b->module ||
            a->name != b->name)
        {
            return false;
        }
        if (!a->hasMemberNames || !b->hasMemberNames)
        {
            // Missing legacy interface data is not evidence of compatibility.
            // Preserve use within the same immutable schema, never guess across
            // independently loaded modules or copied schemas.
            if (a != b || !exact(from, to) || source.enumTypes.data() != target.enumTypes.data() ||
                source.structTypes.data() != target.structTypes.data())
            {
                return false;
            }
        }
        else if (a->memberNames != b->memberNames)
        {
            return false;
        }
    }
    if (from.enumType != kInvalidIrEnumId)
    {
        if (from.enumType >= source.enumTypes.size() || to.enumType >= target.enumTypes.size())
        {
            return false;
        }
        const auto& x = source.enumTypes[from.enumType];
        const auto& y = target.enumTypes[to.enumType];
        return x.underlyingType == y.underlyingType && x.isFlags == y.isFlags && x.knownBits == y.knownBits &&
               x.values.size() == y.values.size() && charge(work, x.values.size()) && x.values == y.values;
    }
    // Recursive container types are compared coinductively only after their
    // nominal identity has matched. This does not make distinct structs equal.
    if (std::ranges::any_of(std::span(active).first(depth),
                            [&](const auto& pair)
                            {
                                return exact(pair.from, from) && exact(pair.to, to);
                            }))
    {
        return true;
    }
    active[depth] = {from, to};
    const auto child = [&](IrTypeMetadata a, IrTypeMetadata b)
    {
        return compatible(source, a, target, b, active, depth + 1, work);
    };
    bool result = true;
    if (from.type == ValueType::Struct)
    {
        if (from.structType >= source.structTypes.size() || to.structType >= target.structTypes.size())
        {
            result = false;
        }
        else
        {
            const auto& a = source.structTypes[from.structType].fields;
            const auto& b = target.structTypes[to.structType].fields;
            result = source.structTypes[from.structType].hostObject == target.structTypes[to.structType].hostObject &&
                     a.size() == b.size();
            for (std::size_t i = 0; result && i < a.size(); ++i)
            {
                result = child(a[i], b[i]);
            }
        }
    }
    else if (from.type == ValueType::FixedArray || from.type == ValueType::DynamicArray)
    {
        if (from.arrayType >= source.arrayTypes.size() || to.arrayType >= target.arrayTypes.size())
        {
            result = false;
        }
        else
        {
            const auto& a = source.arrayTypes[from.arrayType];
            const auto& b = target.arrayTypes[to.arrayType];
            result = a.dynamic == b.dynamic && a.length == b.length && child(a.element, b.element);
        }
    }
    else if (from.type == ValueType::Container)
    {
        if (from.containerType >= source.containerTypes.size() || to.containerType >= target.containerTypes.size())
        {
            result = false;
        }
        else
        {
            const auto& a = source.containerTypes[from.containerType];
            const auto& b = target.containerTypes[to.containerType];
            result =
                a.kind == b.kind && (!isMapContainerKind(a.kind) || child(a.key, b.key)) && child(a.value, b.value);
        }
    }
    else
    {
        result = from.type == ValueType::Void || from.type == ValueType::Bool || integerType(from.type) ||
                 floatingType(from.type) || from.type == ValueType::Char || from.type == ValueType::String;
    }
    return result;
}

// Account for all backing storage before the first destination allocation.
bool fitsTypeSchemaBudget(const TypeSchemaView& source) noexcept
{
    std::size_t remaining = physicalSizeLimit(std::uint64_t{64} * 1024U * 1024U);
    const auto charge = [&](std::size_t count, std::size_t width)
    {
        if (count > remaining / width)
        {
            return false;
        }
        remaining -= count * width;
        return true;
    };
    if (!charge(source.enumTypes.size(), sizeof(EnumType)) || !charge(source.structTypes.size(), sizeof(StructType)) ||
        !charge(source.arrayTypes.size(), sizeof(ArrayType)) ||
        !charge(source.containerTypes.size(), sizeof(ContainerType)) ||
        !charge(source.referenceTypes.size(), sizeof(ReferenceType)) ||
        !charge(source.nominalTypes.size(), sizeof(PublicNominalType)))
    {
        return false;
    }
    for (const auto& item : source.enumTypes)
    {
        if (!charge(item.values.size(), sizeof(std::uint64_t)))
        {
            return false;
        }
    }
    for (const auto& item : source.structTypes)
    {
        if (!charge(item.fields.size(), sizeof(IrTypeMetadata)))
        {
            return false;
        }
    }
    for (const auto& item : source.nominalTypes)
    {
        // Include a terminator for each string, independent of SSO.
        if (!charge(item.provider.size(), 1) || !charge(item.module.size(), 1) || !charge(item.name.size(), 1) ||
            !charge(item.memberNames.size(), 1) || !charge(4, 1))
        {
            return false;
        }
    }
    return true;
}

}

std::expected<TypeSchema, PublicInterfaceError> cloneTypeSchema(TypeSchemaView source,
                                                                std::pmr::memory_resource* resource) noexcept
{
    using Kind = PublicInterfaceErrorKind;
    if (!resource)
    {
        return std::unexpected(PublicInterfaceError{Kind::InvalidMetadata, "missing type schema allocation owner"});
    }
    constexpr PublicInterfaceError kSchemaLimit{Kind::ResourceLimit, "type schema resource limit exceeded"};
    if (!fitsTypeSchemaBudget(source))
    {
        return std::unexpected(kSchemaLimit);
    }
    try
    {
        TypeSchema result(resource);
        result.enumTypes.reserve(source.enumTypes.size());
        result.structTypes.reserve(source.structTypes.size());
        result.nominalTypes.reserve(source.nominalTypes.size());
        for (const auto& item : source.enumTypes)
        {
            result.enumTypes.push_back(
                EnumType{.underlyingType = item.underlyingType,
                         .values = ResourceVector<std::uint64_t>(
                             item.values.begin(), item.values.end(), ResourceAllocator<std::uint64_t>{resource}),
                         .knownBits = item.knownBits,
                         .isFlags = item.isFlags,
                         .libraryKind = item.libraryKind});
        }
        for (const auto& item : source.structTypes)
        {
            result.structTypes.push_back(
                StructType{.fields = ResourceVector<IrTypeMetadata>(
                               item.fields.begin(), item.fields.end(), ResourceAllocator<IrTypeMetadata>{resource}),
                           .hostObject = item.hostObject,
                           .libraryKind = item.libraryKind});
        }
        result.arrayTypes.assign(source.arrayTypes.begin(), source.arrayTypes.end());
        result.containerTypes.assign(source.containerTypes.begin(), source.containerTypes.end());
        result.referenceTypes.assign(source.referenceTypes.begin(), source.referenceTypes.end());
        for (const auto& item : source.nominalTypes)
        {
            result.nominalTypes.push_back(PublicNominalType{
                .kind = item.kind,
                .typeId = item.typeId,
                .provider =
                    ResourceString(item.provider.begin(), item.provider.end(), ResourceAllocator<char>{resource}),
                .module = ResourceString(item.module.begin(), item.module.end(), ResourceAllocator<char>{resource}),
                .name = ResourceString(item.name.begin(), item.name.end(), ResourceAllocator<char>{resource}),
                .memberNames =
                    ResourceString(item.memberNames.begin(), item.memberNames.end(), ResourceAllocator<char>{resource}),
                .hasMemberNames = item.hasMemberNames});
        }
        return result;
    }
    catch (const runtime::OperationFailure& cause)
    {
        return std::unexpected(publicInterfaceFailure(cause));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(PublicInterfaceError{Kind::OutOfMemory, "out of memory"});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(kSchemaLimit);
    }
    catch (...)
    {
        return std::unexpected(PublicInterfaceError{Kind::InternalFailure, "internal type schema copy failure"});
    }
}

std::expected<bool, PublicInterfaceError>
compatibleTypes(TypeSchemaView source, IrTypeMetadata from, TypeSchemaView target, IrTypeMetadata to) noexcept
{
    try
    {
        std::array<TypePair, 128> active;
        Budget work;
        const bool matches = compatible(source, from, target, to, active, 0, work);
        if (work.exceeded)
        {
            return std::unexpected(
                PublicInterfaceError{PublicInterfaceErrorKind::ResourceLimit, "host type comparison budget exceeded"});
        }
        return matches;
    }
    catch (...)
    {
        return std::unexpected(
            PublicInterfaceError{PublicInterfaceErrorKind::InternalFailure, "internal host type comparison failure"});
    }
}
}
