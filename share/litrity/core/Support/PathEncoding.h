#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace litrity
{

// Text stored in compiler metadata and passed to tools uses UTF-8, never the
// Windows active code page. Keep native filesystem paths until this boundary.
[[nodiscard]] inline std::string pathToUtf8(const std::filesystem::path& path)
{
    const std::u8string text = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

[[nodiscard]] inline std::filesystem::path pathFromUtf8(std::string_view text)
{
    // Copy code units explicitly instead of aliasing char storage as char8_t.
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

} // namespace litrity
