#pragma once

#include "Cpp/MemoryDomain.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <expected>
#include <functional>
#include <optional>
#include <type_traits>
#include <unordered_set>
#include <vector>

namespace litrity::cpp_runtime
{

// Borrowed traversal state only. A generated step advances next before returning
// a child; neither this frame nor the workspace owns any language value.
struct HostObjectGraphNode
{
    const void* value;
    std::size_t type;
    std::size_t next;
};

// One immutable helper view can reach the same COW subtree through many paths.
// A repeated shared container needs one validation, not a walk per logical alias.
// Type identity remains part of the key; release planning never uses this memo.
class HostObjectValidationMemo
{
public:
    explicit HostObjectValidationMemo(std::pmr::memory_resource* memory) noexcept
        : memory_(memory)
    {
    }

    HostObjectValidationMemo(const HostObjectValidationMemo&) = delete;
    HostObjectValidationMemo& operator=(const HostObjectValidationMemo&) = delete;

    [[nodiscard]] std::expected<bool, DiagnosticCode>
    visit(std::size_t type, const void* identity, std::size_t references) noexcept
    {
        if (!identity || references == 0)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (references == 1)
        {
            return true;
        }
        const Key key{type, identity};
        for (std::size_t index = 0; index < count_; ++index)
        {
            if (inline_[index] == key)
            {
                return false;
            }
        }
        if (count_ < inline_.size())
        {
            inline_[count_++] = key;
            return true;
        }
        return containAllocation(
            [&]() -> std::expected<bool, DiagnosticCode>
            {
                if (!overflow_)
                {
                    overflow_.emplace(memory_);
                }
                return overflow_->insert(key).second;
            });
    }

private:
    struct Key
    {
        std::size_t type;
        const void* identity;

        bool operator==(const Key&) const noexcept = default;
    };

    struct Hash
    {
        [[nodiscard]] std::size_t operator()(const Key& value) const noexcept
        {
            const auto pointer = std::hash<const void*>{}(value.identity);
            return pointer ^ (std::hash<std::size_t>{}(value.type) + (pointer << 6) + (pointer >> 2));
        }
    };

    std::array<Key, 8> inline_;
    std::size_t count_ = 0;
    std::pmr::memory_resource* memory_;
    std::optional<std::pmr::unordered_set<Key, Hash>> overflow_;
};

class HostObjectGraphNoOverflow
{
public:
    explicit HostObjectGraphNoOverflow(std::pmr::memory_resource*) noexcept
    {
    }
};

template <std::size_t MaximumDepth> struct HostObjectGraphInlineState
{
    explicit HostObjectGraphInlineState(MemoryDomain& memory) noexcept
        : memory_(memory)
    {
    }

    MemoryDomain& memory_;
    std::array<HostObjectGraphNode, std::min(MaximumDepth, std::size_t{8})> inline_;
};

// Keep the PMR vector after its domain and inline frames. The empty alternative
// is an ordinary first base, requiring no optional attribute support in the ABI.
template <std::size_t MaximumDepth, bool = (MaximumDepth > 8)>
class HostObjectGraphWorkspaceState : public HostObjectGraphInlineState<MaximumDepth>
{
protected:
    explicit HostObjectGraphWorkspaceState(MemoryDomain& memory) noexcept
        : HostObjectGraphInlineState<MaximumDepth>(memory)
        , overflow_(&memory)
    {
    }

