#pragma once

#include "Cpp/HostAggregateGraph.h"
#include "Cpp/HostObjectReference.h"
#include "Runtime/ValueReleasePlan.h"

#include <array>
#include <optional>
#include <span>
#include <unordered_set>
#include <utility>

namespace litrity::cpp_runtime
{

// Construction alone must reject repeated unique owners. Ordinary input walks
// and immutable copies need no identity set. The common small result stays on
// inline storage; broad constructed graphs spill lazily into charged memory.
class HostObjectConstructionTracker
{
public:
    explicit HostObjectConstructionTracker(MemoryDomain& memory) noexcept
        : memory_(memory)
    {
    }

    HostObjectConstructionTracker(const HostObjectConstructionTracker&) = delete;
    HostObjectConstructionTracker& operator=(const HostObjectConstructionTracker&) = delete;

    [[nodiscard]] std::expected<void, DiagnosticCode> unique(const void* identity) noexcept
    {
        if (identity == nullptr)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                if (!overflow_)
                {
                    for (std::size_t index = 0; index < count_; ++index)
                    {
                        if (inline_[index] == identity)
                        {
                            return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                        }
                    }
                    if (count_ < inline_.size())
                    {
                        inline_[count_++] = identity;
                        return {};
                    }
                    overflow_.emplace(&memory_);
                    overflow_->reserve(inline_.size() * 2);
                    overflow_->insert(inline_.begin(), inline_.end());
                }
                if (!overflow_->insert(identity).second)
                {
                    return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                }
                return {};
            });
    }

private:
    std::array<const void*, 8> inline_;
    std::size_t count_ = 0;
    MemoryDomain& memory_;
    std::optional<std::pmr::unordered_set<const void*>> overflow_;
};

// Private typed adapter input. Paths borrow only the selected opaque leaf;
// resolving containers runs inside the existing object's checked helper phase.
template <typename T, std::uint64_t Identity, std::size_t Root, typename Graph, typename Bindings, bool Rehome = false>
class HostObjectAggregateArgument
{
public:
    HostObjectAggregateArgument(HostObjectDomain& domain,
                                MemoryDomain& memory,
                                const Bindings& bindings,
                                runtime::HostObjectAccess access,
                                const T& value) noexcept
        : domain_(domain)
        , memory_(memory)
        , bindings_(bindings)
        , value_(value)
        , access_(access)
        , thread_(runtime::currentThreadIdentity())
    {
    }

    HostObjectAggregateArgument(const HostObjectAggregateArgument&) = delete;
    HostObjectAggregateArgument& operator=(const HostObjectAggregateArgument&) = delete;

    template <std::size_t Nominal, typename Accessor>
    [[nodiscard]] HostResult<void> accessObject(std::span<const std::uint64_t> path, Accessor&& accessor) noexcept
    {
        using Leaf = typename decltype(Graph::template objectType<Nominal>())::type;

        struct Borrow
        {
            const T& value;
            std::span<const std::uint64_t> path;
            const bool& closed;

            [[nodiscard]] std::expected<const Leaf*, DiagnosticCode> readPointer() const noexcept
            {
                if (closed)
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                const auto node = Graph::resolve({&value, Root, 0}, path);
                if (!node)
                {
                    return std::unexpected(node.error());
                }
                if (node->type != Nominal)
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                return static_cast<const Leaf*>(node->value);
            }
        } borrow{value_, path, closed_};

        HostObjectReference<Leaf, Borrow, true> reference(
            {domain_, Graph::template registeredType<Nominal>(bindings_), access_}, borrow, thread_);
        return reference.access(runtime::kHostRead, std::forward<Accessor>(accessor));
    }

    [[nodiscard]] HostResult<std::uint64_t> size(std::span<const std::uint64_t> path = {}) noexcept
    {
        if (thread_ != runtime::currentThreadIdentity())
        {
            return std::unexpected(HostFailure{4, hostInvocationDiagnosticCode(4)});
        }
        if (thread_ == 0 || closed_ || !memory_.valid() || !domain_.memory.valid() || domain_.table.poisoned() ||
            !domain_.execution.beginHelper())
        {
            return internalFailure();
        }
        const auto node = Graph::resolve({&value_, Root, 0}, path);
        const auto result =
            node ? Graph::size(*node) : std::expected<std::uint64_t, DiagnosticCode>{std::unexpected(node.error())};
        domain_.execution.endHelper();
        if (!result)
        {
            return internalFailure();
        }
        return *result;
    }

    [[nodiscard]] HostResult<void> close() noexcept
    {
        if (thread_ != runtime::currentThreadIdentity())
        {
            return std::unexpected(HostFailure{4, hostInvocationDiagnosticCode(4)});
        }
        if (domain_.execution.hostCallbackActive())
        {
            return internalFailure();
        }
        closed_ = true;
        return {};
    }

private:
    template <typename, std::uint64_t, std::size_t, typename, typename, bool> friend class HostObjectAggregateOutput;
    template <typename, typename, bool, std::uint64_t, std::size_t, typename, typename, bool>
    friend class HostObjectAggregateReference;
    HostObjectDomain& domain_;
    MemoryDomain& memory_;
    const Bindings& bindings_;
    const T& value_;
    const runtime::HostObjectAccess access_;
    const std::uint64_t thread_;
    bool closed_ = false;

    [[nodiscard]] std::unexpected<HostFailure> internalFailure() noexcept
    {
        domain_.execution.poison();
        return std::unexpected(HostFailure{9, DiagnosticCode::InternalFailure});
    }
};

}
