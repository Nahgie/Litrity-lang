#include <cstdint>
#include "VM/Value.h"
#include "VM/ContainerStorage.h"
#include "VM/ContainerCursor.h"
#include "VM/ClosedLibraryValue.h"
#include "Runtime/HostObjects.h"
#include <algorithm>
#include <array>
#include <span>
#include <stdexcept>
#include <utility>
#include "Runtime/ValueReleasePlan.h"

namespace litrity::detail
{
namespace
{
void charge(std::uint64_t& remaining)
{
    if (remaining == 0)
    {
        throw std::length_error("host type/value traversal budget exceeded");
    }
    --remaining;
}

void remap(VmValue& value, const runtime::TypeSchema& target, IrTypeMetadata to, std::size_t depth, std::uint64_t& work)
{
    charge(work);
    if (depth >= 128)
    {
        throw std::length_error("host value nesting budget exceeded");
    }
    value.enumType = to.enumType;
    value.structType = to.structType;
    value.arrayType = to.arrayType;
    value.containerType = to.containerType;
    if (value.type == ValueType::Struct)
    {
        const auto& definition = target.structTypes.at(to.structType);
        if (runtime::opaqueLibraryStruct(definition.libraryKind))
        {
            const auto& owner = std::as_const(value).managed.closedLibrary();
            if (!owner || owner->kind() != definition.libraryKind)
            {
                throw std::logic_error("invalid closed library storage");
            }
            return;
        }
        if (definition.hostObject.kind != interop::HostObjectKind::None)
        {
            const auto& owner = std::as_const(value).hostObject();
            if (!owner || !*owner || owner->hostObjectType() != definition.hostObject)
            {
                throw std::logic_error("invalid host object ownership storage");
            }
            return;
        }
        const auto& fields = definition.fields;
        if (fields.size() != value.fields().size())
        {
            throw std::logic_error("invalid managed struct storage");
        }
        for (std::size_t i = 0; i < fields.size(); ++i)
        {
            remap(value.fields()[i], target, fields[i], depth + 1, work);
        }
    }
    else if (value.type == ValueType::FixedArray)
    {
        const auto& type = target.arrayTypes.at(to.arrayType);
        if (value.fields().size() != type.length)
        {
            throw std::logic_error("invalid managed fixed-array storage");
        }
        for (auto& item : value.fields())
        {
            remap(item, target, type.element, depth + 1, work);
        }
    }
    else if (value.type == ValueType::DynamicArray)
    {
        if (!value.dynamicArray())
        {
            throw std::logic_error("invalid managed dynamic-array storage");
        }
        value.dynamicArray() = std::allocate_shared<VmArrayStorage>(
            std::pmr::polymorphic_allocator<VmArrayStorage>(value.dynamicArray()->values.get_allocator().resource()),
            *value.dynamicArray());
        for (auto& item : value.dynamicArray()->values)
        {
            remap(item, target, target.arrayTypes.at(to.arrayType).element, depth + 1, work);
        }
    }
    else if (value.type == ValueType::Container)
    {
        const auto& type = target.containerTypes.at(to.containerType);
        const auto source = value.containerStorage();
        if (!source || type.kind != source->kind())
        {
            throw std::logic_error("invalid managed container storage");
        }
        auto* resource = source->resource();
        auto storage = std::allocate_shared<VmContainerStorage>(
            std::pmr::polymorphic_allocator<VmContainerStorage>(resource), type.kind, resource);
        const auto copied = [&](const VmValue& input, IrTypeMetadata metadata)
        {
            VmValue result(input);
            remap(result, target, metadata, depth + 1, work);
            return result;
        };
        storage->visit(
            [&](auto& alternative)
            {
                using Alternative = std::remove_cvref_t<decltype(alternative)>;
                constexpr auto kind = Alternative::kind;
                const auto& original = source->as<Alternative>();
                auto& cells = alternative.cells;
                if constexpr (kind == ContainerKind::FlatMap || kind == ContainerKind::FlatMultimap)
                {
                    VmCells keys{runtime::ResourceAllocator<VmValue>(resource)};
                    VmCells values{runtime::ResourceAllocator<VmValue>(resource)};
                    keys.reserve(original.cells.size());
                    values.reserve(original.cells.size());
                    for (const auto entry : original.cells)
                    {
                        keys.push_back(copied(entry.first, type.key));
                        values.push_back(copied(entry.second, type.value));
                    }
                    cells.replace(std::move(keys), std::move(values));
                }
                else if constexpr (kind == ContainerKind::FlatSet || kind == ContainerKind::FlatMultiset)
                {
                    VmCells keys{runtime::ResourceAllocator<VmValue>(resource)};
                    keys.reserve(original.cells.size());
                    for (const auto& key : original.cells)
                    {
                        keys.push_back(copied(key, type.value));
                    }
                    cells.replace(std::move(keys));
                }
                else if constexpr (isMapContainerKind(kind))
                {
                    for (const auto& entry : original.cells)
                    {
                        VmValue key = copied(entry.first, type.key);
                        VmValue mapped = copied(entry.second, type.value);
                        if constexpr (kind == ContainerKind::TreeMap || kind == ContainerKind::TreeMultimap)
                        {
                            cells.emplace_hint(cells.end(), std::move(key), std::move(mapped));
                        }
                        else
                        {
                            cells.emplace(std::move(key), std::move(mapped));
                        }
                    }
                }
                else if constexpr (isSetContainerKind(kind))
                {
                    for (const auto& key : original.cells)
                    {
                        if constexpr (kind == ContainerKind::TreeSet || kind == ContainerKind::TreeMultiset)
                        {
                            cells.emplace_hint(cells.end(), copied(key, type.value));
                        }
                        else
                        {
                            cells.emplace(copied(key, type.value));
                        }
                    }
                }
                else
                {
                    if constexpr (kind == ContainerKind::Matrix)
                    {
                        cells.reserve(source->size());
                        VmValue scratch{.managed = VmManagedPayload(resource)};
                        for (std::size_t index = 0; index < source->size(); ++index)
                        {
                            cells.push_back(copied(*source->readMatrix(index, scratch), type.value));
                        }
                        storage->replaceMatrix(std::move(cells), source->rows(), source->columns());
                        return;
                    }
                    for (const auto& item : original.iterable())
                    {
                        if constexpr (kind == ContainerKind::Queue)
                        {
                            cells.push(copied(item, type.value));
                        }
                        else
                        {
                            cells.push_back(copied(item, type.value));
                        }
                    }
                }
            });
        value.containerStorage() = std::move(storage);
    }
}
}

bool compatibleHostTypes(const runtime::TypeSchema& source,
                         IrTypeMetadata from,
                         const runtime::TypeSchema& target,
                         IrTypeMetadata to)
{
    auto compatible = runtime::compatibleTypes(source.view(), from, target.view(), to);
    if (compatible)
    {
        return *compatible;
    }
    if (compatible.error().kind == PublicInterfaceErrorKind::ResourceLimit)
    {
        throw std::length_error(compatible.error().message);
    }
    throw std::logic_error(compatible.error().message);
}

VmValue remapHostValue(const VmValue& value,
                       const runtime::TypeSchema& source,
                       const runtime::TypeSchema& target,
                       IrTypeMetadata to)
{
    VmValue result = value; // Existing value/RC/COW semantics, never a borrowed host pointer.
    if (&source != &target)
    {
        std::uint64_t work = std::uint64_t{16} * std::uint64_t{1024} * 1024;
        remap(result, target, to, 0, work);
    }
    return result;
}

std::expected<void, runtime::HostObjectError> checkHostValueRelease(std::span<const VmValue* const> values,
                                                                    const runtime::HostObjectExecution* execution)
{
    struct Cursor
    {
        const VmValue* value;
        std::size_t next;
        std::optional<VmContainerWalker<true>> container;
    };

    if (values.empty())
    {
        return {};
    }
    // Count both roots together. A shared COW container exposes its children
    // only when every reference scheduled for this commit has been dropped.
    runtime::ValueReleasePlan releases(values.front()->managed.resource());
    const auto lastRelease = [&](const auto& owner)
    {
        return releases.releases(owner.get(), static_cast<std::size_t>(owner.use_count()));
    };
    // Match existing host-value depth/work budgets. The common shallow path
    // allocates nothing; unusually broad shared graphs spill before mutation.
    std::array<Cursor, 128> pending;
    std::uint64_t work = std::uint64_t{16} * std::uint64_t{1024} * 1024U;
    for (const auto* value : values)
    {
        std::size_t depth = 1;
        pending[0] = {value, 0, std::nullopt};
        while (depth != 0)
        {
            auto& cursor = pending[depth - 1];
            const auto& current = *cursor.value;
            if (cursor.next == 0)
            {
                if (work == 0)
                {
                    return std::unexpected(runtime::HostObjectError::ResourceLimit);
                }
                --work;
                if (!current.initialized)
                {
                    return std::unexpected(runtime::HostObjectError::InternalFailure);
                }
            }
            const VmValue* child = nullptr;
            switch (current.type)
            {
            case ValueType::Struct:
                if (current.managed.closedLibrary())
                {
                    break;
                }
                if (const auto& owner = current.hostObject())
                {
                    if (lastRelease(owner))
                    {
                        const auto checked = owner->checkRelease(execution);
                        if (!checked)
                        {
                            return std::unexpected(checked.error());
                        }
                    }
                    break;
                }
                [[fallthrough]];
            case ValueType::FixedArray:
            {
                const auto* fields = current.managed.findFields();
                if (!fields)
                {
                    return std::unexpected(runtime::HostObjectError::InternalFailure);
                }
                if (cursor.next < fields->size())
                {
                    child = &(*fields)[cursor.next++];
                }
                break;
            }
            case ValueType::DynamicArray:
                if (!current.dynamicArray())
                {
                    return std::unexpected(runtime::HostObjectError::InternalFailure);
                }
                if (cursor.next == 0 && !lastRelease(current.dynamicArray()))
                {
                    break;
                }
                if (cursor.next < current.dynamicArray()->values.size())
                {
                    child = &current.dynamicArray()->values[cursor.next++];
                }
                break;
            case ValueType::Container:
            case ValueType::ContainerCursor:
            {
                const auto* owner = &current.containerStorage();
                if (current.type == ValueType::ContainerCursor)
                {
                    if (const auto* snapshot = current.managed.findMatrixSnapshot())
                    {
                        owner = &snapshot->owner;
                    }
                    else
                    {
                        const auto& cursorOwner = current.containerCursor();
                        if (!cursorOwner || (cursor.next == 0 && !lastRelease(cursorOwner)))
                        {
                            break;
                        }
                        owner = &cursorOwner->owner();
                    }
                }
                if (!*owner)
                {
                    return std::unexpected(runtime::HostObjectError::InternalFailure);
                }
                if (cursor.next == 0)
                {
                    if (!lastRelease(*owner) || isSetContainerKind((*owner)->kind()))
                    {
                        break;
                    }
                    cursor.container.emplace(**owner);
                }
                ++cursor.next;
                child = cursor.container->next().value;
                break;
            }
            default:
                break;
            }
            if (!child)
            {
                --depth;
            }
            else
            {
                if (depth == pending.size())
                {
                    return std::unexpected(runtime::HostObjectError::ResourceLimit);
                }
                pending[depth++] = {child, 0, std::nullopt};
            }
        }
    }
    return {};
}
}
