#pragma once

#include "Cpp/HostAggregateValue.h"

namespace litrity::cpp_runtime
{

// Call-scoped exact aggregate borrow. Concrete paths follow the current COW root.
// Private construction validates a fresh owner before replacing that target;
// copying retains the already validated source's language value semantics.
template <typename T,
          typename Borrow,
          bool ReadOnly,
          std::uint64_t Identity,
          bool Rehome = false,
          typename Validator = void>
class HostAggregateReference
{
public:
    HostAggregateReference(HostExecution& execution, Borrow& borrow, MemoryDomain* memory) noexcept
        : execution_(execution)
        , borrow_(borrow)
        , memory_(memory)
        , thread_(runtime::currentThreadIdentity())
    {
    }

    HostAggregateReference(const HostAggregateReference&) = delete;
    HostAggregateReference& operator=(const HostAggregateReference&) = delete;

    template <typename Constructor>
    [[nodiscard]] HostResult<void> construct(Constructor&& constructor) noexcept
        requires(!ReadOnly && !std::is_void_v<Validator>)
    {
        static_assert(
            std::is_nothrow_invocable_r_v<std::expected<void, DiagnosticCode>, Constructor&, T&, MemoryDomain&>);
        static_assert(noexcept(Validator::validate(*memory_, std::declval<const T&>())));
        return access(
            [&]() noexcept -> std::expected<void, DiagnosticCode>
            {
                if constexpr (std::is_pointer_v<Borrow>)
                {
                    if (!borrow_)
                    {
                        return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
                    }
                }
                SelectedHostAggregateStorage<T, Rehome> prepared;
                const auto constructed =
                    prepared.construct(*memory_,
                                       [&](T& value) noexcept -> std::expected<void, DiagnosticCode>
                                       {
                                           const auto result = constructor(value, *memory_);
                                           return result ? Validator::validate(*memory_, value) : result;
                                       });
                return constructed ? installPrepared(prepared) : constructed;
            },
            true);
    }

    template <typename Other, bool OtherReadOnly, typename OtherValidator>
    [[nodiscard]] HostResult<void>
    copyFrom(const HostAggregateReference<T, Other, OtherReadOnly, Identity, Rehome, OtherValidator>& source) noexcept
        requires(!ReadOnly)
    {
        if (&execution_ != &source.execution_ || memory_ != source.memory_ || thread_ != source.thread_)
        {
            return statusFailure(4);
        }
        return access(
            [&]() noexcept -> std::expected<void, DiagnosticCode>
            {
                if (source.closed_)
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                const auto value = source.readTarget();
                if (!value)
                {
                    return std::unexpected(value.error());
                }
                if constexpr (std::same_as<Borrow, Other> && ReadOnly == OtherReadOnly &&
                              std::same_as<Validator, OtherValidator>)
                {
                    if (this == &source)
                    {
                        return {};
                    }
                }
                return copyPrepared<false>(**value);
            });
    }

    [[nodiscard]] HostResult<void> copyFrom(const HostAggregateArgument<T, Identity, Rehome>& source) noexcept
        requires(!ReadOnly)
    {
        if (&execution_ != &source.execution_ || memory_ != &source.memory_ || thread_ != source.thread_)
        {
            return statusFailure(4);
        }
        return access(
            [&]() noexcept -> std::expected<void, DiagnosticCode>
            {
                if (source.closed_)
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                return copyPrepared<Rehome>(source.value_);
            });
    }

    template <typename OutputValidator>
    [[nodiscard]] HostResult<void>
    copyTo(HostAggregateOutput<T, Identity, Rehome, OutputValidator>& output) const noexcept
    {
        return output.prepare(&execution_ == &output.execution_ && memory_ == &output.memory_ &&
                                  thread_ == output.thread_,
                              closed_,
                              [&]() noexcept -> std::expected<void, DiagnosticCode>
                              {
                                  const auto value = readTarget();
                                  if (!value)
                                  {
                                      return std::unexpected(value.error());
                                  }
                                  // Both references and output storage belong to
                                  // this checked parent domain. Only independent
                                  // by-value captures require graph rehoming.
                                  return output.storage_.template prepare<false>(*memory_, **value);
                              });
    }

