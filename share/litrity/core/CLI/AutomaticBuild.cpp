#include "CLI/AutomaticBuild.h"
#include "CLI/AutomaticRun.h"
#include "Diagnostics/DiagnosticRegistry.h"
#include "Runtime/UnicodeCore.h"
#include "Support/Json.h"
#include "Support/PathEncoding.h"
#include "Support/ProgramInvocation.h"

#include <array>
#include <chrono>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

namespace litrity::cli
{
namespace
{
constexpr std::uint32_t kMaximumResultBytes = 65536;

void require(bool condition, std::string_view detail)
{
    if (!condition)
    {
        throw std::runtime_error(std::string(detail));
    }
}

bool regularFile(const std::filesystem::path& path)
{
    std::error_code error;
    return std::filesystem::is_regular_file(path, error);
}

std::filesystem::path absolutePath(const std::filesystem::path& path)
{
    return std::filesystem::weakly_canonical(std::filesystem::absolute(path));
}

std::string pathText(const std::filesystem::path& path)
{
    auto text = pathToUtf8(path);
    require(text.size() <= kMaximumResultBytes && unicode::isValidUtf8(text) && text.find('\0') == std::string::npos,
            "automatic build paths must be bounded UTF-8 without NUL bytes");
    return text;
}

std::filesystem::path findInPath(std::string_view name)
{
    const char* environment = std::getenv("PATH");
    if (environment == nullptr)
    {
        return {};
    }
    const std::string_view directories(environment);
    // Infer the list syntax from its data; no platform API or OS-name branch.
    auto first = directories;
    if (!first.empty() && first.front() == '"')
    {
        first.remove_prefix(1);
    }
    const bool drivePath = first.size() >= 3 &&
                           ((first[0] >= 'A' && first[0] <= 'Z') || (first[0] >= 'a' && first[0] <= 'z')) &&
                           first[1] == ':' && (first[2] == '/' || first[2] == '\\');
    const char separator = directories.find(';') != std::string_view::npos || drivePath ? ';' : ':';
    std::size_t begin = 0;
    while (begin <= directories.size())
    {
        auto end = directories.find(separator, begin);
        if (end == std::string_view::npos)
        {
            end = directories.size();
        }
        auto item = directories.substr(begin, end - begin);
        if (item.size() >= 2 && item.front() == '"' && item.back() == '"')
        {
            item.remove_prefix(1);
            item.remove_suffix(1);
        }
        if (!item.empty())
        {
            const auto candidate = pathFromUtf8(item) / pathFromUtf8(name);
            if (regularFile(candidate))
            {
                return absolutePath(candidate);
            }
        }
        if (end == directories.size())
        {
            break;
        }
        begin = end + 1;
    }
    return {};
}

bool shellPathCharacter(char value) noexcept
{
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9') ||
           value == ' ' || value == '/' || value == ':' || value == '.' || value == '_' || value == '-' ||
           value == '+' || value == '(' || value == ')';
}

std::filesystem::path cmakeExecutable()
{
    std::filesystem::path executable;
    if (const char* selected = std::getenv("LITRITY_CMAKE"); selected != nullptr && selected[0] != '\0')
    {
        require(unicode::isValidUtf8(selected), "LITRITY_CMAKE must contain a UTF-8 executable path");
        executable = absolutePath(pathFromUtf8(selected));
        require(regularFile(executable), "LITRITY_CMAKE must name an existing CMake executable");
    }
    else
    {
        executable = findInPath("cmake");
        if (executable.empty())
        {
            executable = findInPath("cmake.exe");
        }
        if (executable.empty())
        {
            if (const auto* configured = std::getenv("CMAKE_COMMAND"); configured != nullptr && configured[0] != '\0')
            {
                const auto candidate = absolutePath(pathFromUtf8(configured));
                if (regularFile(candidate))
                {
                    executable = candidate;
                }
            }
        }
        require(!executable.empty(), "CMake was not found on PATH. Select its executable with LITRITY_CMAKE.");
    }
    for (const char value : pathText(executable))
    {
        require(shellPathCharacter(value),
                "the CMake executable path contains shell-sensitive characters; select a safe path with LITRITY_CMAKE");
    }
    return executable;
}

std::filesystem::path cliExecutable(const std::filesystem::path& requested)
{
    if (requested.has_parent_path() || requested.is_absolute())
    {
        return absolutePath(requested);
    }
    auto found = findInPath(pathText(requested));
    if (found.empty())
    {
        found = findInPath(pathText(requested) + ".exe");
    }
    return found.empty() ? absolutePath(requested) : std::move(found);
}

std::filesystem::path buildSupport(const std::filesystem::path& executable)
{
    const auto directory = executable.parent_path();
    for (const auto& candidate : {directory / "litrity-build" / "BuildApplication.cmake",
                                  directory.parent_path() / "share" / "litrity" / "build" / "BuildApplication.cmake"})
    {
        if (regularFile(candidate))
        {
            return candidate;
        }
    }
    // Source-tree builds retain a fallback without embedding an absolute SDK
    // path into relocatable installations or depending on the development tree.
    for (auto ancestor = directory; !ancestor.empty();)
    {
        for (const auto& root : {ancestor, ancestor / "LitrityCore"})
        {
            const auto candidate = root / "cmake" / "BuildApplication.cmake";
            if (regularFile(candidate) && regularFile(root / "CMakeLists.txt"))
            {
                return candidate;
            }
        }
        auto parent = ancestor.parent_path();
        if (parent == ancestor)
        {
            break;
        }
        ancestor = std::move(parent);
    }
    throw std::runtime_error(
        "automatic build support is missing; retain the litrity-build or share/litrity/build folder");
}

std::filesystem::path invocationDirectory(const std::filesystem::path& work, std::string_view operation = "build")
{
    const auto root = work / "invocations";
    std::filesystem::create_directories(root);
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (std::uint32_t attempt = 0; attempt != 128; ++attempt)
    {
        auto candidate = root / (std::string(operation) + '-' + std::to_string(stamp) + '-' + std::to_string(attempt));
        if (std::filesystem::create_directory(candidate))
        {
            return candidate;
        }
    }
    throw std::runtime_error("cannot allocate a distinct automatic build invocation directory");
}

void writeFile(const std::filesystem::path& path, std::string_view content)
{
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    require(static_cast<bool>(output), "cannot create an automatic build request file");
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    output.close();
    require(static_cast<bool>(output), "cannot write an automatic build request file");
}

bool containsOnlyByte(const std::filesystem::path& path, char expected)
{
    std::ifstream input(path, std::ios::binary);
    return input.get() == expected && input.get() == std::char_traits<char>::eof() && input.eof() && !input.bad();
}

void appendMember(std::string& json, std::string_view name, std::string_view value)
{
    json += ',';
    appendJsonString(json, name);
    json += ':';
    appendJsonString(json, value);
}

std::string cmakeArgument(std::string_view value)
{
    std::string equal = "=";
    while (value.find("]" + equal + "]") != std::string_view::npos)
    {
        equal += '=';
    }
    return '[' + equal + '[' + std::string(value) + ']' + equal + ']';
}

class WorkingDirectory
{
public:
    explicit WorkingDirectory(const std::filesystem::path& path)
        : previous_(std::filesystem::current_path())
    {
        std::filesystem::current_path(path);
    }

