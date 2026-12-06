#pragma once

#include "Cpp/ScalarRuntime.h"

#include <atomic>
#include <new>
#include <optional>

namespace litrity::cpp_runtime
{

// Private adapter transport, not a public VM/lookup/value API. An ordinary
// language bool is the expected value; none of these errors becomes false.
enum class LibraryFailureKind : std::uint8_t
{
    Boundary,
    Fatal,
    Disabled,
    Busy,
    InvalidLifecycle,
};

struct LibraryFailure
{
    LibraryFailureKind kind;
    Failure diagnostic;
    std::int32_t foreignStatus = 0;
};

// One generated library object owns one engine. Only a root call obtains a
// strong lease; generated function calls continue using the existing cheap
// State reference. Selected async adapters wait inside this synchronous boundary;
// engine invocation joins every task before the lease or borrowed inputs end.
// No public task handle or independently live queue escapes an invocation.
// Callers must keep the outer object alive through entry;
// after admission the lease protects engine state even if the owner retires.
template <typename Engine> class LibraryInstance
{
private:
    // The low bits hold the phase, owner and immutable allocation policy.
    // Lease arithmetic preserves all three, including concurrent retirement.
    static constexpr auto kPhaseMask = std::size_t{3};
    static constexpr auto kOwnerPresent = std::size_t{4};
    static constexpr auto kRestrictedMemory = std::size_t{8};
    static constexpr auto kOneLease = std::size_t{16};

    enum class Phase : std::size_t
    {
        Ready = 0,
        Fresh = 1,
        Disabled = 2,
        Active = 3,
    };

    static constexpr auto kComplete =
        kOneLease + static_cast<std::size_t>(Phase::Active) - static_cast<std::size_t>(Phase::Ready);

    class Control
    {
    public:
        template <typename... Arguments>
        explicit Control(Arguments&&... arguments) noexcept
            : engine(std::forward<Arguments>(arguments)...)
        {
            static_assert(std::is_nothrow_constructible_v<Engine, Arguments...>);
            if constexpr (requires { engine.hasStandardUnboundedUpstream(); })
            {
                if (!engine.hasStandardUnboundedUpstream())
                {
                    state.store(static_cast<std::size_t>(Phase::Fresh) + kOwnerPresent + kOneLease + kRestrictedMemory,
                                std::memory_order_relaxed);
                }
            }
        }

        // Phase, retirement and leases share one modification order. The owner
        // starts as the only lease. No runtime store may discard a concurrent RMW.
        std::atomic<std::size_t> state{static_cast<std::size_t>(Phase::Fresh) + kOwnerPresent + kOneLease};
        std::optional<LibraryFailure> failure;
        Engine engine;
    };

    static void destroy(Control* control) noexcept
    {
        delete control;
    }

    static void completeInvocation(Control& control) noexcept
    {
        if (control.state.fetch_sub(kComplete, std::memory_order_acq_rel) < 2 * kOneLease) [[unlikely]]
        {
            static constinit auto* const volatile retire = &destroy;
            retire(&control);
        }
    }

    class Lease
    {
    public:
        explicit Lease(Control& control, std::size_t snapshot, std::size_t completion) noexcept
            : control_(control)
            , snapshot_(snapshot)
            , completion_(completion)
        {
        }

        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;

        ~Lease()
        {
            // This is the last control access. The engine body and its local
            // result have finished cleanup before the phase is published.
            if (completion_ == kComplete)
            {
                // A retired owner with no readers leaves exactly one Active lease.
                completeInvocation(control_);
            }
            else if (control_.state.fetch_sub(completion_, std::memory_order_acq_rel) < 2 * kOneLease) [[unlikely]]
            {
                destroy(&control_);
            }
        }

        [[nodiscard]] Phase phase() const noexcept
        {
            return static_cast<Phase>(snapshot_ & kPhaseMask);
        }

        [[nodiscard]] bool retired() const noexcept
        {
            return (snapshot_ & kOwnerPresent) == 0;
        }

        void disable() noexcept
        {
            completion_ =
                kOneLease + static_cast<std::size_t>(Phase::Active) - static_cast<std::size_t>(Phase::Disabled);
        }

    private:
        Control& control_;
        std::size_t snapshot_;
        std::size_t completion_;
    };

    [[nodiscard]] static std::optional<LibraryFailure> enter(Control* control, Phase expected) noexcept
    {
        if (!control)
        {
            return LibraryFailure{LibraryFailureKind::InvalidLifecycle, {DiagnosticCode::ApiInvalidLifecycle, {}, 0}};
        }
        auto state = kOwnerPresent + kOneLease + static_cast<std::size_t>(expected);
        constexpr auto active = kOwnerPresent + 2 * kOneLease + static_cast<std::size_t>(Phase::Active);
        if (control->state.compare_exchange_strong(state, active, std::memory_order_acquire, std::memory_order_relaxed))
        {
            return {};
        }
        static constinit auto* const volatile fallback = &acquireObserved<true>;
        const auto observed = fallback(control, state, expected);
        if (!observed)
        {
            return observed.error();
        }
        return {};
    }

    template <bool Enter>
    [[nodiscard]] static std::expected<std::size_t, LibraryFailure>
    acquireObserved(Control* control, std::size_t state, Phase expected) noexcept
    {
        const auto expectedFlags = kOwnerPresent | static_cast<std::size_t>(expected);
        for (;;)
        {
            // Exhaustion precedes even retained-fatal and retired-state errors,
            // matching the former retain-before-phase-check ordering.
            if (state > std::numeric_limits<std::size_t>::max() - kOneLease)
            {
                return std::unexpected(
                    LibraryFailure{LibraryFailureKind::Busy, {DiagnosticCode::ResourceLimitExceeded, {}, 0}});
            }
            const bool admitted = Enter && (state & (kOwnerPresent | kPhaseMask)) == expectedFlags;
            const auto phaseDelta = static_cast<std::size_t>(Phase::Active) - static_cast<std::size_t>(expected);
            const auto next = state + kOneLease + (admitted ? phaseDelta : 0);
            if (control->state.compare_exchange_weak(state, next, std::memory_order_acquire, std::memory_order_relaxed))
            {
                // Acquire sees engine/failure publication from an earlier
                // release RMW, including its intervening RMW release sequence.
                if constexpr (Enter)
                {
                    if (!admitted)
                    {
                        const Lease lease(*control, state, kOneLease);
                        return std::unexpected(rejectedAdmission(*control, lease));
                    }
                }
                // The synchronous caller adopts this counted lease before any callback.
                return state;
            }
        }
    }

    [[nodiscard]] static LibraryFailure rejectedAdmission(const Control& control, const Lease& lease) noexcept
    {
        // A retained fatal takes precedence over retirement; retirement in turn
        // takes precedence over Busy. The acquired lease protects the diagnostic.
        if (lease.phase() == Phase::Disabled)
        {
            auto failure = *control.failure;
            failure.kind = LibraryFailureKind::Disabled;
            return failure;
        }
        if (!lease.retired() && lease.phase() == Phase::Active)
        {
            return {LibraryFailureKind::Busy, {DiagnosticCode::ApiBusyOrReentrant, {}, 0}};
        }
        return {LibraryFailureKind::InvalidLifecycle, {DiagnosticCode::ApiInvalidLifecycle, {}, 0}};
    }

public:
    template <typename... Arguments>
    [[nodiscard]] static std::expected<LibraryInstance, Failure> create(Arguments&&... arguments) noexcept
    {
        try
        {
            // One coallocation per object. No allocation on admission, failure,
            // diagnostic query or recurring calls. Never expose this STL layout.
            return LibraryInstance(new Control(std::forward<Arguments>(arguments)...));
        }
        catch (const std::bad_alloc&)
        {
            return std::unexpected(Failure{DiagnosticCode::OutOfMemory, {}, 0});
        }
        catch (...)
        {
            return std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0});
        }
    }

    template <typename... Arguments>
    [[nodiscard]] static std::expected<LibraryInstance, LibraryFailure>
    createInitialized(Arguments&&... arguments) noexcept
    {
        auto owner = create(std::forward<Arguments>(arguments)...);
        if (!owner)
        {
            const auto kind = owner.error().code == DiagnosticCode::OutOfMemory ? LibraryFailureKind::Boundary
                                                                                : LibraryFailureKind::Fatal;
            return std::unexpected(LibraryFailure{kind, owner.error()});
        }
        // Only this local owner can reach the new control until it is returned.
        // Initialization and its callbacks therefore need no admission lease.
        static_assert(noexcept(owner->control_->engine.initialize()));
        const auto initialized = owner->control_->engine.initialize();
        if (!initialized)
        {
            const auto& error = initialized.error();
            LibraryFailure failure{LibraryFailureKind::Fatal, {error.code, error.location, error.function}};
            if constexpr (requires { error.hostStatus; })
            {
                failure.foreignStatus = error.hostStatus;
            }
            // The unpublished owner retires before the caller receives failure.
            // No diagnostic reader can observe this control's discarded phase.
            return std::unexpected(failure);
        }
        // Publication follows the completed initializer. Normal entry retains
        // its acquire/release protocol after this sole-owner construction state.
        constexpr auto readyOwner = static_cast<std::size_t>(Phase::Ready) + kOwnerPresent + kOneLease;
        const auto policy = owner->control_->state.load(std::memory_order_relaxed) & kRestrictedMemory;
        owner->control_->state.store(readyOwner + policy, std::memory_order_relaxed);
        return std::move(*owner);
    }

    LibraryInstance(const LibraryInstance&) = delete;
    LibraryInstance& operator=(const LibraryInstance&) = delete;

    LibraryInstance(LibraryInstance&& other) noexcept
        : control_(std::exchange(other.control_, nullptr))
    {
    }

    LibraryInstance& operator=(LibraryInstance&&) = delete;

    ~LibraryInstance()
    {
        // Skip retirement after the factory has transferred this ownership.
        if (control_ != nullptr)
        {
            retire(std::exchange(control_, nullptr));
        }
    }

    // Compiler-owned bridge for a dedicated generated object. Only its private
    // pointer crosses the header; no STL carrier or second wrapper allocation.
    // releaseOwnership transfers the existing owner reference exactly once.
    [[nodiscard]] void* releaseOwnership() noexcept
    {
        return std::exchange(control_, nullptr);
    }

    static void retire(void* handle) noexcept
    {
        auto* control = static_cast<Control*>(handle);
        if (control)
        {
            // The sole owner retires exactly once. Preserve phase and other
            // leases while dropping ownership; the final release alone deletes.
            if (control->state.fetch_sub(kOneLease + kOwnerPresent, std::memory_order_acq_rel) < 2 * kOneLease)
            {
                delete control;
            }
        }
    }

    class View
    {
    public:
        // Only a generated, factory-certified call whose complete result is a
        // constant and whose body has no observable work may finish here.
        // This load is both admission and completion. Through it the caller
        // owns the outer object; after it only caller-owned output is touched.
        // Any other snapshot goes through ordinary counted admission.
        [[nodiscard]] bool tryCompleteConstantInvocation() const noexcept
        {
            constexpr auto readyOwner = static_cast<std::size_t>(Phase::Ready) + kOwnerPresent + kOneLease;
            return control_ && (control_->state.load(std::memory_order_acquire) & ~kRestrictedMemory) == readyOwner;
        }

        // A single snapshot admits a ready standard domain and completes a
        // compiler-certified caller-owned result. No engine state is read after it.
        [[nodiscard]] bool tryCompleteLocalInvocation() const noexcept
            requires requires(const Engine& engine) { engine.hasStandardUnboundedUpstream(); }
        {
            constexpr auto readyOwner = static_cast<std::size_t>(Phase::Ready) + kOwnerPresent + kOneLease;
            return control_ && control_->state.load(std::memory_order_acquire) == readyOwner;
        }

        // A closed, total operation on caller-owned integers has no observable
        // frame or domain effects. Unlike a constant result, its loops span
        // a real invocation: retain the control and publish Active throughout.
        template <Integer T, typename Callable>
        [[nodiscard]] bool tryInvokeLocal(Callable&& callable, T& output) const noexcept
            requires requires(const Engine& engine) { engine.hasStandardUnboundedUpstream(); }
        {
            static_assert(std::is_nothrow_invocable_r_v<T, Callable>);
            constexpr auto ready = static_cast<std::size_t>(Phase::Ready) + kOwnerPresent + kOneLease;
            constexpr auto active = static_cast<std::size_t>(Phase::Active) + kOwnerPresent + 2 * kOneLease;
            static_assert(active - ready == kComplete);
            auto observed = ready;
            auto* control = control_;
            if (!control ||
                !control->state.compare_exchange_strong(
                    observed, active, std::memory_order_acquire, std::memory_order_relaxed))
            {
                return false;
            }
            const T result = std::forward<Callable>(callable)();
            // Finish the counted invocation before publishing output. Retirement
            // leaves zero after this subtraction only when the active call held the last lease.
            completeInvocation(*control);
            output = result;
            return true;
        }

        [[nodiscard]] std::expected<void, LibraryFailure> initialize() noexcept
        {
            return execute(control_,
                           true,
                           [](Engine& engine) noexcept
                           {
                               return engine.initialize();
                           });
        }

        // A certified scalar is held locally through release of the active lease.
        // A declined shortcut completes the ordinary invocation under that same lease.
        template <bool CanonicalEnvironment, bool KnownUnmetered, typename Callable, typename Success, typename Failure>
        [[nodiscard]] auto dispatchBounded(const Callable& call, const Success& publish, const Failure& reject) noexcept
            -> std::invoke_result_t<const Success&, std::int32_t>
        {
            using Result = std::invoke_result_t<const Success&, std::int32_t>;
            static_assert(std::is_nothrow_invocable_r_v<Result, const Success&, std::int32_t>);
            static_assert(std::is_nothrow_invocable_r_v<Result, const Failure&, const LibraryFailure&>);
            if constexpr (KnownUnmetered && requires(Engine& engine) { engine.tryBounded(call); })
            {
                auto* control = control_;
                static_assert(noexcept(control->engine.tryBounded(call)));
                auto observed = kOwnerPresent + kOneLease + static_cast<std::size_t>(Phase::Ready);
                constexpr auto active = kOwnerPresent + 2 * kOneLease + static_cast<std::size_t>(Phase::Active);
                static constinit auto* const volatile fallback =
                    &finishBounded<CanonicalEnvironment, Callable, Success, Failure>;
                if (!control || !control->state.compare_exchange_strong(
                                    observed, active, std::memory_order_acquire, std::memory_order_relaxed))
                    [[unlikely]]
                {
                    return fallback(control, observed, false, call, publish, reject);
                }
                const auto value = [&]() noexcept
                {
                    if constexpr (requires { control->engine.tryShortProjection(call); })
                    {
                        return control->engine.tryShortProjection(call);
                    }
                    else
                    {
                        return control->engine.tryBounded(call);
                    }
                }();
                if (value)
                {
                    const std::int32_t scalar = *value;
                    completeInvocation(*control);
                    return publish(scalar);
                }
                return fallback(control, observed, true, call, publish, reject);
            }
            else
            {
                const auto result = invoke<CanonicalEnvironment, KnownUnmetered>(call);
                if (!result)
                {
                    return reject(result.error());
                }
                return publish(*result);
            }
        }

        template <bool CanonicalEnvironment, bool KnownUnmetered, typename Callable, Integer T>
        [[nodiscard]] std::optional<LibraryFailure> invokeBounded(const Callable& call, T& output) noexcept
        {
            return dispatchBounded<CanonicalEnvironment, KnownUnmetered, const Callable&>(
                call,
                [&output](std::int32_t scalar) noexcept -> std::optional<LibraryFailure>
                {
                    output = scalar;
                    return {};
                },
                [](const LibraryFailure& failure) noexcept -> std::optional<LibraryFailure>
                {
                    return failure;
                });
        }

        template <bool CanonicalEnvironment = true, bool KnownUnmetered = false, typename Callable>
        [[nodiscard]] auto invoke(Callable&& callable) noexcept
        {
            return execute(control_,
                           false,
                           [&callable](Engine& engine) noexcept
                           {
                               if constexpr (KnownUnmetered)
                               {
                                   return engine.template invoke<CanonicalEnvironment, true>(
                                       std::forward<Callable>(callable));
                               }
                               else if constexpr (CanonicalEnvironment)
                               {
                                   return engine.invoke(std::forward<Callable>(callable));
                               }
                               else
                               {
                                   return engine.template invoke<false>(std::forward<Callable>(callable));
                               }
                           });
        }

        [[nodiscard]] std::optional<LibraryFailure> diagnostic() const noexcept
        {
            if (!control_)
            {
                return {};
            }
            const auto snapshot =
                acquireObserved<false>(control_, control_->state.load(std::memory_order_relaxed), Phase::Fresh);
            if (!snapshot)
            {
                return snapshot.error();
            }
            // Active may be writing failure. Only an acquired Disabled
            // snapshot makes that immutable publication safe to read.
            const Lease lease(*control_, *snapshot, kOneLease);
            return lease.phase() == Phase::Disabled ? control_->failure : std::nullopt;
        }

    private:
        friend class LibraryInstance;

        explicit View(Control* control) noexcept
            : control_(control)
        {
        }

        Control* control_;
    };

    [[nodiscard]] static View borrow(void* handle) noexcept
    {
        return View(static_cast<Control*>(handle));
    }

    [[nodiscard]] std::expected<void, LibraryFailure> initialize() noexcept
    {
        return borrow(control_).initialize();
    }

    template <bool CanonicalEnvironment = true, bool KnownUnmetered = false, typename Callable>
    [[nodiscard]] auto invoke(Callable&& callable) noexcept
    {
        // execute owns its lease before entering user/foreign code. This method
        // must not touch this or its members after that point.
        return borrow(control_).template invoke<CanonicalEnvironment, KnownUnmetered>(std::forward<Callable>(callable));
    }

    [[nodiscard]] std::optional<LibraryFailure> diagnostic() const noexcept
    {
        return borrow(control_).diagnostic();
    }

