#pragma once

#include "Diagnostics/HostInvocationDiagnostic.h"
#include "Interop/HostEffects.h"
#include "Runtime/FloatingEnvironment.h"
#include "Runtime/ForeignCall.h"
#include "Runtime/ThreadIdentity.h"

#include <concepts>
#include <expected>
#include <optional>
#include <type_traits>
#include <utility>

namespace litrity::cpp_runtime
{

// Private adapter result. The foreign status stays distinct from its diagnostic;
// status 8 additionally distinguishes explicit resource denial from host OOM.
struct HostFailure
{
    std::int32_t status;
    DiagnosticCode code;
};

template <typename T> using HostResult = std::expected<T, HostFailure>;

// Private serialized foreign-call admission. A boundary is never
// shared concurrently. Logical Worker dispatch may use the caller's serialized
// scheduler; physical workers require independent boundary/environment state.
class HostBoundary
{
public:
    HostBoundary() = default;
    HostBoundary(const HostBoundary&) = delete;
    HostBoundary& operator=(const HostBoundary&) = delete;

    [[nodiscard]] bool poisoned() const noexcept
    {
        return poisoned_;
    }

    [[nodiscard]] const bool* poisonFlag() const noexcept
    {
        return &poisoned_;
    }

    [[nodiscard]] bool active() const noexcept
    {
        return active_;
    }

    // The adapter also poisons on invalid returned carrier/type or publication.
    void poison() noexcept
    {
        poisoned_ = true;
    }

    // Call before adapter argument preparation; invoke checks again immediately
    // before foreign entry, including poison caused by an allocator callback.
    template <interop::HostExecutor Executor>
    [[nodiscard]] std::int32_t executionStatus(std::uint64_t mainThread,
                                               interop::HostExecutor available = interop::HostExecutor::Caller,
                                               bool concurrentSafe = false) const noexcept
    {
        static_assert(Executor == interop::HostExecutor::Caller || Executor == interop::HostExecutor::Main ||
                      Executor == interop::HostExecutor::Worker || Executor == interop::HostExecutor::Blocking);
        if (poisoned_ || active_)
        {
            return 9;
        }
        if constexpr (Executor == interop::HostExecutor::Worker || Executor == interop::HostExecutor::Blocking)
        {
            return available == Executor && concurrentSafe ? 0 : 4;
        }
        else
        {
            if (available != interop::HostExecutor::Caller)
            {
                return 4;
            }
            if constexpr (Executor == interop::HostExecutor::Main)
            {
                if (mainThread == 0 || mainThread != runtime::currentThreadIdentity())
                {
                    return 4;
                }
            }
            return 0;
        }
    }

    template <interop::HostExecutor Executor, bool PreservesEnvironment = false, typename Callable>
    [[nodiscard]] auto invoke(const runtime::FloatingEnvironment& host,
                              std::uint64_t mainThread,
                              Callable&& callable,
                              interop::HostExecutor available = interop::HostExecutor::Caller,
                              bool concurrentSafe = false,
                              bool inCallerEnvironment = false) noexcept
    {
        return invokeBound<Executor, PreservesEnvironment>(
            &host, mainThread, std::forward<Callable>(callable), available, concurrentSafe, inCallerEnvironment);
    }

    // Only the generated nonthrowing integer leaf can enter without a snapshot.
    // Admission, callback activity, poison and result validation still apply.
    template <typename Callable>
    [[nodiscard]] auto invokeIntegerLeaf(Callable&& callable, interop::HostExecutor available) noexcept
    {
        static_assert(std::is_nothrow_invocable_v<Callable>);
        return invokeBound<interop::HostExecutor::Caller, true>(
            nullptr, 0, std::forward<Callable>(callable), available, false, true);
    }

private:
    friend class HostExecution;

    template <typename Body> [[nodiscard]] auto withVerifiedIntegerLeaves(bool verifiedScope, Body& body) noexcept
    {
        static_assert(noexcept(body.template operator()<true>()) && noexcept(body.template operator()<false>()));
        if (!verifiedScope || executionStatus<interop::HostExecutor::Caller>(0) != 0)
        {
            return body.template operator()<false>();
        }
        // Keep the boundary active even between calls. The certified body can
        // neither reenter this instance nor observe callback state between leaves.
        active_ = true;
        auto result = body.template operator()<true>();
        active_ = false;
        return result;
    }