    ~WorkingDirectory()
    {
        if (active_)
        {
            std::error_code ignored;
            std::filesystem::current_path(previous_, ignored);
        }
    }

    void restore()
    {
        std::filesystem::current_path(previous_);
        active_ = false;
    }

private:
    std::filesystem::path previous_;
    bool active_ = true;
};

std::string readResult(const std::filesystem::path& path, std::uint32_t maximumBytes = kMaximumResultBytes)
{
    std::ifstream input(path, std::ios::binary);
    require(static_cast<bool>(input), "the external operation did not produce its result JSON");
    std::string result;
    std::array<char, 4096> chunk{};
    while (input)
    {
        input.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const auto count = static_cast<std::size_t>(input.gcount());
        require(count <= maximumBytes - result.size(), "external result exceeds its byte limit");
        result.append(chunk.data(), count);
    }
    require(input.eof() && !input.bad(), "cannot read the external result");
    return result;
}

std::string_view resultString(const JsonDocument& json, std::string_view name, JsonId object = 0)
{
    const auto value = json.member(object, name);
    require(json.is(value, JsonKind::String), "the automatic build result contains an invalid string field");
    const auto text = json.string(value);
    require(text.find('\0') == std::string_view::npos, "the automatic build result contains NUL bytes");
    return text;
}

AutomaticBuildResult parseResult(const std::filesystem::path& path,
                                 const std::filesystem::path& manifest,
                                 std::string_view configuration,
                                 const std::filesystem::path& log)
{
    const auto bytes = readResult(path);
    const auto json = JsonDocument::parse(bytes, {.maximumBytes = kMaximumResultBytes, .maximumNodes = 8192});
    if (!json && json.error() == JsonError::OutOfMemory)
    {
        throw std::bad_alloc();
    }
    require(json.has_value() && json->is(0, JsonKind::Object) && json->integer(json->member(0, "schema")) == 1,
            "the external build produced invalid result JSON");
    require(pathFromUtf8(resultString(*json, "manifest")) == manifest,
            "the external build result identifies a different manifest");
    AutomaticBuildResult result;
    result.file = pathFromUtf8(resultString(*json, "file"));
    result.strategy = resultString(*json, "strategy");
    result.configuration = resultString(*json, "configuration");
    result.outputKind = resultString(*json, "outputKind");
    result.log = log;
    result.resultPath = path;
    const auto inventory = json->member(0, "dependencyInventory");
    if (inventory != kNoJson)
    {
        result.dependencyInventory = pathFromUtf8(resultString(*json, "dependencyInventory"));
        require(result.dependencyInventory.is_absolute(), "the dependency inventory path must be absolute");
    }
    const auto sources = json->member(0, "sourcePaths");
    if (sources != kNoJson)
    {
        require(json->is(sources, JsonKind::Array), "the source path inventory must be an array");
        for (auto item = json->first(sources); item != kNoJson; item = json->next(sources, item))
        {
            require(json->is(item, JsonKind::String), "a source path must be a string");
            const auto text = json->string(item);
            require(text.find('\0') == std::string_view::npos, "a source path contains NUL bytes");
            auto source = pathFromUtf8(text);
            require(source.empty() || source.is_absolute(), "a disk source path must be absolute");
            result.sourcePaths.push_back(std::move(source));
        }
    }
    require(result.file.is_absolute() && regularFile(result.file), "the external build output file is missing");
    require((result.strategy == "vm" || result.strategy == "native") && result.configuration == configuration &&
                (result.outputKind == "executable" || result.outputKind == "static" || result.outputKind == "shared"),
            "the automatic build result contains an invalid execution profile");
    return result;
}
} // namespace

std::expected<AutomaticBuildResult, AutomaticBuildError> automaticBuild(const AutomaticBuildRequest& request)
{
    if (request.manifest.empty() || request.work.empty() || request.executable.empty() ||
        (request.configuration != "Debug" && request.configuration != "Release"))
    {
        return std::unexpected(
            AutomaticBuildError{AutomaticBuildErrorKind::Source, "invalid automatic build request", {}});
    }
    std::filesystem::path log;
    try
    {
        const auto manifest = absolutePath(request.manifest);
        require(regularFile(manifest), "the automatic build manifest is missing");
        const auto work = absolutePath(request.work);
        const auto cmake = cmakeExecutable();
        const auto support = buildSupport(cliExecutable(request.executable));
        const auto invocation = invocationDirectory(work);
        const auto resultPath = invocation / "Result.json";
        log = invocation / "Build.log";

        std::string json = "{\"schema\":1";
        appendMember(json, "manifest", pathText(manifest));
        appendMember(json, "work", pathText(work));
        appendMember(json, "configuration", request.configuration);
        appendMember(json, "result", pathText(resultPath));
        appendMember(json, "diagnosticFormat", request.jsonDiagnostics ? "json" : "human");
        appendMember(json, "warningPolicy", request.warningsAsErrors ? "promote" : "normal");
        json += request.forceRebuild ? ",\"forceRebuild\":true" : ",\"forceRebuild\":false";
        if (!request.bundle.empty())
        {
            appendMember(json, "bundle", pathText(absolutePath(request.bundle)));
        }
        const auto sourceRoot = support.parent_path().parent_path();
        if (regularFile(sourceRoot / "Compiler" / "Compiler.cpp"))
        {
            appendMember(json, "sourceRoot", pathText(sourceRoot));
        }
        json += "}\n";
        const auto requestPath = invocation / "Request.json";
        writeFile(requestPath, json);
        const std::string bootstrap = "set(LITRITY_BUILD_REQUEST " + cmakeArgument(pathText(requestPath)) +
                                      ")\ninclude(" + cmakeArgument(pathText(support)) + ")\n";
        writeFile(invocation / "Build.cmake", bootstrap);
        const auto tool = pathText(cmake);
        writeFile(log, "The automatic build broker did not start its build command.\nCMake: " + tool + '\n');
        // Let CMake own the log handles. Shell redirection can fail after a successful
        // child on hosts where the calling process already redirected its streams.
        writeFile(invocation / "Invoke.cmake",
                  "cmake_minimum_required(VERSION 3.28)\n"
                  "execute_process(COMMAND \"${CMAKE_COMMAND}\" -P Build.cmake\n"
                  "    OUTPUT_FILE Build.log ERROR_FILE Build.log RESULT_VARIABLE status)\n"
                  "if(NOT status STREQUAL \"0\")\n"
                  "    file(APPEND Build.log \"\\nAutomatic build command failed: ${status}\\n\")\n"
                  "endif()\n"
                  "file(WRITE Build.status \"${status}\")\n");

        // Only the validated tool path and fixed ASCII words reach the shell.
        // Project paths and build flags are data in the JSON request instead.
        const std::string driver = '"' + tool + "\" -P ";
        WorkingDirectory directory(invocation);
        if (request.jsonToStandardError)
        {
            // Reserve stderr for the JSON document if the shell cannot start the selected tool.
            // The marker admits a separate attempt; only that attempt can complete a build.
            writeFile("Admission.cmake", "cmake_minimum_required(VERSION 3.28)\nfile(WRITE Admission.ready \"1\")\n");
            const auto probe = driver + "Admission.cmake > Admission.log 2>&1";
            const int probeStatus = std::system(probe.c_str());
            writeFile("Admission.status", std::to_string(probeStatus) + '\n');
            if (!containsOnlyByte("Admission.ready", '1'))
            {
                directory.restore();
                writeFile(log,
                          "CMake could not complete the startup check.\nCMake: " + tool +
                              "\nShell status: " + std::to_string(probeStatus) + "\nSee Admission.log.\n");
                return std::unexpected(AutomaticBuildError{
                    AutomaticBuildErrorKind::Environment, "automatic build could not start CMake", log});
            }
        }
        const auto command = driver + "Invoke.cmake";
        const int status = std::system(command.c_str());
        directory.restore();
        if (status != 0 || !containsOnlyByte(invocation / "Build.status", '0'))
        {
            const auto report = invocation / "CompilerDiagnostics";
            if (containsOnlyByte(invocation / "CompilerFailure", '1') && regularFile(report))
            {
                return std::unexpected(AutomaticBuildError{.kind = AutomaticBuildErrorKind::Compilation,
                                                           .detail = "invalid automatic compiler diagnostic report",
                                                           .log = log,
                                                           .diagnosticReport = report});
            }
            const auto rejection = invocation / "RejectedBinding.json";
            if (regularFile(rejection))
            {
                const auto bytes = readResult(rejection);
                const auto json = JsonDocument::parse(bytes, {.maximumBytes = kMaximumResultBytes, .maximumNodes = 16});
                if (!json && json.error() == JsonError::OutOfMemory)
                {
                    throw std::bad_alloc();
                }
                require(json && json->integer(json->member(0, "schema")) == 1,
                        "invalid native declaration rejection record");
                const auto offset = json->integer(json->member(0, "offset"));
                require(offset && *offset >= -1, "invalid native declaration source offset");
                return std::unexpected(AutomaticBuildError{AutomaticBuildErrorKind::UnsupportedBinding,
                                                           std::string(resultString(*json, "detail")),
                                                           log,
                                                           pathFromUtf8(resultString(*json, "header")),
                                                           *offset});
            }
            return std::unexpected(AutomaticBuildError{AutomaticBuildErrorKind::Environment,
                                                       "automatic build failed; inspect the build log",
                                                       log,
                                                       {},
                                                       -1,
                                                       regularFile(report) ? report : std::filesystem::path{}});
        }
        auto result = parseResult(resultPath, manifest, request.configuration, log);
        const auto report = invocation / "CompilerDiagnostics";
        if (regularFile(report))
        {
            result.diagnosticReport = report;
        }
        return result;
    }
    catch (const std::filesystem::filesystem_error& error)
    {
        return std::unexpected(AutomaticBuildError{AutomaticBuildErrorKind::Environment, error.what(), log});
    }
    catch (const std::runtime_error& error)
    {
        return std::unexpected(AutomaticBuildError{AutomaticBuildErrorKind::Environment, error.what(), log});
    }
}

namespace
{
template <typename Integer> Integer runInteger(const JsonDocument& json, std::string_view name, JsonId object = 0)
{
    const auto member = json.member(object, name);
    require(json.is(member, JsonKind::Number), "automatic run result has an invalid numeric field");
    const auto raw = json.raw(member);
    Integer value{};
    const auto parsed = std::from_chars(raw.data(), raw.data() + raw.size(), value);
    require(parsed.ec == std::errc{} && parsed.ptr == raw.data() + raw.size(),
            "automatic run result has an out-of-range numeric field");
    return value;
}

JsonDocument runDocument(std::string_view bytes, JsonLimits limits)
{
    auto json = JsonDocument::parse(bytes, limits);
    if (!json && json.error() == JsonError::OutOfMemory)
    {
        throw std::bad_alloc();
    }
    require(json && json->is(0, JsonKind::Object) && json->integer(json->member(0, "schema")) == 1,
            "automatic run produced invalid result JSON");
    return std::move(*json);
}

void parseRunFrame(AutomaticRunFrame& frame, const JsonDocument& json, JsonId object)
{
    frame.function = resultString(json, "function", object);
    frame.source = runInteger<std::uint32_t>(json, "source", object);
    frame.begin = runInteger<std::uint64_t>(json, "begin", object);
    frame.end = runInteger<std::uint64_t>(json, "end", object);
    require(frame.begin <= frame.end, "automatic run result has an invalid source range");
}

AutomaticRunResult parseRunResult(const std::filesystem::path& processPath, const std::filesystem::path& resultPath)
{
    const auto processBytes = readResult(processPath);
    const auto process = runDocument(processBytes, {.maximumBytes = kMaximumResultBytes, .maximumNodes = 64});
    AutomaticRunResult result;
    result.processStatus = resultString(process, "status");
    std::int64_t status{};
    const auto statusResult =
        std::from_chars(result.processStatus.data(), result.processStatus.data() + result.processStatus.size(), status);
    require(statusResult.ec == std::errc{} &&
                statusResult.ptr == result.processStatus.data() + result.processStatus.size(),
            "program could not complete: " + result.processStatus);
    const auto resultBytes = readResult(resultPath, support::kMaximumProgramResultBytes);
    const auto json = runDocument(resultBytes,
                                  {.maximumBytes = support::kMaximumProgramResultBytes,
                                   .maximumNodes = support::kMaximumProgramCallerFrames * 9U + 64U,
                                   .maximumDepth = 4});
    const auto kind = resultString(json, "kind");
    if (kind == "returned")
    {
        require(status == 0, "program reported a return value but did not exit successfully: " + result.processStatus);
        result.kind = AutomaticRunKind::Returned;
        result.value = runInteger<std::int32_t>(json, "value");
        return result;
    }
    require(kind == "trap" || kind == "internal", "automatic run result has an unknown outcome kind");
    require(status != 0, "program reported a failure but exited successfully");
    result.kind = kind == "trap" ? AutomaticRunKind::Trap : AutomaticRunKind::Internal;
    const auto code = resultString(json, "code");
    require(code.size() == 7 && code.starts_with("LTR"), "automatic run result has an invalid diagnostic code");
    std::uint32_t number{};
    const auto parsed = std::from_chars(code.data() + 3, code.data() + code.size(), number);
    require(parsed.ec == std::errc{} && parsed.ptr == code.data() + code.size(),
            "automatic run result has an invalid diagnostic code");
    result.failure.code = static_cast<DiagnosticCode>(number);
    require(!diagnosticConditionText(result.failure.code).empty(),
            "automatic run result has an unknown diagnostic code");
    result.failure.message = resultString(json, "message");
    if (json.member(0, "sourcePath") != kNoJson)
    {
        result.failure.sourcePath = resultString(json, "sourcePath");
    }
    parseRunFrame(result.failure, json, 0);
    const auto callers = json.member(0, "callers");
    if (callers != kNoJson)
    {
        require(json.is(callers, JsonKind::Array), "automatic run callers must be an array");
        for (auto caller = json.first(callers); caller != kNoJson; caller = json.next(callers, caller))
        {
            require(result.failure.callers.size() < support::kMaximumProgramCallerFrames &&
                        json.is(caller, JsonKind::Object),
                    "automatic run result has invalid caller frames");
            parseRunFrame(result.failure.callers.emplace_back(), json, caller);
        }
    }
    const auto incomplete = json.member(0, "traceIncomplete");
    if (incomplete != kNoJson)
    {
        require(json.is(incomplete, JsonKind::Boolean), "automatic run result has an invalid trace completeness flag");
        result.failure.traceIncomplete = json.raw(incomplete) == "true";
    }
    if (json.member(0, "foreignStatus") != kNoJson)
    {
        result.failure.foreignStatus = runInteger<std::int32_t>(json, "foreignStatus");
    }
    return result;
}
}

std::expected<AutomaticRunResult, AutomaticBuildError> automaticRun(const AutomaticRunRequest& request)
{
    std::filesystem::path resultPath;
    try
    {
        require(!request.application.empty() && !request.executable.empty() && !request.work.empty(),
                "automatic run requires an application, CLI executable and work directory");
        require(request.arguments.size() <= 65536, "automatic run argument count exceeds its limit");
        const auto application = absolutePath(request.application);
        require(regularFile(application), "the automatic run executable is missing");
        const auto workingDirectory =
            request.workingDirectory.empty() ? std::filesystem::current_path() : absolutePath(request.workingDirectory);
        require(std::filesystem::is_directory(workingDirectory), "the automatic run working directory is missing");
        const auto cmake = cmakeExecutable();
        const auto support = buildSupport(cliExecutable(request.executable)).parent_path() / "RunApplication.cmake";
        require(regularFile(support), "automatic run support is missing; retain the build support folder");
        const auto invocation = invocationDirectory(absolutePath(request.work), "run");
        resultPath = invocation / "ProgramResult.json";
        const auto processResult = invocation / "ProcessResult.json";
        const auto requestPath = invocation / "Request.json";
        std::string json = "{\"schema\":1,\"arguments\":[";
        bool first = true;
        constexpr std::uint32_t kMaximumRequestBytes = 16U * 1024U * 1024U;
        for (const auto argument : request.arguments)
        {
            require(argument.size() <= kMaximumRequestBytes && unicode::isValidUtf8(argument) &&
                        argument.find('\0') == std::string_view::npos,
                    "automatic run arguments must be bounded UTF-8 without NUL");
            if (!first)
            {
                json += ',';
            }
            first = false;
            appendJsonString(json, argument);
            require(json.size() <= kMaximumRequestBytes, "automatic run request exceeds its byte limit");
        }
        json += ']';
        appendMember(json, "result", pathText(resultPath));
        appendMember(json, "vmTier", request.quickened ? "quickened" : "portable");
        appendMember(json, "application", pathText(application));
        appendMember(json, "workingDirectory", pathText(workingDirectory));
        appendMember(json, "processResult", pathText(processResult));
        json += "}\n";
        require(json.size() <= kMaximumRequestBytes, "automatic run request exceeds its byte limit");
        writeFile(requestPath, json);
        const auto bootstrap = "set(LITRITY_RUN_REQUEST " + cmakeArgument(pathText(requestPath)) + ")\ninclude(" +
                               cmakeArgument(pathText(support)) + ")\n";
        writeFile(invocation / "Run.cmake", bootstrap);
        // The program, its arguments and working directory never reach the
        // shell. CMake forwards the inherited streams without capturing them.
        const auto command = '"' + pathText(cmake) + "\" -P Run.cmake";
        std::cout.flush();
        std::cerr.flush();
        WorkingDirectory directory(invocation);
        const auto status = std::system(command.c_str());
        directory.restore();
        require(status == 0, "the automatic run broker failed before reporting its result");
        auto result = parseRunResult(processResult, resultPath);
        if (result.kind == AutomaticRunKind::Returned)
        {
            // Successful invocations need no retained argument copies. Remove
            // only owned files; never recursively remove unexpected contents.
            std::error_code cleanupError;
            for (const auto& file : {requestPath, invocation / "Run.cmake", processResult, resultPath})
            {
                std::filesystem::remove(file, cleanupError);
            }
            std::filesystem::remove(invocation, cleanupError);
        }
        return result;
    }
    catch (const std::filesystem::filesystem_error& error)
    {
        return std::unexpected(AutomaticBuildError{AutomaticBuildErrorKind::Environment, error.what(), resultPath});
    }
    catch (const std::runtime_error& error)
    {
        return std::unexpected(AutomaticBuildError{AutomaticBuildErrorKind::Environment, error.what(), resultPath});
    }
}

} // namespace litrity::cli
