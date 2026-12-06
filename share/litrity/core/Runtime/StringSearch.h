#pragma once

#include <cstddef>
#include <memory_resource>
#include <optional>
#include <string_view>
#include <vector>

namespace litrity::runtime
{
// Exact byte search; no Unicode tables, normalization, locale or hidden index.
// Small patterns use a bounded comparison fast path with no allocation.
// Larger patterns use one KMP prefix table: O(m) setup/storage, O(n) search.
// The caller retains both the pattern and the explicit resource.
class BytePattern
{
public:
    explicit BytePattern(std::string_view pattern,
                         std::pmr::memory_resource* resource = std::pmr::get_default_resource())
        : pattern_(pattern)
    {
        if (pattern.size() <= kInlineSearchLimit)
        {
            return;
        }
        auto& prefix =
            prefix_.emplace(pattern.size(), resource != nullptr ? resource : std::pmr::null_memory_resource());
        std::size_t matched = 0;
        for (std::size_t index = 1; index < pattern.size(); ++index)
        {
            while (matched != 0 && pattern[index] != pattern[matched])
            {
                matched = prefix[matched - 1];
            }
            if (pattern[index] == pattern[matched])
            {
                ++matched;
            }
            prefix[index] = matched;
        }
    }

    template <bool FilterLeadingRun = false>
    [[nodiscard]] static std::size_t
    findOnce(std::string_view text, std::string_view pattern, bool last, std::pmr::memory_resource* resource)
    {
        if (pattern.size() > text.size())
        {
            return std::string_view::npos;
        }
        if (pattern.size() <= kInlineSearchLimit)
        {
            return last ? text.rfind(pattern) : findShort(text, pattern, 0);
        }
        return findLongOnce<FilterLeadingRun>(text, pattern, last, resource);
    }

    [[nodiscard]] std::size_t find(std::string_view text, std::size_t start = 0) const noexcept
    {
        if (start > text.size() || pattern_.size() > text.size() - start)
        {
            return std::string_view::npos;
        }
        if (!hasPrefixTable())
        {
            return findShort(text, pattern_, start);
        }
        return scanLongMatches(text,
                               start,
                               [](std::size_t)
                               {
                                   return false;
                               });
    }

    [[nodiscard]] std::size_t findLast(std::string_view text) const noexcept
    {
        if (pattern_.size() > text.size())
        {
            return std::string_view::npos;
        }
        if (pattern_.empty())
        {
            return text.size();
        }
        // Bounded pattern length makes the standard short search O(n).
        if (!hasPrefixTable())
        {
            return text.rfind(pattern_);
        }
        return scanLongMatches(text,
                               0,
                               [](std::size_t)
                               {
                                   return true;
                               });
    }

    // Visit overlapping matches in increasing byte order. Returning false stops
    // the scan. Keep KMP suffix state across matches: repeatedly calling find
    // from match+1 would be quadratic for long self-overlapping patterns.
    template <class Visitor> void forEachMatch(std::string_view text, Visitor&& visitor) const
    {
        if (pattern_.size() > text.size())
        {
            return;
        }
        if (pattern_.empty())
        {
            for (std::size_t offset = 0;; ++offset)
            {
                if (!visitor(offset) || offset == text.size())
                {
                    return;
                }
            }
        }
        if (!hasPrefixTable())
        {
            std::size_t offset = 0;
            while ((offset = find(text, offset)) != std::string_view::npos)
            {
                if (!visitor(offset))
                {
                    return;
                }
                ++offset; // A nonempty match cannot begin at size().
            }
            return;
        }
        scanLongMatches(text, 0, visitor);
    }

private:
    template <bool FilterLeadingRun>
    [[nodiscard]] static std::size_t
    firstPossibleInterior(std::string_view text, std::string_view pattern, std::size_t start) noexcept
    {
        // Only spend O(m) selecting a byte if more than m possible starts remain.
        const auto possibleStarts = text.size() - pattern.size() - start + 1;
        if (possibleStarts <= pattern.size() || pattern.front() != pattern.back())
        {
            return start;
        }
        const auto interior = pattern.find_first_not_of(pattern.front());
        if (interior == std::string_view::npos)
        {
            return start;
        }
        if constexpr (!FilterLeadingRun)
        {
            // Offset queries keep their single required-byte search before falling back to the prefix table.
            const auto offset = text.substr(start + interior, possibleStarts).find(pattern[interior]);
            return offset == std::string_view::npos ? offset : start;
        }
        if (interior == 1)
        {
            // Adjacent anchors form a fixed-width pattern; a single two-byte search remains linear.
            const auto offset = text.substr(start, possibleStarts + 1).find(pattern.substr(0, 2));
            return offset == std::string_view::npos ? offset : start + offset;
        }
        // The first differing byte cannot occur in the leading run. Its rightmost occurrence excludes
        // every start through that occurrence. The next window can only contain a hit beyond this window,
        // so any two successful skips advance by at least one full window.
        const char anchor = pattern[interior];
        const auto lastStart = text.size() - pattern.size();
        while (start <= lastStart)
        {
            const auto blocked = text.substr(start, interior).rfind(anchor);
            if (blocked == std::string_view::npos)
            {
                const auto offset = text.substr(start + interior, lastStart - start + 1).find(anchor);
                return offset == std::string_view::npos ? offset : start + offset;
            }
            start += blocked + 1;
        }
        return std::string_view::npos;
    }

