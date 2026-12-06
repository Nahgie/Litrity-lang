#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace litrity::cpp_detail
{
// Immutable compiler data. Chunk views avoid reconstructing large runtime files.
struct SourceAsset
{
    // Package-relative name, including the fixed runtime/ prefix.
    std::string_view path;
    std::span<const std::string_view> chunks;
    std::span<const std::size_t> dependencies;
    std::string_view contentIdentity;
    std::uint64_t bytes;
};

[[nodiscard]] std::span<const SourceAsset> sourceAssets() noexcept;
}
