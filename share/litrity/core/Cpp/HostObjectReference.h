#pragma once

#include "Cpp/HostObjectOutput.h"

namespace litrity::cpp_runtime
{

// The path is resolved inside helper admission. Neither a COW leaf address nor
// the provider pointer escapes the synchronous access/commit operation.
template <typename T, typename Borrow, bool ReadOnly> class HostObjectReference
{
public:
    HostObjectReference(HostObjectBinding binding, Borrow& borrow) noexcept
        : HostObjectReference(binding, borrow, runtime::currentThreadIdentity())
    {
    }

    HostObjectReference(const HostObjectReference&) = delete;
    HostObjectReference& operator=(const HostObjectReference&) = delete;

    template <typename Accessor>
    [[nodiscard]] HostResult<void> access(std::uint32_t permissions, Accessor&& accessor) noexcept
    {
        static_assert(std::same_as<std::invoke_result_t<Accessor, void*>, HostResult<void>>);
        return helper(
            [&](const runtime::FloatingEnvironment& callback) noexcept -> HostResult<void>
            {
                if (permissions == 0 || (permissions & ~(runtime::kHostRead | runtime::kHostWrite)) != 0 ||
                    ((ReadOnly || T::kImmutable) && (permissions & runtime::kHostWrite) != 0))
                {
                    return statusFailure(1);
                }
                const auto target = readTarget();
                if (!target)
                {
                    return failure(target.error());
                }
                auto borrowed =
                    (*target)->value_.borrow(binding_.domain.table, binding_.type, permissions, binding_.access);
                if (!borrowed)
                {
                    switch (borrowed.error())
                    {
                    case runtime::HostObjectError::InternalFailure:
                        return internalFailure();
                    case runtime::HostObjectError::ResourceLimit:
                        return failure(DiagnosticCode::ResourceLimitExceeded);
                    case runtime::HostObjectError::WrongContext:
                    case runtime::HostObjectError::WrongThread:
                    case runtime::HostObjectError::WrongExecutor:
                    case runtime::HostObjectError::BorrowConflict:
                        return statusFailure(4);
                    default:
                        return statusFailure(1);
                    }
                }
                if (!callback.restore())
                {
                    return internalFailure();
                }
                HostResult<void> result;
                const bool returned = runtime::callForeign(
                    [&]
                    {
                        result = std::forward<Accessor>(accessor)(borrowed->data());
                    });
                if (!runtime::FloatingEnvironment::installCanonical() || !returned)
                {
                    return internalFailure();
                }
                if (!result &&
                    (result.error().status < 1 || result.error().status > 8 ||
                     (result.error().code != hostInvocationDiagnosticCode(result.error().status) &&
                      !(result.error().status == 8 && result.error().code == DiagnosticCode::ResourceLimitExceeded))))
                {
                    return internalFailure();
                }
                return result;
            });
    }

    [[nodiscard]] HostResult<void> adopt(runtime::HostObjectDescriptor descriptor) noexcept
        requires(!ReadOnly)
    {
        return helper(
            [&](const runtime::FloatingEnvironment&) noexcept -> HostResult<void>
            {
                // Prepare all COW allocations before consuming the provider pointer.
                // The old leaf remains valid if adoption subsequently fails.
                const auto target = writeTarget();
                if (!target)
                {
                    return failure(target.error());
                }
                const auto replaceable = (*target)->value_.checkReplacement();
                if (!replaceable)
                {
                    return failure(replaceable.error());
                }
                auto prepared = T::adopt(binding_, descriptor);
                if (!prepared)
                {
                    return failure(prepared.error());
                }
                const auto committed = (*target)->moveFrom(*prepared);
                return committed ? HostResult<void>{} : failure(committed.error());
            });
    }

    template <bool OtherReadOnly>
    [[nodiscard]] HostResult<void> copyFrom(const HostObjectArgument<T, OtherReadOnly>& source) noexcept
        requires(!ReadOnly && T::kImmutable)
    {
        if (!sameAuthority(source.binding_, source.thread_))
        {
            return statusFailure(4);
        }
        return helper(
            [&](const runtime::FloatingEnvironment&) noexcept -> HostResult<void>
            {
                if (source.closed_ || !source.value_.value_.belongsTo(binding_.domain))
                {
                    return internalFailure();
                }
                return copyPrepared(source.value_);
            });
    }

    template <typename Other, bool OtherReadOnly>
    [[nodiscard]] HostResult<void> copyFrom(const HostObjectReference<T, Other, OtherReadOnly>& source) noexcept
        requires(!ReadOnly && T::kImmutable)
    {
        if (!sameAuthority(source.binding_, source.thread_))
        {
            return statusFailure(4);
        }
        return helper(
            [&](const runtime::FloatingEnvironment&) noexcept -> HostResult<void>
            {
                if (source.closed_)
                {
                    return internalFailure();
                }
                const auto value = source.readTarget();
                return value ? copyPrepared(**value) : failure(value.error());
            });
    }

    [[nodiscard]] HostResult<void> copyTo(HostObjectOutput<T>& output) const noexcept
        requires T::kImmutable
    {
        return output.prepare(sameAuthority(output.binding_, output.thread_),
                              [&]() noexcept
                              {
                                  if (closed_)
                                  {
                                      return std::expected<void, DiagnosticCode>(
                                          std::unexpected(DiagnosticCode::InternalFailure));
                                  }
                                  const auto target = readTarget();
                                  return target ? output.value_.copyFrom(**target)
                                                : std::expected<void, DiagnosticCode>(std::unexpected(target.error()));
                              });
    }

    [[nodiscard]] HostResult<void> moveFrom(HostObjectOutput<T>& source) noexcept
        requires(!ReadOnly)
    {
        if (!sameAuthority(source.binding_, source.thread_))
        {
            return statusFailure(4);
        }
        return helper(
            [&](const runtime::FloatingEnvironment&) noexcept -> HostResult<void>
            {
                if (source.finished_ || !source.written_ || !source.value_.value_.belongsTo(binding_.domain))
                {
                    return internalFailure();
                }
                // A prospective internal alias keeps the incoming owner intact even
                // if a late COW sibling copy consumes the prepared replacement.
                const auto committed = copyPrepared(source.value_, true);
                if (committed)
                {
                    source.value_ = {};
                    source.written_ = false;
                }
                return committed;
            });
    }

    [[nodiscard]] HostResult<void> close() noexcept
    {
        if (thread_ != runtime::currentThreadIdentity())
        {
            return statusFailure(4);
        }
        if (binding_.domain.execution.hostCallbackActive())
        {
            return internalFailure();
        }
        closed_ = true;
        return {};
    }

private:
    template <typename, typename, std::uint64_t> friend class HostObjectArrayArgument;
    template <typename, std::uint64_t, std::size_t, typename, typename, bool> friend class HostObjectAggregateArgument;
    template <typename, typename, bool, std::uint64_t, std::size_t, typename, typename, bool>
    friend class HostObjectAggregateReference;

    HostObjectReference(HostObjectBinding binding, Borrow& borrow, std::uint64_t thread) noexcept
        : binding_(binding)
        , borrow_(borrow)
        , thread_(thread)
    {
    }

    template <typename, typename, bool> friend class HostObjectReference;
    HostObjectBinding binding_;
    Borrow& borrow_;
    const std::uint64_t thread_;
    bool closed_ = false;

    [[nodiscard]] bool sameAuthority(HostObjectBinding binding, std::uint64_t thread) const noexcept
    {
        return thread_ == thread && &binding_.domain == &binding.domain && binding_.type == binding.type;
    }

    [[nodiscard]] std::expected<const T*, DiagnosticCode> readTarget() const noexcept
    {
        const auto value = [&]() noexcept -> std::expected<const T*, DiagnosticCode>
        {
            if constexpr (std::is_pointer_v<Borrow>)
            {
                return borrow_;
            }
            else
            {
                return borrow_.readPointer();
            }
        }();
        if (!value)
        {
            return std::unexpected(value.error());
        }
        if (!*value || !(*value)->value_.belongsTo(binding_.domain))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return value;
    }

    [[nodiscard]] std::expected<T*, DiagnosticCode> writeTarget() const noexcept
        requires(!ReadOnly)
    {
        const auto value = [&]() noexcept -> std::expected<T*, DiagnosticCode>
        {
            if constexpr (std::is_pointer_v<Borrow>)
            {
                return borrow_;
            }
            else
            {
                return borrow_.writePointer(binding_.domain.memory);
            }
        }();
        if (!value)
        {
            return std::unexpected(value.error());
        }
        if (!*value || !(*value)->value_.belongsTo(binding_.domain))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return value;
    }

    [[nodiscard]] HostResult<void> copyPrepared(const T& source, bool transfer = false) noexcept
        requires(!ReadOnly)
    {
        const auto target = readTarget();
        if (!target)
        {
            return failure(target.error());
        }
        if (*target == &source)
        {
            return transfer ? statusFailure(1) : HostResult<void>{};
        }
        T prepared;
        const auto copied = prepared.copyFrom(source);
        if (!copied)
        {
            return failure(copied.error());
        }
        const auto writable = writeTarget();
        if (!writable)
        {
            return failure(writable.error());
        }
        const auto replaceable = (*writable)->value_.checkReplacement();
        if (!replaceable)
        {
            return failure(replaceable.error());
        }
        const auto committed = (*writable)->moveFrom(prepared);
        return committed ? HostResult<void>{} : failure(committed.error());
    }

    [[nodiscard]] static HostResult<void> statusFailure(std::int32_t status) noexcept
    {
        return std::unexpected(HostFailure{status, hostInvocationDiagnosticCode(status)});
    }

    [[nodiscard]] HostResult<void> internalFailure() const noexcept
    {
        binding_.domain.execution.poison();
        return statusFailure(9);
    }

    [[nodiscard]] HostResult<void> failure(DiagnosticCode code) const noexcept
    {
        switch (code)
        {
        case DiagnosticCode::ApiInvalidArgument:
            return statusFailure(1);
        case DiagnosticCode::ApiInvalidLifecycle:
            return statusFailure(4);
        case DiagnosticCode::OutOfMemory:
        case DiagnosticCode::ResourceLimitExceeded:
            return std::unexpected(HostFailure{8, code});
        default:
            return internalFailure();
        }
    }

    template <typename Operation> [[nodiscard]] HostResult<void> helper(Operation&& operation) noexcept
    {
        static_assert(noexcept(operation(std::declval<const runtime::FloatingEnvironment&>())));
        if (thread_ != runtime::currentThreadIdentity())
        {
            return statusFailure(4);
        }
        if (thread_ == 0 || closed_ || !binding_.valid() || !binding_.domain.memory.valid() ||
            !binding_.domain.execution.beginHelper())
        {
            return internalFailure();
        }
        runtime::FloatingEnvironment callback;
        if (!callback.capture() || !runtime::FloatingEnvironment::installCanonical())
        {
            static_cast<void>(callback.restore());
            binding_.domain.execution.endHelper();
            return internalFailure();
        }
        const auto result = operation(callback);
        const bool restored = callback.restore();
        binding_.domain.execution.endHelper();
        if (!restored || binding_.domain.execution.poisoned() || !binding_.domain.memory.valid() ||
            binding_.domain.table.poisoned())
        {
            return internalFailure();
        }
        return result;
    }
};

// Private call-borrowed array input. The exact nominal/shape identity remains in
// its type; no element owner or array layout crosses the scoped callback. Object
// checks run at actual access, as in VM borrowed values. A flat array needs no
// graph scratch, eager leaf scan, payload copy or additional ownership count.
template <typename T, typename Array, std::uint64_t Identity> class HostObjectArrayArgument
{
public:
    static_assert(std::same_as<decltype(std::declval<const Array&>().element(std::size_t{})),
                               std::expected<const T*, DiagnosticCode>>);
    static_assert(noexcept(std::declval<const Array&>().element(std::size_t{})) &&
                  noexcept(std::declval<const Array&>().size()));

    HostObjectArrayArgument(HostObjectBinding binding, const Array& value) noexcept
        : binding_(binding)
        , value_(value)
        , thread_(runtime::currentThreadIdentity())
    {
    }

    HostObjectArrayArgument(const HostObjectArrayArgument&) = delete;
    HostObjectArrayArgument& operator=(const HostObjectArrayArgument&) = delete;

    [[nodiscard]] HostResult<std::uint64_t> size() const noexcept
    {
        if (thread_ != runtime::currentThreadIdentity())
        {
            return std::unexpected(HostFailure{4, hostInvocationDiagnosticCode(4)});
        }
        auto& execution = binding_.domain.execution;
        if (thread_ == 0 || closed_ || !binding_.valid() || !binding_.domain.memory.valid() ||
            binding_.domain.table.poisoned() || !execution.beginHelper())
        {
            execution.poison();
            return std::unexpected(HostFailure{9, DiagnosticCode::InternalFailure});
        }
        // Reading a checked container's count neither allocates nor enters foreign
        // code or floating arithmetic; no environment transition is necessary.
        const auto count = value_.size();
        execution.endHelper();
        if (!std::in_range<std::uint64_t>(count))
        {
            return std::unexpected(HostFailure{8, DiagnosticCode::ResourceLimitExceeded});
        }
        return static_cast<std::uint64_t>(count);
    }

    template <Integer Index, typename Accessor>
    [[nodiscard]] HostResult<void> accessElement(Index index, Accessor&& accessor) noexcept
    {
        // Reuse the carrier's original authority. The reference admits that
        // thread before resolving the leaf, with no redundant thread lookup.
        ElementBorrow<Index> borrow{*this, index};
        HostObjectReference<T, ElementBorrow<Index>, true> reference(binding_, borrow, thread_);
        return reference.access(runtime::kHostRead, std::forward<Accessor>(accessor));
    }

    [[nodiscard]] HostResult<void> close() noexcept
    {
        if (thread_ != runtime::currentThreadIdentity())
        {
            return std::unexpected(HostFailure{4, hostInvocationDiagnosticCode(4)});
        }
        if (binding_.domain.execution.hostCallbackActive())
        {
            binding_.domain.execution.poison();
            return std::unexpected(HostFailure{9, DiagnosticCode::InternalFailure});
        }
        closed_ = true;
        return {};
    }

private:
    template <Integer Index> struct ElementBorrow
    {
        const HostObjectArrayArgument& owner;
        Index index;

        [[nodiscard]] std::expected<const T*, DiagnosticCode> readPointer() const noexcept
        {
            // HostObjectReference resolves this only after helper/thread admission.
            // Bounds, uninitialized slots and object-domain failures preserve the
            // existing reference helper's failure mapping and never read a bad leaf.
            return owner.closed_ ? std::unexpected(DiagnosticCode::InternalFailure) : owner.value_.element(index);
        }
    };

    HostObjectBinding binding_;
    const Array& value_;
    const std::uint64_t thread_;
    bool closed_ = false;
};

}
