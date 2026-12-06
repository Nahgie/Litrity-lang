#include "CLI/BuildCache.h"
#include "Compiler/Project.h"
#include "Runtime/UnicodeCore.h"
#include "Support/Json.h"
#include "Support/PathEncoding.h"
#include "Support/Sha256.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <limits>
#include <locale>
#include <new>
#include <span>
#include <spanstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace litrity::cli
{
namespace
{
constexpr std::uint32_t kMaximumMetadataBytes = 16U * 1024U * 1024U;
constexpr std::size_t kMaximumEntries = 131072;

struct FileStamp
{
    std::filesystem::path path;
    std::array<char, 64> digest;
    // Only controls conservative cleaning, never acceptance of a cache hit.
    // Rounding ties request cleaning without assuming the file-clock rep width.
    long double modified = 0;
};

struct DirectoryStamp
{
    std::filesystem::path path;
    bool recursive = false;
    std::string digest;
};

void require(bool condition)
{
    if (!condition)
    {
        throw std::runtime_error("build cache input is incomplete or invalid");
    }
}

std::filesystem::path absolutePath(const std::filesystem::path& path)
{
    return std::filesystem::absolute(path).lexically_normal();
}

std::filesystem::path executablePath(const std::filesystem::path& executable)
{
    if (executable.has_parent_path() || std::filesystem::is_regular_file(executable))
    {
        return absolutePath(executable);
    }
    const auto* environment = std::getenv("PATH");
    require(environment != nullptr);
    const std::string_view paths(environment);
    auto first = paths;
    if (!first.empty() && first.front() == '"')
    {
        first.remove_prefix(1);
    }
    const bool drive = first.size() >= 3 &&
                       ((first[0] >= 'A' && first[0] <= 'Z') || (first[0] >= 'a' && first[0] <= 'z')) &&
                       first[1] == ':' && (first[2] == '/' || first[2] == '\\');
    const char separator = paths.find(';') != std::string_view::npos || drive ? ';' : ':';
    std::size_t begin = 0;
    while (begin <= paths.size())
    {
        auto end = paths.find(separator, begin);
        if (end == std::string_view::npos)
        {
            end = paths.size();
        }
        auto item = paths.substr(begin, end - begin);
        if (item.size() >= 2 && item.front() == '"' && item.back() == '"')
        {
            item = item.substr(1, item.size() - 2);
        }
        if (!item.empty())
        {
            const auto path = pathFromUtf8(item) / executable;
            for (const auto& candidate : {path, std::filesystem::path(path.native() + pathFromUtf8(".exe").native())})
            {
                if (std::filesystem::is_regular_file(candidate))
                {
                    return absolutePath(candidate);
                }
            }
        }
        if (end == paths.size())
        {
            break;
        }
        begin = end + 1;
    }
    throw std::runtime_error("cannot resolve the CLI executable for a build receipt");
}

std::string pathText(const std::filesystem::path& path)
{
    auto text = pathToUtf8(path);
    require(text.size() <= 65536 && unicode::isValidUtf8(text) && text.find('\0') == std::string::npos);
    return text;
}

void appendHash(Sha256& hash, std::string_view text)
{
    hash.append(std::as_bytes(std::span(text.data(), text.size())));
    constexpr std::array<std::byte, 1> kSeparator{};
    hash.append(kSeparator);
}

std::string finish(Sha256& hash)
{
    const auto digest = hash.finish();
    return {digest.begin(), digest.end()};
}

struct FileFingerprint
{
    std::array<char, 64> digest;
    long double modified;
};

FileFingerprint fingerprintFile(const std::filesystem::path& path)
{
    require(std::filesystem::is_regular_file(path));
    const auto size = std::filesystem::file_size(path);
    const auto modified = std::filesystem::last_write_time(path);
    std::ifstream input(path, std::ios::binary);
    require(static_cast<bool>(input));
    Sha256 hash;
    std::array<char, 16384> chunk{};
    std::uintmax_t read = 0;
    while (input)
    {
        input.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const auto count = static_cast<std::size_t>(input.gcount());
        require(read <= size && count <= size - read);
        read += count;
        hash.append(std::as_bytes(std::span(chunk.data(), count)));
    }
    require(input.eof() && !input.bad() && read == size && std::filesystem::file_size(path) == size &&
            std::filesystem::last_write_time(path) == modified);
    return {hash.finish(), std::chrono::duration<long double>(modified.time_since_epoch()).count()};
}

FileStamp stampFile(auto&& path)
{
    // A failed read leaves the path with its caller. Transfer it only when the stamp is ready.
    auto fingerprint = fingerprintFile(path);
    return {std::forward<decltype(path)>(path), std::move(fingerprint.digest), fingerprint.modified};
}

std::string readMetadata(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    require(static_cast<bool>(input));
    std::string bytes;
    std::array<char, 16384> chunk{};
    while (input)
    {
        input.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const auto count = static_cast<std::size_t>(input.gcount());
        require(count <= kMaximumMetadataBytes - bytes.size());
        bytes.append(chunk.data(), count);
    }
    require(input.eof() && !input.bad());
    return bytes;
}

JsonDocument parse(std::string_view bytes)
{
    auto json = JsonDocument::parse(bytes, {.maximumBytes = kMaximumMetadataBytes, .maximumNodes = 1048576});
    if (!json && json.error() == JsonError::OutOfMemory)
    {
        throw std::bad_alloc();
    }
    require(json.has_value() && json->is(0, JsonKind::Object) && json->integer(json->member(0, "schema")) == 1);
    return std::move(*json);
}

std::string_view text(const JsonDocument& json, JsonId object, std::string_view name)
{
    const auto value = json.member(object, name);
    require(json.is(value, JsonKind::String));
    const auto result = json.string(value);
    require(unicode::isValidUtf8(result) && result.find('\0') == std::string_view::npos);
    return result;
}

std::filesystem::path pathValue(std::string_view value)
{
    require(!value.empty() && value.size() <= 65536 && unicode::isValidUtf8(value) &&
            value.find('\0') == std::string_view::npos);
    auto path = pathFromUtf8(value);
    require(path.is_absolute() && path == path.lexically_normal());
    return path;
}

bool boolean(const JsonDocument& json, JsonId object, std::string_view name)
{
    const auto id = json.member(object, name);
    require(json.is(id, JsonKind::Boolean));
    return json.raw(id) == "true";
}

bool within(const std::filesystem::path& child, const std::filesystem::path& parent)
{
    auto left = child.begin();
    for (auto right = parent.begin(); right != parent.end(); ++right, ++left)
    {
        if (left == child.end() || *left != *right)
        {
            return false;
        }
    }
    return true;
}

void normalizePaths(std::vector<std::filesystem::path>& paths)
{
    std::ranges::sort(paths);
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
    require(paths.size() <= kMaximumEntries);
}

// Tree membership is independent of mtimes. Source enumeration ignores build
// outputs, while native inputs retain every file (headers need not have suffixes).
void sourcePaths(const std::filesystem::path& root,
                 const std::filesystem::path& output,
                 bool litsOnly,
                 std::vector<std::filesystem::path>& paths)
{
    if (!std::filesystem::exists(root))
    {
        return;
    }
    require(std::filesystem::is_directory(root));
    const bool rootInOutput = within(root, output);
    std::size_t entries = 0;
    const auto options = litsOnly ? std::filesystem::directory_options::follow_directory_symlink
                                  : std::filesystem::directory_options::none;
    for (auto iterator = std::filesystem::recursive_directory_iterator(root, options);
         iterator != std::filesystem::recursive_directory_iterator();
         ++iterator)
    {
        require(++entries <= kMaximumEntries && iterator.depth() < 128);
        // The root is normalized and directory entries add only file names. Pruning
        // the output directory on first encounter also excludes all its descendants.
        const auto& path = iterator->path();
        if (rootInOutput || path == output)
        {
            iterator.disable_recursion_pending();
            continue;
        }
        if (iterator->is_directory())
        {
            // Native discovery rejects directory links; ordinary module roots
            // may use them. Entry/depth bounds also cover linked source graphs.
            require(litsOnly || !iterator->is_symlink());
            continue;
        }
        if ((!litsOnly || path.extension() == ".lits") && iterator->is_regular_file())
        {
            require(paths.size() < kMaximumEntries);
            paths.push_back(path);
        }
    }
}

std::string directoryDigest(const std::filesystem::path& root, bool recursive)
{
    Sha256 hash;
    if (!std::filesystem::exists(root))
    {
        appendHash(hash, "absent");
        return finish(hash);
    }
    require(std::filesystem::is_directory(root));
    std::vector<std::string> entries;
    const auto add = [&](const std::filesystem::directory_entry& entry)
    {
        require(entries.size() < kMaximumEntries);
        const auto type = entry.symlink_status().type();
        std::string value = pathText(entry.path());
        value += ':';
        value += std::to_string(static_cast<std::int32_t>(type));
        if (type == std::filesystem::file_type::symlink)
        {
            value += ':';
            value += pathText(std::filesystem::read_symlink(entry.path()));
        }
        entries.push_back(std::move(value));
    };
    if (recursive)
    {
        struct PendingDirectory
        {
            std::filesystem::path path;
            std::uint32_t depth = 0;
        };

        auto canonicalRoot = std::filesystem::canonical(root);
        appendHash(hash, pathText(canonicalRoot));
        std::unordered_set<std::filesystem::path> visited;
        visited.insert(canonicalRoot);
        std::vector<PendingDirectory> pending;
        pending.emplace_back(std::move(canonicalRoot), 0U);
        while (!pending.empty())
        {
            auto directory = std::move(pending.back());
            pending.pop_back();
            for (const auto& entry : std::filesystem::directory_iterator(directory.path))
            {
                add(entry);
                if (entry.is_directory())
                {
                    auto target = std::filesystem::canonical(entry.path());
                    if (visited.insert(target).second)
                    {
                        require(directory.depth < 128);
                        pending.emplace_back(std::move(target), directory.depth + 1);
                    }
                }
            }
        }
    }
    else
    {
        for (const auto& entry : std::filesystem::directory_iterator(root))
        {
            add(entry);
        }
    }
    std::ranges::sort(entries);
    appendHash(hash, "directory");
    for (const auto& entry : entries)
    {
        appendHash(hash, entry);
    }
    return finish(hash);
}

std::string environmentDigest()
{
    constexpr std::array kNames = {"PATH",
                                   "CXX",
                                   "CC",
                                   "CXXFLAGS",
                                   "CFLAGS",
                                   "CPPFLAGS",
                                   "LDFLAGS",
                                   "CL",
                                   "_CL_",
                                   "LINK",
                                   "_LINK_",
                                   "LITRITY_CMAKE",
                                   "CMAKE_COMMAND",
                                   "CMAKE_GENERATOR",
                                   "CMAKE_PREFIX_PATH",
                                   "CMAKE_TOOLCHAIN_FILE",
                                   "INCLUDE",
                                   "LIB",
                                   "LIBPATH",
                                   "CPATH",
                                   "CPLUS_INCLUDE_PATH",
                                   "C_INCLUDE_PATH",
                                   "LIBRARY_PATH",
                                   "COMPILER_PATH",
                                   "GCC_EXEC_PREFIX",
                                   "SDKROOT",
                                   "MACOSX_DEPLOYMENT_TARGET",
                                   "SOURCE_DATE_EPOCH",
                                   "ProgramFiles",
                                   "ProgramFiles(x86)",
                                   "ProgramW6432",
                                   "HOME",
                                   "USERPROFILE"};
    Sha256 hash;
    for (const auto* name : kNames)
    {
        appendHash(hash, name);
        const auto* value = std::getenv(name);
        appendHash(hash, value == nullptr ? "absent" : "present");
        if (value != nullptr)
        {
            appendHash(hash, value);
        }
    }
    return finish(hash);
}

std::vector<FileStamp> stampPaths(std::vector<std::filesystem::path> paths, std::size_t existingEntries = 0)
{
    normalizePaths(paths);
    require(existingEntries <= kMaximumEntries - paths.size());
    std::vector<FileStamp> result;
    result.reserve(paths.size());
    for (auto& path : paths)
    {
        result.push_back(stampFile(std::move(path)));
    }
    return result;
}

bool sameFiles(const std::vector<FileStamp>& left, const std::vector<FileStamp>& right)
{
    return std::ranges::equal(left,
                              right,
                              [](const FileStamp& a, const FileStamp& b)
                              {
                                  return a.path == b.path && a.digest == b.digest;
                              });
}

// Split at the later of the two largest independently read tools. This gives
// each lane substantial work without statting every header. Sizes schedule
// reads only: every input still passes the original content and stability checks.
std::size_t receiptInputSplit(const std::vector<FileStamp>& inputs,
                              const std::vector<FileStamp>& base,
                              const std::vector<std::filesystem::path>& tools)
{
    constexpr std::uintmax_t kMinimumToolBytes = 1024U * 1024U;
    auto split = inputs.size();
    if (tools.size() < 2 || std::thread::hardware_concurrency() < 2)
    {
        return split;
    }
    std::uintmax_t largest = 0;
    std::uintmax_t second = 0;
    for (const auto& tool : tools)
    {
        const auto input = std::ranges::lower_bound(inputs, tool, {}, &FileStamp::path);
        if (input == inputs.end() || input->path != tool ||
            std::ranges::binary_search(base, tool, {}, &FileStamp::path))
        {
            continue;
        }
        std::error_code error;
        const auto size = std::filesystem::file_size(tool, error);
        if (!error && size >= kMinimumToolBytes)
        {
            const auto overlap = std::min(size, largest);
            if (overlap > second)
            {
                second = overlap;
                split = static_cast<std::size_t>(input - inputs.begin());
            }
            largest = std::max(size, largest);
        }
    }
    return split;
}

void observeReceiptInputs(std::vector<FileStamp>& inputs,
                          const std::vector<FileStamp>& base,
                          const std::vector<std::filesystem::path>& tools,
                          std::vector<FileStamp>& observed)
{
    const auto split = receiptInputSplit(inputs, base, tools);
    observed.resize(inputs.size());
    const auto capture = [&](std::size_t first, std::size_t last)
    {
        for (auto index = first; index < last; ++index)
        {
            auto& path = inputs[index].path;
            const auto found = std::ranges::lower_bound(base, path, {}, &FileStamp::path);
            if (found != base.end() && found->path == path)
            {
                observed[index] = {std::move(path), found->digest, found->modified};
            }
            else
            {
                observed[index] = stampFile(std::move(path));
            }
        }
    };
    try
    {
        std::exception_ptr failure;
        std::jthread helper;
        if (split < inputs.size())
        {
            try
            {
                helper = std::jthread(
                    [&]
                    {
                        try
                        {
                            capture(split, inputs.size());
                        }
                        catch (...)
                        {
                            failure = std::current_exception();
                        }
                    });
            }
            catch (const std::system_error&)
            {
                // A host with no spare thread can validate all inputs on the caller.
            }
            catch (const std::bad_alloc&)
            {
                // An optional worker must not increase the memory required for a hit.
            }
        }
        capture(0, helper.joinable() ? split : inputs.size());
        if (helper.joinable())
        {
            helper.join();
            if (failure)
            {
                std::rethrow_exception(failure);
            }
        }
    }
    catch (...)
    {
        // Both lanes have finished. Preserve just the successful receipt-order
        // prefix for publication checks, exactly as a failed serial scan does.
        const auto firstMissing = std::ranges::find_if(observed,
                                                       [](const FileStamp& stamp)
                                                       {
                                                           return stamp.path.empty();
                                                       });
        observed.erase(firstMissing, observed.end());
        throw;
    }
}

std::vector<std::filesystem::path> readPaths(const JsonDocument& json, JsonId object, std::string_view name)
{
    const auto array = json.member(object, name);
    require(json.is(array, JsonKind::Array));
    std::vector<std::filesystem::path> paths;
    for (auto item = json.first(array); item != kNoJson; item = json.next(array, item))
    {
        require(json.is(item, JsonKind::String) && paths.size() < kMaximumEntries);
        const auto value = json.string(item);
        // Empty source slots retain the bytecode ID of an embedded standard module.
        paths.push_back(name == "sourcePaths" && value.empty() ? std::filesystem::path{} : pathValue(value));
    }
    return paths;
}

std::vector<FileStamp> readStamps(const JsonDocument& json, std::string_view name)
{
    const auto array = json.member(0, name);
    require(json.is(array, JsonKind::Array));
    std::vector<FileStamp> stamps;
    for (auto item = json.first(array); item != kNoJson; item = json.next(array, item))
    {
        require(stamps.size() < kMaximumEntries);
        const auto digest = text(json, item, "digest");
        require(digest.size() == 64 && digest.find_first_not_of("0123456789abcdef") == std::string_view::npos);
        std::ispanstream input(text(json, item, "modified"));
        input.imbue(std::locale::classic());
        long double count = 0;
        input >> count;
        require(static_cast<bool>(input) && input.peek() == std::char_traits<char>::eof() && std::isfinite(count));
        auto path = pathValue(text(json, item, "path"));
        auto& stamp = stamps.emplace_back();
        stamp.path = std::move(path);
        std::ranges::copy(digest, stamp.digest.begin());
        stamp.modified = count;
    }
    require(std::ranges::is_sorted(stamps, {}, &FileStamp::path));
    require(std::ranges::adjacent_find(stamps, {}, &FileStamp::path) == stamps.end());
    return stamps;
}

void member(std::string& json, std::string_view name, std::string_view value)
{
    json += ',';
    appendJsonString(json, name);
    json += ':';
    appendJsonString(json, value);
}

void writeStamps(std::string& json,
                 std::string_view name,
                 std::span<const FileStamp> stamps,
                 std::span<const FileStamp> extras = {})
{
    json += ',';
    appendJsonString(json, name);
    json += ":[";
    bool first = true;
    // The base and additional inputs are disjoint and sorted; emit their union without copying either list.
    while (!stamps.empty() || !extras.empty())
    {
        auto& next = stamps.empty() || (!extras.empty() && extras.front().path < stamps.front().path) ? extras : stamps;
        const auto& stamp = next.front();
        next = next.subspan(1);
        if (!std::exchange(first, false))
        {
            json += ',';
        }
        json += "{\"path\":";
        appendJsonString(json, pathText(stamp.path));
        member(json, "digest", std::string_view(stamp.digest));
        constexpr auto precision = std::numeric_limits<long double>::max_digits10;
        // General format needs at most the significand, a signed int exponent and punctuation.
        std::array<char, precision + std::numeric_limits<int>::digits10 + 8> modified;
        const auto [end, error] = std::to_chars(
            modified.data(), modified.data() + modified.size(), stamp.modified, std::chars_format::general, precision);
        require(error == std::errc{});
        member(json, "modified", std::string_view(modified.data(), end));
        json += '}';
    }
    json += ']';
}

std::vector<DirectoryStamp> readDirectories(const JsonDocument& json, bool stored)
{
    const auto array = json.member(0, "directories");
    require(json.is(array, JsonKind::Array));
    std::vector<DirectoryStamp> result;
    for (auto item = json.first(array); item != kNoJson; item = json.next(array, item))
    {
        require(result.size() < kMaximumEntries);
        result.push_back({pathValue(text(json, item, "path")),
                          boolean(json, item, "recursive"),
                          stored ? std::string(text(json, item, "digest")) : std::string{}});
    }
    return result;
}

void writePaths(std::string& json, std::string_view name, const std::vector<std::filesystem::path>& paths)
{
    json += ',';
    appendJsonString(json, name);
    json += ":[";
    bool first = true;
    for (const auto& path : paths)
    {
        if (!std::exchange(first, false))
        {
            json += ',';
        }
        appendJsonString(json, pathText(path));
    }
    json += ']';
}

class StagedRecord
{
public:
    explicit StagedRecord(const std::filesystem::path& parent)
    {
        std::filesystem::create_directories(parent);
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (std::uint32_t attempt = 0; attempt != 128; ++attempt)
        {
            auto candidate = parent / ("cache-" + std::to_string(stamp) + '-' + std::to_string(attempt));
            if (std::filesystem::create_directory(candidate))
            {
                directory_ = std::move(candidate);
                file_ = directory_ / "record.json";
                return;
            }
        }
        require(false);
    }

    ~StagedRecord()
    {
        std::error_code ignored;
        std::filesystem::remove(file_, ignored);
        std::filesystem::remove(directory_, ignored);
    }

    const std::filesystem::path& file() const noexcept
    {
        return file_;
    }

private:
    std::filesystem::path directory_;
    std::filesystem::path file_;
};
} // namespace

class BuildCacheData
{
public:
    std::filesystem::path manifest;
    std::filesystem::path sourceRoot;
    std::filesystem::path projectRoot;
    std::filesystem::path output;
    std::filesystem::path executable;
    std::filesystem::path record;
    std::string configuration;
    std::string outputKind;
    std::string environment;
    ProjectBuildTarget target = ProjectBuildTarget::Vm;
    std::vector<FileStamp> base;
    std::vector<FileStamp> observed;
    std::vector<DirectoryStamp> directories;

    std::vector<FileStamp> captureBase() const
    {
        std::vector<std::filesystem::path> paths;
        paths.reserve(std::max(std::size_t{2}, base.size()));
        paths.push_back(manifest);
        paths.push_back(executable);
        sourcePaths(sourceRoot, output, true, paths);
        sourcePaths(projectRoot / "native_src", output, false, paths);
        sourcePaths(projectRoot / "native_lib", output, false, paths);
        return stampPaths(std::move(paths));
    }
};

BuildCacheState::BuildCacheState() = default;
BuildCacheState::~BuildCacheState() = default;
BuildCacheState::BuildCacheState(BuildCacheState&&) noexcept = default;
BuildCacheState& BuildCacheState::operator=(BuildCacheState&&) noexcept = default;

SourceId BuildCacheState::loadDiagnosticSource(SourceManager& sources, const std::filesystem::path& path) const
{
    if (!data_ || !cached || path.empty())
    {
        return kInvalidSourceId;
    }
    const auto& inputs = data_->observed;
    const auto stamp = std::ranges::lower_bound(inputs, path, {}, &FileStamp::path);
    if (stamp != inputs.end() && stamp->path == path)
    {
        if (const auto source = sources.loadFile(path))
        {
            const auto contents = sources.contents(*source);
            Sha256 hash;
            hash.append(std::as_bytes(std::span(contents)));
            if (hash.finish() == stamp->digest)
            {
                return *source;
            }
        }
    }
    return kInvalidSourceId;
}

BuildCacheState prepareBuildCache(const ProjectManifest& project, const std::filesystem::path& executable)
{
    BuildCacheState state;
    try
    {
        auto data = std::make_unique<BuildCacheData>();
        data->manifest = absolutePath(project.manifestPath);
        data->projectRoot = absolutePath(project.projectRoot);
        data->sourceRoot = absolutePath(project.sourceRoot);
        data->output = absolutePath(projectBuildOutputDirectory(project));
        data->executable = executablePath(executable);
        data->record = data->output / ".litrity" / "BuildCache.json";
        data->configuration = project.configuration == ProjectBuildConfigurationName::Debug ? "Debug" : "Release";
        data->target = project.target;
        data->outputKind = project.kind == ProjectKind::Executable              ? "executable"
                           : project.target == ProjectBuildTarget::Vm           ? "library"
                           : project.output == ProjectOutputKind::SharedLibrary ? "shared"
                                                                                : "static";
        data->environment = environmentDigest();
        data->base = data->captureBase();
        state.forceRebuild = std::filesystem::exists(data->record.parent_path());
        state.data_ = std::move(data);
        auto& saved = *state.data_;
        if (!std::filesystem::exists(saved.record))
        {
            return state;
        }
        const auto bytes = readMetadata(saved.record);
        const auto json = parse(bytes);
        require(pathValue(text(json, 0, "manifest")) == saved.manifest &&
                text(json, 0, "configuration") == saved.configuration &&
                text(json, 0, "environment") == saved.environment);
        const auto oldBase = readStamps(json, "base");
        auto oldInputs = readStamps(json, "inputs");
        const auto oldOutputs = readStamps(json, "artifacts");
        auto tools = readPaths(json, 0, "tools");
        normalizePaths(tools);
        require(!oldOutputs.empty());
        bool same = sameFiles(oldBase, saved.base);
        state.forceRebuild = false;
        if (oldBase.size() != saved.base.size() ||
            !std::ranges::equal(oldBase, saved.base, {}, &FileStamp::path, &FileStamp::path))
        {
            state.forceRebuild = true;
        }
        observeReceiptInputs(oldInputs, saved.base, tools, saved.observed);
        for (std::size_t index = 0; index < oldInputs.size(); ++index)
        {
            const auto& old = oldInputs[index];
            const auto& current = saved.observed[index];
            if (current.digest != old.digest)
            {
                same = false;
                state.forceRebuild = state.forceRebuild || current.modified <= old.modified ||
                                     std::ranges::binary_search(tools, current.path);
            }
        }
        for (const auto& old : oldBase)
        {
            const auto found = std::ranges::lower_bound(saved.base, old.path, {}, &FileStamp::path);
            if (found != saved.base.end() && found->path == old.path && found->digest != old.digest)
            {
                state.forceRebuild =
                    state.forceRebuild || found->modified <= old.modified || old.path == saved.executable;
            }
        }
        saved.directories = readDirectories(json, true);
        for (auto& directory : saved.directories)
        {
            auto current = directoryDigest(directory.path, directory.recursive);
            if (current != directory.digest)
            {
                same = false;
                state.forceRebuild = true;
            }
            directory.digest = std::move(current);
        }
        for (const auto& output : oldOutputs)
        {
            if (fingerprintFile(output.path).digest != output.digest)
            {
                same = false;
                state.forceRebuild = true;
            }
        }
        AutomaticBuildResult result;
        result.file = pathValue(text(json, 0, "file"));
        result.strategy = text(json, 0, "strategy");
        result.configuration = saved.configuration;
        result.outputKind = text(json, 0, "outputKind");
        result.sourcePaths = readPaths(json, 0, "sourcePaths");
        require(
            result.outputKind == saved.outputKind &&
            ((saved.target == ProjectBuildTarget::Vm && (result.strategy == "bytecode" || result.strategy == "vm")) ||
             (saved.target == ProjectBuildTarget::Native && result.strategy == "native")));
        require(std::ranges::find(oldOutputs, result.file, &FileStamp::path) != oldOutputs.end());
        if (result.strategy != "bytecode")
        {
            result.dependencyInventory = pathValue(text(json, 0, "dependencyInventory"));
            const auto now = std::ranges::lower_bound(saved.observed, result.dependencyInventory, {}, &FileStamp::path);
            require(now != saved.observed.end() && now->path == result.dependencyInventory);
            // Observations retain receipt order and own the paths from oldInputs.
            const auto index = static_cast<std::size_t>(now - saved.observed.begin());
            state.forceRebuild = state.forceRebuild || oldInputs[index].digest != now->digest;
        }
        if (same)
        {
            state.cached = std::move(result);
        }
    }
    catch (const std::bad_alloc&)
    {
        throw;
    }
    catch (const std::exception&)
    {
        state.forceRebuild = true;
        state.cached.reset();
    }
    return state;
}

bool publishBuildCache(BuildCacheState& state, const AutomaticBuildResult& result)
{
    if (!state.data_)
    {
        return false;
    }
    try
    {
        auto& data = *state.data_;
        require(result.outputKind == data.outputKind && result.configuration == data.configuration &&
                result.file.is_absolute());
        require(sameFiles(data.base, data.captureBase()) && data.environment == environmentDigest());
        for (const auto& before : data.observed)
        {
            // Generated inputs may intentionally change during a build. Only
            // external inputs observed before it are required to remain stable.
            // captureBase() above already rechecked the observed base files.
            if (!within(before.path, data.output) &&
                !std::ranges::binary_search(data.base, before.path, {}, &FileStamp::path))
            {
                require(fingerprintFile(before.path).digest == before.digest);
            }
        }
        for (const auto& before : data.directories)
        {
            if (!within(before.path, data.output))
            {
                require(directoryDigest(before.path, before.recursive) == before.digest);
            }
        }
        std::vector<std::filesystem::path> extraPaths;
        std::vector<std::filesystem::path> artifacts;
        artifacts.push_back(absolutePath(result.file));
        std::vector<std::filesystem::path> tools;
        tools.push_back(data.executable);
        std::vector<DirectoryStamp> directories;
        if (result.strategy != "bytecode")
        {
            require(!result.dependencyInventory.empty());
            const auto bytes = readMetadata(result.dependencyInventory);
            const auto json = parse(bytes);
            require(boolean(json, 0, "complete"));
            for (const auto name : {"files", "tools"})
            {
                auto paths = readPaths(json, 0, name);
                if (std::string_view(name) == "tools")
                {
                    tools.insert(tools.end(), paths.begin(), paths.end());
                }
                extraPaths.insert(
                    extraPaths.end(), std::make_move_iterator(paths.begin()), std::make_move_iterator(paths.end()));
            }
            auto paths = readPaths(json, 0, "artifacts");
            artifacts.insert(
                artifacts.end(), std::make_move_iterator(paths.begin()), std::make_move_iterator(paths.end()));
            extraPaths.push_back(absolutePath(result.dependencyInventory));
            directories = readDirectories(json, false);
            for (auto& directory : directories)
            {
                directory.digest = directoryDigest(directory.path, directory.recursive);
            }
        }
        else
        {
            require(data.target == ProjectBuildTarget::Vm);
        }
        for (const auto& source : result.sourcePaths)
        {
            if (!source.empty() && !std::ranges::binary_search(data.base, source, {}, &FileStamp::path))
            {
                extraPaths.push_back(absolutePath(source));
            }
        }
        std::erase_if(extraPaths,
                      [&](const std::filesystem::path& path)
                      {
                          return std::ranges::binary_search(data.base, path, {}, &FileStamp::path);
                      });
        const auto extras = stampPaths(std::move(extraPaths), data.base.size());
        const auto outputs = stampPaths(std::move(artifacts));
        // The final membership and content check also supplies the base portion of the input receipt.
        const auto finalBase = data.captureBase();
        require(sameFiles(data.base, finalBase));
        std::string json = "{\"schema\":1";
        member(json, "manifest", pathText(data.manifest));
        member(json, "configuration", data.configuration);
        member(json, "environment", data.environment);
        member(json, "file", pathText(absolutePath(result.file)));
        member(json, "strategy", result.strategy);
        member(json, "outputKind", result.outputKind);
        if (!result.dependencyInventory.empty())
        {
            member(json, "dependencyInventory", pathText(absolutePath(result.dependencyInventory)));
        }
        writePaths(json, "sourcePaths", result.sourcePaths);
        writeStamps(json, "base", data.base);
        writeStamps(json, "inputs", finalBase, extras);
        writeStamps(json, "artifacts", outputs);
        normalizePaths(tools);
        writePaths(json, "tools", tools);
        json += ",\"directories\":[";
        bool first = true;
        for (const auto& directory : directories)
        {
            if (!std::exchange(first, false))
            {
                json += ',';
            }
            json += "{\"path\":";
            appendJsonString(json, pathText(directory.path));
            json += directory.recursive ? ",\"recursive\":true" : ",\"recursive\":false";
            member(json, "digest", directory.digest);
            json += '}';
        }
        json += "]}\n";
        require(json.size() <= kMaximumMetadataBytes);
        const StagedRecord staging(data.record.parent_path());
        std::ofstream output(staging.file(), std::ios::binary | std::ios::trunc);
        require(static_cast<bool>(output));
        output.write(json.data(), static_cast<std::streamsize>(json.size()));
        output.close();
        require(static_cast<bool>(output));
        // Readers see either a complete old/new record or a safe missing-record
        // miss. No reader trusts a record's publication time or partial bytes.
        std::filesystem::remove(data.record);
        std::filesystem::rename(staging.file(), data.record);
        return true;
    }
    catch (const std::bad_alloc&)
    {
        throw;
    }
    catch (const std::exception&)
    {
        return false;
    }
}
} // namespace litrity::cli
