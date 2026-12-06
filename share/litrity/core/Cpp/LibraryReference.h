#pragma once

#include "Cpp/FrameStorage.h"
#include "Cpp/ReferencePublication.h"

#include <algorithm>
#include <array>
#include <functional>
#include <limits>
#include <span>
#include <vector>
#include <type_traits>

namespace litrity::cpp_runtime
{

template <typename T> class Reference;
template <typename T, bool Published> struct ReferencePathView;

// The generated callee selects its existing direct/projected/path representation.
// All three carriers borrow this exact caller object for the synchronous call.
template <typename T> class LibraryReference
{
public:
    explicit LibraryReference(T& value, ReferencePublication* publication = nullptr) noexcept
        : value_(&value)
        , publication_(publication)
    {
    }

    operator T*() const noexcept
    {
        return value_;
    }

    operator Reference<T>() const noexcept
    {
        return Reference<T>::root(*value_);
    }

    template <bool Published> operator ReferencePathView<T, Published>() const noexcept
    {
        return {value_, {}, publication_};
    }

private:
    T* value_;
    ReferencePublication* publication_;
};

struct LibraryBorrow
{
    const std::byte* address;
    std::size_t bytes;
    bool writable;

    template <typename T> [[nodiscard]] static LibraryBorrow from(T& value, bool writable) noexcept
    {
        const auto representation = std::as_bytes(std::span(&value, 1));
        return {representation.data(), representation.size(), writable};
    }
};

[[nodiscard]] inline bool libraryBorrowsValid(std::span<LibraryBorrow> borrows) noexcept
{
    const std::less<const std::byte*> order;
    std::ranges::sort(borrows, order, &LibraryBorrow::address);
    for (std::size_t index = 1; index < borrows.size(); ++index)
    {
        const auto& previous = borrows[index - 1];
        const auto& current = borrows[index];
        if (previous.address == current.address && (previous.writable || current.writable))
        {
            return false;
        }
    }
    for (const auto& borrow : borrows)
    {
        // Search actual byte addresses, not numeric pointer ranges. The total
        // order of unrelated pointers need not make object intervals contiguous.
        // Scalar representations are bounded; this keeps many-argument checks
        // O(bytes * N log N), including an unsigned-byte borrow inside a scalar.
        for (std::size_t offset = 1; offset < borrow.bytes; ++offset)
        {
            const auto address = borrow.address + offset;
            const auto found = std::ranges::lower_bound(borrows, address, order, &LibraryBorrow::address);
            if (found != borrows.end() && found->address == address && (borrow.writable || found->writable))
            {
                return false;
            }
        }
    }
    return true;
}

// Managed public graphs contribute their actual live regions, grouped by source
// argument. Internal overlap within one graph is legal; a writable graph cannot
// overlap another borrow or the result. Small admissions allocate no scratch.
class LibraryBorrowSet
{
public:
    explicit LibraryBorrowSet(MemoryDomain& memory) noexcept
        : regions_(&memory)
        , summaries_(&memory)
    {
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> add(LibraryBorrow region, std::size_t group) noexcept
    {
        if (group == kMixedGroup)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (region.bytes == 0)
        {
            return {};
        }
        if (region.address == nullptr ||
            region.bytes > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()))
        {
            return std::unexpected(DiagnosticCode::ApiInvalidArgument);
        }
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                const Region value{region.address, region.address + region.bytes, group, region.writable};
                if (size_ < inlineRegions_.size())
                {
                    inlineRegions_[size_] = value;
                }
                else
                {
                    if (regions_.empty())
                    {
                        regions_.reserve(inlineRegions_.size() * 2);
                        regions_.insert(regions_.end(), inlineRegions_.begin(), inlineRegions_.end());
                    }
                    regions_.push_back(value);
                }
                ++size_;
                hasWritable_ |= region.writable;
                if (firstGroup_ == kMixedGroup)
                {
                    firstGroup_ = group;
                }
                else
                {
                    multipleGroups_ |= firstGroup_ != group;
                }
                return {};
            });
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> validate() noexcept
    {
        if (size_ < 2 || !hasWritable_ || !multipleGroups_)
        {
            return {};
        }
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                auto regions = regions_.empty() ? std::span(inlineRegions_).first(size_) : std::span(regions_);
                const std::less<const std::byte*> less;
                std::ranges::sort(regions,
                                  [&](const Region& first, const Region& second) noexcept
                                  {
                                      return less(first.begin, second.begin);
                                  });
                // One contiguous tree summarizes maximum ends and homogeneous
                // groups. Queries skip readonly-only/self-group subtrees, so
                // nested regions from a single argument do not form all pairs.
                if (size_ > std::numeric_limits<std::size_t>::max() / 2)
                {
                    return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                }
                const auto count = size_ * 2;
                auto tree = std::span(inlineSummaries_).first(std::min(count, inlineSummaries_.size()));
                if (count > inlineSummaries_.size())
                {
                    summaries_.resize(count);
                    tree = summaries_;
                }
                for (std::size_t index = 0; index < size_; ++index)
                {
                    const auto& region = regions[index];
                    tree[size_ + index] = {region.end, region.group, region.writable};
                }
                for (auto index = size_; index-- > 1;)
                {
                    const auto& left = tree[index * 2];
                    const auto& right = tree[index * 2 + 1];
                    tree[index] = {less(left.maximumEnd, right.maximumEnd) ? right.maximumEnd : left.maximumEnd,
                                   left.group == right.group ? left.group : kMixedGroup,
                                   left.writable || right.writable};
                }
                for (std::size_t index = 0; index < size_; ++index)
                {
                    const auto& region = regions[index];
                    // Iterative segment-tree prefix decomposition visits only
                    // earlier starts. Each candidate range is checked exactly
                    // by pointer equality inside actual object representations.
                    auto first = size_;
                    auto last = size_ + index;
                    while (first < last)
                    {
                        if ((first & 1U) != 0)
                        {
                            if (overlaps(regions, tree, first++, region))
                            {
                                return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                            }
                        }
                        if ((last & 1U) != 0)
                        {
                            if (overlaps(regions, tree, --last, region))
                            {
                                return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                            }
                        }
                        first /= 2;
                        last /= 2;
                    }
                }
                return {};
            });
    }

