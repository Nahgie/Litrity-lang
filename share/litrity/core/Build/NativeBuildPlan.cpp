#include "Build/NativeBuildPlan.h"
#include "Runtime/PhysicalSize.h"
#include "Runtime/UnicodeCore.h"
#include "Support/Json.h"
#include "Support/PathEncoding.h"
#include "Support/Sha256.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <set>
#include <stdexcept>
#include <utility>

namespace litrity::build
{
namespace
{
constexpr auto kMaximumPlanBytes = runtime::physicalSizeLimit(std::uint64_t{32} * 1024U * 1024U);
constexpr std::uint32_t kMaximumPlanEntries = 65536;

void require(bool condition, std::string_view message)
{
    if (!condition)
    {
        throw std::runtime_error(std::string(message));
    }
}

bool validText(std::string_view value) noexcept
{
    return value.find('\0') == std::string_view::npos && value.find_first_of("\r\n") == std::string_view::npos &&
           unicode::isValidUtf8(value);
}

void validatePlan(const NativeBuildPlan& plan)
{
    require(plan.manifest.is_absolute() && plan.work.is_absolute() && validText(pathToUtf8(plan.work)),
            "native build plan paths must be absolute UTF-8");
    require(!plan.name.empty() && validText(plan.name) && validText(plan.target),
            "native build plan requires a valid name and target");
    require(plan.configuration == "Debug" || plan.configuration == "Release", "invalid build configuration");
    require(plan.strategy == "vm" || plan.strategy == "native", "invalid build strategy");
    require(plan.outputKind == "executable" || plan.outputKind == "static" || plan.outputKind == "shared",
            "invalid project output kind");
    std::uint32_t standard = 0;
    const auto parsed = std::from_chars(plan.standard.data(), plan.standard.data() + plan.standard.size(), standard);
    require(parsed.ec == std::errc{} && parsed.ptr == plan.standard.data() + plan.standard.size() && standard >= 23 &&
                standard != 98,
            "native build plan requires C++23 or a newer whole-build mode");
    require(plan.toolIdentity.size() == 64 && std::ranges::all_of(plan.toolIdentity,
                                                                  [](char byte)
                                                                  {
                                                                      return (byte >= '0' && byte <= '9') ||
                                                                             (byte >= 'a' && byte <= 'f') ||
                                                                             (byte >= 'A' && byte <= 'F');
                                                                  }),
            "invalid native build tool identity");
    require(!plan.projects.empty() && plan.projects.size() <= kMaximumPlanEntries &&
                plan.headers.size() <= kMaximumPlanEntries && plan.sources.size() <= kMaximumPlanEntries &&
                plan.projects.front().manifest == plan.manifest,
            "invalid native build project closure");
    const auto work = std::filesystem::weakly_canonical(plan.work);
    const auto inputPath = [&](const std::filesystem::path& path)
    {
        require(path.is_absolute() && validText(pathToUtf8(path)), "native build input paths must be absolute UTF-8");
        const auto canonical = std::filesystem::weakly_canonical(path);
        auto input = canonical.begin();
        auto parent = work.begin();
        while (input != canonical.end() && parent != work.end() && *input == *parent)
        {
            ++input;
            ++parent;
        }
        require(parent != work.end(), "native build work directory must not own original input files");
        return canonical;
    };
    const auto values = [](std::span<const std::string> strings)
    {
        require(strings.size() <= 1024 && std::ranges::all_of(strings,
                                                              [](const auto& value)
                                                              {
                                                                  return !value.empty() && validText(value);
                                                              }),
                "invalid native build configuration array");
    };
    std::set<std::filesystem::path> manifests;
    for (const auto& project : plan.projects)
    {
        require(manifests.insert(inputPath(project.manifest)).second, "duplicate native build project manifest");
        require(!project.name.empty() && validText(project.name), "invalid native build project name");
        const auto& configuration = project.configuration;
        for (const auto* list : {&configuration.libraries,
                                 &configuration.includeDirectories,
                                 &configuration.libraryDirectories,
                                 &configuration.sources,
                                 &configuration.compileOptions,
                                 &configuration.linkOptions})
        {
            values(*list);
        }
        for (const auto& source : configuration.sources)
        {
            inputPath(pathFromUtf8(source));
        }
    }
    std::set<std::filesystem::path> sources;
    for (const auto& source : plan.sources)
    {
        require(sources.insert(inputPath(source)).second, "duplicate native build source");
    }
    std::set<std::pair<std::size_t, std::string_view>> ids;
    std::set<std::pair<std::size_t, std::string_view>> includes;
    for (const auto& header : plan.headers)
    {
        require(header.project < plan.projects.size(), "native header has an invalid project identity");
        const auto& configuration = header.configuration;
        require(!configuration.id.empty() && validText(configuration.id) && !configuration.include.empty() &&
                    validText(configuration.include) && validText(configuration.provider) &&
                    (configuration.threading == interop::NativeThreading::Caller ||
                     configuration.threading == interop::NativeThreading::Concurrent),
                "invalid native header configuration");
        require(ids.emplace(header.project, configuration.id).second &&
                    includes.emplace(header.project, configuration.include).second,
                "duplicate native build header identity");
        inputPath(pathFromUtf8(configuration.path));
        values(configuration.includeDirectories);
        values(configuration.systemIncludeDirectories);
        require(configuration.definitions.size() <= 1024, "too many native definitions");
        for (const auto& definition : configuration.definitions)
        {
            require(!definition.name.empty() && validText(definition.name) && validText(definition.value),
                    "invalid native definition");
        }
    }
}

void key(std::string& output, std::string_view name)
{
    if (output.back() != '{')
    {
        output += ',';
    }
    appendJsonString(output, name);
    output += ':';
}

void number(std::string& output, std::string_view name, std::size_t value)
{
    key(output, name);
    output += std::to_string(value);
}

std::string_view string(const JsonDocument& json, JsonId object, std::string_view name)
{
    const auto value = json.member(object, name);
    require(json.is(value, JsonKind::String), "invalid native build plan string");
    const auto text = json.string(value);
    require(text.find('\0') == std::string_view::npos, "native build plan contains NUL");
    return text;
}

std::vector<std::string> strings(const JsonDocument& json, JsonId object, std::string_view name)
{
    const auto array = json.member(object, name);
    require(json.is(array, JsonKind::Array), "invalid native build plan array");
    std::vector<std::string> result;
    for (auto value = json.first(array); value != kNoJson; value = json.next(array, value))
    {
        require(result.size() < kMaximumPlanEntries && json.is(value, JsonKind::String),
                "invalid or oversized native build plan array");
        auto text = json.string(value);
        require(text.find('\0') == std::string_view::npos, "native build plan contains NUL");
        result.emplace_back(text);
    }
    return result;
}

void headerJson(std::string& output, const interop::NativeHeaderConfiguration& header)
{
    appendBuildString(output, "id", header.id);
    appendBuildString(output, "include", header.include);
    appendBuildString(output, "path", header.path);
    appendBuildString(output, "provider", interop::nativeHeaderProvider(header));
    appendBuildString(
        output, "threading", header.threading == interop::NativeThreading::Concurrent ? "concurrent" : "caller");
    appendBuildStrings(output, "includeDirectories", header.includeDirectories);
    appendBuildStrings(output, "systemIncludeDirectories", header.systemIncludeDirectories);
    key(output, "definitions");
    output += '[';
    for (const auto& definition : header.definitions)
    {
        if (output.back() != '[')
        {
            output += ',';
        }
        output += '{';
        appendBuildString(output, "name", definition.name);
        appendBuildString(output, "value", definition.value);
        output += '}';
    }
    output += ']';
}
}

std::string readBuildFile(const std::filesystem::path& path, std::size_t limit)
{
    std::ifstream stream(path, std::ios::binary);
    require(static_cast<bool>(stream), "cannot open build input: " + pathToUtf8(path));
    std::string bytes;
    std::array<char, 16384> chunk;
    while (stream)
    {
        stream.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const auto count = static_cast<std::size_t>(stream.gcount());
        require(count <= limit - bytes.size(), "build input exceeds its byte limit: " + pathToUtf8(path));
        bytes.append(chunk.data(), count);
    }
    require(!stream.bad() && stream.eof(), "cannot read build input: " + pathToUtf8(path));
    return bytes;
}

void writeBuildFile(const std::filesystem::path& path, std::string_view bytes)
{
    std::error_code error;
    if (std::filesystem::is_regular_file(path, error) && !error)
    {
        if (std::filesystem::file_size(path, error) == bytes.size() && !error &&
            readBuildFile(path, bytes.size()) == bytes)
        {
            return;
        }
    }
    std::filesystem::create_directories(path.parent_path());
    auto temporary = path;
    temporary += ".tmp";
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        require(static_cast<bool>(stream), "cannot create build output: " + pathToUtf8(temporary));
        stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        stream.close();
        require(static_cast<bool>(stream), "cannot write build output: " + pathToUtf8(temporary));
    }
    // Only stage-owned individual files are replaced. Source trees and existing
    // immutable source bundles are never removed by this helper.
    std::filesystem::remove(path);
    std::filesystem::rename(temporary, path);
}

