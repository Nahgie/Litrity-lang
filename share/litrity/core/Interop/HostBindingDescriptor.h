#pragma once

#include <cstdint>
#include "Runtime/PhysicalSize.h"
#include "Interop/HostSignature.h"
#include "Interop/HostEffects.h"

#include <span>

namespace litrity::interop
{
// The input is a parsed canonical signature. Its result type does not
// distinguish overloads, even when the signatures have different providers.
[[nodiscard]] inline std::string_view hostCallKey(std::string_view signature) noexcept
{
    return signature.substr(0, signature.find(")->") + 1);
}

struct HostFunctionDescriptor
{
    ParsedHostSignature signature;
    std::uint32_t effects = 0;
    HostExecutor executor = HostExecutor::Caller;
};

struct HostObjectTypeDescriptor
{
    explicit HostObjectTypeDescriptor(std::pmr::memory_resource* resource)
        : module(runtime::ResourceAllocator<char>(resource))
        , name(runtime::ResourceAllocator<char>(resource))
    {
    }

    runtime::ResourceString module;
    runtime::ResourceString name;
    bool immutable = false;
    HostExecutor executor = HostExecutor::Caller;
};

struct HostBindingDescriptor
{
    explicit HostBindingDescriptor(std::pmr::memory_resource* resource)
        : provider(runtime::ResourceAllocator<char>(resource))
        , functions(runtime::ResourceAllocator<HostFunctionDescriptor>(resource))
        , objectTypes(runtime::ResourceAllocator<HostObjectTypeDescriptor>(resource))
    {
    }

    runtime::ResourceString provider;
    runtime::ResourceVector<HostFunctionDescriptor> functions;
    runtime::ResourceVector<HostObjectTypeDescriptor> objectTypes;
};

struct HostDescriptorLimits
{
    std::size_t maximumBytes = ::litrity::runtime::physicalSizeLimit(std::uint64_t{16} * std::uint64_t{1024} * 1024U);
    std::uint32_t maximumFunctions = 65536;
    std::uint32_t maximumTotalTypes = 262144;
    std::uint32_t maximumObjectTypes = 65536;
    HostSignatureLimits signature;
};
enum class HostDescriptorError : std::uint8_t
{
    Malformed,
    UnsupportedVersion,
    InvalidProvider,
    InvalidSignature,
    InvalidEffect,
    DuplicateBinding,
    NonCanonicalOrder,
    ResourceLimit,
    OutOfMemory,
    InternalFailure,
    InvalidType,
};

// Owned bounded transport. Neither function performs source resolution,
// registration, permission granting or execution. No input buffer is retained.
[[nodiscard]] std::expected<HostBindingDescriptor, HostDescriptorError>
readHostDescriptor(std::span<const std::byte> bytes, HostDescriptorLimits limits = {}) noexcept;
[[nodiscard]] std::expected<runtime::ResourceVector<std::byte>, HostDescriptorError>
writeHostDescriptor(const HostBindingDescriptor& descriptor, HostDescriptorLimits limits = {}) noexcept;
}
