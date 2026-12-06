#pragma once

#include "Diagnostics/DiagnosticRegistry.h"
#include "Interop/NativeConfiguration.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace litrity::interop
{

// Private compiler-side probe, not a manifest schema, public ABI or declaration
// importer. A successful check is never permission to emit a foreign call.
enum class NativeHeaderErrorKind : std::uint8_t
{
    InvalidConfiguration,
    InvalidPath,
    MissingPath,
    ToolFailure,
    HeaderRejected,
    ResourceLimitExceeded,
    OutOfMemory,
    InternalFailure,
};

[[nodiscard]] constexpr DiagnosticCode nativeHeaderDiagnosticCode(NativeHeaderErrorKind kind) noexcept
{
    switch (kind)
    {
    case NativeHeaderErrorKind::InvalidConfiguration:
        return DiagnosticCode::InvalidNativeHeaderConfiguration;
    case NativeHeaderErrorKind::InvalidPath:
        return DiagnosticCode::InvalidNativeHeaderPath;
    case NativeHeaderErrorKind::MissingPath:
        return DiagnosticCode::NativeHeaderPathUnavailable;
    case NativeHeaderErrorKind::ToolFailure:
        return DiagnosticCode::NativeHeaderToolFailure;
    case NativeHeaderErrorKind::HeaderRejected:
        return DiagnosticCode::NativeHeaderRejected;
    case NativeHeaderErrorKind::ResourceLimitExceeded:
        return DiagnosticCode::NativeHeaderResourceLimitExceeded;
    case NativeHeaderErrorKind::OutOfMemory:
        return DiagnosticCode::OutOfMemory;
    case NativeHeaderErrorKind::InternalFailure:
        return DiagnosticCode::InternalFailure;
    }
    return DiagnosticCode::InternalFailure;
}

struct NativeHeaderError
{
    NativeHeaderErrorKind kind = NativeHeaderErrorKind::InternalFailure;
    DiagnosticCode code = nativeHeaderDiagnosticCode(kind);
    // Private tool evidence only. Must be normalized before public diagnostics.
    std::string detail;
};

// Lexical resolution only; explicit ../ paths are allowed. Filesystem access
// checks belong to checkNativeHeader, not to this reusable path operation.
[[nodiscard]] std::expected<std::filesystem::path, NativeHeaderError>
resolveNativeHeaderPath(const std::filesystem::path& manifestPath, std::string_view configuredPath) noexcept;

} // namespace litrity::interop