std::string hashBuildFile(const std::filesystem::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    require(static_cast<bool>(stream), "cannot open identity input: " + pathToUtf8(path));
    std::array<char, 16384> chunk;
    Sha256 hash;
    while (stream)
    {
        stream.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        hash.append(std::as_bytes(std::span(chunk.data(), static_cast<std::size_t>(stream.gcount()))));
    }
    require(!stream.bad() && stream.eof(), "cannot read identity input: " + pathToUtf8(path));
    const auto result = hash.finish();
    return std::string(result.data(), result.size());
}

std::filesystem::path headerBuildPath(const NativeBuildPlan& plan, std::size_t index, std::string_view kind)
{
    require(index < plan.headers.size(), "native build header index out of range");
    std::string filename;
    if (kind == "inspection")
    {
        filename = "Inspect" + std::to_string(index) + ".cpp";
    }
    else if (kind == "ast")
    {
        filename = "Ast" + std::to_string(index) + ".json";
    }
    else if (kind == "probe")
    {
        filename = "Probe" + std::to_string(index) + ".cpp";
    }
    else if (kind == "metadata")
    {
        filename = "Header" + std::to_string(index) + ".prepared.json";
    }
    else if (kind == "providerSource")
    {
        filename = "NativeProvider" + std::to_string(index) + ".cpp";
    }
    else
    {
        throw std::runtime_error("unknown native build output kind");
    }
    return plan.work / filename;
}

