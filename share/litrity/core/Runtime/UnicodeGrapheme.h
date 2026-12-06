#pragma once

#include "Runtime/UnicodeGrapheme.generated.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace litrity::unicode::grapheme
{

using generated::GraphemeBreakProperty;
using generated::IndicConjunctBreak;

[[nodiscard]] GraphemeBreakProperty graphemeBreakProperty(std::uint64_t scalar) noexcept;

[[nodiscard]] IndicConjunctBreak indicConjunctBreak(std::uint64_t scalar) noexcept;

[[nodiscard]] bool isExtendedPictographic(std::uint64_t scalar) noexcept;

// Returns the byte offset immediately after the extended grapheme cluster
// beginning at clusterStart. The input is not normalized or allocated. A
// malformed UTF-8 sequence, an interior UTF-8 code-unit offset, or an
// out-of-range offset returns nullopt. clusterStart must be 0 or a boundary
// returned by an earlier step on this same immutable text. This private cursor
// primitive does not rescan the prefix to validate grapheme-boundary identity.
// text.size() is returned when clusterStart is already at the end of the string.
[[nodiscard]] std::optional<std::size_t> nextExtendedGraphemeBoundary(std::string_view text,
                                                                      std::size_t clusterStart) noexcept;

} // namespace litrity::unicode::grapheme
