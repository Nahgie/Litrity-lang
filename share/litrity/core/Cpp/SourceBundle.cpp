#include "Cpp/SourceBundle.h"
#include "Compiler/Compiler.h"
#include "Compiler/Diagnostics.h"
#include "Support/PathEncoding.h"
#include "Cpp/SourceAssets.h"
#include "Cpp/LibraryEmitter.h"
#include "Compiler/ProjectName.h"
#include "Support/Sha256.h"
#include "Support/Json.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <new>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace litrity
{
namespace
{
using Kind = CppEmissionErrorKind;
constexpr std::string_view kRuntimePrefix = "runtime/";

constexpr std::string_view kBuildPrefix = R"CMAKE(cmake_minimum_required(VERSION 3.28)
cmake_policy(SET CMP0141 NEW)
project(LitrityGenerated LANGUAGES CXX)
if(NOT DEFINED CMAKE_CXX_STANDARD)
    set(CMAKE_CXX_STANDARD 23)
elseif(CMAKE_CXX_STANDARD LESS 23 OR CMAKE_CXX_STANDARD EQUAL 98)
    message(FATAL_ERROR "Litrity generated source requires C++23 or a newer standard mode")
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
find_package(Threads REQUIRED)
include(CheckCXXCompilerFlag)
include("${CMAKE_CURRENT_LIST_DIR}/runtime/Cpp/ContainerCapabilities.cmake")
)CMAKE";

constexpr std::string_view kBuildSuffix = R"CMAKE(
target_include_directories(litrity_program PRIVATE runtime)
target_link_libraries(litrity_program PRIVATE Threads::Threads)
if(MSVC OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC" OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    target_compile_definitions(litrity_program ${litrity_usage_scope} _ITERATOR_DEBUG_LEVEL=0 _MSVC_STL_HARDENING=1 _CRT_SECURE_NO_WARNINGS)
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    # Contained allocation/foreign exceptions still require C++ destructor unwinding.
    target_compile_options(litrity_program PRIVATE /utf-8 /permissive- /fp:strict /EHsc)
    if(litrity_optimize)
        # MSVC's optional /RTC instrumentation cannot coexist with optimization.
        # Litrity's generated arithmetic, lifetime and bounds checks are retained.
        string(REGEX REPLACE "/RTC[1su]+" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
        target_compile_options(litrity_program PRIVATE /O2 /Ob2)
    else()
        target_compile_options(litrity_program PRIVATE /Od /Ob0)
    endif()
    if(litrity_debug_info)
        set_property(TARGET litrity_program PROPERTY MSVC_DEBUG_INFORMATION_FORMAT Embedded)
        target_link_options(litrity_program PRIVATE /DEBUG)
    else()
        set_property(TARGET litrity_program PROPERTY MSVC_DEBUG_INFORMATION_FORMAT "")
        target_link_options(litrity_program PRIVATE /DEBUG:NONE)
    endif()
else()
    if(litrity_optimize)
        set(optimization_flag -O2)
    else()
        set(optimization_flag -O0)
    endif()
    if(litrity_debug_info)
        set(debug_flag -g)
    else()
        set(debug_flag -g0)
    endif()
    foreach(flag IN ITEMS -fexceptions -fno-fast-math -ffp-contract=off -frounding-math -finput-charset=UTF-8 -fexec-charset=UTF-8 ${optimization_flag} ${debug_flag})
        string(MAKE_C_IDENTIFIER "LITRITY_SUPPORTS_${flag}" result)
        check_cxx_compiler_flag("${flag}" "${result}")
        if(${result})
            target_compile_options(litrity_program PRIVATE "${flag}")
        else()
            message(WARNING "Apply equivalent development settings for unsupported option: ${flag}")
        endif()
    endforeach()
    if(CMAKE_SIZEOF_VOID_P EQUAL 4 AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        unset(LITRITY_HAS_STACK_REALIGN)
        unset(LITRITY_HAS_STACK_REALIGN CACHE)
        check_cxx_compiler_flag("-mstackrealign" LITRITY_HAS_STACK_REALIGN)
        if(LITRITY_HAS_STACK_REALIGN)
            target_compile_options(litrity_program PRIVATE -mstackrealign)
        endif()
    endif()
endif()
)CMAKE";

constexpr std::string_view kReadme =
    "Litrity generated standard C++23 source\n\n"
    "Build with your hosted C++ development toolchain; C++23 is the minimum.\n"
    "A newer standard mode may be selected consistently for the whole build.\n"
    "For a direct GCC i386 build, enable -mstackrealign for SIMD stack locals.\n"
    "Compile every whole path in sources.txt exactly once, from this directory.\n"
    "Each LF-delimited line names one translation unit, including its runtime\n"
    "dependencies. This is a path manifest, not a shell command or response file.\n"
    "Apply build-settings.json: common include paths, optimization/debug settings,\n"
    "strict floating semantics and exception unwinding. Apply each Native unit's\n"
    "definitions and ordered include paths only to that unit. Foreign header\n"
    "macros are external compiler definitions; do not merge their environments.\n"
    "Search the per-unit include directories before the common directories.\n"
    "Link the objects using the recorded output kind and the standard C++ runtime\n"
    "and threading support. Static libraries use the toolchain's archive step;\n"
    "shared libraries require its documented shared-link/export configuration.\n"
    "MSVC-STL ABI definitions also apply to library consumers. Use consistent\n"
    "toolchain/runtime settings for every linked C++ object and consumer.\n"
    "No Python, source generator or CMake is required. CMake is optional:\n"
    "  cmake -S . -B ../compiled -DCMAKE_BUILD_TYPE=Release\n"
    "  cmake --build ../compiled\n\n"
    "The target is litrity_program. Litrity does not invoke the toolchain.\n"
    "CMake preserves the selected manifest optimization/debug-info settings.\n"
    "Integer arithmetic follows the Litrity project configuration at emission:\n"
    "Debug is checked; Release wraps by width. Changing the external build type\n"
    "does not change that policy; regenerate the Litrity source bundle instead.\n"
    "The runtime requires 8-bit bytes, exact-width integers, IEEE binary32/64,\n"
    "standard floating environment control, PMR and standard threads/atomics.\n"
    "C++23 flat_map, flat_multimap, flat_set, flat_multiset and mdspan are\n"
    "required; optional CMake checks these facilities during configure.\n"
    "Selected array/concurrency runtime code also uses is_trivially_copyable,\n"
    "PMR array allocation and standard cache-interference size constants.\n"
    "Enable standard C++ exception unwinding for contained allocator/foreign\n"
    "failures; internal RAII cleanup requires it even though Litrity has no\n"
    "source exceptions. Native adapters must allow C++ exceptions from C-linkage\n"
    "providers too (MSVC-compatible frontends: /EHsc /EHc-).\n"
    "Preserve round-to-nearest/ties-even, signed zero and gradual underflow.\n"
    "Do not enable fast-math, finite-only assumptions, reassociation or FMA\n"
    "contraction. A compiler not recognizing the supplied floating options must\n"
    "provide equivalent strict semantics through its development configuration.\n"
    "Host floating state is restored at invocation boundaries. NaN payloads and\n"
    "individual math-library results are not promised bit-identical across hosts.\n"
    "Command-line arguments must be UTF-8; no native code-page conversion occurs.\n"
    "Unicode 17.0.0 data terms are in runtime/licenses/unicode.txt.\n"
    "When regional time-zone data is used, its notice is in runtime/licenses/tzdata.txt.\n"
    "Failure output retains stable diagnostic codes and source byte locations.\n"
    "This content-addressed directory is immutable compiler output. Copy it\n"
    "before editing. Rebuilding verifies all original files and never overwrites\n"
    "local changes. Build artifacts belong in a separate directory.\n";

constexpr std::string_view kNativeReadme =
    "\nThis program calls external C/C++ functions through their original headers.\n"
    "Your external development build must provide the configured include names and\n"
    "link their implementation with the generated objects. Headers must be C++\n"
    "includable with actual extern C linkage declarations where required. Litrity\n"
    "does not select a separate C/C++ version for each header. No SDK headers or\n"
    "libraries are copied into this bundle.\n"
    "Exact prototypes and numeric widths are checked by generated static assertions.\n"
    "Text inputs follow their prepared encoding, extent and call-borrow contracts.\n"
    "The VM's provider table is not required by this generated implementation.\n"
    "Native requirements include selected direct and transitive Litrity dependencies.\n"
    "build-settings.json records exact per-unit external macro definitions and search paths.\n"
    "Definitions contain preprocessor replacement text; preserve all its tokens and quotes.\n"
    "For a literal #, optional CMake uses raw -D options on GNU/Clang frontends.\n"
    "MSVC-compatible and other frontends reject that CMake path explicitly. Use an\n"
    "external toolchain setup that preserves the exact recorded foreign-header\n"
    "environment; ordinary MSVC /D cannot preserve literal #. No definition is dropped.\n"
    "Each adapter includes its admitted original header path directly. Regenerate the bundle\n"
    "and revalidate prepared metadata when relocating those headers. Optional CMake cache\n"
    "entries litrity_native_includes_N retain each project's ordered search directories.\n"
    "Distribute the required headers, implementation libraries and their link requirements\n"
    "separately. A static output does not merge dependency archives; its consumer must\n"
    "supply the complete link closure. No provider identifier proves binary ABI identity.\n"
    "The external build validates actual C/C++ language linkage and unique definitions.\n"
    "For VM deployment, rebuild the CLI with every required static provider and its exact\n"
    "target/linkage contract before running; no binding is discovered or loaded at runtime.\n"
    "External native libraries and their dependencies may use OS facilities. Their\n"
    "compatibility, memory safety and thread safety are the integrating user's responsibility.\n"
    "Litrity-owned generated adapters and runtime remain ISO C++23.\n";

struct BundleFile
{
    std::string_view path;
    std::span<const std::string_view> chunks;
    std::string_view contentIdentity{};
    std::uint64_t bytes = 0;
};

void appendCmakeLiteral(std::string& output, std::string_view value)
{
    if (!value.contains("]=]") && !value.ends_with("]="))
    {
        output.append("[=[");
        output.append(value);
        output.append("]=]");
        return;
    }

    constexpr std::size_t kMaskBits = 64;
    std::uint64_t used = 1;
    for (auto start = value.find(']'); start != std::string_view::npos;)
    {
        const auto run = start + 1;
        const auto end = value.find_first_not_of('=', run);
        // An unfinished delimiter at the end would consume the first ']'
        // of the delimiter we append. Mark it ambiguous as well.
        if (end == std::string_view::npos || value[end] == ']')
        {
            const auto equals = (end == std::string_view::npos ? value.size() : end) - run;
            if (equals < kMaskBits)
            {
                used |= std::uint64_t{1} << equals;
            }
        }
        if (end == std::string_view::npos)
        {
            break;
        }
        start = value.find(']', end);
    }

    auto equals = static_cast<std::size_t>(std::countr_one(used));
    if (equals == kMaskBits)
    {
        // All shorter delimiters occurred. Reuse one growing search string
        // for the uncommon longer candidates instead of building temporaries.
        std::string delimiter("]");
        delimiter.append(equals, '=');
        delimiter.push_back(']');
        while (value.contains(delimiter) || value.ends_with(std::string_view(delimiter).substr(0, equals + 1)))
        {
            delimiter.back() = '=';
            delimiter.push_back(']');
            ++equals;
        }
    }

    output.push_back('[');
    output.append(equals, '=');
    output.push_back('[');
    output.append(value);
    output.push_back(']');
    output.append(equals, '=');
    output.push_back(']');
}

void appendNativeSourceBuild(std::string& output,
                             std::string& settings,
                             std::string_view file,
                             std::size_t environment,
                             std::span<const interop::NativeHeaderConfiguration> headers)
{
    if (settings.size() != 1)
    {
        settings += ',';
    }
    settings += "{\"path\":";
    appendJsonString(settings, file);
    settings += ",\"configuration_index\":";
    settings += environment < headers.size() ? std::to_string(environment) : "null";
    settings += ",\"configuration_header\":";
    appendJsonString(settings,
                     environment < headers.size() ? std::string_view(headers[environment].path) : std::string_view{});
    settings += ",\"definitions\":[";
    bool firstDefinition = true;
    if (environment < headers.size())
    {
        for (const auto& definition : headers[environment].definitions)
        {
            if (!firstDefinition)
            {
                settings += ',';
            }
            firstDefinition = false;
            settings += "{\"name\":";
            appendJsonString(settings, definition.name);
            settings += ",\"value\":";
            appendJsonString(settings, definition.value);
            settings += '}';
            std::string replacement = definition.name + '=';
            for (const auto byte : definition.value)
            {
                if (byte == ';')
                {
                    replacement += '\\';
                }
                replacement += byte;
            }
            if (definition.value.find('#') == std::string::npos)
            {
                output += "set_property(SOURCE ";
                output += file;
                output += " APPEND PROPERTY COMPILE_DEFINITIONS ";
                appendCmakeLiteral(output, replacement);
                output += ")\n";
            }
            else
            {
                // CMake discards '#' definitions from COMPILE_DEFINITIONS.
                // GNU-style raw options preserve these tokens; MSVC /D does not.
                const auto appendOption = [&](std::string_view prefix)
                {
                    output += "    set_property(SOURCE ";
                    output += file;
                    output += " APPEND PROPERTY COMPILE_OPTIONS ";
                    std::string option(prefix);
                    option += replacement;
                    appendCmakeLiteral(output, option);
                    output += ")\n";
                };
                output += "if(NOT MSVC AND NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL \"MSVC\"\n"
                          "   AND CMAKE_CXX_COMPILER_ID MATCHES \"^(GNU|Clang|AppleClang)$\")\n";
                appendOption("-D");
                output += "else()\n    message(FATAL_ERROR \"This Native definition contains a literal #. "
                          "Build directly with sources.txt and build-settings.json using a toolchain setup "
                          "that preserves the exact foreign-header environment; the optional CMake build "
                          "cannot preserve it for this frontend. Ordinary MSVC /D changes literal #.\")\n"
                          "endif()\n";
            }
        }
    }
    settings += "],\"include_directories\":[";
    if (environment < headers.size())
    {
        const auto& header = headers[environment];
        if (!header.includeDirectories.empty() || !header.systemIncludeDirectories.empty())
        {
            output += "set_property(SOURCE ";
            output += file;
            output += " APPEND PROPERTY INCLUDE_DIRECTORIES \"${litrity_native_includes_" +
                      std::to_string(environment) + "}\")\n";
        }
        bool firstDirectory = true;
        for (const auto group : {std::span(header.includeDirectories), std::span(header.systemIncludeDirectories)})
        {
            for (const auto& directory : group)
            {
                if (!firstDirectory)
                {
                    settings += ',';
                }
                firstDirectory = false;
                appendJsonString(settings, directory);
            }
        }
    }
    settings += "]}";
}

void hashLength(Sha256& hash, std::uint64_t length) noexcept
{
    std::array<std::byte, 8> bytes;
    for (std::size_t index = 0; index < bytes.size(); ++index)
    {
        bytes[index] = static_cast<std::byte>(length >> (index * 8));
    }

    hash.append(bytes);
}

std::string bundleIdentity(std::span<const BundleFile> files)
{
    Sha256 hash;
    constexpr std::string_view domain = "Litrity C++ source bundle 1\n";
    hash.append(std::as_bytes(std::span(domain)));

    for (const auto& file : files)
    {
        hashLength(hash, file.path.size());
        hash.append(std::as_bytes(std::span(file.path)));
        if (!file.contentIdentity.empty())
        {
            // Static source digests are computed by the developer build once.
            // Output reuse still verifies every byte before reporting success.
            hashLength(hash, file.bytes);
            hash.append(std::as_bytes(std::span(file.contentIdentity)));
        }
        else
        {
            Sha256 content;
            std::uint64_t bytes = 0;
            for (const auto chunk : file.chunks)
            {
                bytes += chunk.size();
                content.append(std::as_bytes(std::span(chunk)));
            }
            const auto identity = content.finish();
            hashLength(hash, bytes);
            hash.append(std::as_bytes(std::span(identity)));
        }
    }

    const auto identity = hash.finish();
    return {identity.data(), identity.size()};
}

std::expected<bool, std::error_code> regularOwnedFile(const std::filesystem::path& root,
                                                      const std::filesystem::path& relative)
{
    auto path = root;
    std::error_code error;
    std::filesystem::file_status status;
    for (const auto& component : relative)
    {
        path /= component;
        status = std::filesystem::symlink_status(path, error);
        if (error)
        {
            return std::unexpected(error);
        }
        if (std::filesystem::is_symlink(status))
        {
            return false;
        }
    }
    return std::filesystem::is_regular_file(status);
}

std::expected<bool, CppEmissionError> matches(const std::filesystem::path& root, std::span<const BundleFile> files)
{
    std::error_code error;
    const auto status = std::filesystem::symlink_status(root, error);
    if (error)
    {
        return std::unexpected(CppEmissionError{Kind::Environment, {}, "could not inspect existing C++ output path"});
    }
    if (!std::filesystem::is_directory(status) || std::filesystem::is_symlink(status))
    {
        return false;
    }

    std::array<char, 8192> buffer;
    for (const auto& file : files)
    {
        const auto regular = regularOwnedFile(root, file.path);
        if (!regular)
        {
            return std::unexpected(CppEmissionError{
                Kind::Environment, {}, "could not inspect an existing C++ output file; verify filesystem path limits"});
        }
        if (!*regular)
        {
            return false;
        }

        std::ifstream input(root / file.path, std::ios::binary);
        if (!input)
        {
            return std::unexpected(
                CppEmissionError{Kind::Environment, {}, "could not open an existing C++ output file for verification"});
        }

        for (auto chunk : file.chunks)
        {
            while (!chunk.empty())
            {
                const auto count = std::min(chunk.size(), buffer.size());
                input.read(buffer.data(), static_cast<std::streamsize>(count));
                if (input.bad())
                {
                    return std::unexpected(
                        CppEmissionError{Kind::Environment, {}, "could not read an existing C++ output file"});
                }
                if (!input || std::string_view(buffer.data(), count) != chunk.substr(0, count))
                {
                    return false;
                }
                chunk.remove_prefix(count);
            }
        }

        const auto next = input.peek();
        if (input.bad())
        {
            return std::unexpected(
                CppEmissionError{Kind::Environment, {}, "could not finish reading an existing C++ output file"});
        }
        if (next != std::char_traits<char>::eof())
        {
            return false;
        }
    }
    return true;
}

bool transientPublicationError(const std::error_code& error) noexcept
{
    return error == std::errc::permission_denied || error == std::errc::device_or_resource_busy ||
           error == std::errc::resource_unavailable_try_again;
}

bool publicationTargetAbsent(const std::filesystem::path& path)
{
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    return status.type() == std::filesystem::file_type::not_found &&
           (!error || error == std::errc::no_such_file_or_directory);
}

class StagingDirectory
{
public:
    explicit StagingDirectory(const std::filesystem::path& parent)
    {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        for (std::uint32_t attempt = 0; attempt < 1024; ++attempt)
        {
            path_ = parent / (".cpp-stage-" + std::to_string(tick) + '-' + std::to_string(attempt));
            if (std::filesystem::create_directory(path_))
            {
                owned_ = true;
                return;
            }
        }
        throw std::filesystem::filesystem_error(
            "could not reserve output directory", parent, std::make_error_code(std::errc::file_exists));
    }

    ~StagingDirectory()
    {
        if (owned_)
        {
            std::error_code ignored;
            // Only a freshly reserved directory belongs to this transaction.
            // remove_all removes a symlink itself, never its external target.
            std::filesystem::remove_all(path_, ignored);
        }
    }

    StagingDirectory(const StagingDirectory&) = delete;
    StagingDirectory& operator=(const StagingDirectory&) = delete;

    const std::filesystem::path& path() const noexcept
    {
        return path_;
    }

    void published() noexcept
    {
        owned_ = false;
    }

private:
    std::filesystem::path path_;
    bool owned_ = false;
};

std::vector<std::size_t> selectAssets(std::span<const std::string_view> sources,
                                      std::span<const std::string_view> publicHeaders,
                                      std::span<const interop::NativeHeaderConfiguration> nativeHeaders,
                                      bool staticLibrary)
{
    const auto assets = cpp_detail::sourceAssets();
    constexpr std::size_t kWordBits = 64;
    std::vector<std::uint64_t> selected(assets.size() / kWordBits + (assets.size() % kWordBits != 0));
    std::vector<std::size_t> queue;
    queue.reserve(assets.size());

    const auto add = [&](std::size_t index)
    {
        auto& word = selected[index / kWordBits];
        const auto bit = std::uint64_t{1} << (index % kWordBits);
        if ((word & bit) == 0)
        {
            word |= bit;
            queue.push_back(index);
        }
    };
    const auto addBuildModule = [&](std::string_view path)
    {
        const auto found = std::ranges::lower_bound(assets, path, {}, &cpp_detail::SourceAsset::path);
        if (found == assets.end() || found->path != path)
        {
            throw std::logic_error("missing generated build module");
        }
        add(static_cast<std::size_t>(found - assets.begin()));
    };
    addBuildModule("runtime/Cpp/ContainerCapabilities.cmake");
    if (staticLibrary)
    {
        addBuildModule("runtime/cmake/StartupLayout.cmake");
    }
    const auto addInclude = [&](std::string_view path)
    {
        if (std::ranges::find(publicHeaders, path) != publicHeaders.end() || path == "program-shared.h")
        {
            return;
        }
        const auto lookupName = [](const cpp_detail::SourceAsset& asset)
        {
            return asset.path.substr(kRuntimePrefix.size());
        };
        const auto found = std::ranges::lower_bound(assets, path, {}, lookupName);
        if (found != assets.end() && lookupName(*found) == path)
        {
            add(static_cast<std::size_t>(found - assets.begin()));
        }
        else if (std::ranges::none_of(nativeHeaders,
                                      [&](const auto& header)
                                      {
                                          return header.include == path || header.path == path;
                                      }))
        {
            throw std::logic_error("missing generated runtime asset");
        }
    };

    constexpr std::string_view prefix = "#include \"";
    for (auto source : sources)
    {
        while (!source.empty())
        {
            // The view starts at a physical line boundary. Escape generated
            // bodies with a bulk search, including when a body precedes an include.
            if (source.front() != '#')
            {
                const auto hash = source.find('#');
                if (hash == std::string_view::npos)
                {
                    break;
                }
                // The first byte is not '#', so a found hash has a predecessor.
                if (source[hash - 1] != '\n')
                {
                    const auto newline = source.find('\n', hash);
                    if (newline == std::string_view::npos)
                    {
                        break;
                    }
                    source.remove_prefix(newline + 1);
                    continue;
                }
                source.remove_prefix(hash);
            }
            const auto end = source.find('\n');
            const auto line = source.substr(0, end);
            if (line.starts_with(prefix))
            {
                const auto rest = line.substr(prefix.size());
                addInclude(rest.substr(0, rest.find('"')));
            }
            if (end == std::string_view::npos)
            {
                break;
            }
            source.remove_prefix(end + 1);
        }
    }

    for (std::size_t index = 0; index < queue.size(); ++index)
    {
        for (const auto dependency : assets[queue[index]].dependencies)
        {
            if (dependency >= assets.size())
            {
                throw std::logic_error("invalid generated runtime dependency");
            }
            add(dependency);
        }
    }

    const auto license = std::ranges::lower_bound(
        assets, std::string_view("runtime/licenses/unicode.txt"), {}, &cpp_detail::SourceAsset::path);
    if (license == assets.end() || license->path != "runtime/licenses/unicode.txt")
    {
        throw std::logic_error("missing runtime license");
    }
    add(static_cast<std::size_t>(license - assets.begin()));

    // Each first-set bit added exactly one queue entry. Dependency discovery
    // is complete, so reuse those entries for the ascending asset indices.
    auto output = queue.begin();
    for (std::size_t index = 0; index < selected.size(); ++index)
    {
        auto word = selected[index];
        while (word != 0)
        {
            *output++ = index * kWordBits + static_cast<std::size_t>(std::countr_zero(word));
            word &= word - std::uint64_t{1};
        }
    }
    return queue;
}
}

CompileFailureKind reportCppEmissionError(DiagnosticSink& diagnostics, const CppEmissionError& failure)
{
    auto code = DiagnosticCode::InternalFailure;
    auto kind = CompileFailureKind::InternalFailure;
    switch (failure.kind)
    {
    case CppEmissionErrorKind::Environment:
        code = DiagnosticCode::NativeBuildEnvironmentFailure;
        kind = CompileFailureKind::EnvironmentFailure;
        break;
    case CppEmissionErrorKind::ResourceLimit:
        code = DiagnosticCode::NativeBuildResourceLimitExceeded;
        kind = CompileFailureKind::ResourceLimitExceeded;
        break;
    case CppEmissionErrorKind::OutOfMemory:
        code = DiagnosticCode::OutOfMemory;
        kind = CompileFailureKind::OutOfMemory;
        break;
    case CppEmissionErrorKind::Cancelled:
        code = DiagnosticCode::CompilationCancelled;
        kind = CompileFailureKind::Cancelled;
        break;
    case CppEmissionErrorKind::Unsupported:
        code = DiagnosticCode::InvalidNativeBuildConfiguration;
        kind = CompileFailureKind::SourceDiagnostics;
        break;
    case CppEmissionErrorKind::InternalFailure:
    case CppEmissionErrorKind::InvalidIr:
        break;
    }
    diagnostics.error(code, failure.range, std::string(failure.description()));
    return kind;
}

std::expected<std::filesystem::path, CppEmissionError>
writeCppSourceBundle(const TypedProgram& program,
                     const ProjectManifest& project,
                     const PublicInterface* compiledInterface,
                     std::span<const CppNativeIntegerLeaf> nativeIntegerLeaves) noexcept
{
    try
    {
        const auto expectedMode = project.configuration == ProjectBuildConfigurationName::Release
                                      ? IntegerOverflowMode::Wrapping
                                      : IntegerOverflowMode::Checked;
        if (program.integerOverflowMode() != expectedMode)
        {
            return std::unexpected(CppEmissionError{
                Kind::InvalidIr, {}, "source bundle configuration differs from analyzed integer overflow mode"});
        }
        const bool library = project.kind == ProjectKind::Library;
        std::pmr::string header;
        std::pmr::string cHeader;
        std::pmr::string cHeaderName;
        std::pmr::string cSource;
        std::pmr::string cObjectHeader;
        std::pmr::string libraryName;
        CppNativeSources nativeAdapter;
        CppProgramSources programSources;
        std::pmr::vector<cpp_detail::LibraryPublicHeader> publicHeaders;
        std::expected<std::pmr::string, CppEmissionError> source;
        if (library)
        {
            auto emitted = cpp_detail::emitCppLibrary(
                program, project, std::pmr::get_default_resource(), compiledInterface, nativeIntegerLeaves);
            if (!emitted)
            {
                return std::unexpected(std::move(emitted.error()));
            }
            source = std::move(emitted->source);
            header = std::move(emitted->header);
            cHeader = std::move(emitted->cHeader);
            cHeaderName = std::move(emitted->cHeaderName);
            cSource = std::move(emitted->cSource);
            cObjectHeader = std::move(emitted->cObjectHeader);
            libraryName = std::move(emitted->namespaceName);
            nativeAdapter = std::move(emitted->nativeAdapter);
            programSources = std::move(emitted->program);
            publicHeaders = std::move(emitted->publicHeaders);
        }
        else
        {
            source = emitCpp(program,
                             {.executable = true,
                              .callLimits = project.callLimits,
                              .nativeHeaders = project.native.headers,
                              .nativeProject = project.name,
                              .nativeIntegerLeaves = nativeIntegerLeaves,
                              .nativeAdapterOutput = &nativeAdapter,
                              .programOutput = &programSources});
        }
        if (!source)
        {
            return std::unexpected(std::move(source.error()));
        }

        std::string headerName;
        if (library)
        {
            headerName = libraryName;
            headerName += ".h";
        }

        const std::array<std::string_view, 3> emittedSources{*source, nativeAdapter.primary, cSource};
        std::vector<std::string_view> groupedSources;
        std::span<const std::string_view> sourceViews = emittedSources;
        if (!nativeAdapter.additional.empty() || !programSources.shared.empty())
        {
            groupedSources.reserve(emittedSources.size() + 1 + nativeAdapter.additional.size() +
                                   programSources.units.size());
            groupedSources.assign(emittedSources.begin(), emittedSources.end());
            for (const auto& adapter : nativeAdapter.additional)
            {
                groupedSources.push_back(adapter.source);
            }
            groupedSources.push_back(programSources.shared);
            for (const auto& unit : programSources.units)
            {
                groupedSources.push_back(unit);
            }
            sourceViews = groupedSources;
        }
        const auto nativeHeaders = program.nativeConfigurations().empty()
                                       ? std::span<const interop::NativeHeaderConfiguration>(project.native.headers)
                                       : program.nativeConfigurations();
        const std::array<std::string_view, 3> interfaceHeaders{headerName, cHeaderName, "library-c-object.h"};
        const bool staticLibrary = library && project.output != ProjectOutputKind::SharedLibrary;
        const auto headers = std::span(interfaceHeaders).first(cObjectHeader.empty() ? 2U : 3U);
        const auto selected = selectAssets(sourceViews, headers, nativeHeaders, staticLibrary);
        const auto assets = cpp_detail::sourceAssets();
        std::string build(kBuildPrefix);
        if (staticLibrary)
        {
            build += "include(\"${CMAKE_CURRENT_LIST_DIR}/runtime/cmake/StartupLayout.cmake\")\n";
        }
        if (library)
        {
            build += "set(litrity_target ";
            build += libraryName;
            build += ")\nset(litrity_usage_scope PUBLIC)\nadd_library(${litrity_target} ";
            build += staticLibrary ? "STATIC" : "SHARED";
            build += " program.cpp\n";
        }
        else
        {
            build += "set(litrity_target litrity_program)\nset(litrity_usage_scope PRIVATE)\n"
                     "add_executable(${litrity_target} program.cpp\n";
        }
        std::string sourceManifest = "program.cpp\n";
        std::string translationUnits = "[\"program.cpp\"";
        const auto appendTranslationUnit = [&sourceManifest, &translationUnits](std::string_view path)
        {
            sourceManifest += path;
            sourceManifest += '\n';
            translationUnits += ',';
            appendJsonString(translationUnits, path);
        };
        std::vector<BundleFile> files;
        const auto libraryFiles = library ? 3U + !cObjectHeader.empty() : 0U;
        files.reserve(selected.size() + 5 + libraryFiles + !nativeAdapter.primary.empty() +
                      nativeAdapter.additional.size() + !programSources.shared.empty() + programSources.units.size() +
                      publicHeaders.size());
        const std::array<std::string_view, 1> sourceChunks{*source};
        const std::array<std::string_view, 1> headerChunks{header};
        const std::array<std::string_view, 1> cHeaderChunks{cHeader};
        const std::array<std::string_view, 1> cSourceChunks{cSource};
        const std::array<std::string_view, 1> cObjectChunks{cObjectHeader};
        const std::array<std::string_view, 1> adapterChunks{nativeAdapter.primary};
        const std::array<std::string_view, 1> sharedChunks{programSources.shared};
        std::vector<std::string> unitNames;
        std::vector<std::string_view> unitViews;
        unitNames.reserve(programSources.units.size());
        unitViews.reserve(programSources.units.size());
        std::vector<std::string> adapterNames;
        std::vector<std::string_view> adapterViews;
        adapterNames.reserve(nativeAdapter.additional.size());
        adapterViews.reserve(nativeAdapter.additional.size());
        std::string headerPath;
        std::string cHeaderPath;
        std::vector<std::string_view> publicHeaderViews;
        publicHeaderViews.reserve(publicHeaders.size());
        files.push_back({"program.cpp", sourceChunks});
        if (!programSources.shared.empty())
        {
            files.push_back({"program-shared.h", sharedChunks});
        }
        for (std::size_t index = 0; index < programSources.units.size(); ++index)
        {
            unitNames.push_back("program-unit" + std::to_string(index) + ".cpp");
            unitViews.push_back(programSources.units[index]);
            files.push_back({unitNames.back(), std::span(&unitViews.back(), 1)});
            build += "    ";
            build += unitNames.back();
            build += '\n';
            appendTranslationUnit(unitNames.back());
        }
        if (!nativeAdapter.primary.empty())
        {
            files.push_back({"native.cpp", adapterChunks});
            build += "    native.cpp\n";
            appendTranslationUnit("native.cpp");
        }
        for (std::size_t index = 0; index < nativeAdapter.additional.size(); ++index)
        {
            adapterNames.push_back("native" + std::to_string(index + 1) + ".cpp");
            adapterViews.push_back(nativeAdapter.additional[index].source);
            files.push_back({adapterNames.back(), std::span(&adapterViews.back(), 1)});
            build += "    ";
            build += adapterNames.back();
            build += '\n';
            appendTranslationUnit(adapterNames.back());
        }
        if (library)
        {
            headerPath = "include/";
            headerPath += headerName;
            files.push_back({headerPath, headerChunks});
            cHeaderPath = "include/";
            cHeaderPath += cHeaderName;
            files.push_back({cHeaderPath, cHeaderChunks});
            files.push_back({"library-c.cpp", cSourceChunks});
            if (!cObjectHeader.empty())
            {
                files.push_back({"library-c-object.h", cObjectChunks});
            }
            build += "    library-c.cpp\n";
            appendTranslationUnit("library-c.cpp");
            for (auto& declaration : publicHeaders)
            {
                declaration.path.insert(0, "include/");
                publicHeaderViews.push_back(declaration.content);
                files.push_back({declaration.path, std::span(&publicHeaderViews.back(), 1)});
            }
        }
        for (const auto index : selected)
        {
            const auto& asset = assets[index];
            if (asset.path.ends_with(".cpp"))
            {
                build.append("    ").append(asset.path).push_back('\n');
                appendTranslationUnit(asset.path);
            }
            // Names and chunks live in immutable compiler storage for the whole call.
            files.push_back({asset.path, asset.chunks, asset.contentIdentity, asset.bytes});
        }
        const auto& configuration = selectedBuildConfiguration(project);
        build += ")\nset(litrity_optimize ";
        build += configuration.optimize ? "ON)\n" : "OFF)\n";
        build += "set(litrity_debug_info ";
        build += configuration.debugInfo ? "ON)\n" : "OFF)\n";
        std::string_view suffix = kBuildSuffix;
        constexpr std::string_view targetName = "litrity_program";
        for (auto position = suffix.find(targetName); position != std::string_view::npos;
             position = suffix.find(targetName))
        {
            build += suffix.substr(0, position);
            build += "${litrity_target}";
            suffix.remove_prefix(position + targetName.size());
        }
        build += suffix;
        if (!program.nativeBindings().empty())
        {
            // A C-linkage provider can be implemented in C++ and throw into its adapter.
            build += "if(CMAKE_CXX_COMPILER_ID STREQUAL \"MSVC\" OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT "
                     "STREQUAL \"MSVC\")\n    target_compile_options(${litrity_target} PRIVATE /EHc-)\nendif()\n";
        }
        std::string nativeSettings = "[";
        if (!program.nativeConfigurations().empty())
        {
            for (std::size_t index = 0; index < nativeHeaders.size(); ++index)
            {
                const auto id = std::to_string(index);
                const auto& nativeHeader = nativeHeaders[index];
                if (!nativeHeader.includeDirectories.empty() || !nativeHeader.systemIncludeDirectories.empty())
                {
                    std::string directories;
                    for (const auto group :
                         {std::span(nativeHeader.includeDirectories), std::span(nativeHeader.systemIncludeDirectories)})
                    {
                        for (const auto& directory : group)
                        {
                            if (!directories.empty())
                            {
                                directories += ';';
                            }
                            for (const auto byte : directory)
                            {
                                if (byte == ';')
                                {
                                    directories += '\\';
                                }
                                directories += byte;
                            }
                        }
                    }
                    build += "set(litrity_native_includes_" + id + " ";
                    appendCmakeLiteral(build, directories);
                    build += " CACHE STRING \"Native header search directories in declared order\")\n";
                }
            }
            appendNativeSourceBuild(build,
                                    nativeSettings,
                                    nativeAdapter.primary.empty() ? "program.cpp" : "native.cpp",
                                    nativeAdapter.primaryHeader,
                                    nativeHeaders);
            if (nativeAdapter.primary.empty() && !programSources.shared.empty())
            {
                for (const auto& unitName : unitNames)
                {
                    appendNativeSourceBuild(
                        build, nativeSettings, unitName, nativeAdapter.primaryHeader, nativeHeaders);
                }
            }
            for (std::size_t index = 0; index < nativeAdapter.additional.size(); ++index)
            {
                const auto& unit = nativeAdapter.additional[index];
                appendNativeSourceBuild(build, nativeSettings, adapterNames[index], unit.header, nativeHeaders);
            }
        }
        if (library)
        {
            build += "target_include_directories(${litrity_target} PUBLIC include)\n";
            build += "target_compile_features(${litrity_target} PUBLIC cxx_std_23)\n";
            if (validProjectName(project.name))
            {
                build += "add_library(Litrity::" + project.name + " ALIAS ${litrity_target})\n";
            }
        }
        translationUnits += ']';
        nativeSettings += ']';
        std::string buildSettings = "{\n  \"format\":1,\n  \"target\":";
        appendJsonString(buildSettings, library ? std::string_view(libraryName) : "litrity_program");
        buildSettings += ",\n  \"output_kind\":";
        appendJsonString(buildSettings,
                         !library                                             ? "executable"
                         : project.output == ProjectOutputKind::SharedLibrary ? "shared-library"
                                                                              : "static-library");
        buildSettings += ",\n  \"cxx_standard\":23,\n  \"source_encoding\":\"UTF-8\",\n  \"optimize\":";
        buildSettings += configuration.optimize ? "true" : "false";
        buildSettings += ",\n  \"debug_information\":";
        buildSettings += configuration.debugInfo ? "true" : "false";
        buildSettings += ",\n  \"integer_arithmetic\":";
        appendJsonString(buildSettings,
                         project.configuration == ProjectBuildConfigurationName::Release ? "wrapping" : "checked");
        buildSettings += ",\n  \"include_directories\":[\"runtime\"";
        if (library)
        {
            buildSettings += ",\"include\"";
        }
        buildSettings += "],\n  \"public_include_directories\":";
        buildSettings += library ? "[\"include\"]" : "[]";
        buildSettings += ",\n  \"msvc_stl_definitions\":[{\"name\":\"_ITERATOR_DEBUG_LEVEL\",\"value\":\"0\"},"
                         "{\"name\":\"_MSVC_STL_HARDENING\",\"value\":\"1\"}],"
                         "\n  \"exception_unwinding\":true,"
                         "\n  \"floating_point\":{\"rounding_environment\":true,\"round_to_nearest_ties_even\":true,"
                         "\"signed_zero\":true,\"gradual_underflow\":true,\"fast_math\":false,"
                         "\"finite_only\":false,\"reassociation\":false,\"contraction\":false},"
                         "\n  \"link_requirements\":[\"standard-c++-runtime\",\"standard-threading-support\"],"
                         "\n  \"translation_units\":";
        buildSettings += translationUnits;
        buildSettings += ",\n  \"native_translation_units\":";
        buildSettings += nativeSettings;
        buildSettings += "\n}\n";
        const std::array<std::string_view, 1> sourceManifestChunks{sourceManifest};
        const std::array<std::string_view, 1> buildSettingsChunks{buildSettings};
        std::string libraryReadme;
        std::string_view readme = kReadme;
        if (library)
        {
            libraryReadme = "Litrity generated C++23 library\n\nPublic header: ";
            libraryReadme += headerPath;
            libraryReadme += "\nPublic C11 header: ";
            libraryReadme += cHeaderPath;
            libraryReadme += "\nNamespace/target: ";
            libraryReadme += libraryName;
            if (validProjectName(project.name))
            {
                libraryReadme += "\nPublic C++ convenience header: include/litrity_" + project.name + ".hpp";
                libraryReadme += "\nBind the desired modules scope to an Object once, then call its methods.";
                libraryReadme += "\nConsumer CMake target: Litrity::" + project.name;
            }
            libraryReadme += "\nC and C++ consumers link the same library. Compile C callers as C11 and "
                             "link the final executable with the C++ runtime.\n";
            if (staticLibrary)
            {
                libraryReadme +=
                    "Optional host startup layout with CMake: after linking the static library, call\n"
                    "  litrity_order_startup(host library path/to/startup-symbols.txt)\n"
                    "Use the executable and static library target names. List linker symbols from that build,\n"
                    "one per line, in the measured layout order for this platform. Candidates include main,\n"
                    "Object::create and the first public export.\n"
                    "Use COFF decorated names or ELF linkage names; compare both first and warmed calls.\n";
            }
            libraryReadme +=
                project.cppExports.empty()
                    ? "\nRoot-library global functions and supported global static methods appear in namespace exports.\n"
                      "Source module and static-owner names form nested namespaces; for example exports::main::answer.\n"
                      "Local functions and dependency-library functions remain private. No export setting is required.\n"
                    : "\nThis internal compilation request selects explicit functions in namespace exports.\n";
            libraryReadme += "Keep the complete include/ tree and its litrity-public/ companion headers.\n"
                             "Use one ordered include search path for all library headers in each consumer.\n"
                             "Object::create initializes an independent object; check every returned Status.\n"
                             "Ordinary bool false is a successful output. Fatal permanently disables its object.\n"
                             "No reset, VM context or script loading API is provided.\n"
                             "Build and link with the same conforming C++23 toolchain and runtime settings.\n"
                             "This is generated C++ source integration, not a stable binary ABI.\n"
                             "Shared-library export/import rules belong to the external toolchain; ISO C++\n"
                             "does not guarantee them. Configure and verify linking explicitly. No OS export\n"
                             "attributes are added to the source.\n\n";
            libraryReadme.append(kReadme.substr(kReadme.find("Build with")));
            const auto targetSentence = libraryReadme.find("The target is litrity_program.");
            libraryReadme.replace(targetSentence,
                                  std::string_view("The target is litrity_program.").size(),
                                  "Use the library target named above.");
            readme = libraryReadme;
        }
        const std::array<std::string_view, 1> buildChunks{build};
        std::string nativeReadme;
        if (!program.nativeBindings().empty())
        {
            std::size_t capacity = kNativeReadme.size() + 64;
            for (const auto& binding : program.nativeBindings())
            {
                capacity += 160 + binding.provider.size() + binding.declarationIdentity.size() + binding.target.size() +
                            binding.releaseName.size();
            }
            nativeReadme.reserve(capacity);
            nativeReadme = kNativeReadme;
            nativeReadme += "\nVerified Native reference contracts (JSON records):\n";
            for (const auto& binding : program.nativeBindings())
            {
                nativeReadme += "{\"provider\":";
                appendJsonString(nativeReadme, binding.provider);
                nativeReadme += ",\"declaration\":";
                appendJsonString(nativeReadme, binding.declarationIdentity);
                nativeReadme += ",\"target\":";
                appendJsonString(nativeReadme, binding.target);
                nativeReadme += ",\"linkage\":";
                appendJsonString(nativeReadme,
                                 binding.languageLinkage == interop::NativeLanguageLinkage::C ? "c" : "c++");
                if (!binding.releaseName.empty())
                {
                    nativeReadme += ",\"release\":";
                    appendJsonString(nativeReadme, binding.releaseName);
                    nativeReadme += ",\"release_linkage\":";
                    appendJsonString(nativeReadme,
                                     binding.releaseLanguageLinkage == interop::NativeLanguageLinkage::C ? "c" : "c++");
                }
                nativeReadme += "}\n";
            }
        }
        const std::array<std::string_view, 2> readmeChunks{readme, nativeReadme};
        files.push_back({"sources.txt", sourceManifestChunks});
        files.push_back({"build-settings.json", buildSettingsChunks});
        files.push_back({"CMakeLists.txt", buildChunks});
        files.push_back({"README.txt", readmeChunks});

        const auto parent = projectBuildOutputDirectory(project);
        // Returning a non-const local moves its path into expected without an
        // allocation after publication. A copy here could fail after commit.
        auto output = parent / ("cpp-" + bundleIdentity(files));
        if (std::filesystem::exists(std::filesystem::symlink_status(output)))
        {
            const auto matched = matches(output, files);
            if (!matched)
            {
                return std::unexpected(matched.error());
            }
            if (*matched)
            {
                return output;
            }
            return std::unexpected(CppEmissionError{
                Kind::Environment,
                {},
                "existing C++ output differs from its content identity; preserve edits and remove or relocate it"});
        }

        std::filesystem::create_directories(parent);
        StagingDirectory staging(parent);
        std::filesystem::path lastDirectory;
        for (const auto& file : files)
        {
            const auto path = staging.path() / file.path;
            auto directory = path.parent_path();
            if (directory != lastDirectory)
            {
                std::filesystem::create_directories(directory);
                lastDirectory = std::move(directory);
            }

            std::ofstream stream(path, std::ios::binary | std::ios::trunc);
            for (const auto chunk : file.chunks)
            {
                stream.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            }
            stream.close();
            if (!stream)
            {
                return std::unexpected(CppEmissionError{Kind::Environment, {}, "could not write C++ source bundle"});
            }
        }

        std::error_code renameError;
        std::filesystem::rename(staging.path(), output, renameError);
        // A closed staging directory can encounter a transient filesystem denial.
        // Keep its bytes and ownership intact; never retry over an observed target.
        // Successful publication performs no extra inspection or waiting. The bound
        // is on attempts, not elapsed time, which also depends on host scheduling.
        constexpr std::uint32_t kPublicationAttempts = 8;
        for (std::uint32_t attempt = 1;
             renameError && attempt < kPublicationAttempts && transientPublicationError(renameError);
             ++attempt)
        {
            if (!publicationTargetAbsent(output))
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
            if (!publicationTargetAbsent(output))
            {
                break;
            }
            std::filesystem::rename(staging.path(), output, renameError);
        }
        if (!renameError)
        {
            staging.published();
            return output;
        }
        // Another publisher can finish the identical immutable directory first.
        const auto matched = matches(output, files);
        if (!matched)
        {
            return std::unexpected(matched.error());
        }
        if (*matched)
        {
            return output;
        }
        return std::unexpected(CppEmissionError{Kind::Environment, {}, "could not publish C++ source bundle"});
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(CppEmissionError{Kind::OutOfMemory, {}, "out of memory creating C++ source bundle"});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(CppEmissionError{Kind::ResourceLimit, {}, "C++ source bundle exceeds a resource limit"});
    }
    catch (const std::filesystem::filesystem_error&)
    {
        return std::unexpected(CppEmissionError{Kind::Environment, {}, "C++ source output path is unavailable"});
    }
    catch (...)
    {
        return std::unexpected(CppEmissionError{Kind::InternalFailure, {}, "internal C++ source bundle failure"});
    }
}
}
