#pragma once

#include "Interop/HostBindingDescriptor.h"

namespace litrity
{
struct HostModuleBinding
{
    std::string_view name;
    std::uint32_t module = 0;
};

struct HostFunctionLocation
{
    std::uint32_t descriptor = 0;
    std::uint32_t function = 0;
};

struct HostObjectTypeLocation
{
    std::uint32_t descriptor = 0;
    std::uint32_t type = 0;
};

struct HostProjectBindings
{
    explicit HostProjectBindings(std::pmr::memory_resource* resource)
        : descriptors(runtime::ResourceAllocator<interop::HostBindingDescriptor>(resource))
        , functions(runtime::ResourceAllocator<HostFunctionLocation>(resource))
        , objectTypes(runtime::ResourceAllocator<HostObjectTypeLocation>(resource))
    {
    }

    runtime::ResourceVector<interop::HostBindingDescriptor> descriptors;
    // Canonical ordinal query order; indices never borrow an input-file buffer.
    runtime::ResourceVector<HostFunctionLocation> functions;
    runtime::ResourceVector<HostObjectTypeLocation> objectTypes;

    [[nodiscard]] const interop::HostFunctionDescriptor& function(HostFunctionLocation location) const
    {
        return descriptors.at(location.descriptor).functions.at(location.function);
    }

    [[nodiscard]] const interop::HostObjectTypeDescriptor& objectType(HostObjectTypeLocation location) const
    {
        return descriptors.at(location.descriptor).objectTypes.at(location.type);
    }
};

// Decode private, already supplied inputs as one bounded transaction.
[[nodiscard]] std::expected<HostProjectBindings, interop::HostDescriptorError>
readHostProjectBindings(std::span<const std::span<const std::byte>> files,
                        interop::HostDescriptorLimits limits = {}) noexcept;

}