    std::pmr::vector<HostObjectGraphNode> overflow_;
};

template <std::size_t MaximumDepth>
class HostObjectGraphWorkspaceState<MaximumDepth, false> : private HostObjectGraphNoOverflow,
                                                           public HostObjectGraphInlineState<MaximumDepth>
{
protected:
    explicit HostObjectGraphWorkspaceState(MemoryDomain& memory) noexcept
        : HostObjectGraphNoOverflow(&memory)
        , HostObjectGraphInlineState<MaximumDepth>(memory)
    {
    }
};

// One serialized instance reuses this scratch space across checked helpers.
// The context supplies its memory domain; opaque authority stays in its policy.
// Small type graphs use only inline state. Deep graphs grow by actual live depth,
// not the potentially much larger static type bound, and never recurse natively.
template <std::size_t MaximumDepth> class HostObjectGraphWorkspace : private HostObjectGraphWorkspaceState<MaximumDepth>
{
    using State = HostObjectGraphWorkspaceState<MaximumDepth>;
    using State::inline_;
    using State::memory_;

public:
    static_assert(MaximumDepth != 0);

    explicit HostObjectGraphWorkspace(MemoryDomain& memory) noexcept
        : State(memory)
    {
    }

    HostObjectGraphWorkspace(const HostObjectGraphWorkspace&) = delete;
    HostObjectGraphWorkspace& operator=(const HostObjectGraphWorkspace&) = delete;

    template <typename Graph, typename Domain>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    validate(Domain& domain, HostObjectGraphNode root, Graph graph = {}) noexcept
    {
        static_assert(Graph::kMaximumDepth == MaximumDepth);
        static_assert(noexcept(graph.next(root, domain)));
        constexpr bool kMemoized = requires(HostObjectValidationMemo& memo) { graph.next(root, domain, memo); };
        using Memo = std::conditional_t<kMemoized, HostObjectValidationMemo, HostObjectGraphNoOverflow>;
        Memo memo(&memory_);
        if (&domain.memory != &memory_ || !memory_.valid())
        {
            return fail(DiagnosticCode::InternalFailure);
        }
        if (!root.value)
        {
            return fail(DiagnosticCode::InvalidReferenceAccess);
        }
        bool spilled = false;
        if constexpr (MaximumDepth > kInlineCapacity)
        {
            spilled = this->overflow_.capacity() != 0;
            if (spilled)
            {
                // The retained allocation already has room for the root.
                this->overflow_.push_back(root);
            }
        }
        if (!spilled)
        {
            inline_[0] = root;
        }
        std::size_t depth = 1;
        while (depth != 0)
        {
            auto& frame = [&]() noexcept -> HostObjectGraphNode&
            {
                if constexpr (MaximumDepth > kInlineCapacity)
                {
                    if (spilled)
                    {
                        return this->overflow_.back();
                    }
                }
                return inline_[depth - 1];
            }();
            const auto next = [&]() noexcept
            {
                if constexpr (kMemoized)
                {
                    static_assert(noexcept(graph.next(frame, domain, memo)));
                    return graph.next(frame, domain, memo);
                }
                else
                {
                    return graph.next(frame, domain);
                }
            }();
            if (!next)
            {
                return fail(next.error());
            }
            if (!*next)
            {
                if constexpr (MaximumDepth > kInlineCapacity)
                {
                    if (spilled)
                    {
                        this->overflow_.pop_back();
                    }
                }
                --depth;
                continue;
            }
            if (!next->value().value)
            {
                return fail(DiagnosticCode::InvalidReferenceAccess);
            }
            if (depth == MaximumDepth)
            {
                // A verified generated graph cannot exceed its declared bound.
                return fail(DiagnosticCode::InternalFailure);
            }
            if (!spilled && depth < kInlineCapacity)
            {
                inline_[depth] = **next;
            }
            else if constexpr (MaximumDepth > kInlineCapacity)
            {
                const auto stored = containAllocation(
                    [&]() -> std::expected<void, DiagnosticCode>
                    {
                        if (!spilled)
                        {
                            this->overflow_.reserve(
                                kInlineCapacity +
                                std::min<std::size_t>(kInlineCapacity, MaximumDepth - kInlineCapacity));
                            this->overflow_.assign(inline_.begin(),
                                                   inline_.begin() + static_cast<std::ptrdiff_t>(depth));
                            spilled = true;
                        }
                        if (this->overflow_.size() == this->overflow_.capacity())
                        {
                            const auto capacity = depth + std::min<std::size_t>(depth, MaximumDepth - depth);
                            if (capacity > this->overflow_.max_size())
                            {
                                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                            }
                            this->overflow_.reserve(capacity);
                        }
                        this->overflow_.push_back(**next);
                        return {};
                    });
                if (!stored)
                {
                    return fail(stored.error());
                }
            }
            ++depth;
        }
        return {};
    }

    void reset() noexcept
    {
        if constexpr (MaximumDepth > kInlineCapacity)
        {
            std::pmr::vector<HostObjectGraphNode> empty(&memory_);
            this->overflow_.swap(empty);
        }
    }

private:
    static constexpr std::size_t kInlineCapacity = std::min(MaximumDepth, std::size_t{8});

    [[nodiscard]] std::expected<void, DiagnosticCode> fail(DiagnosticCode code) noexcept
    {
        // End every active borrowed frame before the source can leave the helper.
        // Capacity alone survives failure; a subsequent call starts at its root.
        if constexpr (MaximumDepth > kInlineCapacity)
        {
            this->overflow_.clear();
        }
        return std::unexpected(code);
    }
};

}
