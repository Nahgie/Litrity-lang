#include "Compiler/Compiler.h"
#include "Compiler/EditorIndex.h"
#include "Compiler/EditorTokenCache.h"
#include "Runtime/FloatingEnvironment.h"
#include "Runtime/UnicodeCore.h"
#include "Support/PathEncoding.h"

#include "Bytecode/BytecodeGenerator.h"
#include "Bytecode/BytecodeLinkInterface.h"
#include "Bytecode/BytecodeLinker.h"
#include "Bytecode/BytecodeProjectPartitioner.h"
#include "Compiler/Ast.h"
#include "Compiler/Lexer.h"
#include "Compiler/Parser.h"
#include "Compiler/NativeImports.h"
#include "Interop/NativeBindingFailure.h"
#include "Compiler/StringLiteral.h"
#include "Compiler/SemanticAnalyzer.h"
#include "Compiler/StandardModules.h"
#include "Compiler/TypedIR.h"
#include "Compiler/TypedIRVerifier.h"
#include "Cpp/CppExports.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace litrity
{

namespace
{

constexpr std::size_t kMaximumCompilerGraphDepth = 128;

constexpr CompileFailure makeCompileFailure(CompileFailureKind kind) noexcept
{
    return CompileFailure{.kind = kind};
}

constexpr CompileFailure sourceDiagnosticsFailure() noexcept
{
    return makeCompileFailure(CompileFailureKind::SourceDiagnostics);
}

CompileFailureKind compileFailureKind(SourceLoadErrorKind kind) noexcept
{
    switch (kind)
    {
    case SourceLoadErrorKind::FileSystem:
        return CompileFailureKind::SourceDiagnostics;
    case SourceLoadErrorKind::ResourceLimitExceeded:
        return CompileFailureKind::ResourceLimitExceeded;
    case SourceLoadErrorKind::OutOfMemory:
        return CompileFailureKind::OutOfMemory;
    case SourceLoadErrorKind::InternalFailure:
        return CompileFailureKind::InternalFailure;
    case SourceLoadErrorKind::Cancelled:
        return CompileFailureKind::Cancelled;
    }
    return CompileFailureKind::InternalFailure;
}

CompileFailureKind compileFailureKind(ProjectErrorKind kind) noexcept
{
    switch (kind)
    {
    case ProjectErrorKind::NotFound:
    case ProjectErrorKind::InvalidManifest:
    case ProjectErrorKind::MultipleManifests:
        return CompileFailureKind::SourceDiagnostics;
    case ProjectErrorKind::FileSystem:
        return CompileFailureKind::EnvironmentFailure;
    case ProjectErrorKind::ResourceLimitExceeded:
        return CompileFailureKind::ResourceLimitExceeded;
    case ProjectErrorKind::OutOfMemory:
        return CompileFailureKind::OutOfMemory;
    case ProjectErrorKind::InternalFailure:
        return CompileFailureKind::InternalFailure;
    }
    return CompileFailureKind::InternalFailure;
}

CompileFailureKind compileFailureKind(BytecodeLinkErrorKind kind) noexcept
{
    switch (kind)
    {
    case BytecodeLinkErrorKind::ValidationFailed:
        return CompileFailureKind::InternalFailure;
    case BytecodeLinkErrorKind::ResourceLimitExceeded:
        return CompileFailureKind::ResourceLimitExceeded;
    case BytecodeLinkErrorKind::OutOfMemory:
        return CompileFailureKind::OutOfMemory;
    case BytecodeLinkErrorKind::InternalFailure:
        return CompileFailureKind::InternalFailure;
    }
    return CompileFailureKind::InternalFailure;
}

CompileFailureKind compileFailureKind(BytecodeProjectPartitionErrorKind kind) noexcept
{
    switch (kind)
    {
    case BytecodeProjectPartitionErrorKind::ValidationFailed:
    case BytecodeProjectPartitionErrorKind::InternalFailure:
        return CompileFailureKind::InternalFailure;
    case BytecodeProjectPartitionErrorKind::ResourceLimitExceeded:
        return CompileFailureKind::ResourceLimitExceeded;
    case BytecodeProjectPartitionErrorKind::OutOfMemory:
        return CompileFailureKind::OutOfMemory;
    }
    return CompileFailureKind::InternalFailure;
}

CompileFailureKind compileFailureKind(BytecodeLinkInterfaceErrorKind kind) noexcept
{
    switch (kind)
    {
    case BytecodeLinkInterfaceErrorKind::ValidationFailed:
    case BytecodeLinkInterfaceErrorKind::InternalFailure:
        return CompileFailureKind::InternalFailure;
    case BytecodeLinkInterfaceErrorKind::ResourceLimitExceeded:
        return CompileFailureKind::ResourceLimitExceeded;
    case BytecodeLinkInterfaceErrorKind::OutOfMemory:
        return CompileFailureKind::OutOfMemory;
    }
    return CompileFailureKind::InternalFailure;
}

template <typename T, typename Operation>
std::expected<T, CompileFailure> containCompileBoundary(Operation&& operation) noexcept
{
    try
    {
        const runtime::ScopedFloatingEnvironment floatingEnvironment;
        if (!floatingEnvironment.valid())
        {
            return std::unexpected(makeCompileFailure(CompileFailureKind::EnvironmentFailure));
        }
        return std::forward<Operation>(operation)();
    }
    catch (const runtime::OperationFailure& failure)
    {
        switch (failure.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(makeCompileFailure(CompileFailureKind::OutOfMemory));
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(makeCompileFailure(CompileFailureKind::ResourceLimitExceeded));
        case runtime::OperationFailureKind::InternalFailure:
            return std::unexpected(makeCompileFailure(CompileFailureKind::InternalFailure));
        }
        return std::unexpected(makeCompileFailure(CompileFailureKind::InternalFailure));
    }
    catch (const runtime::CooperativeCancellation&)
    {
        return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(makeCompileFailure(CompileFailureKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(makeCompileFailure(CompileFailureKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(makeCompileFailure(CompileFailureKind::InternalFailure));
    }
}

struct LoadedModule
{
    std::string name;
    SourceId sourceId = kInvalidSourceId;
    std::size_t project = 0;
    std::uint8_t state = 0;
};

struct LoadedProject
{
    ProjectManifest manifest;
    std::size_t parent = 0;
    std::string alias;

    struct AliasHash
    {
        using is_transparent = void;

        std::size_t operator()(std::string_view alias) const noexcept
        {
            return std::hash<std::string_view>{}(alias);
        }
    };

    std::unordered_map<std::string, std::size_t, AliasHash, std::equal_to<>> dependencyAliases;
    std::uint8_t state = 0;
};

std::string nativeProjectOrigin(const std::vector<LoadedProject>& projects, std::size_t project)
{
    std::vector<std::size_t> path;
    for (auto current = project; current != 0; current = projects[current].parent)
    {
        path.push_back(current);
    }
    std::string result = projects.front().manifest.name;
    for (auto current = path.rbegin(); current != path.rend(); ++current)
    {
        result += " -> " + projects[*current].alias + " (" + projects[*current].manifest.name + ")";
    }
    result += " [" + pathToUtf8(projects[project].manifest.manifestPath) + "]";
    return result;
}

std::string includePath(const Ast& ast, const IncludeDecl& include)
{
    std::string path;
    ModulePathComponentId componentId = include.firstComponent;
    while (componentId != kInvalidModulePathComponentId)
    {
        const ModulePathComponent& component = ast.modulePathComponent(componentId);
        if (!path.empty())
        {
            path.push_back('.');
        }
        path.append(component.name);
        componentId = component.next;
    }
    return path;
}

bool sameIncludePath(const Ast& ast, const IncludeDecl& left, const IncludeDecl& right) noexcept
{
    if (left.componentCount != right.componentCount)
    {
        return false;
    }

    auto leftId = left.firstComponent;
    auto rightId = right.firstComponent;
    while (leftId != kInvalidModulePathComponentId && rightId != kInvalidModulePathComponentId)
    {
        const auto& leftComponent = ast.modulePathComponent(leftId);
        const auto& rightComponent = ast.modulePathComponent(rightId);
        if (leftComponent.name != rightComponent.name)
        {
            return false;
        }
        leftId = leftComponent.next;
        rightId = rightComponent.next;
    }

    return leftId == rightId;
}

std::filesystem::path moduleFilePath(std::string_view moduleName, const std::filesystem::path& sourceRoot)
{
    std::filesystem::path path = sourceRoot;
    std::size_t begin = 0;
    while (begin < moduleName.size())
    {
        const std::size_t dot = moduleName.find('.', begin);
        path /= moduleName.substr(begin, dot == std::string_view::npos ? std::string_view::npos : dot - begin);
        if (dot == std::string_view::npos)
        {
            break;
        }
        begin = dot + 1;
    }
    path += ".lits";
    return path.lexically_normal();
}

struct ModuleKeyView
{
    std::size_t project;
    std::string_view name;

    bool operator==(const ModuleKeyView&) const noexcept = default;
};

struct ModuleKey
{
    std::size_t project;
    std::string name;

    operator ModuleKeyView() const noexcept
    {
        return {project, name};
    }
};

struct ModuleKeyHash
{
    using is_transparent = void;

    std::size_t operator()(ModuleKeyView key) const noexcept
    {
        return std::hash<std::string_view>{}(key.name) ^ std::rotl(std::hash<std::size_t>{}(key.project), 1);
    }
};

struct ModuleKeyEqual
{
    using is_transparent = void;

    bool operator()(ModuleKeyView left, ModuleKeyView right) const noexcept
    {
        return left == right;
    }
};

bool validModuleComponent(std::string_view component) noexcept
{
    if (component.empty())
    {
        return false;
    }
    for (std::size_t index = 0; index < component.size(); ++index)
    {
        const char character = component[index];
        const bool letter =
            (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') || character == '_';
        const bool digit = character >= '0' && character <= '9';
        if ((index == 0 && !letter) || (index != 0 && !letter && !digit))
        {
            return false;
        }
    }
    return true;
}

std::optional<std::string> moduleNameFromPath(const std::filesystem::path& sourcePath,
                                              const std::filesystem::path& sourceRoot)
{
    std::filesystem::path relative = sourcePath.lexically_relative(sourceRoot);
    if (relative.empty() || relative.is_absolute())
    {
        return std::nullopt;
    }
    for (const std::filesystem::path& component : relative)
    {
        if (component == "..")
        {
            return std::nullopt;
        }
    }
    relative.replace_extension();
    std::string name;
    for (const std::filesystem::path& component : relative)
    {
        const std::string text = pathToUtf8(component);
        if (!validModuleComponent(text))
        {
            return std::nullopt;
        }
        if (!name.empty())
        {
            name.push_back('.');
        }
        name.append(text);
    }
    if (name.empty())
    {
        return std::nullopt;
    }
    return name;
}

std::expected<std::unique_ptr<TypedProgram>, CompileFailure>
compileLoadedTypedModules(SourceManager& sourceManager,
                          std::vector<LoadedModule> modules,
                          std::vector<LoadedProject> projects,
                          DiagnosticSink& diagnostics,
                          bool requireEntry,
                          std::stop_token stop = {},
                          std::optional<PublicInterface>* publishedInterface = nullptr,
                          EditorIndex* editorIndex = nullptr,
                          IntegerOverflowMode integerOverflowMode = IntegerOverflowMode::Checked,
                          NativeProjectBuildDiscovery* discovery = nullptr,
                          EditorTokenCache* tokenCache = nullptr)
{
    if (stop.stop_requested())
    {
        return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
    }
    // Executable roots use the same source identity contract for standalone,
    // project, VM and Native compilation. Included/library modules are exempt.
    if (requireEntry && !modules.empty() &&
        pathFromUtf8(sourceManager.path(modules.front().sourceId)).filename() != "main.lits")
    {
        diagnostics.error(DiagnosticCode::EntrySourceMustBeMain,
                          SourceRange{.sourceId = modules.front().sourceId},
                          "executable entry source must be named 'main.lits'");
        return std::unexpected(sourceDiagnosticsFailure());
    }
    EditorTokenCache::RootUse rootText;
    Ast ast;
    std::unordered_map<ModuleKey, ModuleId, ModuleKeyHash, ModuleKeyEqual> moduleIds;
    // Each physical source keeps its declaring project's identity. A fallback has the
    // same nominal types in every project that loads the compiler's copy.
    std::vector<bool> usesBundledModules(projects.size());
    for (ModuleId moduleId = 0; moduleId < modules.size(); ++moduleId)
    {
        const auto [existing, inserted] =
            moduleIds.emplace(ModuleKey{modules[moduleId].project, modules[moduleId].name}, moduleId);
        if (!inserted)
        {
            diagnostics.error(DiagnosticCode::DuplicateSourceModule,
                              {},
                              "duplicate source module '" + modules[moduleId].name + "' in project '" +
                                  projects[modules[moduleId].project].manifest.name + "'");
        }
    }
    if (diagnostics.hasErrors())
    {
        return std::unexpected(sourceDiagnosticsFailure());
    }

    struct ModuleFrame
    {
        ModuleId module;
        IncludeDeclId firstInclude;
        IncludeDeclId nextInclude;
        IncludeDeclId includeEnd;
        // Move only ownership when the DFS stack grows. Some standard-library
        // hash tables allocate on move; their nodes must not be copied here.
        // Names borrow immutable source bytes through the AST. Keep IDs so AST
        // table growth cannot invalidate the stored declaration identity.
        std::unique_ptr<std::unordered_map<std::string_view, IncludeDeclId>> finalNames;
    };

    const auto prepareModule = [&](ModuleId moduleId, std::size_t depth, const SourceRange& includeRange)
        -> std::expected<std::optional<ModuleFrame>, CompileFailure>
    {
        if (stop.stop_requested())
        {
            return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
        }
        if (depth > kMaximumCompilerGraphDepth)
        {
            diagnostics.error(DiagnosticCode::ModuleIncludeDepthLimitExceeded,
                              includeRange,
                              "module include graph exceeds the compiler safety depth limit of " +
                                  std::to_string(kMaximumCompilerGraphDepth));
            return std::unexpected(makeCompileFailure(CompileFailureKind::ResourceLimitExceeded));
        }
        if (modules[moduleId].state == 2)
        {
            return {};
        }
        if (modules[moduleId].state == 1)
        {
            return std::unexpected(sourceDiagnosticsFailure());
        }
        modules[moduleId].state = 1;

        if (!sourceManager.sourceSizeAllowed(modules[moduleId].sourceId))
        {
            diagnostics.error(DiagnosticCode::SourceSizeLimitExceeded,
                              {},
                              "source module '" + modules[moduleId].name + "' exceeds the " +
                                  std::to_string(sourceManager.maximumSourceBytes()) +
                                  " byte implementation safety limit");
            return std::unexpected(makeCompileFailure(CompileFailureKind::ResourceLimitExceeded));
        }

        const auto source = modules[moduleId].sourceId;
        const IncludeDeclId firstInclude = static_cast<IncludeDeclId>(ast.includes().size());
        const auto& native = projects[modules[moduleId].project].manifest.native;
        const bool nativeEnabled = native.enabled || (discovery && !native.enabledSpecified);
        // Module zero is the first DFS root. Its parsed IDs begin at zero in
        // every table; semantic types and resolved includes are always rebuilt.
        const bool editorRoot = tokenCache && moduleId == 0 && depth == 1;
        if (!editorRoot ||
            !tokenCache->restoreRoot(sourceManager.contents(source), source, nativeEnabled, ast, rootText, stop))
        {
            const auto warnings = diagnostics.warningCount();
            std::vector<Token> tokens;
            if (tokenCache)
            {
                tokens = tokenCache->tokenize(sourceManager, source, diagnostics, stop);
                if (editorRoot && !stop.stop_requested() && !diagnostics.hasErrors())
                {
                    tokenCache->bindRootText(sourceManager.contents(source), tokens, rootText, stop);
                }
            }
            else
            {
                Lexer lexer(sourceManager, source, diagnostics, stop);
                // Reject malformed encoding before allocating tokens.
                if (!stop.stop_requested() && !diagnostics.hasErrors())
                {
                    tokens = lexer.lexAll();
                }
            }
            if (!stop.stop_requested() && !diagnostics.hasErrors())
            {
                Parser parser(tokens, sourceManager, diagnostics, ast, moduleId, nativeEnabled, stop);
                parser.parse();
                if (editorRoot && !diagnostics.hasErrors() && warnings == diagnostics.warningCount())
                {
                    rootText.preserve(ast, source, nativeEnabled, stop);
                }
            }
        }
        if (stop.stop_requested())
        {
            return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
        }
        if (diagnostics.hasErrors())
        {
            return std::unexpected(sourceDiagnosticsFailure());
        }
        const IncludeDeclId includeEnd = static_cast<IncludeDeclId>(ast.includes().size());

        // Tokens and parser scratch are released before descending into includes.
        if (firstInclude == includeEnd)
        {
            modules[moduleId].state = 2;
            diagnostics.completeModule(modules[moduleId].sourceId);
            return {};
        }
        return ModuleFrame{moduleId, firstInclude, firstInclude, includeEnd, {}};
    };

    std::vector<ModuleFrame> pendingModules;
    const auto loadModule = [&](ModuleId root) -> std::expected<void, CompileFailure>
    {
        const auto enterModule = [&](ModuleId moduleId,
                                     const SourceRange& includeRange) -> std::expected<void, CompileFailure>
        {
            auto prepared = prepareModule(moduleId, pendingModules.size() + 1, includeRange);
            if (!prepared)
            {
                if (prepared.error().kind == CompileFailureKind::SourceDiagnostics && diagnostics.hasErrors())
                {
                    return {};
                }
                return std::unexpected(prepared.error());
            }
            if (*prepared)
            {
                auto& frame = **prepared;
                constexpr IncludeDeclId kLinearIncludeLimit = 4;
                if (frame.includeEnd - frame.firstInclude > kLinearIncludeLimit)
                {
                    frame.finalNames = std::make_unique<std::unordered_map<std::string_view, IncludeDeclId>>();
                }
                pendingModules.push_back(std::move(frame));
            }
            return {};
        };
        const auto entered = enterModule(root, {});
        if (!entered)
        {
            return std::unexpected(entered.error());
        }
        while (!pendingModules.empty())
        {
            auto& frame = pendingModules.back();
            const ModuleId moduleId = frame.module;
            if (frame.nextInclude == frame.includeEnd)
            {
                modules[moduleId].state = 2;
                diagnostics.completeModule(modules[moduleId].sourceId);
                pendingModules.pop_back();
                continue;
            }
            const IncludeDeclId includeId = frame.nextInclude++;
            if (stop.stop_requested())
            {
                return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
            }

            const IncludeDecl& declaration = ast.include(includeId);
            IncludeDeclId firstWithName = includeId;
            if (frame.finalNames)
            {
                firstWithName = frame.finalNames->try_emplace(declaration.finalName, includeId).first->second;
            }
            else
            {
                // For small include lists, scan only the earlier declarations
                // in this frame. Their IDs survive any intervening child parses.
                for (auto earlier = frame.firstInclude; earlier < includeId; ++earlier)
                {
                    if (ast.include(earlier).finalName == declaration.finalName)
                    {
                        firstWithName = earlier;
                        break;
                    }
                }
            }

            const std::string fullName = includePath(ast, declaration);
            if (firstWithName != includeId && !sameIncludePath(ast, ast.include(firstWithName), declaration))
            {
                diagnostics.error(DiagnosticCode::IncludedModuleNameCollision,
                                  declaration.range,
                                  "included modules '" + includePath(ast, ast.include(firstWithName)) + "' and '" +
                                      fullName + "' have the same access name '" + std::string(declaration.finalName) +
                                      "'");
                continue;
            }

            ModuleId dependencyId = kInvalidModuleId;
            std::size_t dependencyProject = modules[moduleId].project;
            std::string_view dependencyName = fullName;
            const std::size_t firstDot = fullName.find('.');
            const auto firstComponent = dependencyName.substr(0, firstDot);
            const auto& aliases = projects[dependencyProject].dependencyAliases;
            if (const auto alias = aliases.find(firstComponent); alias != aliases.end())
            {
                if (firstDot == std::string_view::npos || firstDot + 1 >= dependencyName.size())
                {
                    diagnostics.error(DiagnosticCode::DependencyAliasMissingModulePath,
                                      declaration.range,
                                      "dependency alias '" + std::string(firstComponent) +
                                          "' must be followed by a module path");
                    continue;
                }

                dependencyProject = alias->second;
                dependencyName.remove_prefix(firstDot + 1);
            }

            ModuleKeyView key{dependencyProject, dependencyName};
            const auto existing = moduleIds.find(key);
            if (existing != moduleIds.end())
            {
                dependencyId = existing->second;
            }
            else
            {
                const std::filesystem::path path =
                    moduleFilePath(dependencyName, projects[dependencyProject].manifest.sourceRoot);
                auto sourceId = sourceManager.loadFile(path, stop);
                if (!sourceId && sourceId.error().kind == SourceLoadErrorKind::FileSystem && dependencyName == fullName)
                {
                    const auto source = detail::bundledModuleSource(dependencyName);
                    if (!source.empty())
                    {
                        // Preserve errors for unreadable files and dangling links. Only a missing module
                        // falls back to the copy incorporated in the compiler.
                        std::error_code error;
                        const auto status = std::filesystem::symlink_status(path, error);
                        if (status.type() == std::filesystem::file_type::not_found &&
                            (!error || error == std::errc::no_such_file_or_directory))
                        {
                            usesBundledModules[dependencyProject] = true;
                            key.project = projects.size();
                            const auto shared = moduleIds.find(key);
                            if (shared != moduleIds.end())
                            {
                                dependencyId = shared->second;
                                sourceId = modules[dependencyId].sourceId;
                            }
                            else
                            {
                                std::string bundledPath = "stdlib/";
                                bundledPath.append(dependencyName).append(".lits");
                                const auto bundled =
                                    sourceManager.addBundledSource(std::move(bundledPath), source, stop);
                                if (!bundled)
                                {
                                    return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
                                }
                                sourceId = *bundled;
                            }
                        }
                    }
                }
                if (!sourceId)
                {
                    const CompileFailureKind failureKind = compileFailureKind(sourceId.error().kind);
                    if (failureKind == CompileFailureKind::OutOfMemory ||
                        failureKind == CompileFailureKind::InternalFailure ||
                        failureKind == CompileFailureKind::Cancelled)
                    {
                        return std::unexpected(makeCompileFailure(failureKind));
                    }
                    diagnostics.error(sourceId.error().code,
                                      declaration.range,
                                      "could not load module '" + fullName + "' from '" + pathToUtf8(path) +
                                          "': " + sourceId.error().message);
                    if (failureKind != CompileFailureKind::SourceDiagnostics)
                    {
                        return std::unexpected(makeCompileFailure(failureKind));
                    }
                    continue;
                }
                if (dependencyId == kInvalidModuleId)
                {
                    dependencyId = static_cast<ModuleId>(modules.size());
                    moduleIds.emplace(ModuleKey{key.project, std::string(key.name)}, dependencyId);
                    modules.emplace_back(std::string(dependencyName), *sourceId, dependencyProject);
                }
            }
            ast.include(includeId).resolvedModule = dependencyId;
            if (modules[dependencyId].state == 1)
            {
                diagnostics.error(DiagnosticCode::CircularModuleInclude,
                                  declaration.range,
                                  "circular include detected through module '" + fullName + "'");
                continue;
            }
            // Growing pending/modules/AST storage may invalidate references;
            // only indices survive into the next iteration.
            const auto dependency = enterModule(dependencyId, declaration.range);
            if (!dependency)
            {
                return std::unexpected(dependency.error());
            }
        }
        if (diagnostics.hasErrors())
        {
            return std::unexpected(sourceDiagnosticsFailure());
        }
        return {};
    };

    for (ModuleId moduleId = 0; moduleId < modules.size(); ++moduleId)
    {
        if (modules[moduleId].state == 0)
        {
            auto loaded = loadModule(moduleId);
            if (!loaded)
            {
                if (loaded.error().kind != CompileFailureKind::SourceDiagnostics)
                {
                    return std::unexpected(loaded.error());
                }
                break;
            }
        }
        if (diagnostics.hasErrors())
        {
            break;
        }
    }
    if (diagnostics.hasErrors())
    {
        return std::unexpected(sourceDiagnosticsFailure());
    }

    // Do not retain traversal capacity during the larger IR/analysis phases.
    std::vector<ModuleFrame>().swap(pendingModules);

    if (discovery)
    {
        NativeProjectBuildDiscovery result;
        result.projects.reserve(projects.size());

        struct HeaderNames
        {
            std::unordered_map<std::string, std::size_t> includes;
            std::unordered_set<std::string> identifiers;
            std::unordered_set<std::string> libraries;
            std::size_t nextIdentifier = 0;
        };

        std::vector<std::optional<HeaderNames>> names(projects.size());
        for (std::size_t index = 0; index < projects.size(); ++index)
        {
            auto& manifest = result.projects.emplace_back(std::move(projects[index].manifest));
            if (!manifest.native.headers.empty() || !manifest.native.libraries.empty())
            {
                names[index].emplace();
            }
            for (std::size_t header = 0; header < manifest.native.headers.size(); ++header)
            {
                const auto& configuration = manifest.native.headers[header];
                names[index]->includes.emplace(configuration.include, header);
                names[index]->identifiers.emplace(configuration.id);
            }
            for (const auto& library : manifest.native.libraries)
            {
                names[index]->libraries.emplace(library);
            }
        }
        for (const auto& declaration : ast.nativeIncludes())
        {
            if (stop.stop_requested())
            {
                return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
            }
            auto key = decodeStringLiteral(declaration.literal, declaration.literalKind);
            if (!key || key->empty() || key->find('\0') != std::string::npos)
            {
                diagnostics.error(
                    DiagnosticCode::InvalidNativeIncludeKey, declaration.range, "invalid native include key");
                return std::unexpected(sourceDiagnosticsFailure());
            }
            const auto projectId = modules[declaration.module].project;
            auto& manifest = result.projects[projectId];
            if (!names[projectId])
            {
                names[projectId].emplace();
            }
            auto& selected = *names[projectId];
            manifest.native.enabled = true;
            manifest.native.automatic = true;
            if (!declaration.libraryLiteral.empty())
            {
                auto library = decodeStringLiteral(declaration.libraryLiteral, declaration.libraryLiteralKind);
                if (!library || library->empty() || library->find('\0') != std::string::npos ||
                    library->find_first_of("\r\n") != std::string::npos || !unicode::isValidUtf8(*library))
                {
                    diagnostics.error(DiagnosticCode::InvalidNativeIncludeKey,
                                      declaration.libraryRange,
                                      "native library must be a nonempty single-line UTF-8 string without NUL");
                    return std::unexpected(sourceDiagnosticsFailure());
                }
                if (selected.libraries.emplace(*library).second)
                {
                    if (manifest.native.libraries.size() == 1024)
                    {
                        diagnostics.error(DiagnosticCode::ProjectResourceLimitExceeded,
                                          declaration.libraryRange,
                                          "native discovery exceeds the 1024 library limit per project");
                        return std::unexpected(makeCompileFailure(CompileFailureKind::ResourceLimitExceeded));
                    }
                    manifest.native.libraries.push_back(std::move(*library));
                }
            }
            if (selected.includes.contains(*key))
            {
                continue;
            }
            if (manifest.native.headers.size() == 1024)
            {
                diagnostics.error(DiagnosticCode::ProjectResourceLimitExceeded,
                                  declaration.range,
                                  "native discovery exceeds the 1024 header limit per project");
                return std::unexpected(makeCompileFailure(CompileFailureKind::ResourceLimitExceeded));
            }
            std::string id;
            do
            {
                id = "discovered_" + std::to_string(selected.nextIdentifier++);
            } while (!selected.identifiers.emplace(id).second);
            selected.includes.emplace(*key, manifest.native.headers.size());
            manifest.native.headers.emplace_back(std::move(id), std::move(*key));
        }
        for (auto& manifest : result.projects)
        {
            if (stop.stop_requested())
            {
                return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
            }
            NativeConventionalInputs conventional;
            if (!manifest.native.enabledSpecified || manifest.native.enabled)
            {
                auto discovered = discoverNativeConventionalInputs(manifest, stop);
                if (!discovered)
                {
                    if (stop.stop_requested())
                    {
                        return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
                    }
                    diagnostics.error(discovered.error().code,
                                      {},
                                      pathToUtf8(manifest.manifestPath) + ": " + discovered.error().detail);
                    const auto kind = discovered.error().kind;
                    return std::unexpected(makeCompileFailure(
                        kind == interop::NativeHeaderErrorKind::OutOfMemory ? CompileFailureKind::OutOfMemory
                        : kind == interop::NativeHeaderErrorKind::ResourceLimitExceeded
                            ? CompileFailureKind::ResourceLimitExceeded
                        : kind == interop::NativeHeaderErrorKind::InternalFailure
                            ? CompileFailureKind::InternalFailure
                            : CompileFailureKind::EnvironmentFailure));
                }
                conventional = std::move(*discovered);
                if (!conventional.roots.empty())
                {
                    manifest.native.enabled = true;
                    manifest.native.automatic = true;
                }
            }
            for (auto& header : manifest.native.headers)
            {
                auto resolved = resolveNativeBuildHeader(manifest, header, conventional);
                if (!resolved)
                {
                    diagnostics.error(resolved.error().code,
                                      {},
                                      pathToUtf8(manifest.manifestPath) + ": native include \"" + header.include +
                                          "\": " + resolved.error().detail);
                    const auto kind = resolved.error().kind;
                    return std::unexpected(makeCompileFailure(
                        kind == interop::NativeHeaderErrorKind::OutOfMemory ? CompileFailureKind::OutOfMemory
                        : kind == interop::NativeHeaderErrorKind::ResourceLimitExceeded
                            ? CompileFailureKind::ResourceLimitExceeded
                        : kind == interop::NativeHeaderErrorKind::InternalFailure
                            ? CompileFailureKind::InternalFailure
                            : CompileFailureKind::EnvironmentFailure));
                }
                header = std::move(*resolved);
            }
            manifest.native.includeDirectories.insert(manifest.native.includeDirectories.end(),
                                                      std::make_move_iterator(conventional.includeDirectories.begin()),
                                                      std::make_move_iterator(conventional.includeDirectories.end()));
            manifest.native.sources.insert(
                manifest.native.sources.end(),
                std::make_move_iterator(conventional.sources.begin()),
                std::make_move_iterator(conventional.sources.end()));
            for (auto* paths :
                 {&manifest.native.includeDirectories, &manifest.native.libraryDirectories, &manifest.native.sources})
            {
                std::unordered_set<std::string> uniquePaths;
                std::size_t retained = 0;
                for (auto& path : *paths)
                {
                    const auto resolved = interop::resolveNativeHeaderPath(manifest.manifestPath, path);
                    if (!resolved)
                    {
                        diagnostics.error(resolved.error().code, {}, "could not resolve native build input path");
                        return std::unexpected(makeCompileFailure(CompileFailureKind::EnvironmentFailure));
                    }
                    std::error_code error;
                    const auto canonical = std::filesystem::weakly_canonical(*resolved, error);
                    if (error)
                    {
                        diagnostics.error(DiagnosticCode::InvalidNativeHeaderPath,
                                          {},
                                          "could not canonicalize native build input path");
                        return std::unexpected(makeCompileFailure(CompileFailureKind::EnvironmentFailure));
                    }
                    path = pathToUtf8(canonical);
                    if (uniquePaths.insert(path).second)
                    {
                        if (retained != static_cast<std::size_t>(&path - paths->data()))
                        {
                            (*paths)[retained] = std::move(path);
                        }
                        ++retained;
                    }
                }
                paths->resize(retained);
                if (paths->size() > 1024)
                {
                    diagnostics.error(DiagnosticCode::ProjectResourceLimitExceeded,
                                      {},
                                      "native discovery exceeds the 1024 build input limit");
                    return std::unexpected(makeCompileFailure(CompileFailureKind::ResourceLimitExceeded));
                }
            }
            for (auto& library : manifest.native.libraries)
            {
                const auto path = pathFromUtf8(library);
                if (path.has_parent_path() || path.has_extension())
                {
                    const auto resolved = interop::resolveNativeHeaderPath(manifest.manifestPath, library);
                    if (!resolved)
                    {
                        diagnostics.error(resolved.error().code, {}, "could not resolve native library input path");
                        return std::unexpected(makeCompileFailure(CompileFailureKind::EnvironmentFailure));
                    }
                    library = pathToUtf8(*resolved);
                }
            }
            std::error_code pathError;
            auto canonical = std::filesystem::weakly_canonical(manifest.manifestPath, pathError);
            if (pathError)
            {
                diagnostics.error(
                    DiagnosticCode::ManifestPathResolutionFailure, {}, "could not canonicalize discovered project");
                return std::unexpected(makeCompileFailure(CompileFailureKind::EnvironmentFailure));
            }
            manifest.manifestPath = std::move(canonical);
        }
        result.sources.reserve(modules.size());
        for (const auto& module : modules)
        {
            if (module.sourceId != kInvalidSourceId && !sourceManager.isBundled(module.sourceId))
            {
                result.sources.push_back(pathFromUtf8(sourceManager.path(module.sourceId)));
            }
        }
        std::ranges::sort(result.sources);
        result.sources.erase(std::unique(result.sources.begin(), result.sources.end()), result.sources.end());
        *discovery = std::move(result);
        return std::unique_ptr<TypedProgram>{};
    }

    struct CachedNativeHeader
    {
        std::size_t project;
        NativeHeaderImport imported;
    };

    std::vector<CachedNativeHeader> nativeHeaders;
    std::size_t nativeDeclarationCount = 0;
    std::vector<interop::NativeHeaderConfiguration> nativeConfigurations;
    const auto failedImport = [&](const interop::NativeHeaderError& failure,
                                  SourceRange range,
                                  std::size_t projectId,
                                  std::string_view include)
    {
        diagnostics.error(failure.code,
                          range,
                          "native header import failed: " + nativeProjectOrigin(projects, projectId) +
                              " native include \"" + std::string(include) + "\": " + failure.detail);
        const auto kind = failure.kind;
        return makeCompileFailure(
            kind == interop::NativeHeaderErrorKind::OutOfMemory             ? CompileFailureKind::OutOfMemory
            : kind == interop::NativeHeaderErrorKind::ResourceLimitExceeded ? CompileFailureKind::ResourceLimitExceeded
            : kind == interop::NativeHeaderErrorKind::InternalFailure       ? CompileFailureKind::InternalFailure
            : kind == interop::NativeHeaderErrorKind::ToolFailure || kind == interop::NativeHeaderErrorKind::MissingPath
                ? CompileFailureKind::EnvironmentFailure
                : CompileFailureKind::SourceDiagnostics);
    };
    std::optional<std::unordered_map<std::string_view, std::size_t>> nativeProjectNames;
    std::optional<std::pair<std::string_view, std::size_t>> firstNativeProject;
    for (std::size_t projectId = 0; projectId < projects.size(); ++projectId)
    {
        const auto& manifest = projects[projectId].manifest;
        if (!manifest.native.enabled)
        {
            continue;
        }
        if (!firstNativeProject)
        {
            firstNativeProject.emplace(manifest.name, projectId);
        }
        else
        {
            // A single Native project has no competing identity. Allocate the
            // bounded lookup only when another selected project requires it.
            if (!nativeProjectNames)
            {
                nativeProjectNames.emplace();
                nativeProjectNames->emplace(*firstNativeProject);
            }
            const auto [prior, inserted] = nativeProjectNames->emplace(manifest.name, projectId);
            if (!inserted)
            {
                diagnostics.error(DiagnosticCode::NativeBindingMetadataConflict,
                                  {},
                                  "distinct Native projects have the same qualified identity: " +
                                      nativeProjectOrigin(projects, prior->second) + " and " +
                                      nativeProjectOrigin(projects, projectId));
                return std::unexpected(sourceDiagnosticsFailure());
            }
        }
        for (const auto& header : manifest.native.headers)
        {
            if (stop.stop_requested())
            {
                return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
            }
            auto imported = importNativeHeader(manifest, header);
            if (!imported)
            {
                return std::unexpected(failedImport(imported.error(), {}, projectId, header.include));
            }
            if (imported->declarations.declarations.size() >
                interop::kMaximumNativeDeclarations - nativeDeclarationCount)
            {
                return std::unexpected(
                    failedImport({.kind = interop::NativeHeaderErrorKind::ResourceLimitExceeded,
                                  .detail = "Native dependency declaration count exceeds the closure limit"},
                                 {},
                                 projectId,
                                 header.include));
            }
            nativeDeclarationCount += imported->declarations.declarations.size();
            const auto& cached = nativeHeaders.emplace_back(projectId, std::move(*imported));
            if (projects.front().manifest.target == ProjectBuildTarget::Native)
            {
                auto configuration = header;
                configuration.provider = cached.imported.provider;
                const auto resolve = [&](std::string& path)
                {
                    path = pathToUtf8((manifest.manifestPath.parent_path() / pathFromUtf8(path)).lexically_normal());
                };
                resolve(configuration.path);
                for (auto& directory : configuration.includeDirectories)
                {
                    resolve(directory);
                }
                for (auto& directory : configuration.systemIncludeDirectories)
                {
                    resolve(directory);
                }
                nativeConfigurations.push_back(std::move(configuration));
            }
        }
    }
    const auto nativeKey = [](const CachedNativeHeader& header)
    {
        return std::pair(header.project, std::string_view(header.imported.include));
    };
    std::ranges::sort(nativeHeaders, {}, nativeKey);
    {
        std::vector<interop::NativeBindingSource> sources;
        sources.reserve(nativeHeaders.size());
        for (const auto& header : nativeHeaders)
        {
            sources.push_back(header.imported.view().source);
        }
        const auto valid = interop::validateNativeClosure(sources);
        if (!valid)
        {
            interop::detail::propagateNativeBindingFailure(valid.error().kind);
            std::string message = "Native dependency declarations, target or ABI requirements conflict";
            for (const auto source : {valid.error().firstSource, valid.error().secondSource})
            {
                if (source < nativeHeaders.size())
                {
                    const auto& header = nativeHeaders[source];
                    message += "; " + nativeProjectOrigin(projects, header.project) + " native include \"" +
                               header.imported.include + "\"";
                }
            }
            diagnostics.error(DiagnosticCode::NativeBindingMetadataConflict, {}, std::move(message));
            return std::unexpected(sourceDiagnosticsFailure());
        }
    }
    std::vector<NativeModuleImport> nativeImports;
    for (const auto& declaration : ast.nativeIncludes())
    {
        if (stop.stop_requested())
        {
            return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
        }
        if (!declaration.libraryLiteral.empty())
        {
            const auto library = decodeStringLiteral(declaration.libraryLiteral, declaration.libraryLiteralKind);
            if (!library || library->empty() || library->find('\0') != std::string::npos ||
                library->find_first_of("\r\n") != std::string::npos || !unicode::isValidUtf8(*library))
            {
                diagnostics.error(DiagnosticCode::InvalidNativeIncludeKey,
                                  declaration.libraryRange,
                                  "native library must be a nonempty single-line UTF-8 string without NUL");
                return std::unexpected(sourceDiagnosticsFailure());
            }
        }
        const auto key = decodeStringLiteral(declaration.literal, declaration.literalKind);
        if (key && std::ranges::any_of(nativeImports,
                                       [&](const auto& previous)
                                       {
                                           return previous.module == declaration.module && previous.include == *key &&
                                                  previous.alias == declaration.alias;
                                       }))
        {
            continue;
        }
        const auto projectId = modules[declaration.module].project;
        const auto desired = std::pair(projectId, key ? std::string_view(*key) : std::string_view{});
        const auto cached = std::ranges::lower_bound(nativeHeaders, desired, {}, nativeKey);
        if (cached == nativeHeaders.end() || nativeKey(*cached) != desired)
        {
            const auto failed = importNativeHeader(projects[projectId].manifest, declaration);
            if (!failed)
            {
                return std::unexpected(failedImport(
                    failed.error(), declaration.range, projectId, key ? std::string_view(*key) : std::string_view{}));
            }
            diagnostics.error(DiagnosticCode::InternalFailure, declaration.range, "missing validated Native header");
            return std::unexpected(sourceDiagnosticsFailure());
        }
        nativeImports.push_back(
            cached->imported.view(declaration.module, declaration.alias, declaration.aliasRange, declaration.range));
    }
    const auto analyzeCandidate = [&](DiagnosticSink& candidateDiagnostics,
                                      EditorIndex* candidateIndex,
                                      std::optional<PublicInterface>* candidateInterface)
        -> std::expected<std::unique_ptr<TypedProgram>, CompileFailure>
    {
        auto typedProgram = std::make_unique<TypedProgram>(integerOverflowMode);
        std::string bundledProvider = "Litrity-StandardModules";
        const bool sharedProvider =
            projects.size() > 1 && std::ranges::find(usesBundledModules, true) != usesBundledModules.end();
        if (sharedProvider)
        {
            // Manifest provider names are user-controlled. Keep the compiler-owned
            // link unit distinct even if a project is named after it.
            while (std::ranges::any_of(projects,
                                       [&](const auto& project)
                                       {
                                           return project.manifest.name == bundledProvider;
                                       }))
            {
                bundledProvider += '-';
            }
        }
        for (const LoadedModule& module : modules)
        {
            const bool bundled = sharedProvider && sourceManager.isBundled(module.sourceId);
            typedProgram->addLinkModule(module.name,
                                        bundled ? bundledProvider : projects[module.project].manifest.name,
                                        static_cast<std::uint32_t>(bundled ? projects.size() : module.project));
        }
        SemanticAnalyzer analyzer(ast,
                                  candidateDiagnostics,
                                  *typedProgram,
                                  0,
                                  requireEntry,
                                  nativeImports,
                                  nullptr,
                                  {},
                                  stop,
                                  candidateIndex);
        const auto& exports = projects.front().manifest.cppExports;
        const bool globalExports = projects.front().manifest.kind == ProjectKind::Library &&
                                   projects.front().manifest.target == ProjectBuildTarget::Native && exports.empty();
        const bool needsInterface = candidateInterface || !exports.empty() || globalExports;
        analyzer.analyze(!needsInterface, &sourceManager);
        if (stop.stop_requested())
        {
            return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
        }
        if (candidateDiagnostics.hasErrors())
        {
            if (needsInterface)
            {
                analyzer.reportUnusedSymbols(&sourceManager);
            }
            return std::unexpected(sourceDiagnosticsFailure());
        }
        std::optional<PublicInterface> compiledInterface;
        if (needsInterface)
        {
            const auto failedInterface = [&](const PublicInterfaceError& failure)
            {
                switch (failure.kind)
                {
                case PublicInterfaceErrorKind::InvalidMetadata:
                    analyzer.reportUnusedSymbols(&sourceManager);
                    candidateDiagnostics.error(DiagnosticCode::InvalidNativeBuildConfiguration,
                                               failure.function < typedProgram->functionCount()
                                                   ? typedProgram->function(failure.function).range
                                                   : SourceRange{},
                                               failure.message);
                    return sourceDiagnosticsFailure();
                case PublicInterfaceErrorKind::OutOfMemory:
                    return makeCompileFailure(CompileFailureKind::OutOfMemory);
                case PublicInterfaceErrorKind::ResourceLimit:
                    return makeCompileFailure(CompileFailureKind::ResourceLimitExceeded);
                case PublicInterfaceErrorKind::InternalFailure:
                    return makeCompileFailure(CompileFailureKind::InternalFailure);
                }
                return makeCompileFailure(CompileFailureKind::InternalFailure);
            };
            auto interface = buildPublicInterface(*typedProgram);
            if (!interface)
            {
                return std::unexpected(failedInterface(interface.error()));
            }
            const auto selected =
                globalExports ? cpp_detail::selectGlobalCppExports(*interface, std::pmr::get_default_resource())
                              : cpp_detail::selectCppExports(*interface, exports, std::pmr::get_default_resource());
            if (!selected)
            {
                return std::unexpected(failedInterface(selected.error()));
            }
            for (const auto& item : *selected)
            {
                if (!analyzer.markExportUsed(item.function->function))
                {
                    return std::unexpected(makeCompileFailure(CompileFailureKind::InternalFailure));
                }
            }
            analyzer.reportUnusedSymbols(&sourceManager);
            if (candidateDiagnostics.hasErrors())
            {
                return std::unexpected(sourceDiagnosticsFailure());
            }
            compiledInterface.emplace(std::move(*interface));
        }

        for (std::size_t projectId = 0; projectId < projects.size(); ++projectId)
        {
            std::vector<std::size_t> providers;
            providers.reserve(projects[projectId].dependencyAliases.size());
            for (const auto& [alias, provider] : projects[projectId].dependencyAliases)
            {
                static_cast<void>(alias);
                providers.push_back(provider);
            }
            std::sort(providers.begin(), providers.end());
            providers.erase(std::unique(providers.begin(), providers.end()), providers.end());
            for (const std::size_t provider : providers)
            {
                typedProgram->addLinkProjectDependency(static_cast<std::uint32_t>(projectId),
                                                       static_cast<std::uint32_t>(provider));
            }
            if (sharedProvider && usesBundledModules[projectId])
            {
                typedProgram->addLinkProjectDependency(static_cast<std::uint32_t>(projectId),
                                                       static_cast<std::uint32_t>(projects.size()));
            }
        }

        auto verification = verifyTypedProgram(*typedProgram, stop);
        if (stop.stop_requested())
        {
            return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
        }
        if (!verification)
        {
            switch (verification.error().kind)
            {
            case TypedIRVerificationErrorKind::Cancelled:
                return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
            case TypedIRVerificationErrorKind::HostOwnership:
                candidateDiagnostics.error(
                    verification.error().code, verification.error().range, verification.error().message);
                return std::unexpected(makeCompileFailure(CompileFailureKind::SourceDiagnostics));
            default:
                break;
            }
            candidateDiagnostics.error(DiagnosticCode::InternalFailure,
                                       verification.error().range,
                                       "internal Typed IR verification failed: " + verification.error().message);
            return std::unexpected(makeCompileFailure(CompileFailureKind::InternalFailure));
        }

        if (stop.stop_requested())
        {
            return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
        }
        if (candidateInterface)
        {
            static_assert(std::is_nothrow_move_constructible_v<PublicInterface>);
            candidateInterface->emplace(std::move(*compiledInterface));
        }
        return typedProgram;
    };
    const auto infrastructureFailure = [](const DiagnosticSink& candidate) -> std::optional<CompileFailureKind>
    {
        for (const auto& diagnostic : candidate.diagnostics())
        {
            switch (diagnostic.code)
            {
            case DiagnosticCode::OutOfMemory:
                return CompileFailureKind::OutOfMemory;
            case DiagnosticCode::ParserNestingLimitExceeded:
            case DiagnosticCode::CompilerResourceLimitExceeded:
            case DiagnosticCode::ConcurrencyAnalysisLimitExceeded:
            case DiagnosticCode::SuspensionAnalysisLimitExceeded:
            case DiagnosticCode::SuspensionMetadataLimitExceeded:
            case DiagnosticCode::HostBindingIndexLimitExceeded:
            case DiagnosticCode::ResourceLimitExceeded:
                return CompileFailureKind::ResourceLimitExceeded;
            case DiagnosticCode::CompilationCancelled:
                return CompileFailureKind::Cancelled;
            case DiagnosticCode::CompilerEnvironmentFailure:
                return CompileFailureKind::EnvironmentFailure;
            case DiagnosticCode::InternalFailure:
                return CompileFailureKind::InternalFailure;
            default:
                break;
            }
        }
        return std::nullopt;
    };
    if (ast.contextualFunctions().empty())
    {
        auto result = analyzeCandidate(diagnostics, editorIndex, publishedInterface);
        if (result)
        {
            (*result)->setNativeConfigurations(std::move(nativeConfigurations));
        }
        return result;
    }

    // The declaration overlay changes only return types and their small parsed
    // body prefixes. Every attempt uses the actual frontend and a fresh IR; no
    // failed program, bindings or editor entries survive into the next attempt.
    std::vector<std::size_t> choices(ast.contextualFunctions().size(), 0);
    DiagnosticSink originalDiagnostics;
    constexpr std::size_t kMaximumContextualSemanticTrials = 256;
    for (std::size_t trial = 0;; ++trial)
    {
        if (stop.stop_requested())
        {
            return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
        }
        if (trial == kMaximumContextualSemanticTrials)
        {
            return std::unexpected(makeCompileFailure(CompileFailureKind::ResourceLimitExceeded));
        }
        DiagnosticSink candidateDiagnostics;
        std::optional<EditorIndex> candidateIndex;
        if (editorIndex != nullptr)
        {
            candidateIndex.emplace();
        }
        std::optional<PublicInterface> candidateInterface;
        auto result = analyzeCandidate(candidateDiagnostics,
                                       candidateIndex ? &*candidateIndex : nullptr,
                                       publishedInterface != nullptr ? &candidateInterface : nullptr);
        if (const auto failure = infrastructureFailure(candidateDiagnostics))
        {
            diagnostics.append(std::move(candidateDiagnostics));
            return std::unexpected(makeCompileFailure(*failure));
        }
        if (result)
        {
            // Original severities choose syntax. Apply the caller's warning
            // policy only to the selected candidate, without another analysis.
            diagnostics.append(std::move(candidateDiagnostics));
            if (diagnostics.hasErrors())
            {
                return std::unexpected(sourceDiagnosticsFailure());
            }
            if (editorIndex != nullptr)
            {
                *editorIndex = std::move(*candidateIndex);
            }
            if (publishedInterface != nullptr)
            {
                *publishedInterface = std::move(candidateInterface);
            }
            (*result)->setNativeConfigurations(std::move(nativeConfigurations));
            return result;
        }
        if (result.error().kind != CompileFailureKind::SourceDiagnostics)
        {
            diagnostics.append(std::move(candidateDiagnostics));
            return result;
        }
        if (trial == 0)
        {
            originalDiagnostics = std::move(candidateDiagnostics);
        }
        bool advanced = false;
        for (std::size_t group = choices.size(); group != 0;)
        {
            --group;
            if (++choices[group] != ast.contextualFunctions()[group].count)
            {
                ast.selectFunctionAlternative(group, choices[group]);
                advanced = true;
                break;
            }
            choices[group] = 0;
            ast.selectFunctionAlternative(group, 0);
        }
        if (!advanced)
        {
            diagnostics.append(std::move(originalDiagnostics));
            return std::unexpected(sourceDiagnosticsFailure());
        }
    }
}

std::expected<BytecodeProgram, CompileFailure> compileLoadedModules(SourceManager& sourceManager,
                                                                    std::vector<LoadedModule> modules,
                                                                    std::vector<LoadedProject> projects,
                                                                    DiagnosticSink& diagnostics,
                                                                    bool requireEntry)
{
    auto typedProgram =
        compileLoadedTypedModules(sourceManager, std::move(modules), std::move(projects), diagnostics, requireEntry);
    if (!typedProgram)
    {
        return std::unexpected(typedProgram.error());
    }

    BytecodeGenerator generator;
    auto bytecode = generator.generate(**typedProgram, requireEntry);
    if (!bytecode)
    {
        diagnostics.error(DiagnosticCode::InternalFailure,
                          bytecode.error().range,
                          "bytecode generation failed: " + bytecode.error().message);
        return std::unexpected(makeCompileFailure(CompileFailureKind::InternalFailure));
    }
    return std::move(*bytecode);
}

std::expected<BytecodeProgram, CompileFailure> compileModuleTreeImpl(SourceManager& sourceManager,
                                                                     SourceId entrySourceId,
                                                                     const std::filesystem::path& sourceRoot,
                                                                     DiagnosticSink& diagnostics,
                                                                     bool requireEntry,
                                                                     std::string_view entryModuleName)
{
    const std::filesystem::path entryPath = pathFromUtf8(sourceManager.path(entrySourceId));
    auto derivedName = moduleNameFromPath(entryPath, sourceRoot);
    std::string moduleName = entryModuleName.empty()
                                 ? (derivedName ? std::move(*derivedName) : pathToUtf8(entryPath.stem()))
                                 : std::string(entryModuleName);
    std::vector<LoadedModule> modules;
    modules.emplace_back(std::move(moduleName), entrySourceId);
    std::vector<LoadedProject> projects;
    ProjectManifest project;
    project.name = "source";
    project.sourceRoot = sourceRoot;
    projects.emplace_back(std::move(project));
    return compileLoadedModules(sourceManager, std::move(modules), std::move(projects), diagnostics, requireEntry);
}

std::expected<void, CompileFailure> appendProjectModules(SourceManager& sourceManager,
                                                         std::size_t projectId,
                                                         const LoadedProject& project,
                                                         std::vector<LoadedModule>& modules,
                                                         DiagnosticSink& diagnostics,
                                                         const std::stop_token& stop = {})
{
    if (stop.stop_requested())
    {
        return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
    }
    const std::filesystem::path normalizedRoot = project.manifest.sourceRoot.lexically_normal();
    std::error_code errorCode;
    std::filesystem::recursive_directory_iterator iterator(normalizedRoot, errorCode);
    const std::filesystem::recursive_directory_iterator end;
    if (errorCode)
    {
        diagnostics.error(DiagnosticCode::LibrarySourceRootInspectionFailure,
                          {},
                          "could not inspect library source root '" + pathToUtf8(normalizedRoot) + "'");
        return std::unexpected(makeCompileFailure(CompileFailureKind::EnvironmentFailure));
    }

    std::vector<std::filesystem::path> sourcePaths;
    while (iterator != end)
    {
        if (stop.stop_requested())
        {
            return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
        }
        if (iterator->is_regular_file(errorCode) && iterator->path().extension() == ".lits")
        {
            sourcePaths.push_back(iterator->path().lexically_normal());
        }
        if (errorCode)
        {
            break;
        }
        iterator.increment(errorCode);
        if (errorCode)
        {
            break;
        }
    }
    if (errorCode)
    {
        diagnostics.error(DiagnosticCode::LibrarySourceRootInspectionFailure,
                          {},
                          "could not inspect library source root '" + pathToUtf8(normalizedRoot) + "'");
        return std::unexpected(makeCompileFailure(CompileFailureKind::EnvironmentFailure));
    }
    for (const auto& overlay : sourceManager.overlays())
    {
        if (overlay.path.extension() != ".lits" ||
            !moduleNameFromPath(overlay.path, std::filesystem::weakly_canonical(normalizedRoot)))
        {
            continue;
        }
        const bool present = std::ranges::any_of(sourcePaths,
                                                 [&](const auto& path)
                                                 {
                                                     return std::filesystem::weakly_canonical(path) == overlay.path;
                                                 });
        if (!present)
        {
            sourcePaths.push_back(overlay.path);
        }
    }
    std::sort(sourcePaths.begin(), sourcePaths.end());
    if (sourcePaths.empty())
    {
        diagnostics.error(DiagnosticCode::EmptyLibrarySourceRoot,
                          {},
                          "library source root contains no .lits modules: '" + pathToUtf8(normalizedRoot) + "'");
        return std::unexpected(sourceDiagnosticsFailure());
    }

    for (const std::filesystem::path& sourcePath : sourcePaths)
    {
        if (stop.stop_requested())
        {
            return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
        }
        auto moduleName = moduleNameFromPath(sourcePath, normalizedRoot);
        if (!moduleName)
        {
            diagnostics.error(DiagnosticCode::InvalidLibraryModulePath,
                              {},
                              "library source path does not form a valid module name: '" + pathToUtf8(sourcePath) +
                                  "'");
            continue;
        }
        const auto sourceId = sourceManager.loadFile(sourcePath, stop);
        if (!sourceId)
        {
            const CompileFailureKind failureKind = compileFailureKind(sourceId.error().kind);
            if (failureKind == CompileFailureKind::OutOfMemory || failureKind == CompileFailureKind::InternalFailure ||
                failureKind == CompileFailureKind::Cancelled)
            {
                return std::unexpected(makeCompileFailure(failureKind));
            }
            diagnostics.error(sourceId.error().code,
                              {},
                              "could not load library module '" + *moduleName + "' from '" + pathToUtf8(sourcePath) +
                                  "': " + sourceId.error().message);
            if (failureKind != CompileFailureKind::SourceDiagnostics)
            {
                return std::unexpected(makeCompileFailure(failureKind));
            }
            continue;
        }
        modules.emplace_back(std::move(*moduleName), *sourceId, projectId);
    }
    if (diagnostics.hasErrors())
    {
        return std::unexpected(sourceDiagnosticsFailure());
    }
    return {};
}

std::optional<std::filesystem::path> canonicalManifestPath(const std::filesystem::path& path,
                                                           bool requireExisting = false)
{
    std::error_code errorCode;
    // The already loaded root may be synthetic. A dependency must resolve to
    // an existing manifest, independently of weakly_canonical's missing suffix.
    std::filesystem::path result = requireExisting ? std::filesystem::canonical(path, errorCode)
                                                   : std::filesystem::weakly_canonical(path, errorCode);
    if (errorCode)
    {
        return std::nullopt;
    }
    return result.lexically_normal();
}

std::expected<BytecodeProgram, CompileFailure> linkExecutableProjectClosure(const TypedProgram& typedProgram,
                                                                            BytecodeProgram bytecode)
{
    auto partition = partitionBytecodeProjectClosure(typedProgram, std::move(bytecode));
    if (!partition)
    {
        return std::unexpected(makeCompileFailure(compileFailureKind(partition.error().kind)));
    }

    auto linked = linkBytecodeArtifacts(std::move(partition->libraries), std::move(partition->root));
    if (!linked)
    {
        return std::unexpected(makeCompileFailure(compileFailureKind(linked.error().kind)));
    }
    return std::move(linked->program);
}

} // namespace

std::expected<BytecodeProgram, CompileFailure>
compileSource(SourceManager& sourceManager, SourceId sourceId, DiagnosticSink& diagnostics) noexcept
{
    return containCompileBoundary<BytecodeProgram>(
        [&]() -> std::expected<BytecodeProgram, CompileFailure>
        {
            const std::filesystem::path sourcePath = pathFromUtf8(sourceManager.path(sourceId));
            std::filesystem::path sourceRoot;
            if (sourcePath.has_parent_path())
            {
                sourceRoot = sourcePath.parent_path();
            }
            else
            {
                std::error_code currentPathError;
                sourceRoot = std::filesystem::current_path(currentPathError);
                if (currentPathError)
                {
                    return std::unexpected(makeCompileFailure(CompileFailureKind::EnvironmentFailure));
                }
            }
            return compileModuleTreeImpl(sourceManager, sourceId, sourceRoot, diagnostics, true, {});
        });
}

std::expected<BytecodeProgram, CompileFailure> compileModuleTree(SourceManager& sourceManager,
                                                                 SourceId entrySourceId,
                                                                 const std::filesystem::path& sourceRoot,
                                                                 DiagnosticSink& diagnostics,
                                                                 bool requireEntry,
                                                                 std::string_view entryModuleName) noexcept
{
    return containCompileBoundary<BytecodeProgram>(
        [&]() -> std::expected<BytecodeProgram, CompileFailure>
        {
            return compileModuleTreeImpl(sourceManager,
                                         entrySourceId,
                                         sourceRoot.lexically_normal(),
                                         diagnostics,
                                         requireEntry,
                                         entryModuleName);
        });
}

std::expected<BytecodeProgram, CompileFailure> compileLibrary(SourceManager& sourceManager,
                                                              const std::filesystem::path& sourceRoot,
                                                              DiagnosticSink& diagnostics) noexcept
{
    return containCompileBoundary<BytecodeProgram>(
        [&]() -> std::expected<BytecodeProgram, CompileFailure>
        {
            std::vector<LoadedModule> modules;
            ProjectManifest projectManifest;
            projectManifest.name = "library";
            projectManifest.kind = ProjectKind::Library;
            projectManifest.sourceRoot = sourceRoot.lexically_normal();
            std::vector<LoadedProject> projects;
            projects.emplace_back(std::move(projectManifest));
            auto appended = appendProjectModules(sourceManager, 0, projects.front(), modules, diagnostics);
            if (!appended)
            {
                return std::unexpected(appended.error());
            }
            return compileLoadedModules(sourceManager, std::move(modules), std::move(projects), diagnostics, false);
        });
}

namespace
{
std::expected<std::unique_ptr<TypedProgram>, CompileFailure>
compileProjectToTypedIrImpl(SourceManager& sourceManager,
                            const ProjectManifest& project,
                            DiagnosticSink& diagnostics,
                            std::stop_token stop,
                            std::optional<PublicInterface>* publishedInterface,
                            EditorIndex* editorIndex,
                            IntegerOverflowMode integerOverflowMode,
                            std::span<const NativeProjectConfigurationOverride> overrides = {},
                            NativeProjectBuildDiscovery* discovery = nullptr,
                            std::span<const ProjectDependencyOverride> dependencyOverrides = {},
                            EditorTokenCache* tokenCache = nullptr) noexcept
{
    if (stop.stop_requested())
    {
        return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
    }
    return containCompileBoundary<std::unique_ptr<TypedProgram>>(
        [&]() -> std::expected<std::unique_ptr<TypedProgram>, CompileFailure>
        {
            if (!project.callLimits.valid() ||
                (project.kind == ProjectKind::Library &&
                 (project.callLimits.maximumCallDepth != 0 || project.callLimits.maximumStackBytes != 0)))
            {
                diagnostics.error(
                    DiagnosticCode::InvalidRuntimeCallLimits, {}, "unsupported executable-root call limits");
                return std::unexpected(makeCompileFailure(CompileFailureKind::SourceDiagnostics));
            }
            std::optional<std::unordered_map<std::string, const interop::NativeProjectConfiguration*>> nativeOverrides;
            if (!overrides.empty())
            {
                nativeOverrides.emplace();
                nativeOverrides->reserve(overrides.size());
            }
            for (const auto& override : overrides)
            {
                if (stop.stop_requested())
                {
                    return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
                }
                const auto canonical = canonicalManifestPath(override.manifestPath);
                if (!canonical)
                {
                    diagnostics.error(DiagnosticCode::ManifestPathResolutionFailure,
                                      {},
                                      "could not canonicalize native override manifest path");
                    return std::unexpected(makeCompileFailure(CompileFailureKind::EnvironmentFailure));
                }
                if (!nativeOverrides->emplace(pathToUtf8(*canonical), &override.configuration).second)
                {
                    diagnostics.error(DiagnosticCode::InvalidNativeHeaderValue,
                                      {},
                                      "duplicate native configuration override for one project manifest");
                    return std::unexpected(sourceDiagnosticsFailure());
                }
            }
            std::optional<std::unordered_map<std::string, const std::vector<ProjectDependency>*>> dependencyInputs;
            if (!dependencyOverrides.empty())
            {
                dependencyInputs.emplace();
                dependencyInputs->reserve(dependencyOverrides.size());
            }
            for (const auto& input : dependencyOverrides)
            {
                if (stop.stop_requested())
                {
                    return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
                }
                if (!input.manifestPath.is_absolute())
                {
                    diagnostics.error(
                        DiagnosticCode::InternalFailure, {}, "dependency override requires an absolute manifest path");
                    return std::unexpected(sourceDiagnosticsFailure());
                }
                const auto canonical = canonicalManifestPath(input.manifestPath, true);
                if (!canonical)
                {
                    diagnostics.error(DiagnosticCode::ManifestPathResolutionFailure,
                                      {},
                                      "could not canonicalize dependency override manifest path");
                    return std::unexpected(makeCompileFailure(CompileFailureKind::EnvironmentFailure));
                }
                std::unordered_set<std::string_view> aliases;
                aliases.reserve(input.dependencies.size());
                for (const auto& dependency : input.dependencies)
                {
                    if (dependency.alias.empty() || !dependency.manifestPath.is_absolute() ||
                        !aliases.insert(dependency.alias).second)
                    {
                        diagnostics.error(DiagnosticCode::InternalFailure,
                                          {},
                                          "dependency override requires unique aliases and absolute paths");
                        return std::unexpected(sourceDiagnosticsFailure());
                    }
                }
                if (!dependencyInputs->emplace(pathToUtf8(*canonical), &input.dependencies).second)
                {
                    diagnostics.error(
                        DiagnosticCode::InternalFailure, {}, "duplicate dependency override for one project manifest");
                    return std::unexpected(sourceDiagnosticsFailure());
                }
            }
            std::size_t appliedDependencyOverrides = 0;
            std::size_t appliedOverrides = 0;
            const auto applyOverride =
                [&](ProjectManifest& manifest,
                    const std::filesystem::path& canonical) -> std::expected<void, CompileFailure>
            {
                if (dependencyInputs)
                {
                    const auto found = dependencyInputs->find(pathToUtf8(canonical));
                    if (found != dependencyInputs->end())
                    {
                        manifest.dependencies = *found->second;
                        ++appliedDependencyOverrides;
                    }
                }
                if (!nativeOverrides)
                {
                    return {};
                }
                const auto found = nativeOverrides->find(pathToUtf8(canonical));
                if (found == nativeOverrides->end())
                {
                    return {};
                }
                manifest.native = *found->second;
                const auto valid = validateNativeBuildConfiguration(manifest);
                if (!valid)
                {
                    diagnostics.error(valid.error().code, {}, valid.error().message);
                    return std::unexpected(makeCompileFailure(compileFailureKind(valid.error().kind)));
                }
                ++appliedOverrides;
                return {};
            };
            std::vector<LoadedProject> projects;
            projects.emplace_back(project);
            std::unordered_map<std::string, std::size_t> projectIds;
            const auto rootCanonical = canonicalManifestPath(project.manifestPath);
            if (!rootCanonical)
            {
                diagnostics.error(DiagnosticCode::ManifestPathResolutionFailure,
                                  {},
                                  "could not canonicalize project manifest '" + pathToUtf8(project.manifestPath) + "'");
                return std::unexpected(makeCompileFailure(CompileFailureKind::EnvironmentFailure));
            }
            projectIds.emplace(pathToUtf8(*rootCanonical), 0);
            if (const auto applied = applyOverride(projects.front().manifest, *rootCanonical); !applied)
            {
                return std::unexpected(applied.error());
            }
            if (stop.stop_requested())
            {
                return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
            }

            struct ProjectFrame
            {
                std::size_t project;
                std::size_t nextDependency = 0;
            };
            std::vector<ProjectFrame> pending;
            if (projects.front().manifest.dependencies.empty())
            {
                projects.front().state = 2;
            }
            else
            {
                pending.push_back({0});
                projects.front().state = 1;
            }
            while (!pending.empty())
            {
                if (stop.stop_requested())
                {
                    return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
                }
                auto& frame = pending.back();
                const auto projectId = frame.project;
                if (frame.nextDependency == projects[projectId].manifest.dependencies.size())
                {
                    projects[projectId].state = 2;
                    pending.pop_back();
                    continue;
                }
                // Copy this edge only. Adding a project may move the parent manifest;
                // no recursive frame retains a copy of its entire dependency list.
                const ProjectDependency dependency = projects[projectId].manifest.dependencies[frame.nextDependency++];
                const auto canonical = canonicalManifestPath(dependency.manifestPath, true);
                if (!canonical)
                {
                    diagnostics.error(DiagnosticCode::ManifestPathResolutionFailure,
                                      {},
                                      "could not resolve dependency '" + dependency.alias + "' manifest '" +
                                          pathToUtf8(dependency.manifestPath) + "'");
                    return std::unexpected(makeCompileFailure(CompileFailureKind::EnvironmentFailure));
                }

                std::size_t dependencyId = 0;
                const auto existing = projectIds.find(pathToUtf8(*canonical));
                if (existing != projectIds.end())
                {
                    dependencyId = existing->second;
                }
                else
                {
                    auto loaded = loadProjectManifest(*canonical);
                    if (!loaded)
                    {
                        const CompileFailureKind failureKind = compileFailureKind(loaded.error().kind);
                        if (failureKind == CompileFailureKind::OutOfMemory ||
                            failureKind == CompileFailureKind::InternalFailure)
                        {
                            return std::unexpected(makeCompileFailure(failureKind));
                        }
                        diagnostics.error(
                            loaded.error().code,
                            {},
                            pathToUtf8(loaded.error().path) +
                                (loaded.error().line == 0 ? std::string{} : ":" + std::to_string(loaded.error().line)) +
                                ": " + loaded.error().message);
                        if (failureKind != CompileFailureKind::SourceDiagnostics)
                        {
                            return std::unexpected(makeCompileFailure(failureKind));
                        }
                        continue;
                    }
                    if (loaded->kind != ProjectKind::Library)
                    {
                        diagnostics.error(DiagnosticCode::DependencyMustReferenceLibrary,
                                          {},
                                          "dependency '" + dependency.alias + "' must reference a library project");
                        continue;
                    }
                    if (const auto applied = applyOverride(*loaded, *canonical); !applied)
                    {
                        return std::unexpected(applied.error());
                    }
                    dependencyId = projects.size();
                    projectIds.emplace(pathToUtf8(*canonical), dependencyId);
                    projects.emplace_back(std::move(*loaded), projectId, dependency.alias);
                }
                projects[projectId].dependencyAliases.emplace(dependency.alias, dependencyId);
                if (projects[dependencyId].state == 1)
                {
                    diagnostics.error(DiagnosticCode::CircularProjectDependency,
                                      {},
                                      "circular project dependency detected through '" + dependency.alias + "'");
                    continue;
                }
                if (stop.stop_requested())
                {
                    return std::unexpected(makeCompileFailure(CompileFailureKind::Cancelled));
                }
                if (pending.size() == kMaximumCompilerGraphDepth)
                {
                    diagnostics.error(DiagnosticCode::ProjectDependencyDepthLimitExceeded,
                                      {},
                                      "project dependency graph exceeds the compiler safety depth limit of " +
                                          std::to_string(kMaximumCompilerGraphDepth));
                    return std::unexpected(makeCompileFailure(CompileFailureKind::ResourceLimitExceeded));
                }
                if (projects[dependencyId].state == 2)
                {
                    continue;
                }
                if (projects[dependencyId].manifest.dependencies.empty())
                {
                    projects[dependencyId].state = 2;
                    continue;
                }
                projects[dependencyId].state = 1;
                pending.push_back({dependencyId});
            }
            if (diagnostics.hasErrors())
            {
                return std::unexpected(sourceDiagnosticsFailure());
            }

            if (nativeOverrides && appliedOverrides != nativeOverrides->size())
            {
                diagnostics.error(DiagnosticCode::InvalidNativeHeaderValue,
                                  {},
                                  "native configuration override does not belong to the project dependency closure");
                return std::unexpected(sourceDiagnosticsFailure());
            }
            if (dependencyInputs && appliedDependencyOverrides != dependencyInputs->size())
            {
                diagnostics.error(DiagnosticCode::InternalFailure,
                                  {},
                                  "dependency override does not belong to the project dependency closure");
                return std::unexpected(sourceDiagnosticsFailure());
            }

            std::vector<ProjectFrame>().swap(pending);
            std::vector<LoadedModule> modules;
            if (project.kind == ProjectKind::Executable)
            {
                const auto entryPath = projectEntrySourcePath(project);
                if (entryPath.filename() != "main.lits")
                {
                    diagnostics.error(
                        DiagnosticCode::EntrySourceMustBeMain, {}, "executable entry source must be named 'main.lits'");
                    return std::unexpected(sourceDiagnosticsFailure());
                }
                const auto sourceId = sourceManager.loadFile(entryPath, stop);
                if (!sourceId)
                {
                    const CompileFailureKind failureKind = compileFailureKind(sourceId.error().kind);
                    if (failureKind == CompileFailureKind::OutOfMemory ||
                        failureKind == CompileFailureKind::InternalFailure ||
                        failureKind == CompileFailureKind::Cancelled)
                    {
                        return std::unexpected(makeCompileFailure(failureKind));
                    }
                    diagnostics.error(sourceId.error().code,
                                      {},
                                      "could not load required main.lits entry source '" + pathToUtf8(entryPath) +
                                          "': " + sourceId.error().message);
                    return std::unexpected(makeCompileFailure(failureKind));
                }
                modules.emplace_back(project.entryModule, *sourceId);
            }
            else
            {
                auto appended = appendProjectModules(sourceManager, 0, projects.front(), modules, diagnostics, stop);
                if (!appended)
                {
                    return std::unexpected(appended.error());
                }
            }

            for (std::size_t projectId = 1; projectId < projects.size(); ++projectId)
            {
                auto appended =
                    appendProjectModules(sourceManager, projectId, projects[projectId], modules, diagnostics, stop);
                if (!appended)
                {
                    return std::unexpected(appended.error());
                }
            }
            return compileLoadedTypedModules(sourceManager,
                                             std::move(modules),
                                             std::move(projects),
                                             diagnostics,
                                             project.kind == ProjectKind::Executable,
                                             std::move(stop),
                                             publishedInterface,
                                             editorIndex,
                                             integerOverflowMode,
                                             discovery,
                                             tokenCache);
        });
}
}

std::expected<NativeProjectBuildDiscovery, CompileFailure> discoverNativeProjectBuild(SourceManager& sourceManager,
                                                                                      const ProjectManifest& project,
                                                                                      DiagnosticSink& diagnostics,
                                                                                      std::stop_token stop) noexcept
{
    return containCompileBoundary<NativeProjectBuildDiscovery>(
        [&]() -> std::expected<NativeProjectBuildDiscovery, CompileFailure>
        {
            NativeProjectBuildDiscovery discovery;
            const auto parsed = compileProjectToTypedIrImpl(sourceManager,
                                                            project,
                                                            diagnostics,
                                                            std::move(stop),
                                                            nullptr,
                                                            nullptr,
                                                            IntegerOverflowMode::Checked,
                                                            {},
                                                            &discovery);
            if (!parsed)
            {
                return std::unexpected(parsed.error());
            }
            return discovery;
        });
}

std::expected<std::unique_ptr<TypedProgram>, CompileFailure>
compileProjectToTypedIr(SourceManager& sourceManager,
                        const ProjectManifest& project,
                        DiagnosticSink& diagnostics,
                        std::stop_token stop,
                        std::optional<PublicInterface>* publishedInterface,
                        EditorIndex* editorIndex,
                        std::span<const NativeProjectConfigurationOverride> overrides,
                        std::span<const ProjectDependencyOverride> dependencyOverrides,
                        EditorTokenCache* tokenCache) noexcept
{
    const auto mode =
        project.target == ProjectBuildTarget::Native && project.configuration == ProjectBuildConfigurationName::Release
            ? IntegerOverflowMode::Wrapping
            : IntegerOverflowMode::Checked;
    return compileProjectToTypedIrImpl(sourceManager,
                                       project,
                                       diagnostics,
                                       std::move(stop),
                                       publishedInterface,
                                       editorIndex,
                                       mode,
                                       overrides,
                                       nullptr,
                                       dependencyOverrides,
                                       tokenCache);
}

std::expected<BytecodeProgram, CompileFailure>
compileProject(SourceManager& sourceManager,
               const ProjectManifest& project,
               DiagnosticSink& diagnostics,
               std::span<const NativeProjectConfigurationOverride> overrides,
               std::span<const ProjectDependencyOverride> dependencyOverrides) noexcept
{
    return containCompileBoundary<BytecodeProgram>(
        [&]() -> std::expected<BytecodeProgram, CompileFailure>
        {
            auto typedProgram = compileProjectToTypedIrImpl(sourceManager,
                                                            project,
                                                            diagnostics,
                                                            {},
                                                            nullptr,
                                                            nullptr,
                                                            IntegerOverflowMode::Checked,
                                                            overrides,
                                                            nullptr,
                                                            dependencyOverrides);
            if (!typedProgram)
            {
                return std::unexpected(typedProgram.error());
            }
            BytecodeGenerator generator;
            auto bytecode = generator.generate(
                **typedProgram, project.kind == ProjectKind::Executable, project.kind == ProjectKind::Executable);
            if (!bytecode)
            {
                diagnostics.error(DiagnosticCode::InternalFailure,
                                  bytecode.error().range,
                                  "bytecode generation failed: " + bytecode.error().message);
                return std::unexpected(makeCompileFailure(CompileFailureKind::InternalFailure));
            }
            bytecode->callLimits = project.callLimits;
            if (project.kind == ProjectKind::Executable && (*typedProgram)->linkProjectDependencyCount() != 0)
            {
                return linkExecutableProjectClosure(**typedProgram, std::move(*bytecode));
            }
            return std::move(*bytecode);
        });
}

std::expected<BytecodeArtifact, CompileFailure>
compileVmProjectArtifact(SourceManager& sourceManager,
                         const ProjectManifest& project,
                         DiagnosticSink& diagnostics,
                         std::span<const NativeProjectConfigurationOverride> overrides,
                         std::span<const ProjectDependencyOverride> dependencyOverrides) noexcept
{
    return containCompileBoundary<BytecodeArtifact>(
        [&]() -> std::expected<BytecodeArtifact, CompileFailure>
        {
            auto typedProgram = compileProjectToTypedIrImpl(sourceManager,
                                                            project,
                                                            diagnostics,
                                                            {},
                                                            nullptr,
                                                            nullptr,
                                                            IntegerOverflowMode::Checked,
                                                            overrides,
                                                            nullptr,
                                                            dependencyOverrides);
            if (!typedProgram)
            {
                return std::unexpected(typedProgram.error());
            }
            BytecodeGenerator generator;
            auto bytecode = generator.generate(
                **typedProgram, project.kind == ProjectKind::Executable, project.kind == ProjectKind::Executable);
            if (!bytecode)
            {
                diagnostics.error(DiagnosticCode::InternalFailure,
                                  bytecode.error().range,
                                  "bytecode generation failed: " + bytecode.error().message);
                return std::unexpected(makeCompileFailure(CompileFailureKind::InternalFailure));
            }

            bytecode->callLimits = project.callLimits;
            if (project.kind == ProjectKind::Executable)
            {
                if ((*typedProgram)->linkProjectDependencyCount() != 0)
                {
                    auto linked = linkExecutableProjectClosure(**typedProgram, std::move(*bytecode));
                    if (!linked)
                    {
                        return std::unexpected(linked.error());
                    }
                    return BytecodeArtifact{
                        .kind = BytecodeArtifactKind::Executable,
                        .program = std::move(*linked),
                    };
                }
                return BytecodeArtifact{
                    .kind = BytecodeArtifactKind::Executable,
                    .program = std::move(*bytecode),
                };
            }

            if ((*typedProgram)->linkProjectDependencyCount() != 0)
            {
                auto partition = partitionBytecodeLibraryProjectClosure(**typedProgram, std::move(*bytecode));
                if (!partition)
                {
                    return std::unexpected(makeCompileFailure(compileFailureKind(partition.error().kind)));
                }
                return std::move(partition->library);
            }

            auto artifact = buildBytecodeLinkableLibraryArtifact(**typedProgram, std::move(*bytecode));
            if (!artifact)
            {
                return std::unexpected(makeCompileFailure(compileFailureKind(artifact.error().kind)));
            }
            return std::move(*artifact);
        });
}

} // namespace litrity
