#include "Runtime/OperationFailure.h"
#include "Runtime/UnicodeNormalization.h"

#include "Runtime/UnicodeCore.h"
#include "Runtime/UnicodeNormalization.generated.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace litrity::unicode::normalization
{
namespace
{

constexpr std::uint32_t kHangulSyllableBase = 0xAC00U;
constexpr std::uint32_t kHangulLeadingBase = 0x1100U;
constexpr std::uint32_t kHangulVowelBase = 0x1161U;
constexpr std::uint32_t kHangulTrailingBase = 0x11A7U;
constexpr std::uint32_t kHangulLeadingCount = 19U;
constexpr std::uint32_t kHangulVowelCount = 21U;
constexpr std::uint32_t kHangulTrailingCount = 28U;
constexpr std::uint32_t kHangulPrimaryCount = kHangulVowelCount * kHangulTrailingCount;
constexpr std::uint32_t kHangulSyllableCount = kHangulLeadingCount * kHangulPrimaryCount;

using DecomposedScalar = CanonicalScalar;

constexpr std::uint8_t canonicalClass(std::uint32_t scalar) noexcept
{
    std::size_t first = 0;
    std::size_t last = generated::kCanonicalClassRanges.size();
    while (first < last)
    {
        const std::size_t middle = first + (last - first) / 2;
        const generated::CanonicalClassRange& range = generated::kCanonicalClassRanges[middle];
        if (scalar < range.first)
        {
            last = middle;
        }
        else if (scalar > range.last)
        {
            first = middle + 1;
        }
        else
        {
            return range.canonicalClass;
        }
    }
    return 0;
}

constexpr const generated::DecompositionEntry* decomposition(std::uint32_t scalar) noexcept
{
    std::size_t first = 0;
    std::size_t last = generated::kCanonicalDecompositions.size();
    while (first < last)
    {
        const std::size_t middle = first + (last - first) / 2;
        const generated::DecompositionEntry& entry = generated::kCanonicalDecompositions[middle];
        if (scalar < entry.scalar)
        {
            last = middle;
        }
        else if (scalar > entry.scalar)
        {
            first = middle + 1;
        }
        else
        {
            return &entry;
        }
    }
    return nullptr;
}

constexpr bool boundedCanonicalMapping(const generated::DecompositionEntry& entry, std::size_t remaining) noexcept
{
    const std::size_t begin = entry.offset;
    const std::size_t length = entry.length;
    const auto count = generated::kCanonicalDecompositionScalars.size();
    if (remaining == 0 || length == 0 || begin > count || length > count - begin)
    {
        return false;
    }

    for (std::size_t index = begin; index != begin + length; ++index)
    {
        const auto scalar = generated::kCanonicalDecompositionScalars[index];
        if (!unicode::isScalar(scalar))
        {
            return false;
        }
        const auto* nested = decomposition(scalar);
        if (nested != nullptr && !boundedCanonicalMapping(*nested, remaining - 1))
        {
            return false;
        }
    }
    return true;
}

consteval bool boundedCanonicalMappings()
{
    // Reject invalid indices, cycles and excessive depth in the checked-in table.
    constexpr std::size_t kMaximumDepth = 8;
    for (const auto& entry : generated::kCanonicalDecompositions)
    {
        if (!boundedCanonicalMapping(entry, kMaximumDepth))
        {
            return false;
        }
    }
    return true;
}

consteval bool isCanonicalLeafRange(std::uint32_t first, std::uint32_t count)
{
    for (std::uint32_t offset = 0; offset < count; ++offset)
    {
        if (canonicalClass(first + offset) != 0 || decomposition(first + offset) != nullptr)
        {
            return false;
        }
    }
    return true;
}

static_assert(boundedCanonicalMappings());
// The ASCII collation path borrows original bytes as the NFD sequence.
static_assert(isCanonicalLeafRange(0, 0x80));
static_assert(isCanonicalLeafRange(kHangulLeadingBase, kHangulLeadingCount));
static_assert(isCanonicalLeafRange(kHangulVowelBase, kHangulVowelCount));
static_assert(isCanonicalLeafRange(kHangulTrailingBase + 1, kHangulTrailingCount - 1));

void appendHangulDecomposition(std::pmr::vector<DecomposedScalar>& output, std::uint32_t scalar)
{
    const std::uint32_t syllableIndex = scalar - kHangulSyllableBase;
    const std::uint32_t leading = kHangulLeadingBase + syllableIndex / kHangulPrimaryCount;
    const std::uint32_t vowel = kHangulVowelBase + (syllableIndex % kHangulPrimaryCount) / kHangulTrailingCount;
    const std::uint32_t trailingIndex = syllableIndex % kHangulTrailingCount;

    output.push_back(DecomposedScalar{leading, 0});
    output.push_back(DecomposedScalar{vowel, 0});
    if (trailingIndex != 0)
    {
        output.push_back(DecomposedScalar{kHangulTrailingBase + trailingIndex, 0});
    }
}

void appendCanonicalDecomposition(std::pmr::vector<DecomposedScalar>& output, std::uint32_t scalar)
{
    if (scalar >= kHangulSyllableBase && scalar < kHangulSyllableBase + kHangulSyllableCount)
    {
        appendHangulDecomposition(output, scalar);
        return;
    }

    if (const auto* entry = decomposition(scalar))
    {
        const std::size_t begin = entry->offset;
        const std::size_t end = begin + entry->length;
        for (std::size_t index = begin; index < end; ++index)
        {
            appendCanonicalDecomposition(output, generated::kCanonicalDecompositionScalars[index]);
        }
        return;
    }

    output.push_back(DecomposedScalar{scalar, canonicalClass(scalar)});
}

struct NoNormalizationWork
{
    void operator()() const noexcept
    {
    }
};

template <class Checkpoint = NoNormalizationWork>
void reorderCanonical(std::pmr::vector<DecomposedScalar>& scalars, Checkpoint checkpoint = {})
{
    std::pmr::vector<DecomposedScalar> scratch(scalars.get_allocator().resource());
    const auto reorder = [&](std::size_t begin, std::size_t end)
    {
        const auto size = end - begin;
        if (size < 2)
        {
            return;
        }
        if (size <= 16)
        {
            // Bounded insertion sort is allocation-free and stable.
            for (auto index = begin + 1; index < end; ++index)
            {
                const auto value = scalars[index];
                auto position = index;
                while (position > begin && scalars[position - 1].canonicalClass > value.canonicalClass)
                {
                    scalars[position] = scalars[position - 1];
                    --position;
                }
                scalars[position] = value;
            }
            return;
        }
        bool ordered = true;
        for (auto index = begin + 1; index < end; ++index)
        {
            if ((index & 16383U) == 0)
            {
                checkpoint();
            }
            if (scalars[index - 1].canonicalClass > scalars[index].canonicalClass)
            {
                ordered = false;
                break;
            }
        }
        if (ordered)
        {
            return;
        }
        // Canonical class is an 8-bit generated property. Stable counting
        // avoids std::stable_sort's hidden global allocation and quadratic
        // fallback under memory pressure. Reuse scratch across mark runs.
        std::array<std::size_t, 256> positions{};
        for (auto index = begin; index < end; ++index)
        {
            if ((index & 16383U) == 0)
            {
                checkpoint();
            }
            ++positions[scalars[index].canonicalClass];
        }
        std::size_t total = 0;
        for (auto& position : positions)
        {
            const auto count = position;
            position = total;
            total += count;
        }
        scratch.resize(size);
        for (auto index = begin; index < end; ++index)
        {
            if ((index & 16383U) == 0)
            {
                checkpoint();
            }
            scratch[positions[scalars[index].canonicalClass]++] = scalars[index];
        }
        if constexpr (std::is_same_v<Checkpoint, NoNormalizationWork>)
        {
            std::copy(scratch.begin(), scratch.end(), scalars.begin() + static_cast<std::ptrdiff_t>(begin));
        }
        else
        {
            for (std::size_t offset = 0; offset < size;)
            {
                checkpoint();
                const auto count = std::min<std::size_t>(16384, size - offset);
                std::copy_n(scratch.begin() + static_cast<std::ptrdiff_t>(offset),
                            count,
                            scalars.begin() + static_cast<std::ptrdiff_t>(begin + offset));
                offset += count;
            }
        }
    };
    std::size_t marksBegin = 0;
    for (std::size_t index = 0; index < scalars.size(); ++index)
    {
        if ((index & 16383U) == 0)
        {
            checkpoint();
        }
        if (scalars[index].canonicalClass != 0)
        {
            continue;
        }
        reorder(marksBegin, index);
        marksBegin = index + 1;
    }
    reorder(marksBegin, scalars.size());
}

std::uint32_t composeHangul(std::uint32_t first, std::uint32_t second) noexcept
{
    if (first >= kHangulLeadingBase && first < kHangulLeadingBase + kHangulLeadingCount && second >= kHangulVowelBase &&
        second < kHangulVowelBase + kHangulVowelCount)
    {
        const std::uint32_t leadingIndex = first - kHangulLeadingBase;
        const std::uint32_t vowelIndex = second - kHangulVowelBase;
        return kHangulSyllableBase + (leadingIndex * kHangulVowelCount + vowelIndex) * kHangulTrailingCount;
    }

    if (first >= kHangulSyllableBase && first < kHangulSyllableBase + kHangulSyllableCount &&
        (first - kHangulSyllableBase) % kHangulTrailingCount == 0 && second > kHangulTrailingBase &&
        second < kHangulTrailingBase + kHangulTrailingCount)
    {
        return first + (second - kHangulTrailingBase);
    }
    return 0;
}

std::uint32_t composePair(std::uint32_t firstScalar, std::uint32_t secondScalar) noexcept
{
    const std::uint32_t hangul = composeHangul(firstScalar, secondScalar);
    if (hangul != 0)
    {
        return hangul;
    }

    std::size_t first = 0;
    std::size_t last = generated::kCanonicalCompositions.size();
    while (first < last)
    {
        const std::size_t middle = first + (last - first) / 2;
        const generated::CompositionEntry& entry = generated::kCanonicalCompositions[middle];
        if (firstScalar < entry.first || (firstScalar == entry.first && secondScalar < entry.second))
        {
            last = middle;
        }
        else if (firstScalar > entry.first || (firstScalar == entry.first && secondScalar > entry.second))
        {
            first = middle + 1;
        }
        else
        {
            return entry.composite;
        }
    }
    return 0;
}

void composeCanonical(std::pmr::vector<DecomposedScalar>& scalars)
{
    if (scalars.empty())
    {
        return;
    }

    std::size_t write = 0;
    std::size_t starter = 0;
    bool haveStarter = false;
    std::uint8_t lastClass = 0;
    for (const DecomposedScalar current : scalars)
    {
        const std::uint32_t composite = haveStarter && (lastClass == 0 || lastClass < current.canonicalClass)
                                            ? composePair(scalars[starter].scalar, current.scalar)
                                            : 0;
        if (composite != 0)
        {
            scalars[starter].scalar = composite;
            continue;
        }

        scalars[write] = current;
        if (current.canonicalClass == 0)
        {
            starter = write;
            haveStarter = true;
        }
        lastClass = current.canonicalClass;
        ++write;
    }
    scalars.resize(write);
}

template <class Allocator>
std::expected<std::basic_string<char, std::char_traits<char>, Allocator>, NormalizationError> normalizeImpl(
    std::string_view text, CanonicalNormalizationForm form, Allocator allocator, std::pmr::memory_resource* resource)
{
    using String = std::basic_string<char, std::char_traits<char>, Allocator>;
    if (form != CanonicalNormalizationForm::Nfc && form != CanonicalNormalizationForm::Nfd)
    {
        return std::unexpected(NormalizationError::InvalidForm);
    }
    bool allAscii = true;
    for (const std::uint8_t byte : text)
    {
        if (byte > 0x7FU)
        {
            allAscii = false;
            break;
        }
    }
    if (allAscii)
    {
        return String(text, allocator);
    }

    std::pmr::vector<DecomposedScalar> scalars(resource);
    scalars.reserve(text.size());

    std::size_t offset = 0;
    while (offset < text.size())
    {
        const auto decoded = unicode::decodeUtf8(text, offset);
        if (!decoded)
        {
            return std::unexpected(NormalizationError::InvalidUtf8);
        }
        appendCanonicalDecomposition(scalars, decoded->scalar);
        offset += decoded->width;
    }

    reorderCanonical(scalars);
    if (form == CanonicalNormalizationForm::Nfc)
    {
        composeCanonical(scalars);
    }

    String output(allocator);
    output.reserve(text.size());
    for (const DecomposedScalar scalar : scalars)
    {
        if (!unicode::appendUtf8Scalar(output, scalar.scalar))
        {
            return std::unexpected(NormalizationError::InvalidUtf8);
        }
    }
    return output;
}

} // namespace

std::expected<std::pmr::vector<CanonicalScalar>, NormalizationError>
decomposeCanonicalUtf8Owned(std::string_view text, std::pmr::memory_resource* resource, CanonicalWork work)
{
    if (resource == nullptr)
    {
        resource = std::pmr::null_memory_resource();
    }
    try
    {
        std::pmr::vector<CanonicalScalar> scalars(resource);
        if (text.empty())
        {
            return scalars;
        }
        scalars.reserve(text.size());
        std::size_t offset = 0;
        std::size_t untilPoll = 0;
        while (offset < text.size())
        {
            if (untilPoll == 0)
            {
                work();
                untilPoll = 4096;
            }
            const auto decoded = unicode::decodeUtf8(text, offset);
            if (!decoded)
            {
                return std::unexpected(NormalizationError::InvalidUtf8);
            }
            appendCanonicalDecomposition(scalars, decoded->scalar);
            offset += decoded->width;
            --untilPoll;
        }
        reorderCanonical(scalars, work);
        return scalars;
    }
    catch (const runtime::OperationFailure& cause)
    {
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(NormalizationError::OutOfMemory);
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(NormalizationError::InputTooLarge);
        default:
            throw;
        }
    }
    catch (const std::length_error&)
    {
        return std::unexpected(NormalizationError::InputTooLarge);
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(NormalizationError::OutOfMemory);
    }
}

