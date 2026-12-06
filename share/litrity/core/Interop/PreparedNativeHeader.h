#pragma once

#include "Interop/NativeConnection.h"

#include <array>
#include <optional>

namespace litrity::interop
{
// Compiler-owned prepared connection artifact. It asserts declarations; only
// an exact statically compiled adapter grants execution. No frontend/process,
// native address, VM registration API or automatic header analysis is implied.
struct PreparedNativeHeader
{
    std::string target;
    std::array<char, 64> headerHash{};
    std::array<char, 64> configurationHash{};
    NativeDeclarationSet declarations;
    std::optional<NativeConnection> connection;
};

[[nodiscard]] std::expected<std::array<char, 64>, NativeHeaderError>
nativeHeaderHash(const std::filesystem::path& path) noexcept;
[[nodiscard]] std::array<char, 64> nativeConfigurationHash(const NativeHeaderConfiguration& header) noexcept;
[[nodiscard]] std::expected<void, NativeHeaderError>
validatePreparedNativeHeader(const PreparedNativeHeader& header) noexcept;
// Derives call-borrowed scalar-reference rules from typed declarations. Pointer
// extent, encoding and ownership are never guessed. Failure preserves the
// previous connection; scalar-only success needs no connection table.
[[nodiscard]] std::expected<void, NativeHeaderError> inferNativeTypeContracts(PreparedNativeHeader& header) noexcept;
[[nodiscard]] std::expected<std::string, NativeHeaderError>
writePreparedNativeHeader(const PreparedNativeHeader& header) noexcept;
[[nodiscard]] std::expected<PreparedNativeHeader, NativeHeaderError>
readPreparedNativeHeader(std::string_view input) noexcept;
[[nodiscard]] std::expected<PreparedNativeHeader, NativeHeaderError> loadPreparedNativeHeader(
    const std::filesystem::path& manifest, const NativeHeaderConfiguration& header, std::string_view target) noexcept;
}
