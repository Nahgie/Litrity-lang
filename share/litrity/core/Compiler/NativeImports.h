#pragma once

#include "Compiler/Ast.h"
#include "Compiler/Project.h"
#include "Interop/NativeConnection.h"
#include "Interop/NativeBindings.h"
#include <optional>
#include <stop_token>

namespace litrity
{
// Private automatic-build input validation; no corresponding manifest section.
[[nodiscard]] std::expected<void, ProjectError> validateNativeBuildConfiguration(const ProjectManifest& project);

struct NativeModuleImport
{
    ModuleId module = 0;
    std::string_view include;
    // Phase-owned declarations outlive semantic analysis. Imports grant only
    // module-local visibility; sharing metadata never shares execution state.
    interop::NativeBindingSource source;
    std::string_view alias;
    SourceRange aliasRange;
    SourceRange range;
};

struct NativeHeaderImport
{
    std::string include;
    // Qualified by declaring project, not a consumer dependency alias.
    std::string provider;
    interop::NativeDeclarationSet declarations;
    bool registered = false;
    std::optional<interop::NativeConnection> connection;
    std::string target;
    interop::NativeThreading threading = interop::NativeThreading::Concurrent;

    [[nodiscard]] NativeModuleImport view(ModuleId module = 0,
                                          std::string_view alias = {},
                                          SourceRange aliasRange = {},
                                          SourceRange range = {}) const noexcept
    {
        return {module,
                include,
                {.provider = provider,
                 .declarations = &declarations,
                 .registered = registered,
                 .connection = connection ? &*connection : nullptr,
                 .target = target,
                 .threading = threading},
                alias,
                aliasRange,
                range};
    }
};

[[nodiscard]] std::expected<NativeHeaderImport, interop::NativeHeaderError>
importNativeHeader(const ProjectManifest& project, const NativeIncludeDecl& declaration) noexcept;

[[nodiscard]] std::expected<NativeHeaderImport, interop::NativeHeaderError>
importNativeHeader(const ProjectManifest& project, const interop::NativeHeaderConfiguration& header) noexcept;

struct NativeConventionalInputs
{
    std::vector<std::string> roots;
    std::vector<std::string> includeDirectories;
    std::vector<std::string> sources;
};

// One bounded traversal per declaring project, independent of header count.
[[nodiscard]] std::expected<NativeConventionalInputs, interop::NativeHeaderError>
discoverNativeConventionalInputs(const ProjectManifest& project, std::stop_token stop = {}) noexcept;

// Explicit paths retain priority. Conventional fallback rejects ambiguous names.
[[nodiscard]] std::expected<interop::NativeHeaderConfiguration, interop::NativeHeaderError>
resolveNativeBuildHeader(const ProjectManifest& project,
                         const interop::NativeHeaderConfiguration& header,
                         const NativeConventionalInputs& conventional = {}) noexcept;
}