    template <bool FilterLeadingRun>
    [[nodiscard]] static std::size_t
    findLongOnce(std::string_view text, std::string_view pattern, bool last, std::pmr::memory_resource* resource)
    {
        if (last)
        {
            if (text.ends_with(pattern))
            {
                return text.size() - pattern.size();
            }
            if (text.size() == pattern.size())
            {
                return std::string_view::npos;
            }
            text.remove_suffix(1);
        }
        // Both views use the candidate start as their index. Forward byte search
        // can skip impossible starts efficiently in either search direction.
        const auto lastStart = text.size() - pattern.size();
        const auto starts = text.substr(0, lastStart + 1);
        const auto ends = text.substr(pattern.size() - 1);
        auto candidate = starts.find(pattern.front());
        if (candidate == std::string_view::npos)
        {
            return candidate;
        }
        if (ends[candidate] != pattern.back())
        {
            candidate = ends.find(pattern.back(), candidate);
            if (candidate == std::string_view::npos)
            {
                return candidate;
            }
        }
        if (last && starts.find(pattern.front(), candidate + 1) != std::string_view::npos &&
            ends.find(pattern.back(), candidate + 1) != std::string_view::npos)
        {
            // Several complete candidates remain possible. A single KMP scan
            // accounts for every overlap and keeps the worst case O(n + m).
            candidate = firstPossibleInterior<FilterLeadingRun>(text, pattern, candidate);
            if (candidate == std::string_view::npos)
            {
                return std::string_view::npos;
            }
            const auto offset = BytePattern(pattern, resource).findLast(text.substr(candidate));
            return offset == std::string_view::npos ? offset : candidate + offset;
        }
        if (text.substr(candidate, pattern.size()) == pattern)
        {
            return candidate;
        }
        if (last || candidate == lastStart)
        {
            return std::string_view::npos;
        }
        candidate = firstPossibleInterior<FilterLeadingRun>(text, pattern, candidate + 1);
        if (candidate == std::string_view::npos)
        {
            return std::string_view::npos;
        }
        return BytePattern(pattern, resource).find(text, candidate);
    }

    [[nodiscard]] static std::size_t
    findShort(std::string_view text, std::string_view pattern, std::size_t start) noexcept
    {
        if (pattern.empty())
        {
            return start;
        }
        if (pattern.size() == 1)
        {
            // An equal byte already proves the entire one-byte match.
            return text.find(pattern.front(), start);
        }
        const auto last = text.size() - pattern.size();
        const auto tailOffset = pattern.size() - 1;
        while ((start = text.find(pattern.front(), start)) <= last)
        {
            if (std::char_traits<char>::compare(text.data() + start + 1, pattern.data() + 1, tailOffset) == 0)
            {
                return start;
            }
            // The pattern has at least two bytes, so this lookahead is in bounds.
            ++start;
            if (text[start] == pattern.front())
            {
                // Every match needs the differing byte at this offset, even when matches overlap.
                auto offset = tailOffset;
                while (offset > 1 && text[start - 1 + offset] == pattern[offset])
                {
                    --offset;
                }
                const auto next = text.find(pattern[offset], start + offset);
                if (next == std::string_view::npos)
                {
                    break;
                }
                start = next - offset;
            }
        }
        return std::string_view::npos;
    }

    [[nodiscard]] bool hasPrefixTable() const noexcept
    {
        return prefix_ && !prefix_->empty();
    }

    template <class Visitor>
    std::size_t scanLongMatches(std::string_view text, std::size_t start, Visitor&& visitor) const
    {
        if (text[start] != pattern_.front())
        {
            start = text.find(pattern_.front(), start + 1);
            if (start > text.size() - pattern_.size())
            {
                return std::string_view::npos;
            }
        }
        const auto& prefix = *prefix_;
        std::size_t last = std::string_view::npos;
        std::size_t matched = 1;
        for (std::size_t index = start + 1; index < text.size(); ++index)
        {
            while (matched != 0 && text[index] != pattern_[matched])
            {
                matched = prefix[matched - 1];
            }
            if (text[index] == pattern_[matched])
            {
                ++matched;
            }
            if (matched == pattern_.size())
            {
                last = index - (matched - 1);
                if (!visitor(last))
                {
                    break;
                }
                matched = prefix[matched - 1];
            }
        }
        return last;
    }

    static constexpr std::size_t kInlineSearchLimit = 16;
    std::string_view pattern_;
    std::optional<std::pmr::vector<std::size_t>> prefix_;
};

[[nodiscard]] inline bool containsExact(std::string_view text,
                                        std::string_view pattern,
                                        std::pmr::memory_resource* resource = std::pmr::get_default_resource())
{
    return pattern.size() <= text.size() &&
           BytePattern::findOnce<true>(text, pattern, false, resource) != std::string_view::npos;
}
}
