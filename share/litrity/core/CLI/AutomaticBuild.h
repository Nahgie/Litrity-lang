#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace litrity::cli
{

enum class AutomaticBuildErrorKind : std::uint8_t
{
    Source,
    Compilation,
    UnsupportedBinding,
    Environment,
    Internal
};

struct AutomaticBuildError
{
    AutomaticBuildErrorKind kind = AutomaticBuildErrorKind::Environment;
    std::string detail;
    std::filesystem::path log;
    std::filesystem::path header{};
    std::int32_t byteOffset = -1;
    std::filesystem::path diagnosticReport{};
};

struct AutomaticBuildRequest
{
    std::filesystem::path manifest;
    std::filesystem::path work;
    std::string configuration;
    std::filesystem::path executable;
    // An existing generated bundle avoids compiling native-free sources twice.
    std::filesystem::path bundle;
    bool forceRebuild = false;
    bool jsonToStandardError = false;
    bool jsonDiagnostics = false;
    bool warningsAsErrors = false;
};

struct AutomaticBuildResult
{
    std::filesystem::path file;
    std::string strategy;
    std::string configuration;
    std::string outputKind;
    std::filesystem::path log;
    std::filesystem::path resultPath;
    std::filesystem::path dependencyInventory;
    // Indexed by compiler source ID. Embedded modules have an empty path.
    std::vector<std::filesystem::path> sourcePaths;
    std::filesystem::path diagnosticReport{};
};

// Called by the CLI before starting workers. This operation temporarily changes
// the process working directory and launches the external CMake build driver.
// Resource exceptions propagate to the existing CLI allocation/error boundary.
[[nodiscard]] std::expected<AutomaticBuildResult, AutomaticBuildError>
automaticBuild(const AutomaticBuildRequest& request);

} // namespace litrity::cli
