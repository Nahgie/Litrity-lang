#pragma once

#include "Cpp/HostBoundary.h"
#include "Cpp/ScalarRuntime.h"

namespace litrity::cpp_runtime
{

class HostEnvironmentScope;

enum class HostEnvironmentMode : std::uint8_t
{
    Suspended,
    Caller,
    VerifiedInteger
};

// Raw foreign status is published only at host-enabled roots. Ordinary generated
// bodies keep the common Failure representation and its original compiler lowering.
struct HostExecutionFailure
{
    HostExecutionFailure(const Failure& failure, std::int32_t status = 0) noexcept
        : code(failure.code)
        , location(failure.location)
        , function(failure.function)
        , hostStatus(status)
    {
    }

    DiagnosticCode code;
    Location location;
    std::uint32_t function;
    std::int32_t hostStatus;
};

// One serialized instance/context keeps poison across calls, while its borrowed
// floating snapshot is published only for the lifetime of an active root scope.
class HostExecution
{
public:
    using EnvironmentScope = HostEnvironmentScope;

    [[nodiscard]] bool hasEnvironment() const noexcept
    {
        return host_ != nullptr || mode_ == HostEnvironmentMode::VerifiedInteger;
    }

    // A joined child publishes its raw status with the first fatal diagnostic.
    // Only the root's serialized boundary imports it before exporting failure.
    void retainFailureStatus(std::int32_t status) noexcept
    {
        failureStatus_ = status;
        if (status == 9)
        {
            poison();
        }
    }

    [[nodiscard]] bool poisoned() const noexcept
    {
        return boundary_.poisoned();
    }

    // Borrowed only during serialized object admission. A foreign allocator
    // callback can poison the execution before the table accepts ownership.
    [[nodiscard]] const bool* poisonFlag() const noexcept
    {
        return boundary_.poisonFlag();
    }

    void poison() noexcept
    {
        boundary_.poison();
    }

    [[nodiscard]] bool hostCallbackActive() const noexcept
    {
        return hasEnvironment() && boundary_.active();
    }

    // One callback may expose several independent slots. Allocator/cleanup
    // reentry through any of them must not observe a partially updated owner.
    [[nodiscard]] bool beginHelper() noexcept
    {
        if (!hostCallbackActive() || helperActive_ || poisoned())
        {
            poison();
            return false;
        }
        helperActive_ = true;
        return true;
    }

    void endHelper() noexcept
    {
        helperActive_ = false;
    }

    [[nodiscard]] std::unexpected<Failure>
    failure(HostFailure cause, Location location, std::uint32_t function) noexcept
    {
        // A failed HostCall stops every enclosing generated body. One active
        // root therefore owns this status until it publishes the matching error.
        failureStatus_ = cause.status;
        return std::unexpected(Failure{cause.code, location, function});
    }

    [[nodiscard]] HostExecutionFailure exportFailure(const Failure& failure) const noexcept
    {
        // A cleanup violation can poison the domain after the body has already
        // failed. Keep its diagnostic and raw status, including an internal
        // failure without a foreign status. Poison remains independently sticky.
        return {failure, failureStatus_};
    }

    template <interop::HostExecutor Executor>
    [[nodiscard]] std::int32_t executionStatus(std::uint64_t mainThread,
                                               interop::HostExecutor available = interop::HostExecutor::Caller,
                                               bool concurrentSafe = false) const noexcept
    {
        return hasEnvironment() ? boundary_.executionStatus<Executor>(mainThread, available, concurrentSafe) : 9;
    }

    template <interop::HostExecutor Executor,
              bool IntegerNativeBody = false,
              bool PreservesEnvironment = false,
              typename Callable>
    [[nodiscard]] auto invoke(std::uint64_t mainThread,
                              Callable&& callable,
                              interop::HostExecutor available = interop::HostExecutor::Caller,
                              bool concurrentSafe = false) noexcept
    {
        using Result = std::invoke_result_t<Callable>;
        static_assert(!PreservesEnvironment || IntegerNativeBody);
        if (!host_)
        {
            if constexpr (Executor == interop::HostExecutor::Caller && PreservesEnvironment &&
                          std::is_nothrow_invocable_v<Callable>)
            {
                if (mode_ == HostEnvironmentMode::VerifiedInteger)
                {
                    return boundary_.invokeIntegerLeaf(std::forward<Callable>(callable), available);
                }
            }
            poison();
            return Result(std::unexpected(HostFailure{9, DiagnosticCode::InternalFailure}));
        }
        return boundary_.invoke<Executor, PreservesEnvironment>(*host_,
                                                                mainThread,
                                                                std::forward<Callable>(callable),
                                                                available,
                                                                concurrentSafe,
                                                                IntegerNativeBody &&
                                                                    mode_ == HostEnvironmentMode::Caller);
    }

