#pragma once

#include "CLI/CliGuard.h"
#include "Compiler/Diagnostics.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>

namespace litrity
{
enum class CompileFailureKind : std::uint8_t;
}

namespace litrity::cli
{

// Owns source bytes and diagnostics through final rendering, including failures.
class DiagnosticOutput
{
public:
    SourceManager sources;
    DiagnosticSink diagnostics;
    std::filesystem::path projectRoot;
    std::string_view command;
    std::string_view destination;
    bool json = false;
    bool programReturned = false;
    bool cancelled = false;

    void error(std::string message, DiagnosticCode code, SourceRange range = {});
    void usageError(std::string message);
    [[nodiscard]] std::int32_t
    internalFailure(InternalFailureReason reason = InternalFailureReason::InternalFailure) noexcept;
    [[nodiscard]] std::int32_t finish(std::int32_t exitCode) noexcept;
    void render(std::ostream& output, std::int32_t exitCode) const;
    [[nodiscard]] std::int32_t compileExitCode(CompileFailureKind kind) noexcept;
    // The originating stage has already retained its exact diagnostic.
    [[nodiscard]] std::int32_t reportedCompileExitCode(CompileFailureKind kind) noexcept;
    // Private transfer between the native build helper and the invoking CLI.
    void writeBuildReport(const std::filesystem::path& path, std::int32_t status) const;
    [[nodiscard]] std::optional<std::int32_t> adoptBuildReport(const std::filesystem::path& path, bool failed);

private:
    void renderRecords(std::ostream& output) const;
    mutable std::optional<std::ifstream> forwardedRecords_;
    std::streamoff forwardedOffset_ = 0;
    std::streamoff forwardedSize_ = 0;
    std::size_t forwardedErrors_ = 0;
    std::size_t forwardedWarnings_ = 0;
    std::size_t forwardedPromoted_ = 0;
    std::optional<InternalFailureReason> internalFailure_;
};

} // namespace litrity::cli
