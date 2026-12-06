#pragma once

#include <cstdint>
#include "Runtime/TypeSchema.h"
#include "Runtime/OperationFailure.h"

#include <memory>

namespace litrity::runtime
{
struct HostOwnershipLimits
{
    std::uint64_t maximumWork = std::uint64_t{4} * std::uint64_t{1024} * 1024U;
    std::uint64_t maximumScratchBytes = std::uint64_t{64} * std::uint64_t{1024} * 1024U;
};

// Derived from verified type tables, never trusted serialized flags. Recursive
// container graphs propagate host ownership without recursive traversal.
class HostOwnershipTypes
{
public:
    explicit HostOwnershipTypes(std::pmr::memory_resource* resource) noexcept
        : flags_(nullptr, FlagsDeleter{resource})
    {
    }

    [[nodiscard]] bool containsUnique(IrTypeMetadata type) const noexcept;
    [[nodiscard]] bool containsHost(IrTypeMetadata type) const noexcept;
    [[nodiscard]] std::uint8_t requiredExecutors(IrTypeMetadata type) const noexcept;

    [[nodiscard]] bool empty() const noexcept
    {
        return !flags_;
    }

    [[nodiscard]] bool hasUnique() const noexcept
    {
        return unique_;
    }

    [[nodiscard]] std::size_t storageBytes() const noexcept
    {
        return flags_ ? flags_.get_deleter().count : 0;
    }

    [[nodiscard]] std::uint64_t workUnits() const noexcept
    {
        return work_;
    }

    [[nodiscard]] static std::expected<HostOwnershipTypes, OperationFailure>
    build(const TypedProgram& types, std::pmr::memory_resource* resource, HostOwnershipLimits limits = {}) noexcept;
    [[nodiscard]] static std::expected<HostOwnershipTypes, OperationFailure>
    build(TypeSchemaView types, std::pmr::memory_resource* resource, HostOwnershipLimits limits = {}) noexcept;

private:
    struct FlagsDeleter
    {
        std::pmr::memory_resource* resource;
        std::size_t count = 0;

        void operator()(std::uint8_t* data) const noexcept
        {
            std::destroy_n(data, count);
            std::pmr::polymorphic_allocator<std::uint8_t>{resource}.deallocate(data, count);
        }
    };
    template <class Types>
    [[nodiscard]] static std::expected<HostOwnershipTypes, OperationFailure>
    buildTypes(const Types& types, std::pmr::memory_resource* resource, HostOwnershipLimits limits) noexcept;
    [[nodiscard]] std::uint32_t index(IrTypeMetadata type) const noexcept;
    [[nodiscard]] std::uint8_t flags(IrTypeMetadata type) const noexcept;
    // Exact-size retained flags move with their external allocator, not scratch.
    std::unique_ptr<std::uint8_t[], FlagsDeleter> flags_;
    std::uint32_t structures_ = 0;
    std::uint32_t arrays_ = 0;
    std::uint32_t containers_ = 0;
    std::uint64_t work_ = 0;
    bool unique_ = false;
};
}
