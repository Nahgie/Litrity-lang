#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/HostObjects.h"
#include "Runtime/ResourceAllocator.h"
#include "VM/ScalarPayload.h"
#include "VM/ManagedPayload.h"
#include <cstddef>
#include <memory>
#include <memory_resource>
#include <optional>
#include <algorithm>
#include <type_traits>

namespace litrity::detail
{
struct VmArrayStorage;
class VmContainerStorage;

// Private interpreter storage, never a host ABI or on-disk representation.
struct VmValue
{
    ValueType type = ValueType::Invalid;
    bool initialized = false;
    bool referenceGlobal = false;
    IrEnumId enumType = kInvalidIrEnumId;
    IrStructId structType = kInvalidIrStructId;
    IrArrayId arrayType = kInvalidIrArrayId;
    IrContainerId containerType = kInvalidIrContainerId;
    IrReferenceId referenceType = kInvalidIrReferenceId;
    VmScalarPayload scalar;
    std::size_t referenceFrame = static_cast<std::size_t>(-1);
    std::uint32_t referenceStorage = 0;
    VmManagedPayload managed;

    void endLifetime() noexcept
    {
        // Keep static type and allocation provenance for a later definition.
        // Empty and partially constructed registers are valid cleanup inputs.
        initialized = false;
        managed.clear();
        scalar = VmScalarPayload{};
        referenceGlobal = false;
        referenceFrame = static_cast<std::size_t>(-1);
        referenceStorage = 0;
    }

    [[nodiscard]] VmManagedPayload::String& stringValue()
    {
        return managed.string();
    }

    [[nodiscard]] const VmManagedPayload::String& stringValue() const noexcept
    {
        return managed.string();
    }

    [[nodiscard]] VmManagedPayload::Fields& fields()
    {
        return managed.fields();
    }

    [[nodiscard]] const VmManagedPayload::Fields& fields() const
    {
        return managed.fields();
    }

    [[nodiscard]] VmManagedPayload::Array& dynamicArray()
    {
        return managed.array();
    }

    [[nodiscard]] const VmManagedPayload::Array& dynamicArray() const noexcept
    {
        return managed.array();
    }

    [[nodiscard]] VmManagedPayload::Container& containerStorage()
    {
        return managed.container();
    }

    [[nodiscard]] const VmManagedPayload::Container& containerStorage() const noexcept
    {
        return managed.container();
    }

    [[nodiscard]] VmManagedPayload::Cursor& containerCursor()
    {
        return managed.cursor();
    }

    [[nodiscard]] const VmManagedPayload::Cursor& containerCursor() const noexcept
    {
        return managed.cursor();
    }

    [[nodiscard]] VmManagedPayload::Path& referencePath()
    {
        return managed.path();
    }

    [[nodiscard]] std::span<const std::size_t> referencePath() const
    {
        return managed.path();
    }

    [[nodiscard]] VmManagedPayload::HostObject& hostObject()
    {
        return managed.hostObject();
    }

    [[nodiscard]] const VmManagedPayload::HostObject& hostObject() const noexcept
    {
        return managed.hostObject();
    }
};

struct VmArrayStorage
{
    // A fallible empty constructor lets checked-iterator proxy allocation failures propagate.
    explicit VmArrayStorage(std::pmr::memory_resource* resource)
        : values(std::size_t{0}, runtime::ResourceAllocator<VmValue>(resource))
    {
    }

    runtime::ResourceVector<VmValue> values;
};

// Only implicit map-value mutation creates this provenance. Every lookup key
// is captured by value before later expressions execute; weak identities and
// structural generations reject redirection to a replaced same-key entry.
class VmMapOwnerStep
{
public:
    VmManagedPayload::Path prefix;
    VmValue key;
    std::weak_ptr<const std::byte> owner;
    std::uint64_t generation = 0;
};

class VmMapOwnerPath
{
public:
    explicit VmMapOwnerPath(const VmValue& source)
        : root(source)
        , steps(runtime::ResourceAllocator<VmMapOwnerStep>(source.managed.resource()))
        , tail(runtime::ResourceAllocator<std::size_t>(source.managed.resource()))
    {
    }

