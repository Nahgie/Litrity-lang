#pragma once

#include "Runtime/PhysicalSize.h"

#include "Compiler/TypedIR.h"

#include <expected>
#include <cstdint>

namespace litrity
{
struct HostImportEncodingLimits
{
    std::size_t maximumBytes = runtime::physicalSizeLimit(std::uint64_t{16} * 1024U * 1024U);
    std::uint32_t maximumBindings = 65536;
    std::uint32_t maximumParameters = 1024;
    std::size_t maximumStringBytes = runtime::physicalSizeLimit(std::uint64_t{16} * 1024U * 1024U);
    std::pmr::memory_resource* resource = std::pmr::get_default_resource();
};
enum class HostImportEncodingError : std::uint8_t
{
    Malformed,
    Unsupported,
    ResourceLimit,
    OutOfMemory,
    InternalFailure
};

// Only structural transport: exact signature/type/effect compatibility is the
// verifier's job. Zero bindings has no section; an encoded zero-count section
// is non-canonical and rejects. No registration or execution occurs here.
[[nodiscard]] std::expected<std::size_t, HostImportEncodingError>
hostImportsEncodedSize(std::span<const IrHostBinding> bindings, HostImportEncodingLimits limits = {}) noexcept;
[[nodiscard]] std::expected<runtime::ResourceVector<std::byte>, HostImportEncodingError>
encodeHostImports(std::span<const IrHostBinding> bindings, HostImportEncodingLimits limits = {}) noexcept;
[[nodiscard]] std::expected<runtime::ResourceVector<IrHostBinding>, HostImportEncodingError>
decodeHostImports(std::span<const std::byte> bytes, HostImportEncodingLimits limits = {}) noexcept;
}