private:
    static constexpr auto kMixedGroup = std::numeric_limits<std::size_t>::max();

    struct Region
    {
        const std::byte* begin;
        const std::byte* end;
        std::size_t group;
        bool writable;
    };

    struct Summary
    {
        const std::byte* maximumEnd;
        std::size_t group;
        bool writable;
    };

    [[nodiscard]] static bool exactlyOverlaps(const Region& first, const Region& second) noexcept
    {
        if (first.begin == second.begin)
        {
            return true;
        }
        // Ordering unrelated pointers provides only a coarse filter. Confirm
        // actual aliasing without assuming that every address between ordered
        // endpoints belongs to either region, or converting pointers to numbers.
        for (auto pointer = first.begin + 1; pointer != first.end; ++pointer)
        {
            if (pointer == second.begin)
            {
                return true;
            }
        }
        for (auto pointer = second.begin + 1; pointer != second.end; ++pointer)
        {
            if (pointer == first.begin)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool overlaps(std::span<const Region> regions,
                                std::span<const Summary> tree,
                                std::size_t root,
                                const Region& current) const noexcept
    {
        const std::less<const std::byte*> less;
        std::array<std::size_t, std::numeric_limits<std::size_t>::digits> stack;
        std::size_t count = 0;
        stack[count++] = root;
        while (count != 0)
        {
            const auto index = stack[--count];
            const auto& node = tree[index];
            if (node.group == current.group || (!node.writable && !current.writable) ||
                !less(current.begin, node.maximumEnd))
            {
                continue;
            }
            if (index >= size_)
            {
                const auto& previous = regions[index - size_];
                if (less(previous.begin, current.end) && exactlyOverlaps(previous, current))
                {
                    return true;
                }
            }
            else
            {
                // The complete binary tree has fewer than size_t::digits
                // levels. Depth-first traversal retains at most one sibling
                // per level, independently of the number of input regions.
                stack[count++] = index * 2;
                stack[count++] = index * 2 + 1;
            }
        }
        return false;
    }

    std::array<Region, 8> inlineRegions_;
    std::array<Summary, 16> inlineSummaries_;
    std::pmr::vector<Region> regions_;
    std::pmr::vector<Summary> summaries_;
    std::size_t size_ = 0;
    std::size_t firstGroup_ = kMixedGroup;
    bool hasWritable_ = false;
    bool multipleGroups_ = false;
};

}
