#pragma once

#include "Runtime/PhysicalSize.h"
#include "Interop/NativeDeclarations.h"
#include "Interop/NativeReturn.h"

#include <span>
#include <cstdint>
#include <limits>

namespace litrity
{
class JsonDocument;
}

namespace litrity::interop
{
enum class NativeConnectionKind : std::uint8_t
{
    Scalar,
    Reference,
    Text,
    Buffer,
    Length,
};

enum class NativeConnectionAccess : std::uint8_t
{
    Read,
    ReadWrite,
    Write,
};

enum class NativeConnectionEncoding : std::uint8_t
{
    None,
    Utf8,
    Utf16,
};

struct NativeConnectionParameter
{
    NativeConnectionKind kind = NativeConnectionKind::Scalar;
    NativeConnectionAccess access = NativeConnectionAccess::Read;
    NativeConnectionEncoding encoding = NativeConnectionEncoding::None;
    bool terminated = false;
    // Only Length uses source; it identifies the foreign text/buffer parameter.
    std::uint32_t source = std::numeric_limits<std::uint32_t>::max();
    bool operator==(const NativeConnectionParameter&) const = default;
};

struct NativeConnectionFunction
{
    std::string name;
    std::string prototype;
    std::uint32_t parameterOffset = 0;
    std::uint32_t parameterCount = 0;
    std::uint32_t result = std::numeric_limits<std::uint32_t>::max();
};

static_assert(kMaximumNativeParameters < (+std::numeric_limits<std::uint16_t>::max()));

struct NativeConnectionResult
{
    NativeReturnOwnership ownership = NativeReturnOwnership::Borrowed;
    NativeConnectionEncoding encoding = NativeConnectionEncoding::Utf8;
    // Foreign writable integer-reference parameter; UINT16_MAX selects a NUL scan.
    std::uint16_t lengthParameter = (+std::numeric_limits<std::uint16_t>::max());
    std::uint32_t maximumCodeUnits = 0;
    std::string releaseName;
    std::string releasePrototype;
    bool operator==(const NativeConnectionResult&) const = default;
};

struct NativeConnection
{
    std::string target;
    // Canonical name/prototype order, independent of JSON member/list order.
    std::vector<NativeConnectionFunction> functions;
    // One bounded table; function ranges survive moves and canonical sorting.
    std::vector<NativeConnectionParameter> parameters;
    // Only explicit text returns occupy this table; scalar functions use no row.
    std::vector<NativeConnectionResult> results;
};

inline constexpr std::size_t kMaximumNativeConnectionBytes =
    ::litrity::runtime::physicalSizeLimit(std::uint64_t{1024} * 1024U);
inline constexpr std::size_t kMaximumNativeConnectionFunctions = 4096;
inline constexpr std::size_t kMaximumNativeConnectionParameters = 65536;

// Metadata is a provider assertion, not permission to load or call foreign code.
// Parsing owns its result and never retains the JSON buffer or Clang objects.
[[nodiscard]] std::expected<NativeConnection, NativeHeaderError> readNativeConnection(std::string_view json) noexcept;
// Reuse the prepared artifact's parsed document without reparsing or retaining it.
[[nodiscard]] std::expected<NativeConnection, NativeHeaderError> readNativeConnection(const JsonDocument& json,
                                                                                      std::uint32_t root) noexcept;
[[nodiscard]] std::expected<NativeConnection, NativeHeaderError> loadNativeConnection(
    const std::filesystem::path& manifest, std::string_view configuredPath, std::string_view target) noexcept;
// Optional output identifies exact release-helper declarations after success;
// its size is zero or the complete declaration count. Ignore it on failure.
[[nodiscard]] std::expected<void, NativeHeaderError>
validateNativeConnection(const NativeConnection& connection,
                         std::string_view target,
                         const NativeDeclarationSet& declarations,
                         std::span<std::uint8_t> releaseDeclarations = {}) noexcept;
} // namespace litrity::interop
