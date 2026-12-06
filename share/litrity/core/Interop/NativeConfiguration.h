#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace litrity::interop
{

struct NativeHeaderDefinition
{
    std::string name;
    std::string value;
};

enum class NativeThreading : std::uint8_t
{
    Caller,
    Concurrent,
};

struct NativeHeaderConfiguration
{
    std::string id;
    std::string include;
    std::string path;
    // Internal binding identity, derived from the header id and qualified by
    // the declaring project during lowering. Not a manifest setting.
    std::string provider;
    // Assigned by automatic build preparation, never read from a manifest key.
    std::string preparedMetadataPath;
    std::vector<std::string> includeDirectories;
    std::vector<std::string> systemIncludeDirectories;
    std::vector<NativeHeaderDefinition> definitions;
    // Internal policy ceiling. Imported functions may run on any task thread;
    // correctness of external native code is the integrating user's responsibility.
    NativeThreading threading = NativeThreading::Concurrent;
};

struct NativeProjectConfiguration
{
    bool enabled = false;
    std::string targetTriple;
    std::vector<NativeHeaderConfiguration> headers;
    std::vector<std::string> libraries;
    std::vector<std::string> includeDirectories;
    std::vector<std::string> libraryDirectories;
    std::vector<std::string> sources;
    std::vector<std::string> compileOptions;
    std::vector<std::string> linkOptions;
    bool automatic = false;
    bool enabledSpecified = false;
};

[[nodiscard]] inline std::string_view nativeHeaderProvider(const NativeHeaderConfiguration& header) noexcept
{
    return header.provider.empty() ? std::string_view(header.id) : std::string_view(header.provider);
}

} // namespace litrity::interop