std::string_view normalizationErrorMessage(NormalizationError error) noexcept
{
    switch (error)
    {
    case NormalizationError::InvalidUtf8:
        return "input is not valid UTF-8";
    case NormalizationError::InputTooLarge:
        return "input is too large to normalize";
    case NormalizationError::OutOfMemory:
        return "not enough memory to normalize input";
    case NormalizationError::InvalidForm:
        return "canonical normalization form is invalid";
    }
    return "unknown normalization error";
}

std::expected<std::string, NormalizationError> normalizeCanonicalUtf8(std::string_view text,
                                                                      CanonicalNormalizationForm form) noexcept
{
    try
    {
        return normalizeImpl(text, form, std::allocator<char>{}, std::pmr::new_delete_resource());
    }
    catch (const std::length_error&)
    {
        return std::unexpected(NormalizationError::InputTooLarge);
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(NormalizationError::OutOfMemory);
    }
}

std::expected<std::pmr::string, NormalizationError>
normalizeCanonicalUtf8Owned(std::string_view text, CanonicalNormalizationForm form, std::pmr::memory_resource* resource)
{
    if (resource == nullptr)
    {
        resource = std::pmr::null_memory_resource();
    }
    try
    {
        return normalizeImpl(text, form, std::pmr::polymorphic_allocator<char>(resource), resource);
    }
    catch (const runtime::OperationFailure& cause)
    {
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(NormalizationError::OutOfMemory);
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(NormalizationError::InputTooLarge);
        default:
            throw;
        }
    }
    catch (const std::length_error&)
    {
        return std::unexpected(NormalizationError::InputTooLarge);
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(NormalizationError::OutOfMemory);
    }
}