void appendBuildString(std::string& output, std::string_view name, std::string_view value)
{
    require(unicode::isValidUtf8(value) && value.find('\0') == std::string_view::npos, "invalid UTF-8 build string");
    key(output, name);
    appendJsonString(output, value);
}

void appendBuildStrings(std::string& output, std::string_view name, std::span<const std::string> values)
{
    key(output, name);
    output += '[';
    for (const auto& value : values)
    {
        if (output.back() != '[')
        {
            output += ',';
        }
        require(unicode::isValidUtf8(value) && value.find('\0') == std::string_view::npos,
                "invalid UTF-8 build string");
        appendJsonString(output, value);
    }
    output += ']';
}

std::string writeNativeBuildPlan(const NativeBuildPlan& plan)
{
    validatePlan(plan);
    std::vector<std::vector<std::size_t>> projectHeaders(plan.projects.size());
    for (std::size_t header = 0; header < plan.headers.size(); ++header)
    {
        projectHeaders[plan.headers[header].project].push_back(header);
    }
    std::string output = "{\"schema\":1";
    appendBuildString(output, "manifest", pathToUtf8(plan.manifest));
    appendBuildString(output, "work", pathToUtf8(plan.work));
    appendBuildString(output, "name", plan.name);
    appendBuildString(output, "target", plan.target);
    appendBuildString(output, "configuration", plan.configuration);
    appendBuildString(output, "standard", plan.standard);
    appendBuildString(output, "strategy", plan.strategy);
    appendBuildString(output, "outputKind", plan.outputKind);
    appendBuildString(output, "toolIdentity", plan.toolIdentity);
    key(output, "sources");
    output += '[';
    for (const auto& source : plan.sources)
    {
        if (output.back() != '[')
        {
            output += ',';
        }
        appendJsonString(output, pathToUtf8(source));
    }
    output += ']';
    key(output, "projects");
    output += '[';
    for (std::size_t index = 0; index < plan.projects.size(); ++index)
    {
        if (index != 0)
        {
            output += ',';
        }
        const auto& project = plan.projects[index];
        output += '{';
        appendBuildString(output, "manifest", pathToUtf8(project.manifest));
        appendBuildString(output, "name", project.name);
        appendBuildStrings(output, "libraries", project.configuration.libraries);
        appendBuildStrings(output, "includeDirectories", project.configuration.includeDirectories);
        appendBuildStrings(output, "libraryDirectories", project.configuration.libraryDirectories);
        appendBuildStrings(output, "sources", project.configuration.sources);
        appendBuildStrings(output, "compileOptions", project.configuration.compileOptions);
        appendBuildStrings(output, "linkOptions", project.configuration.linkOptions);
        key(output, "headerIndices");
        output += '[';
        for (const auto header : projectHeaders[index])
        {
            if (output.back() != '[')
            {
                output += ',';
            }
            output += std::to_string(header);
        }
        output += "]}";
    }
    output += ']';
    key(output, "headers");
    output += '[';
    for (std::size_t index = 0; index < plan.headers.size(); ++index)
    {
        if (index != 0)
        {
            output += ',';
        }
        const auto& header = plan.headers[index];
        output += '{';
        number(output, "project", header.project);
        headerJson(output, header.configuration);
        appendBuildString(output, "target", plan.target);
        for (const auto kind : {"inspection", "ast", "probe", "metadata", "providerSource"})
        {
            appendBuildString(output, kind, pathToUtf8(headerBuildPath(plan, index, kind)));
        }
        appendBuildStrings(output, "compileOptions", plan.projects[header.project].configuration.compileOptions);
        output += '}';
    }
    output += "]}\n";
    require(output.size() <= kMaximumPlanBytes, "native build plan exceeds its byte limit");
    return output;
}

