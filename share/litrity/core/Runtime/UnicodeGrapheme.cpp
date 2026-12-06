#include "Runtime/UnicodeGrapheme.h"

#include "Runtime/UnicodeCore.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace litrity::unicode::grapheme
{
namespace
{

using generated::GraphemeBreakProperty;
using generated::IndicConjunctBreak;

enum class IndicSequenceState : std::uint8_t
{
    None,
    AfterConsonant,
    AfterLinker,
};

struct ScalarProperties
{
    GraphemeBreakProperty grapheme = GraphemeBreakProperty::Other;
    IndicConjunctBreak indic = IndicConjunctBreak::None;
    bool extendedPictographic = false;
};

struct ScanState
{
    std::size_t regionalIndicatorRun = 0;
    bool extendedPictographicThenExtends = false;
    bool emojiZwjPrefix = false;
    IndicSequenceState indicSequence = IndicSequenceState::None;

    void consume(const ScalarProperties current) noexcept
    {
        const bool previousPictographicSequence = extendedPictographicThenExtends;
        emojiZwjPrefix = current.grapheme == GraphemeBreakProperty::ZWJ && previousPictographicSequence;
        extendedPictographicThenExtends =
            current.extendedPictographic ||
            (current.grapheme == GraphemeBreakProperty::Extend && previousPictographicSequence);

        if (current.grapheme == GraphemeBreakProperty::RegionalIndicator)
        {
            ++regionalIndicatorRun;
        }
        else
        {
            regionalIndicatorRun = 0;
        }

        switch (current.indic)
        {
        case IndicConjunctBreak::Consonant:
            indicSequence = IndicSequenceState::AfterConsonant;
            break;
        case IndicConjunctBreak::Linker:
            indicSequence =
                indicSequence == IndicSequenceState::None ? IndicSequenceState::None : IndicSequenceState::AfterLinker;
            break;
        case IndicConjunctBreak::Extend:
            break;
        case IndicConjunctBreak::None:
            indicSequence = IndicSequenceState::None;
            break;
        }
    }
};

template <typename Range, std::size_t Size>
const Range* findRange(const std::array<Range, Size>& ranges, std::uint32_t scalar) noexcept
{
    std::size_t first = 0;
    std::size_t last = ranges.size();
    while (first < last)
    {
        const std::size_t middle = first + (last - first) / 2;
        const Range& range = ranges[middle];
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
            return &range;
        }
    }
    return nullptr;
}

ScalarProperties properties(std::uint32_t scalar) noexcept
{
    return ScalarProperties{
        graphemeBreakProperty(scalar),
        indicConjunctBreak(scalar),
        isExtendedPictographic(scalar),
    };
}

bool isControl(GraphemeBreakProperty property) noexcept
{
    return property == GraphemeBreakProperty::Control || property == GraphemeBreakProperty::CR ||
           property == GraphemeBreakProperty::LF;
}

bool shouldBreak(const ScalarProperties previous, const ScalarProperties current, const ScanState& state) noexcept
{
    // GB3
    if (previous.grapheme == GraphemeBreakProperty::CR && current.grapheme == GraphemeBreakProperty::LF)
    {
        return false;
    }

    // GB4 and GB5
    if (isControl(previous.grapheme) || isControl(current.grapheme))
    {
        return true;
    }

    // GB6
    if (previous.grapheme == GraphemeBreakProperty::L &&
        (current.grapheme == GraphemeBreakProperty::L || current.grapheme == GraphemeBreakProperty::V ||
         current.grapheme == GraphemeBreakProperty::LV || current.grapheme == GraphemeBreakProperty::LVT))
    {
        return false;
    }

    // GB7
    if ((previous.grapheme == GraphemeBreakProperty::LV || previous.grapheme == GraphemeBreakProperty::V) &&
        (current.grapheme == GraphemeBreakProperty::V || current.grapheme == GraphemeBreakProperty::T))
    {
        return false;
    }

    // GB8
    if ((previous.grapheme == GraphemeBreakProperty::LVT || previous.grapheme == GraphemeBreakProperty::T) &&
        current.grapheme == GraphemeBreakProperty::T)
    {
        return false;
    }

    // GB9 and GB9a
    if (current.grapheme == GraphemeBreakProperty::Extend || current.grapheme == GraphemeBreakProperty::ZWJ ||
        current.grapheme == GraphemeBreakProperty::SpacingMark)
    {
        return false;
    }

    // GB9b
    if (previous.grapheme == GraphemeBreakProperty::Prepend)
    {
        return false;
    }

    // GB9c
    if (current.indic == IndicConjunctBreak::Consonant && state.indicSequence == IndicSequenceState::AfterLinker)
    {
        return false;
    }

    // GB11
    if (current.extendedPictographic && state.emojiZwjPrefix)
    {
        return false;
    }

    // GB12 and GB13
    if (current.grapheme == GraphemeBreakProperty::RegionalIndicator && (state.regionalIndicatorRun & 1U) != 0U)
    {
        return false;
    }

    // GB999
    return true;
}

} // namespace

GraphemeBreakProperty graphemeBreakProperty(std::uint64_t scalar) noexcept
{
    if (scalar <= 0x7FU)
    {
        if (scalar == 0x0DU)
        {
            return GraphemeBreakProperty::CR;
        }
        if (scalar == 0x0AU)
        {
            return GraphemeBreakProperty::LF;
        }
        if (scalar <= 0x1FU || scalar == 0x7FU)
        {
            return GraphemeBreakProperty::Control;
        }
        return GraphemeBreakProperty::Other;
    }
    if (!unicode::isScalar(scalar))
    {
        return GraphemeBreakProperty::Other;
    }
    const auto* range = findRange(generated::kGraphemeBreakRanges, static_cast<std::uint32_t>(scalar));
    return range ? range->property : GraphemeBreakProperty::Other;
}

IndicConjunctBreak indicConjunctBreak(std::uint64_t scalar) noexcept
{
    if (scalar <= 0x7FU || !unicode::isScalar(scalar))
    {
        return IndicConjunctBreak::None;
    }
    const auto* range = findRange(generated::kIndicConjunctRanges, static_cast<std::uint32_t>(scalar));
    return range ? range->property : IndicConjunctBreak::None;
}

bool isExtendedPictographic(std::uint64_t scalar) noexcept
{
    if (scalar <= 0x7FU || !unicode::isScalar(scalar))
    {
        return false;
    }
    return findRange(generated::kExtendedPictographicRanges, static_cast<std::uint32_t>(scalar)) != nullptr;
}

std::optional<std::size_t> nextExtendedGraphemeBoundary(std::string_view text, std::size_t clusterStart) noexcept
{
    if (clusterStart > text.size())
    {
        return std::nullopt;
    }
    if (clusterStart == text.size())
    {
        return clusterStart;
    }

    const auto first = unicode::decodeUtf8(text, clusterStart);
    if (!first)
    {
        return std::nullopt;
    }

    ScalarProperties previous = properties(first->scalar);
    ScanState state;
    state.consume(previous);
    std::size_t offset = clusterStart + first->width;

    while (offset < text.size())
    {
        const auto decoded = unicode::decodeUtf8(text, offset);
        if (!decoded)
        {
            return std::nullopt;
        }
        const ScalarProperties current = properties(decoded->scalar);
        if (shouldBreak(previous, current, state))
        {
            return offset;
        }

        state.consume(current);
        previous = current;
        offset += decoded->width;
    }
    return offset;
}

} // namespace litrity::unicode::grapheme
