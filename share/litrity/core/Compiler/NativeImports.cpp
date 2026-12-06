#include "Compiler/NativeImports.h"
#include "Compiler/StringLiteral.h"
#include "Interop/PreparedNativeHeader.h"
#include "Support/PathEncoding.h"
#include "Runtime/UnicodeCore.h"
#include <algorithm>
#include <new>
#include <span>
#include <stdexcept>
#include <unordered_set>

namespace litrity
{
namespace
{
bool identifier(std::string_view name) noexcept
{
    if (name.empty())
    {
        return false;
    }
    for (std::size_t index = 0; index < name.size(); ++index)
    {
        const char c = name[index];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_')
        {
            continue;
        }
        if (index != 0 && c >= '0' && c <= '9')
        {
            continue;
        }
        return false;
    }
    return true;
}

bool singleLine(std::string_view text) noexcept
{
    return text.find_first_of("\r\n") == std::string_view::npos && text.find('\0') == std::string_view::npos &&
           unicode::isValidUtf8(text);
}

} // namespace

std::expected<void, ProjectError> validateNativeBuildConfiguration(const ProjectManifest& project)
{
    const auto& config = project.native;
    const auto bad = [&](DiagnosticCode code, std::string message) -> std::expected<void, ProjectError>
    {
        return std::unexpected(
            ProjectError{ProjectErrorKind::InvalidManifest, code, project.manifestPath, 0, std::move(message)});
    };
    if (config.headers.size() > 1024)
    {
        return std::unexpected(ProjectError{ProjectErrorKind::ResourceLimitExceeded});
    }
    if (!config.enabled)
    {
        if (!config.targetTriple.empty() || !config.headers.empty() || config.automatic || !config.libraries.empty() ||
            !config.includeDirectories.empty() || !config.libraryDirectories.empty() || !config.sources.empty() ||
            !config.compileOptions.empty() || !config.linkOptions.empty())
        {
            return bad(DiagnosticCode::NativeManifestEnableRequired,
                       "native build configuration is disabled while inputs are present");
        }
        return {};
    }
    if ((!config.automatic && config.targetTriple.empty()) || !singleLine(config.targetTriple))
    {
        return bad(DiagnosticCode::InvalidNativeManifestTarget,
                   "enabled native configuration requires a valid explicit native.target");
    }
    const auto checkPath = [&](std::string_view path) -> std::expected<void, ProjectError>
    {
        const auto resolved = interop::resolveNativeHeaderPath(project.manifestPath, path);
        if (!resolved)
        {
            const auto kind = resolved.error().kind == interop::NativeHeaderErrorKind::OutOfMemory
                                  ? ProjectErrorKind::OutOfMemory
                              : resolved.error().kind == interop::NativeHeaderErrorKind::ResourceLimitExceeded
                                  ? ProjectErrorKind::ResourceLimitExceeded
                              : resolved.error().kind == interop::NativeHeaderErrorKind::InvalidPath
                                  ? ProjectErrorKind::InvalidManifest
                                  : ProjectErrorKind::InternalFailure;
            return std::unexpected(
                ProjectError{kind,
                             kind == ProjectErrorKind::InvalidManifest ? DiagnosticCode::InvalidNativeManifestPath
                                                                       : projectFailureDiagnosticCode(kind),
                             project.manifestPath,
                             0,
                             "native path must be absolute or declaring-manifest-relative, not drive-relative"});
        }
        return {};
    };
    for (const auto* values : {&config.libraries,
                               &config.includeDirectories,
                               &config.libraryDirectories,
                               &config.sources,
                               &config.compileOptions,
                               &config.linkOptions})
    {
        if (values->size() > 1024)
        {
            return std::unexpected(ProjectError{ProjectErrorKind::ResourceLimitExceeded});
        }
        if (std::ranges::any_of(*values,
                                [](const auto& value)
                                {
                                    return value.empty() || !singleLine(value);
                                }))
        {
            return bad(DiagnosticCode::InvalidNativeManifestArray,
                       "native build settings require nonempty single-line strings");
        }
    }
    for (const auto* paths : {&config.includeDirectories, &config.libraryDirectories, &config.sources})
    {
        for (const auto& path : *paths)
        {
            const auto valid = checkPath(path);
            if (!valid)
            {
                return valid;
            }
        }
    }
    for (std::size_t index = 0; index < config.headers.size(); ++index)
    {
        const auto& header = config.headers[index];
        if (!identifier(header.id) || header.include.empty() || !singleLine(header.include) ||
            !identifier(interop::nativeHeaderProvider(header)) ||
            header.threading > interop::NativeThreading::Concurrent)
        {
            return bad(DiagnosticCode::InvalidNativeHeaderValue,
                       "native header '" + header.id +
                           "' requires a valid include spelling and internal header configuration");
        }
        for (std::size_t prior = 0; prior < index; ++prior)
        {
            if (config.headers[prior].include == header.include || config.headers[prior].id == header.id)
            {
                return bad(DiagnosticCode::DuplicateNativeHeader,
                           "native include spelling has more than one configured header");
            }
        }
        if (!header.path.empty() || !config.automatic)
        {
            const auto valid = checkPath(header.path);
            if (!valid)
            {
                return valid;
            }
        }
        if (!header.preparedMetadataPath.empty())
        {
            const auto metadataPath = checkPath(header.preparedMetadataPath);
            if (!metadataPath)
            {
                return metadataPath;
            }
        }
        if (header.includeDirectories.size() > 1024 || header.systemIncludeDirectories.size() > 1024 ||
            header.definitions.size() > 1024)
        {
            return std::unexpected(ProjectError{ProjectErrorKind::ResourceLimitExceeded});
        }
        for (std::size_t definition = 0; definition < header.definitions.size(); ++definition)
        {
            const auto& value = header.definitions[definition];
            if (!identifier(value.name) || !singleLine(value.value))
            {
                return bad(DiagnosticCode::InvalidNativeDefinition, "invalid native definition");
            }
            for (std::size_t prior = 0; prior < definition; ++prior)
            {
                if (header.definitions[prior].name == value.name)
                {
                    return bad(DiagnosticCode::DuplicateNativeDefinition, "duplicate native definition");
                }
            }
        }
        for (const auto* paths : {&header.includeDirectories, &header.systemIncludeDirectories})
        {
            for (const auto& path : *paths)
            {
                const auto validDirectory = checkPath(path);
                if (!validDirectory)
                {
                    return validDirectory;
                }
            }
        }
    }
    return {};
}

std::expected<NativeConventionalInputs, interop::NativeHeaderError>
discoverNativeConventionalInputs(const ProjectManifest& project, std::stop_token stop) noexcept
{
    using namespace interop;
    try
    {
        NativeConventionalInputs result;
        std::unordered_set<std::string> sourceNames;
        std::size_t entries = 0;
        const auto failure = [](NativeHeaderErrorKind kind, std::string detail)
        {
            return std::unexpected(NativeHeaderError{.kind = kind, .detail = std::move(detail)});
        };
        for (const auto name : {"native_src", "native_lib"})
        {
            const auto root = project.manifestPath.parent_path() / name;
            std::error_code error;
            const auto rootStatus = std::filesystem::symlink_status(root, error);
            if (error == std::errc::no_such_file_or_directory ||
                (!error && rootStatus.type() == std::filesystem::file_type::not_found))
            {
                continue;
            }
            if (error || !std::filesystem::is_directory(rootStatus))
            {
                return failure(NativeHeaderErrorKind::InvalidPath,
                               "native discovery root must be an accessible directory, not a symbolic link: " +
                                   pathToUtf8(root));
            }
            const auto absolute = resolveNativeHeaderPath(project.manifestPath, pathToUtf8(root));
            if (!absolute)
            {
                return std::unexpected(absolute.error());
            }
            const auto canonicalRoot = std::filesystem::canonical(*absolute, error);
            if (error)
            {
                return failure(NativeHeaderErrorKind::InvalidPath, "could not resolve native discovery root");
            }
            if (result.includeDirectories.size() == 1024)
            {
                return failure(NativeHeaderErrorKind::ResourceLimitExceeded,
                               "native directory discovery exceeds the 1024 include directory limit");
            }
            result.roots.push_back(pathToUtf8(canonicalRoot));
            result.includeDirectories.push_back(result.roots.back());
            std::filesystem::recursive_directory_iterator iterator(canonicalRoot, error), end;
            if (error)
            {
                return failure(NativeHeaderErrorKind::InvalidPath,
                               "could not enumerate native directory: " + pathToUtf8(*absolute));
            }
            while (iterator != end)
            {
                if (stop.stop_requested())
                {
                    return failure(NativeHeaderErrorKind::ResourceLimitExceeded, "native discovery cancelled");
                }
                if (++entries > 65536 || iterator.depth() >= 128)
                {
                    return failure(NativeHeaderErrorKind::ResourceLimitExceeded,
                                   "native directory discovery exceeds its entry or depth limit");
                }
                const auto& entry = *iterator;
                auto status = entry.symlink_status(error);
                if (error)
                {
                    return failure(NativeHeaderErrorKind::InvalidPath, "could not inspect native directory entry");
                }
                if (std::filesystem::is_symlink(status))
                {
                    status = entry.status(error);
                    if (error || !std::filesystem::is_regular_file(status))
                    {
                        return failure(NativeHeaderErrorKind::InvalidPath,
                                       "native discovery symbolic links must resolve to regular files; directory links "
                                       "are not traversed: " +
                                           pathToUtf8(entry.path()));
                    }
                }
                if (std::filesystem::is_directory(status))
                {
                    if (result.includeDirectories.size() == 1024)
                    {
                        return failure(NativeHeaderErrorKind::ResourceLimitExceeded,
                                       "native directory discovery exceeds the 1024 include directory limit");
                    }
                    const auto path = resolveNativeHeaderPath(project.manifestPath, pathToUtf8(entry.path()));
                    if (!path)
                    {
                        return std::unexpected(path.error());
                    }
                    result.includeDirectories.push_back(pathToUtf8(*path));
                }
                else if (std::filesystem::is_regular_file(status) && std::string_view(name) == "native_src")
                {
                    const auto extension = pathToUtf8(entry.path().extension());
                    if (extension == ".c" || extension == ".cc" || extension == ".cpp" || extension == ".cxx" ||
                        extension == ".c++" || extension == ".C")
                    {
                        const auto path = resolveNativeHeaderPath(project.manifestPath, pathToUtf8(entry.path()));
                        if (!path)
                        {
                            return std::unexpected(path.error());
                        }
                        const auto canonical = std::filesystem::canonical(*path, error);
                        if (error)
                        {
                            return failure(NativeHeaderErrorKind::InvalidPath,
                                           "could not resolve discovered native source");
                        }
                        auto name = pathToUtf8(canonical);
                        if (sourceNames.insert(name).second)
                        {
                            if (result.sources.size() == 1024)
                            {
                                return failure(NativeHeaderErrorKind::ResourceLimitExceeded,
                                               "native directory discovery exceeds the 1024 source limit");
                            }
                            result.sources.push_back(std::move(name));
                        }
                    }
                }
                iterator.increment(error);
                if (error)
                {
                    return failure(NativeHeaderErrorKind::InvalidPath, "could not enumerate native directory entry");
                }
            }
        }
        std::ranges::sort(result.roots);
        std::ranges::sort(result.includeDirectories);
        std::ranges::sort(result.sources);
        return result;
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(interop::NativeHeaderError{.kind = interop::NativeHeaderErrorKind::OutOfMemory});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(
            interop::NativeHeaderError{.kind = interop::NativeHeaderErrorKind::ResourceLimitExceeded});
    }
    catch (...)
    {
        return std::unexpected(interop::NativeHeaderError{.kind = interop::NativeHeaderErrorKind::InternalFailure});
    }
}

std::expected<interop::NativeHeaderConfiguration, interop::NativeHeaderError>
resolveNativeBuildHeader(const ProjectManifest& project,
                         const interop::NativeHeaderConfiguration& header,
                         const NativeConventionalInputs& conventional) noexcept
{
    using namespace interop;
    try
    {
        NativeHeaderConfiguration result = header;
        const auto resolve = [&](std::string& value) -> std::expected<void, NativeHeaderError>
        {
            const auto path = resolveNativeHeaderPath(project.manifestPath, value);
            if (!path)
            {
                return std::unexpected(path.error());
            }
            value = pathToUtf8(*path);
            return {};
        };
        if (!project.native.includeDirectories.empty())
        {
            std::vector<std::string> combined;
            combined.reserve(project.native.includeDirectories.size() + result.includeDirectories.size());
            combined.insert(
                combined.end(), project.native.includeDirectories.begin(), project.native.includeDirectories.end());
            for (auto& directory : result.includeDirectories)
            {
                combined.push_back(std::move(directory));
            }
            result.includeDirectories = std::move(combined);
        }
        for (auto& directory : result.includeDirectories)
        {
            if (const auto valid = resolve(directory); !valid)
            {
                return std::unexpected(valid.error());
            }
            std::error_code error;
            const auto canonical = std::filesystem::weakly_canonical(pathFromUtf8(directory), error);
            if (error)
            {
                return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidPath,
                                                         .detail = "could not resolve native include directory"});
            }
            directory = pathToUtf8(canonical);
        }
        for (auto& directory : result.systemIncludeDirectories)
        {
            if (const auto valid = resolve(directory); !valid)
            {
                return std::unexpected(valid.error());
            }
        }
        if (!result.preparedMetadataPath.empty())
        {
            if (const auto valid = resolve(result.preparedMetadataPath); !valid)
            {
                return std::unexpected(valid.error());
            }
        }
        std::unordered_set<std::string> directoryNames;
        std::erase_if(result.includeDirectories,
                      [&](const auto& directory)
                      {
                          return !directoryNames.insert(directory).second;
                      });
        if (result.includeDirectories.size() > 1024)
        {
            return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
        }
        const auto explicitDirectoryCount = result.includeDirectories.size();
        for (const auto& directory : conventional.includeDirectories)
        {
            if (directoryNames.insert(directory).second)
            {
                if (result.includeDirectories.size() == 1024)
                {
                    return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
                }
                result.includeDirectories.push_back(directory);
            }
        }
        const auto select = [&](const std::filesystem::path& path) -> std::expected<bool, NativeHeaderError>
        {
            std::error_code error;
            const bool regular = std::filesystem::is_regular_file(path, error);
            if (error && error != std::errc::no_such_file_or_directory)
            {
                return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidPath,
                                                         .detail = "could not inspect native header path"});
            }
            if (regular)
            {
                result.path = pathToUtf8(path);
            }
            return regular;
        };
        if (!result.path.empty())
        {
            const auto path = resolveNativeHeaderPath(project.manifestPath, result.path);
            if (!path)
            {
                return std::unexpected(path.error());
            }
            const auto selected = select(*path);
            if (!selected)
            {
                return std::unexpected(selected.error());
            }
            if (*selected)
            {
                return result;
            }
        }
        else
        {
            const auto path = resolveNativeHeaderPath(project.manifestPath, result.include);
            if (!path)
            {
                return std::unexpected(path.error());
            }
            const auto selected = select(*path);
            if (!selected)
            {
                return std::unexpected(selected.error());
            }
            if (*selected)
            {
                return result;
            }
            const auto include = pathFromUtf8(result.include);
            if (!include.is_absolute())
            {
                for (const auto directories :
                     {std::span<const std::string>(result.includeDirectories).first(explicitDirectoryCount),
                      std::span<const std::string>(result.systemIncludeDirectories)})
                {
                    for (const auto& directory : directories)
                    {
                        const auto found = select(pathFromUtf8(directory) / include);
                        if (!found)
                        {
                            return std::unexpected(found.error());
                        }
                        if (*found)
                        {
                            return result;
                        }
                    }
                }
                const auto search =
                    [&](const std::vector<std::string>& directories) -> std::expected<bool, NativeHeaderError>
                {
                    std::optional<std::filesystem::path> match;
                    for (const auto& directory : directories)
                    {
                        const auto candidate = pathFromUtf8(directory) / include;
                        const auto found = select(candidate);
                        if (!found)
                        {
                            return std::unexpected(found.error());
                        }
                        if (!*found)
                        {
                            continue;
                        }
                        std::error_code error;
                        const auto canonical = std::filesystem::canonical(candidate, error);
                        if (error)
                        {
                            return std::unexpected(
                                NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidPath,
                                                  .detail = "could not resolve discovered native header"});
                        }
                        if (match && *match != canonical)
                        {
                            return std::unexpected(
                                NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidPath,
                                                  .detail = "ambiguous native header '" + result.include +
                                                            "'; use a relative path that distinguishes the headers"});
                        }
                        match = canonical;
                    }
                    if (match)
                    {
                        result.path = pathToUtf8(*match);
                    }
                    return match.has_value();
                };
                if (include.has_parent_path())
                {
                    const auto exact = search(conventional.roots);
                    if (!exact)
                    {
                        return std::unexpected(exact.error());
                    }
                    if (*exact)
                    {
                        return result;
                    }
                }
                const auto found = search(conventional.includeDirectories);
                if (!found)
                {
                    return std::unexpected(found.error());
                }
                if (*found)
                {
                    return result;
                }
            }
        }
        return std::unexpected(
            NativeHeaderError{.kind = NativeHeaderErrorKind::MissingPath,
                              .detail = "native header was not found in its configured search paths"});
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::OutOfMemory});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
    }
    catch (...)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InternalFailure});
    }
}

