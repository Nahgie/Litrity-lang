#pragma once

#include "Cpp/ScalarRuntime.h"

#include <optional>

namespace litrity::cpp_runtime
{

// Every i32, including INT32_MIN, has a distinct sign-extended representation.
// A declined projection can travel in that same register without a second tag.
class BoundedI32
{
public:
    constexpr BoundedI32() noexcept = default;

    constexpr BoundedI32(std::int32_t value) noexcept
        : value_(value)
    {
    }

    [[nodiscard]] constexpr explicit operator bool() const noexcept
    {
        return value_ != kDeclined;
    }

    [[nodiscard]] constexpr std::int32_t operator*() const noexcept
    {
        return static_cast<std::int32_t>(value_);
    }

private:
    static constexpr auto kDeclined = std::numeric_limits<std::int64_t>::min();
    std::int64_t value_ = kDeclined;
};

// Every valid root admits at least one level. Zero rejects every certified
// positive frame charge, including when execution work must be metered.
[[nodiscard]] constexpr std::uint64_t unmeteredRootStackBytes(runtime::CallLimits limits,
                                                              std::uint64_t maximumWork) noexcept
{
    if (maximumWork != 0 || !limits.valid())
    {
        return 0;
    }
    return limits.maximumStackBytes == 0 ? std::numeric_limits<std::uint64_t>::max() : limits.maximumStackBytes;
}

// Private synchronous engine admission, like VmExecutionSession. This guard
// neither publishes a public handle nor authorizes concurrent access.
class InstanceAdmission
{
public:
    [[nodiscard]] DiagnosticCode beginInitialization() noexcept
    {
        return begin(Phase::Fresh);
    }

    void endInitialization(bool succeeded) noexcept
    {
        phase_ = succeeded ? Phase::Ready : Phase::Unavailable;
    }

    [[nodiscard]] DiagnosticCode beginInvocation() noexcept
    {
        return begin(Phase::Ready);
    }

    void endInvocation() noexcept
    {
        phase_ = Phase::Ready;
    }

    template <typename Cleanup> [[nodiscard]] auto close(Cleanup&& cleanup) noexcept
    {
        return closeIf([]() noexcept { return true; }, std::forward<Cleanup>(cleanup));
    }

    template <typename Check, typename Cleanup> [[nodiscard]] auto closeIf(Check&& check, Cleanup&& cleanup) noexcept
    {
        using Result = std::invoke_result_t<Cleanup>;
        static_assert(std::is_nothrow_invocable_r_v<bool, Check> && std::is_nothrow_invocable_v<Cleanup>);
        static_assert(std::same_as<Result, std::expected<void, Failure>>);
        if (phase_ == Phase::Active)
        {
            return Result(std::unexpected(Failure{DiagnosticCode::ApiBusyOrReentrant, {}, 0}));
        }
        // Keep Active through preflight and cleanup, including reentrant deallocation.
        const auto previous = std::exchange(phase_, Phase::Active);
        if (!std::forward<Check>(check)())
        {
            // Failed preflight must leave the previous lifecycle intact.
            phase_ = previous;
            return Result(std::unexpected(Failure{DiagnosticCode::ApiInvalidLifecycle, {}, 0}));
        }
        auto result = std::forward<Cleanup>(cleanup)();
        phase_ = Phase::Unavailable;
        return result;
    }

private:
    enum class Phase : std::uint8_t
    {
        Fresh,
        Ready,
        Active,
        Unavailable,
    };

    [[nodiscard]] DiagnosticCode begin(Phase expected) noexcept
    {
        if (phase_ != expected)
        {
            return phase_ == Phase::Active ? DiagnosticCode::ApiBusyOrReentrant : DiagnosticCode::ApiInvalidLifecycle;
        }
        phase_ = Phase::Active;
        return DiagnosticCode::None;
    }

    Phase phase_ = Phase::Fresh;
};

// The callback is a generated adapter, not a source-language function value.
// It marshals managed results while their instance remains alive. Only plain
// values/status may leave this private boundary; payload pinning is an ABI task.
template <bool KnownUnmetered = false, typename State, typename Callable>
[[nodiscard]] auto invokeInstance(State& state, Callable&& callable) noexcept
{
    using Result = decltype(callable.template operator()<false>(state));
    static_assert(std::same_as<Result, decltype(callable.template operator()<true>(state))>);
    static_assert(std::is_void_v<typename Result::value_type> ||
                  std::is_trivially_copyable_v<typename Result::value_type>);
    static_assert(noexcept(callable.template operator()<false>(state)) &&
                  noexcept(callable.template operator()<true>(state)));
    if (!state.invocation.idle())
    {
        return Result(std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0}));
    }
    if constexpr (KnownUnmetered)
    {
        // Only a factory-certified adapter selects this path. Reject a stale
        // certificate before resetting credit or executing either body.
        if (state.invocation.metered())
        {
            return Result(std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0}));
        }
    }
    else if (state.invocation.metered())
    {
        state.invocation.resetWork();
        return callable.template operator()<true>(state);
    }
    return callable.template operator()<false>(state);
}

// The typed callable has released every task slot before scheduler reclamation.
// Retained public-library fatal state belongs to LibraryInstance, outside this
// private invocation channel, and is never cleared by this helper.
template <bool KnownUnmetered = false, typename State, typename Callable>
[[nodiscard]] auto invokeScheduledInstance(State& state, Callable&& callable) noexcept
{
    using Result = decltype(invokeInstance<KnownUnmetered>(state, std::forward<Callable>(callable)));
    const auto started = state.tasks.beginInvocation();
    if (started != DiagnosticCode::None)
    {
        return Result(std::unexpected(state.tasks.invocationFailure(started)));
    }
    const auto result = invokeInstance<KnownUnmetered>(state, std::forward<Callable>(callable));
    // Teardown still poisons damaged storage and rejects later admission. Its
    // secondary failure must not erase the body's first diagnostic or location.
    if (!state.tasks.endInvocation(result.has_value()) && result)
    {
        return Result(std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0}));
    }
    return result;
}

}
