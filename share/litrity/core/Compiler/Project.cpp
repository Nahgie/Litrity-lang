#include "Runtime/PhysicalSize.h"
#include "Compiler/Project.h"
#include "Compiler/ProjectName.h"
#include "Runtime/UnicodeCore.h"
#include "Support/PathEncoding.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <new>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <limits>

namespace litrity
{
namespace
{

constexpr std::uintmax_t kMaximumProjectManifestBytes = std::uint64_t{64} * 1024U * 1024U;

ProjectError projectExceptionFallback(ProjectErrorKind kind) noexcept
{
    return ProjectError{.kind = kind};
}

std::string_view trim(std::string_view text) noexcept
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
    {
        text.remove_suffix(1);
    }
    return text;
}

std::string_view removeComment(std::string_view line) noexcept
{
    char quote = '\0';
    bool escaped = false;
    for (std::size_t index = 0; index < line.size(); ++index)
    {
        const char character = line[index];
        if (escaped)
        {
            escaped = false;
            continue;
        }
        if (quote == '"' && character == '\\')
        {
            escaped = true;
            continue;
        }
        if (character == '\'' || character == '"')
        {
            if (quote == '\0')
            {
                quote = character;
            }
            else if (quote == character)
            {
                quote = '\0';
            }
            continue;
        }
        if (character == '#' && quote == '\0')
        {
            return line.substr(0, index);
        }
    }
    return line;
}

std::optional<std::size_t> findAssignment(std::string_view line) noexcept
{
    char quote = '\0';
    bool escaped = false;
    for (std::size_t index = 0; index < line.size(); ++index)
    {
        const char character = line[index];
        if (escaped)
        {
            escaped = false;
            continue;
        }
        if (quote == '"' && character == '\\')
        {
            escaped = true;
            continue;
        }
        if (character == '\'' || character == '"')
        {
            if (quote == '\0')
            {
                quote = character;
            }
            else if (quote == character)
            {
                quote = '\0';
            }
            continue;
        }
        if (character == '=' && quote == '\0')
        {
            return index;
        }
    }
    return std::nullopt;
}

std::optional<std::string> parseString(std::string_view value)
{
    value = trim(value);
    if (!unicode::isValidUtf8(value) || value.find('\0') != std::string_view::npos)
    {
        return std::nullopt;
    }
    if (value.size() < 2 ||
        ((value.front() != '"' || value.back() != '"') && (value.front() != '\'' || value.back() != '\'')))
    {
        return std::nullopt;
    }
    const char quote = value.front();
    std::string result;
    for (std::size_t index = 1; index + 1 < value.size(); ++index)
    {
        const char character = value[index];
        if (character == quote)
        {
            return std::nullopt;
        }
        if (quote == '\'' || character != '\\')
        {
            result.push_back(character);
            continue;
        }
        // An escape cannot consume the required closing quote.
        if (++index >= value.size() - 1)
        {
            return std::nullopt;
        }
        switch (value[index])
        {
        case '\\':
            result.push_back('\\');
            break;
        case '"':
            result.push_back('"');
            break;
        case 'n':
            result.push_back('\n');
            break;
        case 'r':
            result.push_back('\r');
            break;
        case 't':
            result.push_back('\t');
            break;
        default:
            return std::nullopt;
        }
    }
    return result;
}

std::optional<bool> parseBool(std::string_view value) noexcept
{
    value = trim(value);
    if (value == "true")
    {
        return true;
    }
    if (value == "false")
    {
        return false;
    }
    return std::nullopt;
}

bool validModuleName(std::string_view name) noexcept
{
    bool needFirst = true;
    for (const char character : name)
    {
        if (character == '.')
        {
            if (needFirst)
            {
                return false;
            }
            needFirst = true;
            continue;
        }
        const bool letter =
            (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') || character == '_';
        const bool digit = character >= '0' && character <= '9';
        if (needFirst && !letter)
        {
            return false;
        }
        if (!needFirst && !letter && !digit)
        {
            return false;
        }
        needFirst = false;
    }
    return !name.empty() && !needFirst;
}

bool safeRelativePath(const std::filesystem::path& path)
{
    if (path.empty() || path.is_absolute() || path.has_root_name())
    {
        return false;
    }
    for (const std::filesystem::path& component : path)
    {
        if (component == "..")
        {
            return false;
        }
    }
    return true;
}

ProjectError invalid(DiagnosticCode code, const std::filesystem::path& path, std::size_t line, std::string message)
{
    return ProjectError{
        .kind = ProjectErrorKind::InvalidManifest,
        .code = code,
        .path = path,
        .line = line,
        .message = std::move(message),
    };
}

} // namespace

std::expected<std::filesystem::path, ProjectError>
discoverProjectManifest(const std::filesystem::path& start, const std::filesystem::path& stopDirectory) noexcept
{
    return discoverProjectManifest(start, stopDirectory, {});
}

std::expected<std::filesystem::path, ProjectError>
discoverProjectManifest(const std::filesystem::path& start,
                        const std::filesystem::path& stopDirectory,
                        const std::filesystem::path& expectedManifest) noexcept
{
    try
    {
        std::error_code errorCode;
        std::filesystem::path directory = std::filesystem::absolute(start, errorCode);
        if (errorCode)
        {
            return std::unexpected(ProjectError{
                .kind = ProjectErrorKind::FileSystem,
                .code = DiagnosticCode::ProjectSearchPathResolutionFailure,
                .path = start,
                .message = "could not resolve project search path",
            });
        }
        const bool isDirectory = std::filesystem::is_directory(directory, errorCode);
        if (errorCode)
        {
            return std::unexpected(ProjectError{
                .kind = ProjectErrorKind::FileSystem,
                .code = DiagnosticCode::ProjectSearchPathInspectionFailure,
                .path = directory,
                .message = "could not inspect project search path",
            });
        }
        if (!isDirectory)
        {
            directory = directory.parent_path();
        }

        while (!directory.empty())
        {
            std::optional<std::filesystem::path> manifest;
            std::filesystem::directory_iterator iterator(directory, errorCode);
            const std::filesystem::directory_iterator end;
            if (errorCode)
            {
                return std::unexpected(ProjectError{
                    .kind = ProjectErrorKind::FileSystem,
                    .code = DiagnosticCode::ProjectDirectoryInspectionFailure,
                    .path = directory,
                    .message = "could not inspect directory while discovering project",
                });
            }
            while (iterator != end)
            {
                if (iterator->path().extension() == ".litsproj")
                {
                    const bool regularFile = iterator->is_regular_file(errorCode);
                    if (errorCode)
                    {
                        break;
                    }
                    if (!regularFile)
                    {
                        iterator.increment(errorCode);
                        if (errorCode)
                        {
                            break;
                        }
                        continue;
                    }
                    if (manifest)
                    {
                        return std::unexpected(ProjectError{
                            .kind = ProjectErrorKind::MultipleManifests,
                            .path = directory,
                            .message = "multiple .litsproj files exist in the same project root",
                        });
                    }
                    manifest = iterator->path();
                }
                iterator.increment(errorCode);
                if (errorCode)
                {
                    break;
                }
            }
            if (errorCode)
            {
                return std::unexpected(ProjectError{
                    .kind = ProjectErrorKind::FileSystem,
                    .code = DiagnosticCode::ProjectDirectoryInspectionFailure,
                    .path = directory,
                    .message = "could not inspect directory while discovering project",
                });
            }
            if (manifest)
            {
                if (!expectedManifest.empty() && expectedManifest != *manifest &&
                    !std::filesystem::equivalent(expectedManifest, *manifest, errorCode))
                {
                    return std::unexpected(ProjectError{
                        .kind = ProjectErrorKind::FileSystem,
                        .code = DiagnosticCode::ExplicitManifestMismatch,
                        .path = expectedManifest,
                        .message = "the specified file is not the unique .litsproj manifest in its directory",
                    });
                }
                return std::move(*manifest);
            }
            if (!stopDirectory.empty() && directory.lexically_normal() == stopDirectory.lexically_normal())
            {
                break;
            }
            std::filesystem::path parent = directory.parent_path();
            if (parent == directory)
            {
                break;
            }
            directory = std::move(parent);
        }
        return std::unexpected(ProjectError{
            .kind = ProjectErrorKind::NotFound,
            .path = start,
            .message = "no .litsproj file was found in this directory or its parents",
        });
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(projectExceptionFallback(ProjectErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(projectExceptionFallback(ProjectErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(projectExceptionFallback(ProjectErrorKind::InternalFailure));
    }
}

std::expected<ProjectManifest, ProjectError> loadProjectManifest(const std::filesystem::path& manifestPath) noexcept
{
    return loadProjectManifest(manifestPath, nullptr);
}

std::expected<ProjectManifest, ProjectError> loadProjectManifest(const std::filesystem::path& manifestPath,
                                                                 ProjectErrorSource* errorSource) noexcept
{
    if (errorSource != nullptr)
    {
        *errorSource = {};
    }
    try
    {
        std::ifstream input(manifestPath, std::ios::binary);
        if (!input)
        {
            return std::unexpected(ProjectError{
                .kind = ProjectErrorKind::FileSystem,
                .code = DiagnosticCode::ProjectManifestOpenFailure,
                .path = manifestPath,
                .message = "could not open project manifest",
            });
        }
        std::error_code sizeError;
        const std::uintmax_t manifestBytes = std::filesystem::file_size(manifestPath, sizeError);
        if (!sizeError && manifestBytes > kMaximumProjectManifestBytes)
        {
            return std::unexpected(ProjectError{
                .kind = ProjectErrorKind::ResourceLimitExceeded,
                .code = DiagnosticCode::ManifestSizeLimitExceeded,
                .path = manifestPath,
                .message = "project manifest exceeds the 67108864 byte "
                           "implementation safety limit",
            });
        }

        std::string contents;
        if (!sizeError)
        {
            if (manifestBytes > contents.max_size())
            {
                return std::unexpected(ProjectError{
                    .kind = ProjectErrorKind::ResourceLimitExceeded,
                    .code = DiagnosticCode::ManifestSizeLimitExceeded,
                    .path = manifestPath,
                    .message = "project manifest is too large for this host",
                });
            }
            contents.reserve(static_cast<std::size_t>(manifestBytes));
        }

        constexpr std::size_t kReadBufferBytes = runtime::physicalSizeLimit(std::min<std::uintmax_t>(
            std::uint64_t{64} * 1024U, static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max())));
        std::array<char, kReadBufferBytes> buffer{};
        while (input)
        {
            input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize readCount = input.gcount();
            if (readCount <= 0)
            {
                break;
            }
            const std::size_t count = static_cast<std::size_t>(readCount);
            if (contents.size() > kMaximumProjectManifestBytes ||
                count > kMaximumProjectManifestBytes - contents.size())
            {
                return std::unexpected(ProjectError{
                    .kind = ProjectErrorKind::ResourceLimitExceeded,
                    .code = DiagnosticCode::ManifestSizeLimitExceeded,
                    .path = manifestPath,
                    .message = "project manifest exceeds the 67108864 byte "
                               "implementation safety limit",
                });
            }
            contents.append(buffer.data(), count);
        }
        if (input.bad())
        {
            return std::unexpected(ProjectError{
                .kind = ProjectErrorKind::FileSystem,
                .code = DiagnosticCode::ProjectManifestReadFailure,
                .path = manifestPath,
                .message = "could not read project manifest",
            });
        }

        std::error_code absoluteError;
        const std::filesystem::path absoluteManifest = std::filesystem::absolute(manifestPath, absoluteError);
        if (absoluteError)
        {
            return std::unexpected(ProjectError{
                .kind = ProjectErrorKind::FileSystem,
                .code = DiagnosticCode::ProjectManifestPathResolutionFailure,
                .path = manifestPath,
                .message = "could not resolve project manifest path",
            });
        }

        ProjectManifest result;
        result.manifestPath = absoluteManifest.lexically_normal();
        result.projectRoot = result.manifestPath.parent_path();
        std::string sourceRoot = ".";
        std::string outputDirectory = "build";
        std::string_view section;
        bool kindDefined = false;
        bool configurationDefined = false;
        std::unordered_set<std::string> definedKeys;
        std::size_t lineNumber = 0;
        std::size_t begin = 0;
        while (begin <= contents.size())
        {
            ++lineNumber;
            const std::size_t end = contents.find_first_of("\r\n", begin);
            std::string_view line(contents.data() + begin, (end == std::string::npos ? contents.size() : end) - begin);
            line = trim(removeComment(line));
            if (!line.empty())
            {
                const auto invalidLine = [&](DiagnosticCode code, std::string message)
                {
                    auto error = invalid(code, result.manifestPath, lineNumber, std::move(message));
                    if (errorSource != nullptr)
                    {
                        errorSource->lineOffset = begin;
                        errorSource->contents = std::move(contents);
                    }
                    return std::unexpected(std::move(error));
                };
                if (line.front() == '[' && line.back() == ']')
                {
                    section = trim(line.substr(1, line.size() - 2));
                    if (section != "project" && section != "build" && section != "build.release")
                    {
                        return invalidLine(DiagnosticCode::UnsupportedManifestConstruct,
                                           "unsupported manifest section '[" + std::string(section) + "]'");
                    }
                }
                else
                {
                    const auto assignment = findAssignment(line);
                    if (!assignment || section.empty())
                    {
                        return invalidLine(DiagnosticCode::MalformedManifestAssignment,
                                           "expected a key/value assignment inside a manifest section");
                    }
                    const auto key = trim(line.substr(0, *assignment));
                    const std::string_view value = trim(line.substr(*assignment + 1));
                    if (key.empty())
                    {
                        return invalidLine(DiagnosticCode::MalformedManifestAssignment,
                                           "manifest key must not be empty");
                    }
                    std::string name;
                    name.reserve(section.size() + 1 + key.size());
                    name.append(section).push_back('.');
                    name.append(key);
                    const auto [stored, inserted] = definedKeys.insert(std::move(name));
                    const auto& qualifiedKey = *stored;
                    if (!inserted)
                    {
                        return invalidLine(DiagnosticCode::DuplicateManifestKey,
                                           "duplicate manifest key '" + qualifiedKey + "'");
                    }

                    if (qualifiedKey == "project.kind")
                    {
                        const auto parsed = parseString(value);
                        if (!parsed || (*parsed != "executable" && *parsed != "library"))
                        {
                            return invalidLine(DiagnosticCode::InvalidProjectIdentityOrKind,
                                               "project.kind must be \"executable\" or \"library\"");
                        }
                        result.kind = *parsed == "executable" ? ProjectKind::Executable : ProjectKind::Library;
                        kindDefined = true;
                    }
                    else if (qualifiedKey == "project.name")
                    {
                        auto parsed = parseString(value);
                        if (!parsed || !validProjectName(*parsed))
                        {
                            return invalidLine(DiagnosticCode::InvalidProjectIdentityOrKind,
                                               "project.name must match [A-Za-z0-9][A-Za-z0-9_-]*");
                        }
                        result.name = std::move(*parsed);
                    }
                    else if (qualifiedKey == "project.entry")
                    {
                        auto parsed = parseString(value);
                        if (!parsed || !validModuleName(*parsed))
                        {
                            return invalidLine(DiagnosticCode::InvalidProjectIdentityOrKind,
                                               "project.entry must be a dotted module name");
                        }
                        result.entryModule = std::move(*parsed);
                    }
                    else if (qualifiedKey == "project.source_root")
                    {
                        auto parsed = parseString(value);
                        if (!parsed || !safeRelativePath(pathFromUtf8(*parsed)))
                        {
                            return invalidLine(DiagnosticCode::UnsafeManifestPath,
                                               "project.source_root must stay within the project root");
                        }
                        sourceRoot = std::move(*parsed);
                    }
                    else if (qualifiedKey == "build.target")
                    {
                        const auto parsed = parseString(value);
                        if (!parsed || (*parsed != "vm" && *parsed != "native"))
                        {
                            return invalidLine(DiagnosticCode::InvalidBuildConfigurationValue,
                                               "build.target must be \"vm\" or \"native\"");
                        }
                        result.target = *parsed == "vm" ? ProjectBuildTarget::Vm : ProjectBuildTarget::Native;
                    }
                    else if (qualifiedKey == "build.configuration")
                    {
                        const auto parsed = parseString(value);
                        if (!parsed || (*parsed != "debug" && *parsed != "release"))
                        {
                            return invalidLine(DiagnosticCode::InvalidBuildConfigurationValue,
                                               "build.configuration must be \"debug\" or \"release\"");
                        }
                        result.configuration = *parsed == "debug" ? ProjectBuildConfigurationName::Debug
                                                                  : ProjectBuildConfigurationName::Release;
                        configurationDefined = true;
                    }
                    else if (qualifiedKey == "build.output_dir")
                    {
                        auto parsed = parseString(value);
                        if (!parsed || !safeRelativePath(pathFromUtf8(*parsed)))
                        {
                            return invalidLine(DiagnosticCode::UnsafeManifestPath,
                                               "build.output_dir must stay within the project root");
                        }
                        outputDirectory = std::move(*parsed);
                    }
                    else if (qualifiedKey == "build.release.optimize" || qualifiedKey == "build.release.debug_info")
                    {
                        const auto parsed = parseBool(value);
                        if (!parsed)
                        {
                            return invalidLine(DiagnosticCode::InvalidBuildConfigurationValue,
                                               "build configuration values must be true or false");
                        }
                        ProjectBuildConfiguration& configuration = result.release;
                        if (key == "optimize")
                        {
                            configuration.optimize = *parsed;
                        }
                        else
                        {
                            configuration.debugInfo = *parsed;
                        }
                    }
                    else
                    {
                        return invalidLine(DiagnosticCode::UnsupportedManifestConstruct,
                                           "unsupported manifest key '" + qualifiedKey + "'");
                    }
                }
            }
            if (end == std::string::npos)
            {
                break;
            }
            begin = end + 1;
            if (contents[end] == '\r' && begin < contents.size() && contents[begin] == '\n')
            {
                ++begin;
            }
        }

        if (!kindDefined)
        {
            return std::unexpected(invalid(
                DiagnosticCode::MissingRequiredManifestField, result.manifestPath, 0, "project.kind is required"));
        }
        if (!configurationDefined)
        {
            return std::unexpected(invalid(DiagnosticCode::MissingRequiredManifestField,
                                           result.manifestPath,
                                           0,
                                           "build.configuration is required"));
        }
        if (result.kind == ProjectKind::Executable && result.entryModule.empty())
        {
            return std::unexpected(invalid(DiagnosticCode::MissingRequiredManifestField,
                                           result.manifestPath,
                                           0,
                                           "project.entry is required for an executable project"));
        }
        if (result.kind == ProjectKind::Executable && result.entryModule != "main" &&
            !result.entryModule.ends_with(".main"))
        {
            return std::unexpected(
                invalid(DiagnosticCode::InvalidProjectIdentityOrKind,
                        result.manifestPath,
                        0,
                        "project.entry must select a main.lits module ('main' or a dotted name ending in '.main')"));
        }
        const std::filesystem::path sourceRootPath = pathFromUtf8(sourceRoot);
        const std::filesystem::path outputDirectoryPath = pathFromUtf8(outputDirectory);
        result.sourceRoot =
            sourceRootPath == "." ? result.projectRoot : (result.projectRoot / sourceRootPath).lexically_normal();
        result.outputDirectory = outputDirectoryPath == "."
                                     ? result.projectRoot
                                     : (result.projectRoot / outputDirectoryPath).lexically_normal();
        if (result.name.empty())
        {
            result.name = pathToUtf8(result.manifestPath.stem());
        }
        if (!validProjectName(result.name))
        {
            return std::unexpected(invalid(DiagnosticCode::InvalidProjectIdentityOrKind,
                                           result.manifestPath,
                                           0,
                                           "derived project name must match [A-Za-z0-9][A-Za-z0-9_-]*; "
                                           "set project.name explicitly"));
        }

        if (result.kind == ProjectKind::Library && result.target == ProjectBuildTarget::Native)
        {
            result.output = ProjectOutputKind::StaticLibrary;
        }
        return result;
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(projectExceptionFallback(ProjectErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(projectExceptionFallback(ProjectErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(projectExceptionFallback(ProjectErrorKind::InternalFailure));
    }
}

std::filesystem::path projectEntrySourcePath(const ProjectManifest& project)
{
    std::filesystem::path result = project.sourceRoot;
    std::size_t begin = 0;
    while (begin < project.entryModule.size())
    {
        const std::size_t dot = project.entryModule.find('.', begin);
        result /= project.entryModule.substr(begin, dot == std::string::npos ? std::string::npos : dot - begin);
        if (dot == std::string::npos)
        {
            break;
        }
        begin = dot + 1;
    }
    result += ".lits";
    return result.lexically_normal();
}

const ProjectBuildConfiguration& selectedBuildConfiguration(const ProjectManifest& project) noexcept
{
    return project.configuration == ProjectBuildConfigurationName::Debug ? project.debug : project.release;
}

std::string_view projectBuildConfigurationName(ProjectBuildConfigurationName configuration) noexcept
{
    return configuration == ProjectBuildConfigurationName::Debug ? "debug" : "release";
}

std::filesystem::path projectBuildOutputDirectory(const ProjectManifest& project)
{
    return (project.outputDirectory / projectBuildConfigurationName(project.configuration)).lexically_normal();
}

} // namespace litrity
