#pragma once

#include "Runtime/StandardLibrary/CollationData.h"
#include "Runtime/StandardLibrary/Text.h"
#include "Runtime/UnicodeCore.h"
#include "Runtime/UnicodeNormalization.h"

#include <ranges>
#include <vector>

namespace litrity::runtime::stdlib
{
enum class CollationStrength : std::uint32_t
{
    Primary,
    Secondary,
    Tertiary,
    Identical,
};

namespace collation_detail
{
class Plan
{
public:
    Plan(std::string_view ascii, std::pmr::memory_resource* memory) noexcept
        : ascii_(ascii)
        , scalars_(memory)
        , weights_(memory)
    {
    }

    Plan(std::pmr::vector<unicode::normalization::CanonicalScalar> scalars, std::pmr::vector<Element> weights) noexcept
        : scalars_(std::move(scalars))
        , weights_(std::move(weights))
    {
    }

    // DUCET proves a single element and no all-ASCII contraction for each byte.
    // The view and its source remain local to the operation.
    template <class Use> decltype(auto) withWeights(Use use) const
    {
        if (!ascii_.empty())
        {
            return use(ascii_ | std::views::transform(
                                    [table = asciiElements()](char byte) -> const Element&
                                    {
                                        return table[static_cast<unsigned char>(byte)];
                                    }));
        }
        return use(weights_);
    }

    [[nodiscard]] std::size_t scalarCount() const noexcept
    {
        return ascii_.empty() ? scalars_.size() : ascii_.size();
    }