    VmValue root;
    runtime::ResourceVector<VmMapOwnerStep> steps;
    VmManagedPayload::Path tail;
};

// Keep definitions after VmValue is complete. This ordering is required by
// std::vector's incomplete-element rules and checked by the Clang fuzz build.
inline VmManagedPayload::VmManagedPayload(std::pmr::memory_resource* resource) noexcept
    : resource_(resource)
{
}

inline VmManagedPayload::~VmManagedPayload()
{
    // Scalar and shallow handles retain their ordinary member destruction.
    // Only compound owners need the stack-bounded disposal path.
    if (!empty() && (std::holds_alternative<Fields>(storage_) || std::holds_alternative<Array>(storage_) ||
                     std::holds_alternative<Container>(storage_) || std::holds_alternative<MapOwnerPath>(storage_)))
    {
        clearOwned();
    }
}

inline VmManagedPayload::VmManagedPayload(const VmManagedPayload& other)
    : resource_(other.resource_)
{
    if (const auto* fields = other.findFields())
    {
        copyFields(*fields);
        return;
    }
    // Fields need the stack-bounded deep copy above. Other alternatives can
    // construct directly in the empty variant, without a temporary owner.
    storage_ = other.storage_;
}

inline VmManagedPayload::VmManagedPayload(VmManagedPayload&&) noexcept = default;

inline VmManagedPayload& VmManagedPayload::operator=(VmManagedPayload&& other) noexcept
{
    if (this != &other)
    {
        if (empty() && other.empty())
        {
            // Scalar returns/adoption own no payload. Preserve allocator
            // provenance without constructing and swapping empty variants.
            resource_ = other.resource_;
            return *this;
        }
        moveOwnedFrom(other);
    }
    return *this;
}

inline VmManagedPayload& VmManagedPayload::operator=(const VmManagedPayload& other)
{
    if (this == &other)
    {
        return *this;
    }
    if (empty() && other.empty())
    {
        resource_ = other.resource_;
        return *this;
    }
    if (empty() && !other.findFields())
    {
        // An empty destination has no owner to retire or source descendant to
        // protect. Handle copies cannot fail. Path copies retain variant's
        // prepare/commit guarantee because their move construction is noexcept.
        static_assert(std::is_nothrow_move_constructible_v<Path>);
        storage_ = other.storage_;
        resource_ = other.resource_;
        return *this;
    }
    auto* destination = std::get_if<Fields>(&storage_);
    const auto* source = std::get_if<Fields>(&other.storage_);
    if (destination && source && resource_ == other.resource_ &&
        destination->get_allocator() == source->get_allocator() && destination->size() == source->size())
    {
        const auto scalarOnly = [](const VmValue& value)
        {
            return value.managed.empty();
        };
        // Neither vector can contain the other. Every element assignment is
        // allocation-free, so reuse preserves the prepare/commit guarantee.
        if (std::all_of(source->begin(), source->end(), scalarOnly) &&
            std::all_of(destination->begin(), destination->end(), scalarOnly))
        {
            std::copy(source->begin(), source->end(), destination->begin());
            return *this;
        }
    }
    // Prepare/commit preserves the destination and owner if a deep copy fails.
    VmManagedPayload prepared(other);
    swap(prepared);
    return *this;
}

inline VmManagedPayload VmManagedPayload::forString(std::pmr::memory_resource* resource, String value)
{
    VmManagedPayload result(resource);
    result.string() = std::move(value);
    return result;
}

inline VmManagedPayload VmManagedPayload::forReference(std::pmr::memory_resource* resource)
{
    VmManagedPayload result(resource);
    static_cast<void>(result.path());
    return result;
}

inline void VmManagedPayload::swap(VmManagedPayload& other) noexcept
{
    std::swap(resource_, other.resource_);
    storage_.swap(other.storage_);
}

inline void VmManagedPayload::clear() noexcept
{
    if (empty())
    {
        return;
    }
    if (std::holds_alternative<Fields>(storage_) || std::holds_alternative<Array>(storage_) ||
        std::holds_alternative<Container>(storage_) || std::holds_alternative<MapOwnerPath>(storage_))
    {
        clearOwned();
        return;
    }
    storage_.emplace<std::monostate>();
}

inline bool VmManagedPayload::empty() const noexcept
{
    return storage_.index() == 0;
}

inline std::pmr::memory_resource* VmManagedPayload::resource() const noexcept
{
    return resource_;
}

template <class T, class... Args> T& VmManagedPayload::activate(Args&&... args)
{
    if (auto* value = std::get_if<T>(&storage_))
    {
        return *value;
    }
    if (!empty())
    {
        throw std::logic_error("incompatible VM managed payload access");
    }
    return storage_.emplace<T>(std::forward<Args>(args)...);
}

template <class T> const T& VmManagedPayload::handleOrEmpty() const noexcept
{
    if (const auto* value = std::get_if<T>(&storage_))
    {
        return *value;
    }
    // Only shared_ptr alternatives use this allocation-free empty sentinel.
    static const T kEmpty;
    return kEmpty;
}

inline VmManagedPayload::String& VmManagedPayload::string()
{
    return activate<String>();
}

inline const VmManagedPayload::String& VmManagedPayload::string() const noexcept
{
    return handleOrEmpty<String>();
}

inline VmManagedPayload::Array& VmManagedPayload::array()
{
    return activate<Array>();
}

inline const VmManagedPayload::Array& VmManagedPayload::array() const noexcept
{
    return handleOrEmpty<Array>();
}

inline VmManagedPayload::Array* VmManagedPayload::findArray() noexcept
{
    return std::get_if<Array>(&storage_);
}

inline VmManagedPayload::Container& VmManagedPayload::container()
{
    return activate<Container>();
}

inline const VmManagedPayload::Container& VmManagedPayload::container() const noexcept
{
    return handleOrEmpty<Container>();
}

inline VmManagedPayload::Container* VmManagedPayload::findContainer() noexcept
{
    return std::get_if<Container>(&storage_);
}

inline VmManagedPayload::Cursor& VmManagedPayload::cursor()
{
    return activate<Cursor>();
}

inline const VmManagedPayload::Cursor& VmManagedPayload::cursor() const noexcept
{
    return handleOrEmpty<Cursor>();
}

inline void VmManagedPayload::setMatrixSnapshot(Container owner, std::uint64_t generation)
{
    storage_.emplace<MatrixSnapshot>(std::move(owner), generation);
}

inline const VmManagedPayload::MatrixSnapshot* VmManagedPayload::findMatrixSnapshot() const noexcept
{
    return std::get_if<MatrixSnapshot>(&storage_);
}

inline VmManagedPayload::MapOwnerPath& VmManagedPayload::mapOwnerPath()
{
    return activate<MapOwnerPath>();
}

inline const VmManagedPayload::MapOwnerPath& VmManagedPayload::mapOwnerPath() const noexcept
{
    return handleOrEmpty<MapOwnerPath>();
}

inline VmManagedPayload::Fields& VmManagedPayload::fields()
{
    return activate<Fields>(runtime::ResourceAllocator<VmValue>(resource_));
}

inline const VmManagedPayload::Fields& VmManagedPayload::fields() const
{
    return std::get<Fields>(storage_);
}

inline const VmManagedPayload::Fields* VmManagedPayload::findFields() const noexcept
{
    return std::get_if<Fields>(&storage_);
}

inline VmManagedPayload::Fields* VmManagedPayload::findFields() noexcept
{
    return std::get_if<Fields>(&storage_);
}

inline VmManagedPayload::Path& VmManagedPayload::path()
{
    if (auto* mapped = std::get_if<MapOwnerPath>(&storage_); mapped && *mapped)
    {
        return (*mapped)->tail;
    }
    if (const auto* coordinates = std::get_if<RootCoordinates>(&storage_))
    {
        const auto saved = *coordinates;
        const auto indices = saved.view();
        try
        {
            return storage_.emplace<Path>(
                indices.begin(), indices.end(), runtime::ResourceAllocator<std::size_t>(resource_));
        }
        catch (...)
        {
            storage_.emplace<RootCoordinates>(saved);
            throw;
        }
    }
    return activate<Path>(std::size_t{0}, runtime::ResourceAllocator<std::size_t>(resource_));
}

inline std::span<const std::size_t> VmManagedPayload::path() const
{
    if (const auto* coordinates = std::get_if<RootCoordinates>(&storage_))
    {
        return coordinates->view();
    }
    if (const auto* mapped = std::get_if<MapOwnerPath>(&storage_); mapped && *mapped)
    {
        return (*mapped)->tail;
    }
    return std::get<Path>(storage_);
}

inline VmManagedPayload::Path VmManagedPayload::copyPlainPath() const
{
    if (const auto* coordinates = std::get_if<RootCoordinates>(&storage_))
    {
        const auto indices = coordinates->view();
        return Path(indices.begin(), indices.end(), runtime::ResourceAllocator<std::size_t>(resource_));
    }
    return std::get<Path>(storage_);
}

inline bool VmManagedPayload::isRootReferencePath(std::pmr::memory_resource* requiredResource) const noexcept
{
    const auto* path = std::get_if<Path>(&storage_);
    return path && path->empty() && (!requiredResource || path->get_allocator().resource() == requiredResource);
}

inline void VmManagedPayload::resetReferencePath()
{
    if (auto* existing = std::get_if<Path>(&storage_))
    {
        existing->clear();
        return;
    }
    clear();
    static_cast<void>(path());
}

inline void VmManagedPayload::setRootCoordinates(std::size_t first, std::optional<std::size_t> second)
{
    clear();
    storage_.emplace<RootCoordinates>(RootCoordinates{{first, second.value_or(0)}, second ? 2U : 1U});
}

inline bool VmManagedPayload::tryExtendCoordinates(const VmManagedPayload& source, std::size_t index)
{
    if (const auto* coordinates = std::get_if<RootCoordinates>(&source.storage_))
    {
        if (coordinates->count == 1 && source.resource_ == resource_)
        {
            setRootCoordinates(coordinates->indices[0], index);
            return true;
        }
    }
    else if (const auto* path = std::get_if<Path>(&source.storage_);
             path && path->size() <= 1 && path->get_allocator().resource() == resource_)
    {
        if (path->empty())
        {
            setRootCoordinates(index, std::nullopt);
        }
        else
        {
            setRootCoordinates(path->front(), index);
        }
        return true;
    }
    return false;
}

inline void copyVmReferencePath(VmValue& destination, const VmValue& source)
{
    const auto& mapped = source.managed.mapOwnerPath();
    if (mapped)
    {
        auto copy = std::allocate_shared<VmMapOwnerPath>(
            std::pmr::polymorphic_allocator<VmMapOwnerPath>(source.managed.resource()), *mapped);
        destination.managed.clear();
        destination.managed.mapOwnerPath() = std::move(copy);
    }
    else
    {
        auto copy = source.managed.copyPlainPath();
        destination.managed.clear();
        destination.referencePath() = std::move(copy);
    }
}

inline void extendVmReferencePath(VmValue& destination, const VmValue& source, std::size_t index)
{
    if (!destination.managed.tryExtendCoordinates(source.managed, index))
    {
        // A longer or mapped path retains its allocator and lookup identities.
        copyVmReferencePath(destination, source);
        destination.referencePath().push_back(index);
    }
}

inline VmManagedPayload::HostObject& VmManagedPayload::hostObject()
{
    return activate<HostObject>();
}

inline const VmManagedPayload::HostObject& VmManagedPayload::hostObject() const noexcept
{
    return handleOrEmpty<HostObject>();
}

inline VmManagedPayload::ClosedLibrary& VmManagedPayload::closedLibrary()
{
    return activate<ClosedLibrary>();
}

inline const VmManagedPayload::ClosedLibrary& VmManagedPayload::closedLibrary() const noexcept
{
    return handleOrEmpty<ClosedLibrary>();
}

// Keep key admission independent of the ordered/hash storage strategy. Nominal
// identity and initialization are checked by the operation's typed boundary.
[[nodiscard]] inline bool isCanonicalMapKey(const VmValue& key) noexcept
{
    if (isIntegerType(key.type))
    {
        const auto width = integerBitWidth(key.type);
        return width != 0 && width <= 64;
    }
    return key.type == ValueType::Char || (key.type == ValueType::String && key.stringValue() != nullptr);
}

[[nodiscard]] std::uint64_t stringMapKeyHash(std::string_view text) noexcept;
[[nodiscard]] std::optional<std::uint64_t> canonicalMapKeyHash(const VmValue& key) noexcept;

[[nodiscard]] inline IrTypeMetadata valueMetadata(const VmValue& value) noexcept
{
    return {.type = value.type,
            .enumType = value.enumType,
            .structType = value.structType,
            .arrayType = value.arrayType,
            .containerType = value.containerType,
            .referenceType = value.referenceType};
}

// Neither side is arbitrary host memory: these are independently verified
// program type tables, with a fixed work/depth budget for boundary matching.
[[nodiscard]] bool compatibleHostTypes(const runtime::TypeSchema& source,
                                       IrTypeMetadata from,
                                       const runtime::TypeSchema& target,
                                       IrTypeMetadata to);
[[nodiscard]] VmValue remapHostValue(const VmValue& value,
                                     const runtime::TypeSchema& source,
                                     const runtime::TypeSchema& target,
                                     IrTypeMetadata to);
// Joined replacement may release every old opaque leaf. Check cleanup authority
// before committing either the reference or its readable callback snapshot.
[[nodiscard]] std::expected<void, runtime::HostObjectError>
checkHostValueRelease(std::span<const VmValue* const> values, const runtime::HostObjectExecution* execution);
}