    // The emitter selects this only for integer bodies without guest calls
    // whose actual native targets are all proven nonthrowing, callback-free leaves.
    template <typename Body> [[nodiscard]] auto withVerifiedIntegerLeaves(Body&& body) noexcept
    {
        return boundary_.withVerifiedIntegerLeaves(mode_ == HostEnvironmentMode::VerifiedInteger, body);
    }

private:
    friend class HostEnvironmentScope;
    HostBoundary boundary_;
    bool helperActive_ = false;
    HostEnvironmentMode mode_ = HostEnvironmentMode::Suspended;
    std::int32_t failureStatus_ = 0;
    const runtime::FloatingEnvironment* host_ = nullptr;
};

class HostEnvironmentScope
{
public:
    HostEnvironmentScope(HostExecution& execution,
                         const runtime::FloatingEnvironment* host,
                         HostEnvironmentMode mode = HostEnvironmentMode::Suspended) noexcept
        : execution_(execution)
    {
        if ((host == nullptr) != (mode == HostEnvironmentMode::VerifiedInteger) || execution.hasEnvironment() ||
            execution.poisoned())
        {
            execution.poison();
            return;
        }
        execution.host_ = host;
        execution.mode_ = mode;
        execution.failureStatus_ = 0;
        bound_ = true;
    }

    HostEnvironmentScope(const HostEnvironmentScope&) = delete;
    HostEnvironmentScope& operator=(const HostEnvironmentScope&) = delete;

    ~HostEnvironmentScope()
    {
        if (bound_)
        {
            execution_.host_ = nullptr;
            execution_.mode_ = HostEnvironmentMode::Suspended;
        }
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return bound_;
    }

private:
    HostExecution& execution_;
    bool bound_ = false;
};

template <typename Callable>
[[nodiscard]] auto withHostExecution(HostExecution& execution,
                                     const runtime::FloatingEnvironment* host,
                                     Callable&& callable,
                                     HostEnvironmentMode mode = HostEnvironmentMode::Suspended) noexcept
{
    static_assert(noexcept(callable()));
    using BodyResult = decltype(callable());
    using Value = typename BodyResult::value_type;
    using Result = std::expected<Value, HostExecutionFailure>;
    static_assert(std::same_as<typename BodyResult::error_type, Failure>);
    static_assert(std::is_void_v<Value> || std::is_trivially_copyable_v<Value>);
    HostEnvironmentScope scope(execution, host, mode);
    if (!scope.valid())
    {
        return Result(std::unexpected(HostExecutionFailure{Failure{DiagnosticCode::InternalFailure, {}, 0}, 9}));
    }
    const auto result = callable();
    if (!result)
    {
        return Result(std::unexpected(execution.exportFailure(result.error())));
    }
    if (execution.poisoned())
    {
        return Result(std::unexpected(HostExecutionFailure{Failure{DiagnosticCode::InternalFailure, {}, 0}, 9}));
    }
    if constexpr (std::is_void_v<Value>)
    {
        return Result{};
    }
    else
    {
        return Result{*result};
    }
}

// Integer-only roots with exclusively verified native targets cannot change the
// caller's environment, including on a guest trap. All other integer roots keep
// a snapshot for opaque callbacks and the final restoration attempt on failure.
template <bool AllNativeLeavesProven = false, typename Callable>
[[nodiscard]] auto withIntegerNativeExecution(HostExecution& execution, Callable&& callable) noexcept
{
    if constexpr (AllNativeLeavesProven)
    {
        return withHostExecution(execution, nullptr, callable, HostEnvironmentMode::VerifiedInteger);
    }
    else
    {
        runtime::FloatingEnvironment host;
        using Result = decltype(withHostExecution(execution, &host, callable));
        if (host.capture())
        {
            const auto result = withHostExecution(execution, &host, callable, HostEnvironmentMode::Caller);
            if (result || host.restore())
            {
                return result;
            }
        }
        return Result(std::unexpected(HostExecutionFailure{Failure{DiagnosticCode::InternalFailure, {}, 0}}));
    }
}

// Cold resolved tables own these immutable typed connections; the registration
// owner keeps userData alive. No function boxing or per-call signature lookup.
template <typename T, typename... Arguments> class HostFunction
{
public:
    using Callback = HostResult<T> (*)(void*, Arguments...) noexcept;

    explicit HostFunction(Callback callback = nullptr, void* userData = nullptr) noexcept
        : callback_(callback)
        , userData_(userData)
    {
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return callback_ != nullptr;
    }

    [[nodiscard]] HostResult<T> operator()(Arguments... arguments) const noexcept
    {
        static_assert((std::is_trivially_copyable_v<Arguments> && ...));
        if (!callback_)
        {
            return std::unexpected(HostFailure{9, DiagnosticCode::InternalFailure});
        }
        return callback_(userData_, arguments...);
    }

private:
    Callback callback_;
    void* userData_;
};

// Provider qualification covers its callback and all reachable user state.
// Keep this extra field out of Caller/Main tables. The immutable connection is
// rejected at root admission unless the provider explicitly grants qualification.
template <typename T, typename... Arguments> class ConcurrentHostFunction : public HostFunction<T, Arguments...>
{
    using Base = HostFunction<T, Arguments...>;

public:
    explicit ConcurrentHostFunction(typename Base::Callback callback = nullptr,
                                    void* userData = nullptr,
                                    bool concurrentSafe = false) noexcept
        : Base(callback, userData)
        , concurrentSafe_(concurrentSafe)
    {
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return Base::valid() && concurrentSafe_;
    }

    [[nodiscard]] bool concurrentSafe() const noexcept
    {
        return concurrentSafe_;
    }

private:
    bool concurrentSafe_;
};

}
