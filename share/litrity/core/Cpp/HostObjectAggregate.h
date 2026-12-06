#pragma once

#include "Cpp/HostAggregateValue.h"
#include "Cpp/HostObjectGraph.h"
#include "Runtime/ValueReleasePlan.h"

namespace litrity::cpp_runtime
{

// A trusted, compiler-owned constructor runs inside the checked helper, with
// canonical FP state and an exact generated destination type. Each successful
// adopt transfers one provider pointer; later construction failure destroys that
// staged owner. This is neither a public reflection API nor an all-pointer rollback.
template <typename Graph, typename Bindings> class HostObjectConstruction
{
public:
    HostObjectConstruction(HostObjectDomain& domain,
                           MemoryDomain& memory,
                           const Bindings& bindings,
                           runtime::HostObjectAccess access) noexcept
        : domain_(domain)
        , memory_(memory)
        , bindings_(bindings)
        , access_(access)
    {
    }

    [[nodiscard]] MemoryDomain& memory() const noexcept
    {
        return memory_;
    }

    template <std::size_t Nominal> [[nodiscard]] auto adopt(runtime::HostObjectDescriptor descriptor) const noexcept
    {
        using Leaf = typename decltype(Graph::template objectType<Nominal>())::type;
        return Leaf::adopt({domain_, Graph::template registeredType<Nominal>(bindings_), access_}, descriptor);
    }

private:
    HostObjectDomain& domain_;
    MemoryDomain& memory_;
    const Bindings& bindings_;
    runtime::HostObjectAccess access_;
};

// Call-scoped graph helpers keep concrete language layouts private. Validation
// scratch grows only for an actually visited deep graph and is reused in this
// slot. Ordinary scalar/plain aggregate slots do not carry this state.
template <typename Graph> class HostObjectAggregateBoundary
{
public:
    HostObjectAggregateBoundary(HostObjectDomain& domain, MemoryDomain& memory) noexcept
        : domain(domain)
        , memory(memory)
        , thread(runtime::currentThreadIdentity())
        , workspace_(memory)
    {
    }

    template <typename Operation>
    [[nodiscard]] HostResult<void> invoke(bool sameAuthority, const bool& closed, Operation&& operation) noexcept
    {
        if (thread != runtime::currentThreadIdentity() || !sameAuthority)
        {
            return failure(4);
        }
        if (thread == 0 || closed || !valid() || !domain.execution.beginHelper())
        {
            return internalFailure();
        }
        runtime::FloatingEnvironment callback;
        if (!callback.capture() || !runtime::FloatingEnvironment::installCanonical())
        {
            static_cast<void>(callback.restore());
            domain.execution.endHelper();
            return internalFailure();
        }
        const auto result = containAllocation(std::forward<Operation>(operation));
        const bool restored = callback.restore();
        domain.execution.endHelper();
        if (!restored || !valid())
        {
            return internalFailure();
        }
        if (result)
        {
            return {};
        }
        switch (result.error())
        {
        case DiagnosticCode::ApiInvalidArgument:
            return failure(1);
        case DiagnosticCode::ApiInvalidLifecycle:
            return failure(4);
        case DiagnosticCode::OutOfMemory:
        case DiagnosticCode::ResourceLimitExceeded:
            return std::unexpected(HostFailure{8, result.error()});
        default:
            return internalFailure();
        }
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> validate(HostObjectGraphNode node) noexcept
    {
        return workspace_.template validate<Graph>(domain, node);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> validateConstruction(HostObjectGraphNode node) noexcept
    {
        HostObjectConstructionTracker unique(memory);
        return workspace_.template validate<typename Graph::Construction>(domain, node, {unique});
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> replacement(HostObjectGraphNode node) noexcept
    {
        runtime::ValueReleasePlan releases(&memory);
        return workspace_.template validate<Replacement>(domain, node, Replacement{releases});
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return memory.valid() && domain.memory.valid() && !domain.execution.poisoned() && !domain.table.poisoned();
    }

    [[nodiscard]] HostResult<void> close(bool& closed) noexcept
    {
        if (thread != runtime::currentThreadIdentity())
        {
            return failure(4);
        }
        if (domain.execution.hostCallbackActive() || !valid())
        {
            return internalFailure();
        }
        closed = true;
        return {};
    }

    [[nodiscard]] static HostResult<void> failure(std::int32_t status) noexcept
    {
        return std::unexpected(HostFailure{status, hostInvocationDiagnosticCode(status)});
    }

    [[nodiscard]] HostResult<void> internalFailure() noexcept
    {
        domain.execution.poison();
        return failure(9);
    }

    HostObjectDomain& domain;
    MemoryDomain& memory;
    const std::uint64_t thread;

private:
    struct Replacement
    {
        static constexpr std::size_t kMaximumDepth = Graph::kMaximumDepth;
        runtime::ValueReleasePlan& releases;

        [[nodiscard]] std::expected<std::optional<HostObjectGraphNode>, DiagnosticCode>
        next(HostObjectGraphNode& node, HostObjectDomain& domain) const noexcept
        {
            return Graph::next(node, domain, &releases);
        }
    };

    HostObjectGraphWorkspace<Graph::kMaximumDepth> workspace_;
};

template <typename T, std::uint64_t Identity, std::size_t Root, typename Graph, typename Bindings, bool Rehome = false>
class HostObjectAggregateOutput
{
public:
    HostObjectAggregateOutput(HostObjectDomain& domain,
                              MemoryDomain& memory,
                              const Bindings& bindings,
                              runtime::HostObjectAccess access) noexcept
        : boundary_(domain, memory)
        , bindings_(bindings)
        , access_(access)
    {
    }

    HostObjectAggregateOutput(const HostObjectAggregateOutput&) = delete;
    HostObjectAggregateOutput& operator=(const HostObjectAggregateOutput&) = delete;

    template <typename Constructor> [[nodiscard]] HostResult<void> construct(Constructor&& constructor) noexcept
    {
        using Context = HostObjectConstruction<Graph, Bindings>;
        static_assert(std::is_nothrow_invocable_r_v<std::expected<void, DiagnosticCode>, Constructor&, T&, Context&>);
        return boundary_.invoke(true,
                                finished_,
                                [&]() -> std::expected<void, DiagnosticCode>
                                {
                                    Context context(boundary_.domain, boundary_.memory, bindings_, access_);
                                    SelectedHostAggregateStorage<T, Rehome> prepared;
                                    const auto created = prepared.construct(
                                        boundary_.memory,
                                        [&](T& value) noexcept
                                        {
                                            const auto built = constructor(value, context);
                                            return built ? boundary_.validateConstruction({&value, Root, 0}) : built;
                                        });
                                    return created ? install(std::move(prepared)) : created;
                                });
    }

    [[nodiscard]] HostResult<void>
    copyFrom(const HostObjectAggregateArgument<T, Identity, Root, Graph, Bindings, Rehome>& source) noexcept
        requires(Graph::kCopyable(Root))
    {
        return boundary_.invoke(&boundary_.domain == &source.domain_ && &boundary_.memory == &source.memory_ &&
                                    boundary_.thread == source.thread_,
                                finished_,
                                [&]() -> std::expected<void, DiagnosticCode>
                                {
                                    if (source.closed_)
                                    {
                                        return std::unexpected(DiagnosticCode::InternalFailure);
                                    }
                                    return prepare<Rehome>(source.value_);
                                });
    }

    [[nodiscard]] HostResult<void> finish(const HostResult<void>& callback, T& destination) noexcept
    {
        if (boundary_.thread != runtime::currentThreadIdentity())
        {
            return boundary_.failure(4);
        }
        if (finished_ || boundary_.domain.execution.hostCallbackActive() || !boundary_.valid())
        {
            return boundary_.internalFailure();
        }
        finished_ = true;
        if (!callback)
        {
            return std::unexpected(callback.error());
        }
        if (!written_)
        {
            return boundary_.internalFailure();
        }
        const auto published = storage_.publish(destination);
        return published && boundary_.valid() ? HostResult<void>{} : boundary_.internalFailure();
    }

private:
    template <typename, typename, bool, std::uint64_t, std::size_t, typename, typename, bool>
    friend class HostObjectAggregateReference;
    HostObjectAggregateBoundary<Graph> boundary_;
    const Bindings& bindings_;
    runtime::HostObjectAccess access_;
    SelectedHostAggregateStorage<T, Rehome> storage_;
    bool written_ = false;
    bool finished_ = false;

    template <bool Transfer> [[nodiscard]] std::expected<void, DiagnosticCode> prepare(const T& source) noexcept
    {
        const auto valid = boundary_.validate({&source, Root, 0});
        if (!valid)
        {
            return valid;
        }
        SelectedHostAggregateStorage<T, Rehome> prepared;
        const auto copied = prepared.template prepare<Transfer>(boundary_.memory, source);
        if (!copied)
        {
            return copied;
        }
        return install(std::move(prepared));
    }

    [[nodiscard]] std::expected<void, DiagnosticCode>
    install(SelectedHostAggregateStorage<T, Rehome>&& prepared) noexcept
    {
        if (!boundary_.valid())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (written_)
        {
            const auto replaceable = storage_.consume(
                [&](T& value) noexcept
                {
                    return boundary_.replacement({&value, Root, 0});
                });
            if (!replaceable)
            {
                return replaceable;
            }
        }
        if (!boundary_.valid())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const auto installed = storage_.replaceFrom(std::move(prepared));
        if (!installed)
        {
            return installed;
        }
        written_ = true;
        return {};
    }
};

template <typename T,
          typename Borrow,
          bool ReadOnly,
          std::uint64_t Identity,
          std::size_t Root,
          typename Graph,
          typename Bindings,
          bool Rehome = false>
class HostObjectAggregateReference
{
public:
    HostObjectAggregateReference(HostObjectDomain& domain,
                                 MemoryDomain& memory,
                                 const Bindings& bindings,
                                 runtime::HostObjectAccess access,
                                 Borrow& borrow) noexcept
        : boundary_(domain, memory)
        , bindings_(bindings)
        , access_(access)
        , borrow_(borrow)
    {
    }

    HostObjectAggregateReference(const HostObjectAggregateReference&) = delete;
    HostObjectAggregateReference& operator=(const HostObjectAggregateReference&) = delete;

    template <typename Constructor>
    [[nodiscard]] HostResult<void> construct(Constructor&& constructor) noexcept
        requires(!ReadOnly)
    {
        using Context = HostObjectConstruction<Graph, Bindings>;
        static_assert(std::is_nothrow_invocable_r_v<std::expected<void, DiagnosticCode>, Constructor&, T&, Context&>);
        return boundary_.invoke(true,
                                closed_,
                                [&]() -> std::expected<void, DiagnosticCode>
                                {
                                    Context context(boundary_.domain, boundary_.memory, bindings_, access_);
                                    SelectedHostAggregateStorage<T, Rehome> prepared;
                                    const auto created = prepared.construct(
                                        boundary_.memory,
                                        [&](T& value) noexcept
                                        {
                                            const auto built = constructor(value, context);
                                            return built ? boundary_.validateConstruction({&value, Root, 0}) : built;
                                        });
                                    return created ? install(prepared) : created;
                                });
    }

    template <std::size_t Nominal, typename Accessor>
    [[nodiscard]] HostResult<void>
    accessObject(std::span<const std::uint64_t> path, std::uint32_t permissions, Accessor&& accessor) noexcept
    {
        using Leaf = typename decltype(Graph::template objectType<Nominal>())::type;

        struct PathBorrow
        {
            const HostObjectAggregateReference& owner;
            std::span<const std::uint64_t> path;

            [[nodiscard]] std::expected<const Leaf*, DiagnosticCode> readPointer() const noexcept
            {
                // Only the checked leaf helper's admitted thread reaches this
                // point. A retained or wrong-thread wrapper cannot read state.
                if (owner.closed_)
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                const auto root = owner.readTarget();
                if (!root)
                {
                    return std::unexpected(root.error());
                }
                const auto node = Graph::resolve({*root, Root, 0}, path);
                if (!node)
                {
                    return std::unexpected(node.error());
                }
                if (node->type != Nominal)
                {
                    return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                }
                return static_cast<const Leaf*>(node->value);
            }
        } borrow{*this, path};

        HostObjectReference<Leaf, PathBorrow, ReadOnly> reference(
            {boundary_.domain, Graph::template registeredType<Nominal>(bindings_), access_}, borrow, boundary_.thread);
        return reference.access(permissions, std::forward<Accessor>(accessor));
    }

    [[nodiscard]] HostResult<void>
    copyFrom(const HostObjectAggregateArgument<T, Identity, Root, Graph, Bindings, Rehome>& source) noexcept
        requires(!ReadOnly && Graph::kCopyable(Root))
    {
        return boundary_.invoke(&boundary_.domain == &source.domain_ && &boundary_.memory == &source.memory_ &&
                                    boundary_.thread == source.thread_,
                                closed_,
                                [&]() -> std::expected<void, DiagnosticCode>
                                {
                                    if (source.closed_)
                                    {
                                        return std::unexpected(DiagnosticCode::InternalFailure);
                                    }
                                    return copyPrepared<Rehome>(source.value_);
                                });
    }

    template <typename Other, bool OtherReadOnly>
    [[nodiscard]] HostResult<void>
    copyFrom(const HostObjectAggregateReference<T, Other, OtherReadOnly, Identity, Root, Graph, Bindings, Rehome>&
                 source) noexcept
        requires(!ReadOnly && Graph::kCopyable(Root))
    {
        return boundary_.invoke(sameAuthority(source.boundary_),
                                closed_,
                                [&]() -> std::expected<void, DiagnosticCode>
                                {
                                    if (source.closed_)
                                    {
                                        return std::unexpected(DiagnosticCode::InternalFailure);
                                    }
                                    const auto value = source.readTarget();
                                    return value ? copyPrepared<false>(**value) : std::unexpected(value.error());
                                });
    }

    [[nodiscard]] HostResult<void>
    copyTo(HostObjectAggregateOutput<T, Identity, Root, Graph, Bindings, Rehome>& output) const noexcept
        requires(Graph::kCopyable(Root))
    {
        return output.boundary_.invoke(sameAuthority(output.boundary_),
                                       output.finished_,
                                       [&]() -> std::expected<void, DiagnosticCode>
                                       {
                                           if (closed_)
                                           {
                                               return std::unexpected(DiagnosticCode::InternalFailure);
                                           }
                                           const auto value = readTarget();
                                           return value ? output.template prepare<false>(**value)
                                                        : std::unexpected(value.error());
                                       });
    }

    [[nodiscard]] HostResult<void> close() noexcept
    {
        return boundary_.close(closed_);
    }

private:
    template <typename, typename, bool, std::uint64_t, std::size_t, typename, typename, bool>
    friend class HostObjectAggregateReference;
    HostObjectAggregateBoundary<Graph> boundary_;
    const Bindings& bindings_;
    runtime::HostObjectAccess access_;
    Borrow& borrow_;
    bool closed_ = false;

    [[nodiscard]] bool sameAuthority(const HostObjectAggregateBoundary<Graph>& other) const noexcept
    {
        return &boundary_.domain == &other.domain && &boundary_.memory == &other.memory &&
               boundary_.thread == other.thread;
    }

    [[nodiscard]] std::expected<const T*, DiagnosticCode> readTarget() const noexcept
    {
        if constexpr (std::is_pointer_v<Borrow>)
        {
            return borrow_ ? std::expected<const T*, DiagnosticCode>{borrow_}
                           : std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        else
        {
            return borrow_.readPointer();
        }
    }

    [[nodiscard]] std::expected<T*, DiagnosticCode> writeTarget() noexcept
        requires(!ReadOnly)
    {
        if constexpr (std::is_pointer_v<Borrow>)
        {
            return borrow_ ? std::expected<T*, DiagnosticCode>{borrow_}
                           : std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        else
        {
            // Detach every shared parent first. A leaf in the detached branch
            // can have aliases that were previously hidden by its parent's RC.
            return borrow_.writePointer(boundary_.memory);
        }
    }

    template <bool Transfer>
    [[nodiscard]] std::expected<void, DiagnosticCode> copyPrepared(const T& source) noexcept
        requires(!ReadOnly)
    {
        const auto valid = boundary_.validate({&source, Root, 0});
        if (!valid)
        {
            return valid;
        }
        SelectedHostAggregateStorage<T, Rehome> prepared;
        const auto copied = prepared.template prepare<Transfer>(boundary_.memory, source);
        if (!copied)
        {
            return copied;
        }
        return install(prepared);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode>
    install(SelectedHostAggregateStorage<T, Rehome>& prepared) noexcept
        requires(!ReadOnly)
    {
        if (!boundary_.valid())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const auto target = writeTarget();
        if (!target)
        {
            return std::unexpected(target.error());
        }
        const auto replaceable = boundary_.replacement({*target, Root, 0});
        if (!replaceable)
        {
            return replaceable;
        }
        if (!boundary_.valid())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return prepared.consume(
            [&](T& value) noexcept
            {
                return moveValue(**target, value);
            });
    }
};

}
