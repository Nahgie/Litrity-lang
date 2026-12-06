#pragma once

#include "Runtime/PhysicalSize.h"

#include "Diagnostics/DiagnosticRegistry.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <span>
#include <vector>

namespace litrity
{

using SourceId = std::uint32_t;
inline constexpr SourceId kInvalidSourceId = static_cast<SourceId>(-1);

struct SourceRange
{
    SourceId sourceId = kInvalidSourceId;
    std::size_t beginOffset = 0;
    std::size_t endOffset = 0;

    [[nodiscard]] std::size_t length() const noexcept
    {
        return endOffset >= beginOffset ? endOffset - beginOffset : 0;
    }

    [[nodiscard]] bool isValid() const noexcept
    {
        return sourceId != kInvalidSourceId && beginOffset <= endOffset;
    }
};

struct SourcePosition
{
    std::size_t line = 1;
    std::size_t byteColumn = 1;
};

enum class SourceLoadErrorKind : std::uint8_t
{
    FileSystem = 0,
    ResourceLimitExceeded = 1,
    OutOfMemory = 2,
    InternalFailure = 3,
    Cancelled = 4,
};

[[nodiscard]] constexpr DiagnosticCode sourceLoadDiagnosticCode(SourceLoadErrorKind kind) noexcept
{
    switch (kind)
    {
    case SourceLoadErrorKind::FileSystem:
        return DiagnosticCode::ModuleSourceLoadFailure;
    case SourceLoadErrorKind::ResourceLimitExceeded:
        return DiagnosticCode::SourceResourceLimitExceeded;
    case SourceLoadErrorKind::OutOfMemory:
        return DiagnosticCode::OutOfMemory;
    case SourceLoadErrorKind::InternalFailure:
        return DiagnosticCode::InternalFailure;
    case SourceLoadErrorKind::Cancelled:
        return DiagnosticCode::CompilationCancelled;
    }
    return DiagnosticCode::InternalFailure;
}

struct SourceLoadError
{
    SourceLoadErrorKind kind = SourceLoadErrorKind::FileSystem;
    DiagnosticCode code = sourceLoadDiagnosticCode(kind);
    std::filesystem::path path;
    std::string message;
};

struct SourceManagerLimits
{
    std::size_t maximumSourceBytes = runtime::physicalSizeLimit(std::uint64_t{64} * 1024U * 1024U);
    std::size_t maximumLineIndexBytes = runtime::physicalSizeLimit(std::uint64_t{64} * 1024U * 1024U);
};

// Canonical absolute paths and immutable UTF-8 bytes. Owners outlive the manager.
struct SourceOverlay
{
    std::filesystem::path path;
    std::string_view contents;
};

class SourceManager
{
public:
    explicit SourceManager(SourceManagerLimits limits = {}, std::span<const SourceOverlay> overlays = {})
        : limits_(limits)
        , overlays_(overlays)
    {
    }

    SourceId addSource(std::string path, std::string contents);
    [[nodiscard]] std::optional<SourceId>
    addBundledSource(std::string path, std::string_view contents, const std::stop_token& stop);
    [[nodiscard]] bool isBundled(SourceId sourceId) const noexcept;

    // Cancellation never publishes a partial source or line index. Blocking
    // standard filesystem operations can only observe it before/after the call.
    [[nodiscard]] std::expected<SourceId, SourceLoadError> loadFile(const std::filesystem::path& path,
                                                                    const std::stop_token& stop = {}) noexcept;

    [[nodiscard]] std::string_view path(SourceId sourceId) const noexcept;
    [[nodiscard]] std::string_view contents(SourceId sourceId) const noexcept;
    [[nodiscard]] std::string_view text(SourceRange range) const noexcept;
    [[nodiscard]] std::string_view lineText(SourceId sourceId, std::size_t byteOffset) const noexcept;
    [[nodiscard]] SourcePosition position(SourceId sourceId, std::size_t byteOffset) const noexcept;
    [[nodiscard]] bool contains(SourceId sourceId) const noexcept;
    [[nodiscard]] std::size_t sourceCount() const noexcept;
    [[nodiscard]] bool sourceSizeAllowed(SourceId sourceId) const noexcept;
    [[nodiscard]] std::size_t maximumSourceBytes() const noexcept;

    [[nodiscard]] std::span<const SourceOverlay> overlays() const noexcept
    {
        return overlays_;
    }

    [[nodiscard]] bool hasOverlay(const std::filesystem::path& path) const;

private:
    struct SourceFile
    {
        std::string path;
        std::string contents;
        std::vector<std::size_t> lineStarts;
        bool bundled = false;
    };

    [[nodiscard]] std::optional<SourceId>
    addSourceIfActive(std::string&& path, std::string&& contents, const std::stop_token& stop);

    std::deque<SourceFile> sources_;
    SourceManagerLimits limits_;
    std::span<const SourceOverlay> overlays_;
};

} // namespace litrity
