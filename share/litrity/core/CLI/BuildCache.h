#pragma once

#include "CLI/AutomaticBuild.h"
#include "Compiler/SourceManager.h"

#include <filesystem>
#include <memory>
#include <optional>

namespace litrity
{
struct ProjectManifest;
}

namespace litrity::cli
{
class BuildCacheData;

class BuildCacheState
{
public:
    BuildCacheState();
    ~BuildCacheState();
    BuildCacheState(BuildCacheState&&) noexcept;
    BuildCacheState& operator=(BuildCacheState&&) noexcept;
    BuildCacheState(const BuildCacheState&) = delete;
    BuildCacheState& operator=(const BuildCacheState&) = delete;

    std::optional<AutomaticBuildResult> cached;
    bool forceRebuild = false;

    // Use the exact bytes admitted by this receipt when rendering a cached program's trap.
    [[nodiscard]] SourceId loadDiagnosticSource(SourceManager& sources, const std::filesystem::path& path) const;

private:
    friend BuildCacheState prepareBuildCache(const ProjectManifest&, const std::filesystem::path&);
    friend bool publishBuildCache(BuildCacheState&, const AutomaticBuildResult&);
    std::unique_ptr<BuildCacheData> data_;
};

// Cache I/O and invalid metadata are safe misses. Resource exceptions propagate
// to the existing CLI boundary. A hit verifies bytes, not only modification times.
[[nodiscard]] BuildCacheState prepareBuildCache(const ProjectManifest& project,
                                                const std::filesystem::path& executable);

// A successful plain VM artifact uses strategy "bytecode". External builds must
// supply a complete dependency inventory. Inputs changing during a build prevent
// publication; the build result itself remains usable by the current invocation.
[[nodiscard]] bool publishBuildCache(BuildCacheState& state, const AutomaticBuildResult& result);
} // namespace litrity::cli
