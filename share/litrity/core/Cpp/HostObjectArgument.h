#pragma once

#include "Cpp/HostObject.h"
#include "Runtime/ForeignCall.h"

namespace litrity::cpp_runtime
{

// Synchronous callback view. By-value inputs never permit replacing/consuming
// their carrier; opaque object access still follows its explicit permissions.
template <typename T, bool ReadOnly = false> class HostObjectArgument
{
public:
    HostObjectArgument(HostObjectBinding binding, const T& value) noexcept
        : binding_(binding)
        , value_(value)
        , thread_(runtime::currentThreadIdentity())
    {
    }

    HostObjectArgument(const HostObjectArgument&) = delete;
    HostObjectArgument& operator=(const HostObjectArgument&) = delete;

    template <typename Accessor>
    [[nodiscard]] HostResult<void> access(std::uint32_t permissions, Accessor&& accessor) noexcept
    {
        static_assert(std::same_as<std::invoke_result_t<Accessor, void*>, HostResult<void>>);
        if (thread_ != runtime::currentThreadIdentity())
        {
            return statusFailure(4);
        }
        if (thread_ == 0 || closed_ || !binding_.valid() || !binding_.domain.memory.valid() ||
            !value_.value_.belongsTo(binding_.domain) || !binding_.domain.execution.beginHelper())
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
        const auto result = [&]() noexcept -> HostResult<void>
        {
            if (permissions == 0 || (permissions & ~(runtime::kHostRead | runtime::kHostWrite)) != 0 ||
                ((ReadOnly || T::kImmutable) && (permissions & runtime::kHostWrite) != 0))
            {
                return statusFailure(1);
            }
            auto borrowed = value_.value_.borrow(binding_.domain.table, binding_.type, permissions, binding_.access);
            if (!borrowed)
            {
                switch (borrowed.error())
                {
                case runtime::HostObjectError::InternalFailure:
                    return internalFailure();
                case runtime::HostObjectError::ResourceLimit:
                    return std::unexpected(HostFailure{8, DiagnosticCode::ResourceLimitExceeded});
                case runtime::HostObjectError::WrongContext:
                case runtime::HostObjectError::WrongThread:
                case runtime::HostObjectError::WrongExecutor:
                case runtime::HostObjectError::BorrowConflict:
                    return statusFailure(4);
                default:
                    return statusFailure(1);
                }
            }
            // A scoped accessor is called by this helper's caller, whose current
            // floating state may differ from the outer language-entry snapshot.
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
        }();
        const bool restored = callback.restore();
        binding_.domain.execution.endHelper();
        if (!restored || binding_.domain.execution.poisoned() || !binding_.domain.memory.valid() ||
            binding_.domain.table.poisoned())
        {
            return internalFailure();
        }
        return result;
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
    template <typename> friend class HostObjectOutput;
    template <typename, typename, bool> friend class HostObjectReference;
    HostObjectBinding binding_;
    const T& value_;
    const std::uint64_t thread_;
    bool closed_ = false;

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