std::expected<bool, NormalizationError>
isCanonicalNormalizedUtf8(std::string_view text, CanonicalNormalizationForm form, std::pmr::memory_resource* resource)
{
    if (form != CanonicalNormalizationForm::Nfc && form != CanonicalNormalizationForm::Nfd)
    {
        return std::unexpected(NormalizationError::InvalidForm);
    }
    const auto contains = [](const auto& ranges, std::uint32_t scalar)
    {
        const auto found = std::lower_bound(ranges.begin(),
                                            ranges.end(),
                                            scalar,
                                            [](const auto& range, std::uint32_t value)
                                            {
                                                return range.last < value;
                                            });
        return found != ranges.end() && found->first <= scalar;
    };
    bool definiteNo = false;
    bool maybe = false;
    std::uint8_t previousClass = 0;
    std::size_t offset = 0;
    while (offset < text.size())
    {
        const auto decoded = unicode::decodeUtf8(text, offset);
        if (!decoded)
        {
            return std::unexpected(NormalizationError::InvalidUtf8);
        }
        offset += decoded->width;
        // Do not allow an early No to hide invalid input later in the string.
        if (definiteNo)
        {
            continue;
        }
        if (decoded->scalar < 0x80U)
        {
            previousClass = 0;
            continue;
        }
        const auto currentClass = canonicalClass(decoded->scalar);
        if (currentClass != 0 && previousClass > currentClass)
        {
            definiteNo = true;
        }
        previousClass = currentClass;
        if (form == CanonicalNormalizationForm::Nfd)
        {
            definiteNo = definiteNo || contains(generated::kNfdQuickCheckNo, decoded->scalar);
        }
        else
        {
            definiteNo = definiteNo || contains(generated::kNfcQuickCheckNo, decoded->scalar);
            maybe = maybe || contains(generated::kNfcQuickCheckMaybe, decoded->scalar);
        }
    }
    if (definiteNo)
    {
        return false;
    }
    if (!maybe)
    {
        return true;
    }
    // Composition can depend on a preceding starter (including Hangul).
    // Quick_Check=Maybe is not a negative answer: normalize and compare using
    // the same linear canonical engine and the caller-owned scratch resource.
    const auto normalized = normalizeCanonicalUtf8Owned(text, form, resource);
    if (!normalized)
    {
        return std::unexpected(normalized.error());
    }
    return std::string_view(*normalized) == text;
}

} // namespace litrity::unicode::normalization
