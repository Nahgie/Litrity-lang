#pragma once

#include "Compiler/Compiler.h"

#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace litrity::build
{
struct PlannedProject
{
    std::filesystem::path manifest;
    std::string name;
    interop::NativeProjectConfiguration configuration;
};

struct PlannedHeader
{
    std::size_t project = 0;
    interop::NativeHeaderConfiguration configuration;
};

struct NativeBuildPlan
{
    std::filesystem::path manifest;
    std::filesystem::path work;
    std::string name;
    std::string target;
    std::string configuration;
    std::string standard;
    std::string strategy;
    std::string outputKind;
    std::string toolIdentity;
    std::vector<PlannedProject> projects;
    std::vector<PlannedHeader> headers;
    std::vector<std::filesystem::path> sources;
};

// These private build-stage functions throw a descriptive runtime_error for
// invalid data or I/O. The executable boundary contains every exception.
[[nodiscard]] std::string readBuildFile(const std::filesystem::path& path, std::size_t limit);
void writeBuildFile(const std::filesystem::path& path, std::string_view bytes);
[[nodiscard]] std::string hashBuildFile(const std::filesystem::path& path);
[[nodiscard]] std::filesystem::path
headerBuildPath(const NativeBuildPlan& plan, std::size_t index, std::string_view kind);
[[nodiscard]] std::string writeNativeBuildPlan(const NativeBuildPlan& plan);
[[nodiscard]] NativeBuildPlan readNativeBuildPlan(const std::filesystem::path& path);
[[nodiscard]] std::string cppBuildString(std::string_view value);
void appendBuildString(std::string& output, std::string_view key, std::string_view value);
void appendBuildStrings(std::string& output, std::string_view key, std::span<const std::string> values);
}
