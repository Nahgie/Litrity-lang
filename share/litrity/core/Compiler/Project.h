#pragma once

#include "Diagnostics/DiagnosticRegistry.h"
#include "Interop/NativeConfiguration.h"
#include "Runtime/CallLimits.h"

#include <cstdint>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace litrity
{

enum class ProjectKind : std::uint8_t
{
    Executable,
    Library,
};

enum class ProjectBuildTarget : std::uint8_t
{
    Vm,
    Native,
};

enum class ProjectBuildConfigurationName : std::uint8_t
{
    Debug,
    Release,
};

enum class ProjectOutputKind : std::uint8_t
{
    Executable,
    StaticLibrary,
    SharedLibrary,
};

struct ProjectCppExport
{
    std::string signature;
    std::string name;
    std::size_t line = 0;
};

struct ProjectBuildConfiguration
{
    bool optimize = false;
    bool debugInfo = true;
};

struct ProjectDependency
{
    std::string alias;
    std::filesystem::path manifestPath;
};

struct ProjectManifest
{
    std::filesystem::path manifestPath;
    std::filesystem::path projectRoot;
    std::filesystem::path sourceRoot;
    std::filesystem::path outputDirectory;
    std::string name;
    std::string entryModule;
    ProjectKind kind = ProjectKind::Executable;
    ProjectBuildTarget target = ProjectBuildTarget::Vm;
    // Derived for manifest input; explicit overrides below belong to internal
    // compiler/build integrations, not to the public .litsproj key set.
    ProjectOutputKind output = ProjectOutputKind::Executable;
    ProjectBuildConfigurationName configuration = ProjectBuildConfigurationName::Debug;
    ProjectBuildConfiguration debug; // Fixed public Debug defaults.
    ProjectBuildConfiguration release{.optimize = true, .debugInfo = true};
    // Private typed compilation inputs. The manifest parser never loads these.
    runtime::CallLimits callLimits;
    std::vector<ProjectDependency> dependencies;
    interop::NativeProjectConfiguration native;
    // Empty uses the library's global declarations (DEC-037). Nonempty remains
    // a private explicit-selection seam, unavailable in the manifest language.
    std::vector<ProjectCppExport> cppExports;
};

enum class ProjectErrorKind : std::uint8_t
{
    NotFound = 0,
    FileSystem = 1,
    InvalidManifest = 2,
    MultipleManifests = 3,
    ResourceLimitExceeded = 4,
    OutOfMemory = 5,
    InternalFailure = 6,
};

[[nodiscard]] constexpr DiagnosticCode projectFailureDiagnosticCode(ProjectErrorKind kind) noexcept
{
    switch (kind)
    {
    case ProjectErrorKind::NotFound:
        return DiagnosticCode::ProjectManifestNotFound;
    case ProjectErrorKind::MultipleManifests:
        return DiagnosticCode::MultipleProjectManifests;
    case ProjectErrorKind::FileSystem:
        return DiagnosticCode::ProjectFileSystemFailure;
    case ProjectErrorKind::ResourceLimitExceeded:
        return DiagnosticCode::ProjectResourceLimitExceeded;
    case ProjectErrorKind::OutOfMemory:
        return DiagnosticCode::OutOfMemory;
    case ProjectErrorKind::InvalidManifest:
    case ProjectErrorKind::InternalFailure:
        return DiagnosticCode::InternalFailure;
    }
    return DiagnosticCode::InternalFailure;
}

struct ProjectError
{
    ProjectErrorKind kind = ProjectErrorKind::InvalidManifest;
    DiagnosticCode code = projectFailureDiagnosticCode(kind);
    std::filesystem::path path;
    std::size_t line = 0;
    std::string message;
};

// A line-level parse error may retain the bytes actually read and its line start.
struct ProjectErrorSource
{
    std::string contents;
    std::size_t lineOffset = 0;
};

[[nodiscard]] std::expected<std::filesystem::path, ProjectError>
discoverProjectManifest(const std::filesystem::path& start, const std::filesystem::path& stopDirectory = {}) noexcept;

// An explicitly selected file must be the unique manifest found by the same search.
[[nodiscard]] std::expected<std::filesystem::path, ProjectError>
discoverProjectManifest(const std::filesystem::path& start,
                        const std::filesystem::path& stopDirectory,
                        const std::filesystem::path& expectedManifest) noexcept;

[[nodiscard]] std::expected<ProjectManifest, ProjectError>
loadProjectManifest(const std::filesystem::path& manifestPath) noexcept;

[[nodiscard]] std::expected<ProjectManifest, ProjectError>
loadProjectManifest(const std::filesystem::path& manifestPath, ProjectErrorSource* errorSource) noexcept;

[[nodiscard]] std::filesystem::path projectEntrySourcePath(const ProjectManifest& project);

[[nodiscard]] const ProjectBuildConfiguration& selectedBuildConfiguration(const ProjectManifest& project) noexcept;

[[nodiscard]] std::string_view projectBuildConfigurationName(ProjectBuildConfigurationName configuration) noexcept;

[[nodiscard]] std::filesystem::path projectBuildOutputDirectory(const ProjectManifest& project);

} // namespace litrity
