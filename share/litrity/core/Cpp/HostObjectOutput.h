#pragma once

#include "Cpp/HostObjectArgument.h"

namespace litrity::cpp_runtime
{

// One pointer-sized staged value; preparing a replacement preserves prior output
// on ordinary validation/allocation failure. Only successful callback completion
// moves its owner into the generated destination.
template <typename T> class HostObjectOutput
{
public:
    explicit HostObjectOutput(HostObjectBinding binding) noexcept
        : binding_(binding)
        , thread_(runtime::currentThreadIdentity())
    {
    }

    HostObjectOutput(const HostObjectOutput&) = delete;
    HostObjectOutput& operator=(const HostObjectOutput&) = delete;

    [[nodiscard]] HostResult<void> adopt(runtime::HostObjectDescriptor descriptor) noexcept
    {
        return prepare(true,
                       [&]() noexcept
                       {
                           auto prepared = T::adopt(binding_, descriptor);
                           if (!prepared)
                           {
                               return std::expected<void, DiagnosticCode>(std::unexpected(prepared.error()));
                           }
                           return value_.moveFrom(*prepared);
                       });
    }

    template <bool ReadOnly>
    [[nodiscard]] HostResult<void> copyFrom(const HostObjectArgument<T, ReadOnly>& source) noexcept
        requires T::kImmutable
    {
        return prepare(thread_ == source.thread_ && &binding_.domain == &source.binding_.domain &&
                           binding_.type == source.binding_.type,
                       [&]() noexcept
                       {
                           // Read mutable source state only after prepare has
                           // admitted this thread and the shared slot authority.
                           if (source.closed_ || !source.value_.value_.belongsTo(binding_.domain))
                           {
                               return std::expected<void, DiagnosticCode>(
                                   std::unexpected(DiagnosticCode::InternalFailure));
                           }
                           return value_.copyFrom(source.value_);
                       });
    }

    [[nodiscard]] HostResult<void> finish(const HostResult<void>& callback, T& destination) noexcept
    {
        if (thread_ != runtime::currentThreadIdentity())
        {
            return statusFailure(4);
        }
        if (finished_ || binding_.domain.execution.hostCallbackActive() || binding_.domain.execution.poisoned() ||
            !binding_.domain.memory.valid())
        {
            return internalFailure();
        }
        finished_ = true;
        if (!callback)
        {
            return std::unexpected(callback.error());
        }
        if (!written_)
        {
            return internalFailure();
        }
        const auto published = destination.moveFrom(value_);
        return published && binding_.domain.memory.valid() && !binding_.domain.execution.poisoned() ? HostResult<void>{}
                                                                                                    : internalFailure();
    }

private:
    template <typename, typename, bool> friend class HostObjectReference;
    HostObjectBinding binding_;
    const std::uint64_t thread_;
    T value_;
    bool written_ = false;
    bool finished_ = false;

    template <typename Producer>
    [[nodiscard]] HostResult<void> prepare(bool sameAuthority, Producer&& producer) noexcept
    {
        static_assert(noexcept(producer()));
        if (thread_ != runtime::currentThreadIdentity() || !sameAuthority)
        {
            return statusFailure(4);
        }
        if (thread_ == 0 || finished_ || !binding_.valid() || !binding_.domain.memory.valid() ||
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
        const auto prepared = producer();
        if (prepared)
        {
            written_ = true;
        }
        const bool restored = callback.restore();
        binding_.domain.execution.endHelper();
        if (!restored || binding_.domain.execution.poisoned() || !binding_.domain.memory.valid() ||
            binding_.domain.table.poisoned())
        {
            return internalFailure();
        }
        if (!prepared)
        {
            switch (prepared.error())
            {
            case DiagnosticCode::ApiInvalidArgument:
                return statusFailure(1);
            case DiagnosticCode::ApiInvalidLifecycle:
                return statusFailure(4);
            case DiagnosticCode::OutOfMemory:
            case DiagnosticCode::ResourceLimitExceeded:
                return std::unexpected(HostFailure{8, prepared.error()});
            default:
                return internalFailure();
            }
        }
        return {};
    }

    [[nodiscard]] static HostResult<void> statusFailure(std::int32_t status) noexcept
    {
        return std::unexpected(HostFailure{status, hostInvocationDiagnosticCode(status)});
    }

    [[nodiscard]] HostResult<void> internalFailure() noexcept
    {
        binding_.domain.execution.poison();
        return statusFailure(9);
    }
};

}