private:
    explicit LibraryInstance(Control* control) noexcept
        : control_(control)
    {
    }

    template <typename Error>
    [[nodiscard]] static LibraryFailure retainFatal(Control& control, Lease& lease, const Error& error) noexcept
    {
        LibraryFailure failure{LibraryFailureKind::Fatal, {error.code, error.location, error.function}};
        if constexpr (requires { error.hostStatus; })
        {
            failure.foreignStatus = error.hostStatus;
        }
        control.failure = failure;
        lease.disable();
        return failure;
    }

    template <bool CanonicalEnvironment, typename Callable, Integer T>
    [[nodiscard]] static std::optional<LibraryFailure>
    ordinaryBounded(Control& control, const Callable& call, T& output) noexcept
    {
        T scalar;
        {
            Lease lease(control, kOwnerPresent, kComplete);
            const auto result = control.engine.template invoke<CanonicalEnvironment, true>(
                [&call]<bool Metered>(auto& state) noexcept
                {
                    return call.template operator()<Metered>(state);
                });
            if (!result)
            {
                return retainFatal(control, lease, result.error());
            }
            scalar = *result;
        }
        output = scalar;
        return {};
    }

    // The generated public adapter passes a small aggregate of by-value integer arguments.
    // Passing it by value here lets the normal branch keep its arguments in registers.
    // Borrowed callables and larger captures keep their references on the fallback.
    template <typename T>
    using ColdArgument =
        std::conditional_t<std::is_trivially_copyable_v<T> && sizeof(T) <= 2 * sizeof(void*), T, const T&>;

    template <bool CanonicalEnvironment, typename Callable, typename Success, typename Failure>
    [[nodiscard]] static auto finishBounded(Control* control,
                                            std::size_t observed,
                                            bool admitted,
                                            ColdArgument<Callable> call,
                                            ColdArgument<Success> publish,
                                            ColdArgument<Failure> reject) noexcept
        -> std::invoke_result_t<const Success&, std::int32_t>
    {
        if (!control)
        {
            return reject(
                LibraryFailure{LibraryFailureKind::InvalidLifecycle, {DiagnosticCode::ApiInvalidLifecycle, {}, 0}});
        }
        if (!admitted)
        {
            const auto entry = acquireObserved<true>(control, observed, Phase::Ready);
            if (!entry)
            {
                return reject(entry.error());
            }
        }
        // A miss on the short period calculation still owns the original active lease.
        // Try the full checked projection before entering the ordinary execution frame.
        if constexpr (requires { control->engine.tryShortProjection(call); })
        {
            if (admitted)
            {
                if (const auto value = control->engine.tryBounded(call))
                {
                    const std::int32_t scalar = *value;
                    completeInvocation(*control);
                    return publish(scalar);
                }
            }
        }
        std::int32_t scalar;
        if (const auto failure = ordinaryBounded<CanonicalEnvironment>(*control, call, scalar))
        {
            return reject(*failure);
        }
        return publish(scalar);
    }

    template <typename Callable>
    [[nodiscard]] static auto execute(Control* control, bool initialize, Callable&& callable) noexcept
    {
        using BodyResult = std::invoke_result_t<Callable, Engine&>;
        using Value = typename BodyResult::value_type;
        using Result = std::expected<Value, LibraryFailure>;
        static_assert(std::is_nothrow_invocable_v<Callable, Engine&>);
        static_assert(std::is_void_v<Value> || std::is_trivially_copyable_v<Value>);
        const auto expected = initialize ? Phase::Fresh : Phase::Ready;
        if (const auto failure = enter(control, expected))
        {
            return Result(std::unexpected(*failure));
        }
        const auto admittedPhase = static_cast<std::size_t>(expected) + kOwnerPresent;
        Lease lease(*control, admittedPhase, kComplete);
        // The successful admission CAS already owns Active and a strong lease.
        // No synchronization spans generated/foreign execution or its cleanup.
        const auto result = std::forward<Callable>(callable)(control->engine);
        if (!result)
        {
            return Result(std::unexpected(retainFatal(*control, lease, result.error())));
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

    Control* control_ = nullptr;
};

}