    [[nodiscard]] std::uint32_t scalarAt(std::size_t index) const noexcept
    {
        return ascii_.empty() ? scalars_[index].scalar : static_cast<unsigned char>(ascii_[index]);
    }

private:
    std::string_view ascii_;
    std::pmr::vector<unicode::normalization::CanonicalScalar> scalars_;
    std::pmr::vector<Element> weights_;
};

[[nodiscard]] inline std::uint32_t child(std::uint32_t parent,
                                         std::uint32_t scalar,
                                         std::span<const Node> nodeTable = nodes(),
                                         std::span<const Edge> edgeTable = edges()) noexcept
{
    const auto& node = nodeTable[parent];
    const auto values = edgeTable.subspan(node.edgeStart, node.edgeCount);
    const auto found = std::lower_bound(values.begin(),
                                        values.end(),
                                        scalar,
                                        [](const Edge& edge, std::uint32_t value)
                                        {
                                            return edge.scalar < value;
                                        });
    return found != values.end() && found->scalar == scalar ? found->node : 0;
}

inline void appendImplicit(std::pmr::vector<Element>& output,
                           std::uint32_t scalar,
                           std::span<const ImplicitRange> ranges = implicitRanges())
{
    const auto found = std::lower_bound(ranges.begin(),
                                        ranges.end(),
                                        scalar,
                                        [](const ImplicitRange& range, std::uint32_t value)
                                        {
                                            return range.last < value;
                                        });
    std::uint32_t first = 0xFBC0U + (scalar >> 15U);
    std::uint32_t second = (scalar & 0x7FFFU) | 0x8000U;
    if (found != ranges.end() && found->first <= scalar)
    {
        first = found->weight;
        if (found->han)
        {
            first += scalar >> 15U;
        }
        else
        {
            second = (scalar - found->base) | 0x8000U;
        }
    }
    output.push_back({static_cast<std::uint16_t>(first), 0x20, 2});
    output.push_back({static_cast<std::uint16_t>(second), 0, 0});
}

template <class Checkpoint>
[[nodiscard]] std::expected<Plan, ParseError>
plan(std::string_view text, CollationStrength strength, std::pmr::memory_resource* memory, Checkpoint checkpoint)
{
    if (strength > CollationStrength::Identical)
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    checkpoint(static_cast<std::uint64_t>(text.size()));

    // Bound the unmetered ASCII probe and retain the same polling/charging
    // sequence as short NFD text followed by single-element trie matches.
    constexpr std::size_t kShortAsciiLimit = 64;
    if (text.size() <= kShortAsciiLimit && unicode::asciiPrefixLength(text) == text.size())
    {
        if (!text.empty())
        {
            checkpoint(0);
            checkpoint(0);
            for (std::size_t index = 0; index < text.size(); ++index)
            {
                checkpoint(1);
                checkpoint(1);
            }
        }
        return Plan(text, memory);
    }

    unicode::normalization::CanonicalWork work;
    if constexpr (!std::is_same_v<Checkpoint, UnmeteredWork>)
    {
        work = {&checkpoint,
                [](void* state)
                {
                    (*static_cast<Checkpoint*>(state))(0);
                }};
    }
    auto decomposed = unicode::normalization::decomposeCanonicalUtf8Owned(text, memory, work);
    if (!decomposed)
    {
        switch (decomposed.error())
        {
        case unicode::normalization::NormalizationError::OutOfMemory:
            throw std::bad_alloc();
        case unicode::normalization::NormalizationError::InputTooLarge:
            throw std::length_error("collation input exceeds the supported object size");
        default:
            return std::unexpected(ParseError::InvalidText);
        }
    }
    auto& scalars = *decomposed;
    std::pmr::vector<Element> weights(memory);
    weights.reserve(scalars.size());

    const auto nodeTable = nodes();
    const auto edgeTable = edges();
    const auto elementTable = elements();
    std::span<const ImplicitRange> implicitTable;
    // Allocate a successor forest only when a discontiguous match actually
    // removes a scalar. Path compression avoids repeated scans of removed runs.
    std::pmr::vector<std::size_t> successors(memory);
    const auto next = [&](std::size_t index)
    {
        if (successors.empty())
        {
            return index;
        }
        auto root = index;
        while (successors[root] != root)
        {
            root = successors[root];
        }
        while (successors[index] != index)
        {
            const auto previous = index;
            index = successors[index];
            successors[previous] = root;
        }
        return root;
    };
    std::size_t position = 0;
    std::size_t marksEnd = 0;
    while (position < scalars.size())
    {
        checkpoint(1);
        auto node = child(0, scalars[position].scalar, nodeTable, edgeTable);
        auto best = node != 0 && nodeTable[node].weightCount != 0 ? node : 0;
        auto after = next(position + 1);
        auto afterBest = after;
        while (node != 0 && nodeTable[node].edgeCount != 0 && after < scalars.size())
        {
            node = child(node, scalars[after].scalar, nodeTable, edgeTable);
            if (node == 0)
            {
                break;
            }
            after = next(after + 1);
            if (nodeTable[node].weightCount != 0)
            {
                best = node;
                afterBest = after;
            }
        }
        if (best == 0)
        {
            if (implicitTable.empty())
            {
                implicitTable = implicitRanges();
            }
            appendImplicit(weights, scalars[position].scalar, implicitTable);
            position = next(position + 1);
            continue;
        }
        auto candidate = afterBest;
        if (nodeTable[best].edgeCount != 0 && candidate < scalars.size() && scalars[candidate].canonicalClass != 0)
        {
            if (marksEnd <= candidate)
            {
                marksEnd = candidate;
                while (marksEnd < scalars.size() && scalars[marksEnd].canonicalClass != 0)
                {
                    checkpoint(1);
                    ++marksEnd;
                }
            }
            while (candidate < marksEnd && nodeTable[best].edgeCount != 0)
            {
                checkpoint(1);
                const auto extension = child(best, scalars[candidate].scalar, nodeTable, edgeTable);
                if (extension != 0 && nodeTable[extension].weightCount != 0)
                {
                    best = extension;
                    if (successors.empty())
                    {
                        const auto count = text_detail::addSize(scalars.size(), 1);
                        successors.reserve(count);
                        for (std::size_t index = 0; index < count; ++index)
                        {
                            checkpoint(1);
                            successors.emplace_back(index);
                        }
                    }
                    successors[candidate] = next(candidate + 1);
                    candidate = next(candidate);
                }
                else
                {
                    // NFD classes are ordered. Every further mark of this class
                    // is blocked, so jump to the next class in logarithmic time.
                    const auto found = std::upper_bound(scalars.begin() + static_cast<std::ptrdiff_t>(candidate),
                                                        scalars.begin() + static_cast<std::ptrdiff_t>(marksEnd),
                                                        scalars[candidate].canonicalClass,
                                                        [](std::uint8_t value, const auto& scalar)
                                                        {
                                                            return value < scalar.canonicalClass;
                                                        });
                    candidate = next(static_cast<std::size_t>(found - scalars.begin()));
                }
            }
        }
        const auto& matched = nodeTable[best];
        const auto values = elementTable.subspan(matched.weightStart, matched.weightCount);
        checkpoint(static_cast<std::uint64_t>(values.size()));
        weights.insert(weights.end(), values.begin(), values.end());
        position = next(afterBest);
    }
    return Plan(std::move(scalars), std::move(weights));
}

[[nodiscard]] inline std::uint16_t weight(const Element& value, std::uint32_t level) noexcept
{
    return level == 0 ? value.primary : level == 1 ? value.secondary : value.tertiary;
}

[[nodiscard]] inline std::uint32_t levels(CollationStrength strength) noexcept
{
    return std::min(static_cast<std::uint32_t>(strength) + 1U, 3U);
}

template <class First, class Second, class Checkpoint>
[[nodiscard]] std::int32_t
compareWeights(const First& first, const Second& second, std::uint32_t levelCount, Checkpoint& checkpoint)
{
    for (std::uint32_t level = 0; level < levelCount; ++level)
    {
        std::size_t a = 0;
        std::size_t b = 0;
        for (;;)
        {
            std::uint16_t x = 0;
            std::uint16_t y = 0;
            while (a < first.size() && x == 0)
            {
                checkpoint(1);
                x = weight(first[a++], level);
            }
            while (b < second.size() && y == 0)
            {
                checkpoint(1);
                y = weight(second[b++], level);
            }
            if (x != y)
            {
                return x < y ? -1 : 1;
            }
            if (x == 0)
            {
                break;
            }
        }
    }
    return 0;
}
}

template <class Checkpoint>
[[nodiscard]] std::expected<std::int32_t, ParseError> compareCollation(std::string_view left,
                                                                       std::string_view right,
                                                                       CollationStrength strength,
                                                                       std::pmr::memory_resource* memory,
                                                                       Checkpoint checkpoint)
{
    auto first = collation_detail::plan(left, strength, memory, checkpoint);
    if (!first)
    {
        return std::unexpected(first.error());
    }
    auto second = collation_detail::plan(right, strength, memory, checkpoint);
    if (!second)
    {
        return std::unexpected(second.error());
    }
    const auto order = first->withWeights(
        [&](const auto& firstWeights)
        {
            return second->withWeights(
                [&](const auto& secondWeights)
                {
                    return collation_detail::compareWeights(
                        firstWeights, secondWeights, collation_detail::levels(strength), checkpoint);
                });
        });
    if (order != 0 || strength != CollationStrength::Identical)
    {
        return order;
    }

    const auto firstCount = first->scalarCount();
    const auto secondCount = second->scalarCount();
    for (std::size_t index = 0; index < std::min(firstCount, secondCount); ++index)
    {
        checkpoint(1);
        const auto x = first->scalarAt(index);
        const auto y = second->scalarAt(index);
        if (x != y)
        {
            return x < y ? -1 : 1;
        }
    }
    return firstCount == secondCount ? 0 : firstCount < secondCount ? -1 : 1;
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::size_t
collationKeySize(const collation_detail::Plan& prepared, CollationStrength strength, Checkpoint checkpoint = {})
{
    std::size_t size = 2 * (collation_detail::levels(strength) - 1U);
    prepared.withWeights(
        [&](const auto& weights)
        {
            for (const auto& element : weights)
            {
                checkpoint(1);
                for (std::uint32_t level = 0; level < collation_detail::levels(strength); ++level)
                {
                    if (collation_detail::weight(element, level) != 0)
                    {
                        size = text_detail::addSize(size, 2);
                    }
                }
            }
        });
    if (strength == CollationStrength::Identical)
    {
        size = text_detail::addSize(size, text_detail::addSize(2, repeatedTextSize(4, prepared.scalarCount())));
    }
    return size;
}

template <class Emit, class Checkpoint>
void collationKeyTo(const collation_detail::Plan& prepared,
                    CollationStrength strength,
                    Emit emit,
                    Checkpoint checkpoint)
{
    const auto appendWeight = [&](std::uint16_t value)
    {
        emit(static_cast<std::uint8_t>(value >> 8U));
        emit(static_cast<std::uint8_t>(value));
    };
    prepared.withWeights(
        [&](const auto& weights)
        {
            for (std::uint32_t level = 0; level < collation_detail::levels(strength); ++level)
            {
                if (level != 0)
                {
                    appendWeight(0);
                }
                for (const auto& element : weights)
                {
                    checkpoint(1);
                    const auto value = collation_detail::weight(element, level);
                    if (value != 0)
                    {
                        appendWeight(value);
                    }
                }
            }
        });
    if (strength == CollationStrength::Identical)
    {
        appendWeight(0);
        for (std::size_t index = 0; index < prepared.scalarCount(); ++index)
        {
            checkpoint(1);
            const auto scalar = prepared.scalarAt(index);
            appendWeight(static_cast<std::uint16_t>(scalar >> 16U));
            appendWeight(static_cast<std::uint16_t>(scalar));
        }
    }
}

template <class Checkpoint>
[[nodiscard]] std::expected<std::pmr::vector<std::uint8_t>, ParseError> collationKey(std::string_view text,
                                                                                     CollationStrength strength,
                                                                                     std::pmr::memory_resource* memory,
                                                                                     Checkpoint checkpoint)
{
    auto prepared = collation_detail::plan(text, strength, memory, checkpoint);
    if (!prepared)
    {
        return std::unexpected(prepared.error());
    }
    std::pmr::vector<std::uint8_t> result(memory);
    result.reserve(collationKeySize(*prepared, strength, checkpoint));
    collationKeyTo(
        *prepared,
        strength,
        [&](std::uint8_t value)
        {
            result.push_back(value);
        },
        checkpoint);
    return result;
}
}