    template <interop::HostExecutor Executor, bool PreservesEnvironment, typename Callable>
    [[nodiscard]] auto invokeBound(const runtime::FloatingEnvironment* host,
                                   std::uint64_t mainThread,
                                   Callable&& callable,
                                   interop::HostExecutor available,
                                   bool concurrentSafe,
                                   bool inCallerEnvironment) noexcept
    {
        static_assert(Executor == interop::HostExecutor::Caller || Executor == interop::HostExecutor::Main ||
                      Executor == interop::HostExecutor::Worker || Executor == interop::HostExecutor::Blocking);
        using Result = std::invoke_result_t<Callable>;
        static_assert(std::same_as<typename Result::error_type, HostFailure>);
        // Managed carriers must be validated/published by the adapter while the
        // instance is alive, not returned as unpinned owners through this leaf.
        static_assert(std::is_void_v<typename Result::value_type> ||
                      std::is_trivially_copyable_v<typename Result::value_type>);
        const auto status = executionStatus<Executor>(mainThread, available, concurrentSafe);
        if (status == 9)
        {
            return internalFailure<Result>();
        }
        if (status != 0)
        {
            return Result(std::unexpected(HostFailure{status, hostInvocationDiagnosticCode(status)}));
        }
        active_ = true;
        // The compiler-proved integer body resumes in this same environment.
        // A separately supplied native implementation can still change it.
        if (inCallerEnvironment)
        {
            return dispatch<PreservesEnvironment>(host, true, std::forward<Callable>(callable));
        }
        runtime::FloatingEnvironment suspended;
        const bool captured = suspended.capture();
        const bool sharedEnvironment = captured && suspended.matches(*host);
        if (!captured || (!sharedEnvironment && !host->restore()))
        {
            static_cast<void>(suspended.restore());
            active_ = false;
            return internalFailure<Result>();
        }
        return dispatch<false>(&suspended, sharedEnvironment, std::forward<Callable>(callable));
    }

    template <bool PreservesEnvironment, typename Callable>
    [[nodiscard]] auto dispatch(const runtime::FloatingEnvironment* suspended,
                                bool sharedEnvironment,
                                Callable&& callable) noexcept -> std::invoke_result_t<Callable>
    {
        using Result = std::invoke_result_t<Callable>;
        auto result = [&]() noexcept -> Result
        {
            if constexpr (std::is_nothrow_invocable_v<Callable>)
            {
                return std::forward<Callable>(callable)();
            }
            else
            {
                std::optional<Result> returned;
                if (!runtime::callForeign(
                        [&]
                        {
                            returned.emplace(std::forward<Callable>(callable)());
                        }))
                {
                    return internalFailure<Result>();
                }
                return std::move(*returned);
            }
        }();
        // Only normal completion of a proven leaf in the caller environment
        // skips this step. Every exceptional or opaque exit retains isolation.
        const bool restored = (PreservesEnvironment && result.has_value()) ||
                              (suspended && (sharedEnvironment ? restoreShared(*suspended) : suspended->restore()));
        active_ = false;
        // An explicit fatal status or a malformed failure makes poison sticky.
        if (!restored || poisoned_ || (!result && !operationalFailure(result.error())))
        {
            return internalFailure<Result>();
        }
        return result;
    }

    [[nodiscard]] bool restoreShared(const runtime::FloatingEnvironment& suspended) noexcept
    {
        if constexpr (std::has_unique_object_representations_v<std::fenv_t>)
        {
            // After two consecutive mismatches, restore directly for seven calls,
            // then sample again. The hint only chooses how to restore this snapshot.
            if (restoreCountdown_ > 1)
            {
                --restoreCountdown_;
            }
            else if (suspended.isCurrent())
            {
                restoreCountdown_ = 0;
                return true;
            }
            else
            {
                restoreCountdown_ = restoreCountdown_ == 0 ? 1 : 8;
            }
        }
        return suspended.restore();
    }

    std::uint8_t restoreCountdown_ = 0;
    bool active_ = false;
    bool poisoned_ = false;

    [[nodiscard]] static bool operationalFailure(HostFailure failure) noexcept
    {
        if (failure.status < 1 || failure.status > 8)
        {
            return false;
        }
        return failure.code == hostInvocationDiagnosticCode(failure.status) ||
               (failure.status == 8 && failure.code == DiagnosticCode::ResourceLimitExceeded);
    }

    template <typename Result> [[nodiscard]] Result internalFailure() noexcept
    {
        poisoned_ = true;
        return std::unexpected(HostFailure{9, DiagnosticCode::InternalFailure});
    }
};

}
