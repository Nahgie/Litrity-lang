#pragma once

#include <cstdint>
#include <expected>
#include <memory_resource>
#include <string>
#include <string_view>
#include <vector>

namespace litrity::unicode::normalization
{

// Internal engine contract; approved source names are owned by STDLIB_CORE.
enum class CanonicalNormalizationForm : std::uint8_t
{
    Nfd,
    Nfc,
};

enum class NormalizationError : std::uint8_t
{
    InvalidUtf8,
    InputTooLarge,
    OutOfMemory,
    InvalidForm,
};

struct CanonicalScalar
{
    std::uint32_t scalar = 0;
    std::uint8_t canonicalClass = 0;
};

struct CanonicalWork
{
    void* state = nullptr;
    void (*poll)(void*) = nullptr;

    void operator()() const
    {
        if (poll)
        {
            poll(state);
        }
    }
};

// Shared internal NFD representation for collation. Avoids encoding normalized
// text only to decode it again; storage belongs to the caller's resource.
[[nodiscard]] std::expected<std::pmr::vector<CanonicalScalar>, NormalizationError>
decomposeCanonicalUtf8Owned(std::string_view text, std::pmr::memory_resource* resource, CanonicalWork work = {});

[[nodiscard]] std::string_view normalizationErrorMessage(NormalizationError error) noexcept;

// Normalizes valid UTF-8 using Unicode 17.0.0 canonical normalization only.
// It never performs compatibility normalization, case folding, locale work,
// or grapheme segmentation. ASCII follows a direct copy fast path.
//
// Let d be the number of scalars after recursive canonical decomposition.
// Stable bounded-class ordering takes O(d), with no hidden sort allocator.
// Total time is O(input bytes + d + output bytes); additional space O(d + output
// bytes). ASCII follows the direct output-copy path.
[[nodiscard]] std::expected<std::string, NormalizationError>
normalizeCanonicalUtf8(std::string_view text, CanonicalNormalizationForm form) noexcept;

// Resource owns output, decomposition and ordering scratch. Allocator invariant
// failures propagate to the enclosing internal runtime boundary; normal size
// and allocation failures are returned. Resource outlives returned storage.
[[nodiscard]] std::expected<std::pmr::string, NormalizationError> normalizeCanonicalUtf8Owned(
    std::string_view text, CanonicalNormalizationForm form, std::pmr::memory_resource* resource);

// Exact normalized-state test. Unicode Quick_Check and canonical ordering
// decide Yes/No without allocation; NFC Maybe is fully verified. Invalid UTF-8
// is always rejected, including a malformed suffix after a definitive No.
// O(n) time for pinned Unicode data. Scratch uses only the supplied resource;
// no normalized output is retained and normal inputs do not require a copy.
[[nodiscard]] std::expected<bool, NormalizationError>
isCanonicalNormalizedUtf8(std::string_view text,
                          CanonicalNormalizationForm form,
                          std::pmr::memory_resource* resource = std::pmr::new_delete_resource());

} // namespace litrity::unicode::normalization
