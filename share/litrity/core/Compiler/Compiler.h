#pragma once

#include "Bytecode/Bytecode.h"
#include "Bytecode/BytecodeFile.h"
#include "Compiler/Diagnostics.h"
#include "Compiler/Project.h"
#include "Compiler/PublicInterface.h"
#include "Compiler/SourceManager.h"
#include "Compiler/TypedIR.h"

#include <expected>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string_view>

namespace litrity
{
class EditorIndex;
class EditorTokenCache;

enum class CompileFailureKind : std::uint8_t
{
    SourceDiagnostics = 1,
    ResourceLimitExceeded = 2,
    OutOfMemory = 3,
    InternalFailure = 4,
    EnvironmentFailure = 5,
    Cancelled = 6,
};

[[nodiscard]] constexpr DiagnosticCode compileFailureDiagnosticCode(CompileFailureKind kind) noexcept
{
    switch (kind)
    {
    case CompileFailureKind::SourceDiagnostics:
        return DiagnosticCode::InternalFailure;
    case CompileFailureKind::ResourceLimitExceeded:
        return DiagnosticCode::CompilerResourceLimitExceeded;
    case CompileFailureKind::OutOfMemory:
        return DiagnosticCode::OutOfMemory;
    case CompileFailureKind::InternalFailure:
        return DiagnosticCode::InternalFailure;
    case CompileFailureKind::EnvironmentFailure:
        return DiagnosticCode::CompilerEnvironmentFailure;
    case CompileFailureKind::Cancelled:
        return DiagnosticCode::CompilationCancelled;
    }
    return DiagnosticCode::InternalFailure;
}

struct CompileFailure
{
    CompileFailureKind kind = CompileFailureKind::SourceDiagnostics;
};

// Internal build inputs. Overrides replace only Native configuration and never
// rewrite a manifest. Keys identify the canonical declaring manifest path.
struct NativeProjectConfigurationOverride
{
    std::filesystem::path manifestPath;
    interop::NativeProjectConfiguration configuration;
};

// Private typed dependency inputs for compiler integrations. The public manifest
// grammar never reads these edges. Only the matching manifest's dependencies
// are replaced; its source paths, kind and other settings still come from disk.
struct ProjectDependencyOverride
{
    std::filesystem::path manifestPath;
    std::vector<ProjectDependency> dependencies;
};

struct NativeProjectBuildDiscovery
{
    // Root first, then its unique project dependency closure. Native header,
    // source and search paths are resolved relative to their declaring project.
    std::vector<ProjectManifest> projects;
    std::vector<std::filesystem::path> sources;
};

[[nodiscard]] std::expected<NativeProjectBuildDiscovery, CompileFailure>
discoverNativeProjectBuild(SourceManager& sourceManager,
                           const ProjectManifest& project,
                           DiagnosticSink& diagnostics,
                           std::stop_token stop = {}) noexcept;

[[nodiscard]] std::expected<BytecodeProgram, CompileFailure>
compileSource(SourceManager& sourceManager, SourceId sourceId, DiagnosticSink& diagnostics) noexcept;

[[nodiscard]] std::expected<BytecodeProgram, CompileFailure>
compileModuleTree(SourceManager& sourceManager,
                  SourceId entrySourceId,
                  const std::filesystem::path& sourceRoot,
                  DiagnosticSink& diagnostics,
                  bool requireEntry = true,
                  std::string_view entryModuleName = {}) noexcept;

[[nodiscard]] std::expected<BytecodeProgram, CompileFailure> compileLibrary(SourceManager& sourceManager,
                                                                            const std::filesystem::path& sourceRoot,
                                                                            DiagnosticSink& diagnostics) noexcept;

[[nodiscard]] std::expected<BytecodeProgram, CompileFailure>
compileProject(SourceManager& sourceManager,
               const ProjectManifest& project,
               DiagnosticSink& diagnostics,
               std::span<const NativeProjectConfigurationOverride> overrides = {},
               std::span<const ProjectDependencyOverride> dependencyOverrides = {}) noexcept;

[[nodiscard]] std::expected<BytecodeArtifact, CompileFailure>
compileVmProjectArtifact(SourceManager& sourceManager,
                         const ProjectManifest& project,
                         DiagnosticSink& diagnostics,
                         std::span<const NativeProjectConfigurationOverride> overrides = {},
                         std::span<const ProjectDependencyOverride> dependencyOverrides = {}) noexcept;

[[nodiscard]] std::expected<std::unique_ptr<TypedProgram>, CompileFailure>
// Cancellation never publishes partial IR. Diagnostics accumulated before a
// Cancelled result are incomplete and must be discarded by the analysis caller.
// Optional source-interface output changes only on success. It borrows no project
// strings and may be reused while the returned TypedProgram remains unmodified.
// Optional editor metadata is request-owned and usable only after compilation
// succeeds and EditorIndex::ready() is true. Discard it on cancellation or failure.
compileProjectToTypedIr(SourceManager& sourceManager,
                        const ProjectManifest& project,
                        DiagnosticSink& diagnostics,
                        std::stop_token stop = {},
                        std::optional<PublicInterface>* publishedInterface = nullptr,
                        EditorIndex* editorIndex = nullptr,
                        std::span<const NativeProjectConfigurationOverride> overrides = {},
                        std::span<const ProjectDependencyOverride> dependencyOverrides = {},
                        EditorTokenCache* tokenCache = nullptr) noexcept;

} // namespace litrity