std::expected<NativeHeaderImport, interop::NativeHeaderError>
importNativeHeader(const ProjectManifest& project, const NativeIncludeDecl& declaration) noexcept
{
    using namespace interop;
    try
    {
        if (!project.native.enabled)
        {
            return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidConfiguration,
                                                     .code = DiagnosticCode::NativeHeaderConfigurationRequired,
                                                     .detail = "native includes require enabled configuration"});
        }
        auto key = decodeStringLiteral(declaration.literal, declaration.literalKind);
        if (!key)
        {
            return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InternalFailure});
        }
        if (key->empty() || key->find('\0') != std::string::npos)
        {
            return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidConfiguration,
                                                     .code = DiagnosticCode::InvalidNativeIncludeKey,
                                                     .detail = "invalid native include key"});
        }
        const auto header = std::ranges::find(project.native.headers, *key, &NativeHeaderConfiguration::include);
        if (header == project.native.headers.end())
        {
            return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidConfiguration,
                                                     .code = DiagnosticCode::NativeHeaderNotConfigured,
                                                     .detail = "native include has no configured header"});
        }
        return importNativeHeader(project, *header);
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::OutOfMemory, .detail = {}});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded, .detail = {}});
    }
    catch (...)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InternalFailure, .detail = {}});
    }
}

std::expected<NativeHeaderImport, interop::NativeHeaderError>
importNativeHeader(const ProjectManifest& project, const interop::NativeHeaderConfiguration& header) noexcept
{
    using namespace interop;
    try
    {
        if (header.preparedMetadataPath.empty())
        {
            return std::unexpected(NativeHeaderError{
                .kind = NativeHeaderErrorKind::ToolFailure,
                .detail = "native headers require prepared declarations from the automatic CMake build"});
        }
        auto prepared = loadPreparedNativeHeader(project.manifestPath, header, project.native.targetTriple);
        if (!prepared)
        {
            return std::unexpected(prepared.error());
        }
        return NativeHeaderImport{.include = header.include,
                                  .provider = project.name + "::" + std::string(nativeHeaderProvider(header)),
                                  .declarations = std::move(prepared->declarations),
                                  .registered = true,
                                  .connection = std::move(prepared->connection),
                                  .target = std::move(prepared->target),
                                  .threading = header.threading};
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::OutOfMemory, .detail = {}});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded, .detail = {}});
    }
    catch (...)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InternalFailure, .detail = {}});
    }
}
}