    [[nodiscard]] HostResult<void> close() noexcept
    {
        if (thread_ != runtime::currentThreadIdentity())
        {
            return statusFailure(4);
        }
        if (execution_.hostCallbackActive())
        {
            return internalFailure();
        }
        closed_ = true;
        return memory_ && memory_->valid() && !execution_.poisoned() ? HostResult<void>{} : internalFailure();
    }

private:
    template <typename, typename, bool, std::uint64_t, bool, typename> friend class HostAggregateReference;
    HostExecution& execution_;
    Borrow& borrow_;
    MemoryDomain* memory_;
    const std::uint64_t thread_;
    bool closed_ = false;

    [[nodiscard]] std::expected<const T*, DiagnosticCode> readTarget() const noexcept
    {
        if constexpr (std::is_pointer_v<Borrow>)
        {
            if (!borrow_)
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
            return borrow_;
        }
        else
        {
            return borrow_.readPointer();
        }
    }

    template <bool Transfer>
    [[nodiscard]] std::expected<void, DiagnosticCode> copyPrepared(const T& source) noexcept
        requires(!ReadOnly)
    {
        if constexpr (std::is_pointer_v<Borrow>)
        {
            if (!borrow_)
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
        }
        SelectedHostAggregateStorage<T, Rehome> prepared;
        const auto copied = prepared.template prepare<Transfer>(*memory_, source);
        if (!copied)
        {
            return copied;
        }
        return installPrepared(prepared);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode>
    installPrepared(SelectedHostAggregateStorage<T, Rehome>& prepared) noexcept
        requires(!ReadOnly)
    {
        if (execution_.poisoned() || !memory_->valid())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return prepared.consume(
            [&](T& value) noexcept -> std::expected<void, DiagnosticCode>
            {
                if constexpr (std::is_pointer_v<Borrow>)
                {
                    return moveValue(*borrow_, value);
                }
                else
                {
                    return borrow_.storeOwned(*memory_, std::move(value));
                }
            });
    }

    [[nodiscard]] static HostResult<void> statusFailure(std::int32_t status) noexcept
    {
        return std::unexpected(HostFailure{status, hostInvocationDiagnosticCode(status)});
    }

    [[nodiscard]] HostResult<void> internalFailure() const noexcept
    {
        execution_.poison();
        return statusFailure(9);
    }

    template <typename Operation>
    [[nodiscard]] HostResult<void> access(Operation&& operation, bool construction = false) noexcept
    {
        static_assert(noexcept(operation()));
        if (thread_ != runtime::currentThreadIdentity())
        {
            return statusFailure(4);
        }
        if (thread_ == 0 || closed_ || !memory_ || !memory_->valid() || !execution_.beginHelper())
        {
            return internalFailure();
        }
        runtime::FloatingEnvironment callback;
        if (!callback.capture() || !runtime::FloatingEnvironment::installCanonical())
        {
            static_cast<void>(callback.restore());
            execution_.endHelper();
            return internalFailure();
        }
        // Operation owns and destroys all temporary aggregates before returning.
        const auto result = operation();
        const bool restored = callback.restore();
        execution_.endHelper();
        if (!restored || execution_.poisoned() || !memory_->valid())
        {
            return internalFailure();
        }
        if (!result)
        {
            switch (result.error())
            {
            case DiagnosticCode::ApiInvalidArgument:
                return construction ? statusFailure(1) : internalFailure();
            case DiagnosticCode::OutOfMemory:
            case DiagnosticCode::ResourceLimitExceeded:
                return std::unexpected(HostFailure{8, result.error()});
            default:
                return internalFailure();
            }
        }
        return {};
    }
};

}