NativeBuildPlan readNativeBuildPlan(const std::filesystem::path& path)
{
    const auto bytes = readBuildFile(path, kMaximumPlanBytes);
    auto parsed = JsonDocument::parse(bytes, {.maximumBytes = static_cast<std::uint32_t>(kMaximumPlanBytes)});
    require(parsed.has_value(), "invalid native build plan JSON");
    const auto& json = *parsed;
    require(json.integer(json.member(0, "schema")) == 1, "unsupported native build plan schema");
    NativeBuildPlan plan;
    plan.manifest = pathFromUtf8(string(json, 0, "manifest"));
    plan.work = pathFromUtf8(string(json, 0, "work"));
    require(plan.manifest.is_absolute() && plan.work.is_absolute(), "native build plan paths must be absolute");
    require(path.lexically_normal() == (plan.work / "plan.json").lexically_normal(),
            "native build plan is outside its declared work directory");
    plan.name = string(json, 0, "name");
    plan.target = string(json, 0, "target");
    plan.configuration = string(json, 0, "configuration");
    plan.standard = string(json, 0, "standard");
    plan.strategy = string(json, 0, "strategy");
    plan.outputKind = string(json, 0, "outputKind");
    plan.toolIdentity = string(json, 0, "toolIdentity");
    require(plan.configuration == "Debug" || plan.configuration == "Release", "invalid build configuration");
    require(plan.strategy == "vm" || plan.strategy == "native", "invalid build strategy");
    require(plan.outputKind == "executable" || plan.outputKind == "static" || plan.outputKind == "shared",
            "invalid project output kind");
    for (const auto& source : strings(json, 0, "sources"))
    {
        plan.sources.push_back(pathFromUtf8(source));
    }
    const auto projects = json.member(0, "projects");
    require(json.is(projects, JsonKind::Array), "native build plan requires projects");
    std::vector<std::vector<std::size_t>> projectHeaders;
    std::size_t totalHeaderIndices = 0;
    for (auto item = json.first(projects); item != kNoJson; item = json.next(projects, item))
    {
        require(plan.projects.size() < kMaximumPlanEntries && json.is(item, JsonKind::Object),
                "invalid native build project");
        auto& project = plan.projects.emplace_back();
        project.manifest = pathFromUtf8(string(json, item, "manifest"));
        project.name = string(json, item, "name");
        auto& configuration = project.configuration;
        configuration.enabled = true;
        configuration.automatic = true;
        configuration.targetTriple = plan.target;
        configuration.libraries = strings(json, item, "libraries");
        configuration.includeDirectories = strings(json, item, "includeDirectories");
        configuration.libraryDirectories = strings(json, item, "libraryDirectories");
        configuration.sources = strings(json, item, "sources");
        configuration.compileOptions = strings(json, item, "compileOptions");
        configuration.linkOptions = strings(json, item, "linkOptions");
        auto& indices = projectHeaders.emplace_back();
        const auto headerIndices = json.member(item, "headerIndices");
        require(json.is(headerIndices, JsonKind::Array), "native project requires header indices");
        for (auto value = json.first(headerIndices); value != kNoJson; value = json.next(headerIndices, value))
        {
            const auto index = json.integer(value);
            require(index && *index >= 0 && ++totalHeaderIndices <= kMaximumPlanEntries,
                    "invalid native project header index");
            indices.push_back(static_cast<std::size_t>(*index));
        }
    }
    require(!plan.projects.empty() && plan.projects.front().manifest == plan.manifest,
            "native build plan root identity mismatch");
    const auto headers = json.member(0, "headers");
    require(json.is(headers, JsonKind::Array), "native build plan requires headers");
    for (auto item = json.first(headers); item != kNoJson; item = json.next(headers, item))
    {
        require(plan.headers.size() < kMaximumPlanEntries && json.is(item, JsonKind::Object),
                "invalid native build header");
        const auto project = json.integer(json.member(item, "project"));
        require(project && *project >= 0 && static_cast<std::size_t>(*project) < plan.projects.size(),
                "native header has an invalid project identity");
        auto& header = plan.headers.emplace_back();
        header.project = static_cast<std::size_t>(*project);
        require(string(json, item, "target") == plan.target &&
                    strings(json, item, "compileOptions") == plan.projects[header.project].configuration.compileOptions,
                "native header target/compiler options differ from its project");
        auto& configuration = header.configuration;
        configuration.id = string(json, item, "id");
        configuration.include = string(json, item, "include");
        configuration.path = string(json, item, "path");
        configuration.provider = string(json, item, "provider");
        configuration.includeDirectories = strings(json, item, "includeDirectories");
        configuration.systemIncludeDirectories = strings(json, item, "systemIncludeDirectories");
        const auto threading = string(json, item, "threading");
        require(threading == "caller" || threading == "concurrent", "invalid native threading policy");
        configuration.threading =
            threading == "concurrent" ? interop::NativeThreading::Concurrent : interop::NativeThreading::Caller;
        const auto definitions = json.member(item, "definitions");
        require(json.is(definitions, JsonKind::Array), "invalid native definitions");
        for (auto value = json.first(definitions); value != kNoJson; value = json.next(definitions, value))
        {
            require(configuration.definitions.size() < 1024, "too many native definitions");
            auto& definition = configuration.definitions.emplace_back();
            definition.name = string(json, value, "name");
            definition.value = string(json, value, "value");
        }
        const auto index = plan.headers.size() - 1;
        for (const auto kind : {"inspection", "ast", "probe", "metadata", "providerSource"})
        {
            require(pathFromUtf8(string(json, item, kind)) == headerBuildPath(plan, index, kind),
                    "native build output escapes its assigned stage path");
        }
        configuration.preparedMetadataPath = pathToUtf8(headerBuildPath(plan, index, "metadata"));
    }
    std::vector<std::size_t> nextHeader(plan.projects.size());
    for (std::size_t index = 0; index < plan.headers.size(); ++index)
    {
        const auto project = plan.headers[index].project;
        const auto position = nextHeader[project]++;
        require(position < projectHeaders[project].size() && projectHeaders[project][position] == index,
                "native project header indices differ from the header ownership table");
    }
    for (std::size_t project = 0; project < plan.projects.size(); ++project)
    {
        require(nextHeader[project] == projectHeaders[project].size(), "native project lists an absent header");
    }
    validatePlan(plan);
    return plan;
}

std::string cppBuildString(std::string_view value)
{
    require(unicode::isValidUtf8(value) && value.find('\0') == std::string_view::npos, "invalid UTF-8 build string");
    std::string result = "\"";
    for (const char character : value)
    {
        switch (character)
        {
        case '\\':
        case '"':
            result += '\\';
            result += character;
            break;
        case '\n':
            result += "\\n";
            break;
        case '\r':
            result += "\\r";
            break;
        case '\t':
            result += "\\t";
            break;
        default:
            result += character;
            break;
        }
    }
    result += '"';
    return result;
}
}
