#pragma once

#include <cstdint>
#include <expected>
#include <memory_resource>
#include <string>
#include <string_view>

namespace litrity::unicode::casing
{

// Internal runtime names; approved source names are owned by STDLIB_CORE.
enum class DefaultCaseMapping : std::uint8_t
{
    Lower,
    Upper,
};

enum class CasingError : std::uint8_t
{
    InvalidUtf8,
    InvalidMapping,
    InputTooLarge,
    OutOfMemory,
};

[[nodiscard]] std::string_view casingErrorMessage(CasingError error) noexcept;

// Applies Unicode 17.0.0 default full case conversion. Locale-tailored case
// conversion, normalization, case folding, and grapheme segmentation are not
// performed. Time is O(input bytes + output bytes), with constant scratch
// space beyond the output. ASCII uses a direct byte fast path.
[[nodiscard]] std::expected<std::string, CasingError> mapDefaultCaseUtf8(std::string_view text,
                                                                         DefaultCaseMapping mapping) noexcept;

// The supplied resource owns the output. Normal allocation and size failures
// are returned. Allocator invariant failures reach the internal runtime boundary.
// The resource must outlive the returned string.
[[nodiscard]] std::expected<std::pmr::string, CasingError>
mapDefaultCaseUtf8Owned(std::string_view text, DefaultCaseMapping mapping, std::pmr::memory_resource* resource);

} // namespace litrity::unicode::casing
