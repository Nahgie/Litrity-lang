#pragma once

#include "Runtime/ResourceAllocator.h"

#include <array>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

namespace litrity::runtime
{
class HostObjectValue;
}

namespace litrity::detail
{
struct VmValue;
struct VmArrayStorage;
class VmContainerStorage;
class VmContainerCursor;
class VmMapOwnerPath;
class VmClosedLibraryValue;

// Mutually exclusive managed parts of one statically typed VM value. Scalars
// stay unboxed. Definitions follow the complete VmValue in Value.h: invoking
// vector<VmValue> members while VmValue is incomplete is not portable C++.
class VmManagedPayload
{
public:
    using String = std::shared_ptr<const std::pmr::string>;
    using Fields = runtime::ResourceVector<VmValue>;
    using Array = std::shared_ptr<VmArrayStorage>;
    using Container = std::shared_ptr<VmContainerStorage>;
    using Cursor = std::shared_ptr<VmContainerCursor>;
    using MapOwnerPath = std::shared_ptr<VmMapOwnerPath>;
    using Path = runtime::ResourceVector<std::size_t>;
    using HostObject = std::shared_ptr<runtime::HostObjectValue>;
    using ClosedLibrary = std::shared_ptr<VmClosedLibraryValue>;

    struct MatrixSnapshot
    {
        Container owner;
        std::uint64_t generation;
    };

    explicit VmManagedPayload(std::pmr::memory_resource* resource = std::pmr::get_default_resource()) noexcept;
    ~VmManagedPayload();
    [[nodiscard]] static VmManagedPayload forString(std::pmr::memory_resource* resource, String value);
    [[nodiscard]] static VmManagedPayload forReference(std::pmr::memory_resource* resource);
    VmManagedPayload(const VmManagedPayload&);
    VmManagedPayload(VmManagedPayload&&) noexcept;
    VmManagedPayload& operator=(VmManagedPayload&&) noexcept;
    VmManagedPayload& operator=(const VmManagedPayload&);
    void swap(VmManagedPayload&) noexcept;
    void clear() noexcept;
    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept;
    [[nodiscard]] String& string();
    [[nodiscard]] const String& string() const noexcept;
    [[nodiscard]] Array& array();
    [[nodiscard]] const Array& array() const noexcept;
    [[nodiscard]] Array* findArray() noexcept;
    [[nodiscard]] Container& container();
    [[nodiscard]] const Container& container() const noexcept;
    [[nodiscard]] Container* findContainer() noexcept;
    [[nodiscard]] Cursor& cursor();
    [[nodiscard]] const Cursor& cursor() const noexcept;
    void setMatrixSnapshot(Container owner, std::uint64_t generation);
    [[nodiscard]] const MatrixSnapshot* findMatrixSnapshot() const noexcept;
    [[nodiscard]] MapOwnerPath& mapOwnerPath();
    [[nodiscard]] const MapOwnerPath& mapOwnerPath() const noexcept;
    [[nodiscard]] Fields& fields();
    [[nodiscard]] const Fields& fields() const;
    [[nodiscard]] const Fields* findFields() const noexcept;
    [[nodiscard]] Fields* findFields() noexcept;
    [[nodiscard]] Path& path();
    [[nodiscard]] std::span<const std::size_t> path() const;
    [[nodiscard]] Path copyPlainPath() const;
    [[nodiscard]] bool isRootReferencePath(std::pmr::memory_resource* requiredResource = nullptr) const noexcept;
    void resetReferencePath();
    void setRootCoordinates(std::size_t first, std::optional<std::size_t> second);
    [[nodiscard]] bool tryExtendCoordinates(const VmManagedPayload& source, std::size_t index);
    [[nodiscard]] HostObject& hostObject();
    [[nodiscard]] const HostObject& hostObject() const noexcept;
    [[nodiscard]] ClosedLibrary& closedLibrary();
    [[nodiscard]] const ClosedLibrary& closedLibrary() const noexcept;

private:
    struct RootCoordinates
    {
        std::array<std::size_t, 2> indices;
        std::size_t count;

        [[nodiscard]] std::span<const std::size_t> view() const noexcept
        {
            return {indices.data(), count};
        }
    };
    using Storage = std::variant<std::monostate,
                                 String,
                                 Fields,
                                 Array,
                                 Container,
                                 Path,
                                 HostObject,
                                 Cursor,
                                 MapOwnerPath,
                                 ClosedLibrary,
                                 MatrixSnapshot,
                                 RootCoordinates>;
    template <class T, class... Args> T& activate(Args&&... args);
    template <class T> const T& handleOrEmpty() const noexcept;
    void copyFields(const Fields& source);
    void moveOwnedFrom(VmManagedPayload& other) noexcept;
    void clearOwned() noexcept;
    std::pmr::memory_resource* resource_;
    Storage storage_;
};
} // namespace litrity::detail
