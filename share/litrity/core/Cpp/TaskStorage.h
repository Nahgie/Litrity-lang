#pragma once

#include "Cpp/ExecutionFrame.h"
#include "Cpp/TaskRuntime.h"
#include "Cpp/WorkerSnapshot.h"

#include <cstdint>
#include <exception>

namespace litrity::cpp_runtime
{

template <typename State> class TaskSlot;

// Only mixed-consumption IR needs a runtime selection. Both alternatives occupy
// the cold task's allocation; ordinary direct awaits retain their smaller State.
// Construct the replacement before rebinding the unentered frame's Invocation.
template <typename State, typename Independent> class AdaptiveTaskState
{
public:
    explicit AdaptiveTaskState(State& parent) noexcept
        : borrowed_(std::in_place, parent)
    {
        static_assert(std::is_nothrow_constructible_v<State, State&>);
        static_assert(std::is_nothrow_constructible_v<Independent, State&>);
    }

    [[nodiscard]] State& taskState() noexcept
    {
        return independent_ ? static_cast<State&>(*independent_) : *borrowed_;
    }

    void isolateTaskState() noexcept
    {
        independent_.emplace(*borrowed_);
    }

    void finishTaskIsolation() noexcept
    {
        borrowed_.reset();
    }

private:
    std::optional<State> borrowed_;
    std::optional<Independent> independent_;
};

namespace detail
{
template <typename T> inline constexpr std::uint8_t kTaskResultIdentity = 0;

template <typename OwnedState, bool Borrowed = requires { OwnedState::kBorrowsMemory; }> class TaskBorrowScope
{
public:
    TaskBorrowScope(TaskRuntime&, MemoryDomain&) noexcept
    {
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return true;
    }

    [[nodiscard]] bool finish() noexcept
    {
        return true;
    }
};

// The owner can be an inactive Worker domain or the still-active root Caller
// domain. Only direct await borrows it; the structured parent chain is paused.
// SharedAccess serializes allocator/cache activity, not an entire foreign call.
template <typename OwnedState> class TaskBorrowScope<OwnedState, true>
{
public:
    TaskBorrowScope(TaskRuntime& runtime, MemoryDomain& memory) noexcept
        : execution_(runtime, memory)
    {
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return execution_.valid();
    }

    [[nodiscard]] bool finish() noexcept
    {
        return execution_.finish();
    }

private:
    TaskRuntime::ExecutionScope execution_;
};

template <typename State, bool HasHost = requires(State& state) { state.host; }> class TaskHostScope
{
public:
    explicit TaskHostScope(State&) noexcept
    {
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return true;
    }

    [[nodiscard]] bool finish() noexcept
    {
        return true;
    }
};

template <typename State> class TaskHostScope<State, true>
{
    using Scope = typename std::remove_reference_t<decltype(std::declval<State&>().host)>::EnvironmentScope;

public:
    explicit TaskHostScope(State& state) noexcept
        : state_(state)
    {
        if (!state.host.hasEnvironment())
        {
            scope_.emplace(state.host, state.tasks.callbackHost());
        }
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return !state_.host.poisoned() && (!scope_ || scope_->valid());
    }

    [[nodiscard]] bool finish() noexcept
    {
        const auto healthy = valid();
        scope_.reset();
        return healthy;
    }

private:
    State& state_;
    std::optional<Scope> scope_{};
};

template <bool NewFailure = false, typename State> void publishTaskFailure(State& state, Failure failure) noexcept
{
    if constexpr (requires { state.host.exportFailure(failure); })
    {
        if constexpr (NewFailure)
        {
            // Admission/cleanup found a new failure. A poisoned foreign domain
            // supplies status 9; an existing body failure keeps its own status.
            state.tasks.fail(failure, state.host.poisoned() ? 9 : 0);
        }
        else
        {
            const auto exported = state.host.exportFailure(failure);
            state.tasks.fail({exported.code, exported.location, exported.function}, exported.hostStatus);
        }
    }
    else
    {
        state.tasks.fail(failure);
    }
}

template <typename State> class TaskControl
{
public:
    struct Operations
    {
        concurrency::JobStep (*resume)(void*, concurrency::JobContext&) noexcept;
        void (*cleanup)(void*, concurrency::OperationOutcome) noexcept;
        void (*destroy)(void*) noexcept;
        DiagnosticCode (*prepareWorker)(void*, State&) noexcept;
        DiagnosticCode (*prepareResult)(void*, State&) noexcept;
        bool blocking;
    };

protected:
    TaskControl(TaskRuntime& runtime,
                TaskControl** owner,
                const Operations& operations,
                const void* resultType,
                Location location,
                std::uint32_t caller) noexcept
        : runtime_(runtime)
        , owner_(owner)
        , operations_(operations)
        , resultType_(resultType)
        , location_(location)
        , caller_(caller)
    {
    }

    ~TaskControl() = default;

private:
    friend class ::litrity::cpp_runtime::TaskSlot<State>;
    template <typename Parent, typename Registers, typename Result, typename OwnedState>
    friend class CompiledTaskStorage;
    TaskRuntime& runtime_;
    TaskControl** owner_;
    const Operations& operations_;
    const void* resultType_;
    Location location_;
    std::uint32_t caller_;
    void* output_ = nullptr;
    concurrency::JobHandle handle_;
    concurrency::OperationOutcome outcome_ = concurrency::OperationOutcome::Cancelled;
    bool scheduled_ = false;
    bool terminal_ = false;
    bool schedulerOwned_ = false;

    [[nodiscard]] concurrency::JobBody body() noexcept
    {
        return {this, operations_.resume, operations_.cleanup, schedulerOwned_ ? operations_.destroy : nullptr};
    }
};

// This base is constructed before the frame's Invocation reference is bound.
// Coallocation keeps the typed state, register record and eventual result in one
// allocation without type-erased value storage or a separate root-frame block.
template <typename State> struct TaskStateOwner
{
    template <typename Parent>
    explicit TaskStateOwner(Parent& parent) noexcept
        : ownedState(parent)
    {
        static_assert(std::is_nothrow_constructible_v<State, Parent&>);
    }

    [[nodiscard]] auto& taskState() noexcept
    {
        if constexpr (requires(State& state) { state.taskState(); })
        {
            return ownedState.taskState();
        }
        else
        {
            return ownedState;
        }
    }

    State ownedState;
};

template <bool Capture> struct TaskTraceAncestry
{
};

template <> struct TaskTraceAncestry<true>
{
    FailureTrace::Ancestry ancestry;
};

template <typename State, typename Registers, typename Result, typename OwnedState>
class CompiledTaskStorage final : private TaskTraceAncestry<kCapturesFailureTrace<Registers>>,
                                  private TaskStateOwner<OwnedState>,
                                  public CompiledFrameStorage<Registers>,
                                  public TaskControl<State>
{
    using Control = TaskControl<State>;
    using Operations = typename Control::Operations;
    using Owner = TaskStateOwner<OwnedState>;
    using Trace = TaskTraceAncestry<kCapturesFailureTrace<Registers>>;
    using FrameStorage = CompiledFrameStorage<Registers>;
    using Dispatch = std::expected<FrameStep, Failure> (*)(State&, FrameControl&) noexcept;

    struct NoResult
    {
    };

    using StoredResult = std::conditional_t<std::is_void_v<Result>, NoResult, Result>;

public:
    CompiledTaskStorage(State& parent,
                        Control** owner,
                        Dispatch dispatch,
                        Location location,
                        std::uint32_t caller,
                        const FrameControl* traceParent) noexcept
        : Owner(parent)
        , FrameStorage(parent.memory, Owner::taskState().invocation, nullptr, nullptr, false, taskLayout())
        , Control(parent.tasks, owner, operations(), &kTaskResultIdentity<Result>, location, caller)
        , root_(*this)
        , dispatch_(dispatch)
    {
        static_assert(!Registers::kGenerator);
        static_assert(std::is_convertible_v<decltype(Owner::taskState()), State&>);
        static_assert(std::is_nothrow_default_constructible_v<StoredResult>);
        if constexpr (!std::is_void_v<Result>)
        {
            Control::output_ = std::addressof(result_);
        }
        if constexpr (kCapturesFailureTrace<Registers>)
        {
            if (traceParent != nullptr)
            {
                traceParent->captureAncestry(Trace::ancestry, location);
            }
        }
    }

    ~CompiledTaskStorage()
    {
        // The root frame is part of this allocation. After joined cleanup it
        // contains no live registers; a never-published cold task only has args.
        static_cast<void>(root_.take());
    }

private:
    FrameSlot root_;
    FrameCursor cursor_;
    Dispatch dispatch_;
    StoredResult result_;

    [[nodiscard]] DiagnosticCode transferResult(State& parent) noexcept
    {
        auto& state = Owner::taskState();
        if (&state.memory == &parent.memory)
        {
            return DiagnosticCode::None;
        }
        // The joined child's inactive allocator and the transfer plan's final
        // releases observe this consumer's host environment. The scope includes
        // commit/destruction, not just allocation inside the value traversal.
        runtime::FloatingEnvironment suspended;
        const auto* host = state.memory.activeHost() == nullptr ? parent.memory.activeHost() : nullptr;
        if (host != nullptr && (!suspended.capture() || !host->restore()))
        {
            static_cast<void>(suspended.restore());
            return DiagnosticCode::InternalFailure;
        }
        const auto result = transferResultStorage(state, parent);
        if (host != nullptr && !suspended.restore())
        {
            return DiagnosticCode::InternalFailure;
        }
        return result;
    }

    template <typename Context>
    [[nodiscard]] DiagnosticCode transferResultStorage(Context& state, State& parent) noexcept
    {
        if constexpr (requires(Context& value) { value.objects; })
        {
            using Transfers = typename std::remove_reference_t<decltype(state.objects)>::Transfers;
            Transfers transfers(state.objects, parent.objects, Transfers::Purpose::CompletedResult);
            TaskValueTransfer<false, Transfers> snapshot(transfers, parent.memory);
            const auto prepared = snapshot.prepare(result_);
            const auto ready = prepared ? transfers.commit() : prepared;
            return ready ? DiagnosticCode::None : ready.error();
        }
        else
        {
            TaskResultTransfer snapshot(state.memory, parent.memory);
            const auto ready = snapshot.prepare(result_);
            return ready ? DiagnosticCode::None : ready.error();
        }
    }

    [[nodiscard]] static CompiledTaskStorage& self(void* raw) noexcept
    {
        return *static_cast<CompiledTaskStorage*>(static_cast<Control*>(raw));
    }

    static void destroy(void* raw) noexcept
    {
        auto& task = self(raw);
        // The cold root is allocated by its parent before the owned execution
        // state exists. Its allocator also outlives destruction of that state.
        auto& memory = task.FrameControl::memory_;
        auto& runtime = task.Control::runtime_;
        TaskRuntime::ExecutionScope execution(runtime, memory);
        runtime::FloatingEnvironment suspended;
        const auto* host = &task.Owner::taskState().memory != &memory ? memory.activeHost() : nullptr;
        bool environment = host == nullptr || (suspended.capture() && host->restore());
        *task.Control::owner_ = nullptr;
        std::destroy_at(std::addressof(task));
        if (host != nullptr && !suspended.restore())
        {
            environment = false;
        }
        memory.deallocate(std::addressof(task), sizeof(CompiledTaskStorage), alignof(CompiledTaskStorage));
        if (!execution.finish() || !environment)
        {
            runtime.taskMemory().invalidate();
        }
    }

    [[nodiscard]] static const FrameControl::Layout& taskLayout() noexcept
    {
        static constexpr auto kLayout = []() constexpr
        {
            auto layout = FrameStorage::definition();
            layout.storageBytes = sizeof(CompiledTaskStorage);
            layout.definitionStackFailure = true;
            layout.destroyStorage = [](FrameControl& control) noexcept
            {
                auto& task = static_cast<CompiledTaskStorage&>(static_cast<FrameStorage&>(control));
                destroy(static_cast<Control*>(std::addressof(task)));
            };
            return layout;
        }();
        return kLayout;
    }

    [[nodiscard]] static concurrency::JobStep dispatchOne(CompiledTaskStorage& task,
                                                          concurrency::JobContext& context) noexcept
    {
        auto& state = task.Owner::taskState();
        if (state.tasks.failed() || context.cancellationPoint())
        {
            return concurrency::JobStep::Wait;
        }
        TaskRuntime::ExecutionScope execution(state.tasks, state.memory);
        TaskBorrowScope<OwnedState> borrowed(state.tasks, task.FrameControl::memory_);
        TaskHostScope<State> host(state);
        if (!execution.valid() || !borrowed.valid() || !host.valid())
        {
            publishTaskFailure<true>(state, {DiagnosticCode::InternalFailure, task.location_, task.Control::caller_});
            return concurrency::JobStep::Fatal;
        }
        state.job = &context;
        const auto result = task.root_.resume(
            task.cursor_,
            [&](FrameControl& control) noexcept
            {
                return task.dispatch_(state, control);
            },
            task.Control::output_,
            task.location_,
            task.Control::caller_);
        state.job = nullptr;
        const bool cancelled = !result && result.error().code == DiagnosticCode::CooperativeCancelled;
        if (!result && !cancelled)
        {
            // Preserve the failing expression before teardown can add
            // a secondary environment/cleanup failure at the task site.
            // Admission/preparation failures use the consuming site.
            // Once dispatched, retain the failing instruction's range,
            // including a synthesized Blocking adapter's actual call.
            publishTaskFailure(state, result.error());
        }
        const auto borrowedFinished = borrowed.finish();
        const auto hostFinished = host.finish();
        if (!execution.finish() || !hostFinished || !borrowedFinished)
        {
            publishTaskFailure<true>(state, {DiagnosticCode::InternalFailure, task.location_, task.Control::caller_});
            return concurrency::JobStep::Fatal;
        }
        if (cancelled)
        {
            return concurrency::JobStep::Wait;
        }
        if (!result)
        {
            return concurrency::JobStep::Fatal;
        }
        switch (*result)
        {
        case FrameStep::Completed:
            return concurrency::JobStep::Completed;
        case FrameStep::Suspended:
            return concurrency::JobStep::Wait;
        case FrameStep::Reschedule:
            return concurrency::JobStep::Yield;
        default:
            publishTaskFailure<true>(state, {DiagnosticCode::InternalFailure, task.location_, task.Control::caller_});
            return concurrency::JobStep::Fatal;
        }
    }

    [[nodiscard]] static const Operations& operations() noexcept
    {
        static constexpr Operations kOperations{
            [](void* raw, concurrency::JobContext& context) noexcept
            {
                auto& task = self(raw);
                if constexpr (kCapturesFailureTrace<Registers>)
                {
                    if (const auto* sink = task.runtime_.trace())
                    {
                        FailureTrace trace(sink->functions(), std::addressof(task.Trace::ancestry));
                        const FailureTrace::Scope traceScope(std::addressof(trace));
                        return dispatchOne(task, context);
                    }
                }
                return dispatchOne(task, context);
            },
            [](void* raw, concurrency::OperationOutcome outcome) noexcept
            {
                auto& task = self(raw);
                auto& state = task.Owner::taskState();
                TaskRuntime::ExecutionScope execution(state.tasks, state.memory);
                TaskBorrowScope<OwnedState> borrowed(state.tasks, task.FrameControl::memory_);
                TaskHostScope<State> host(state);
                if (!execution.valid() || !borrowed.valid() || !host.valid())
                {
                    publishTaskFailure<true>(state,
                                             {DiagnosticCode::InternalFailure, task.location_, task.Control::caller_});
                }
                const auto cleaned = task.root_.cleanup(task.cursor_, false);
                if (!cleaned)
                {
                    publishTaskFailure<true>(state, {cleaned.error(), task.location_, task.Control::caller_});
                }
                const auto borrowedFinished = borrowed.finish();
                const auto hostFinished = host.finish();
                if (!execution.finish() || !hostFinished || !borrowedFinished)
                {
                    publishTaskFailure<true>(state,
                                             {DiagnosticCode::InternalFailure, task.location_, task.Control::caller_});
                }
                task.outcome_ = outcome;
                task.terminal_ = true;
            },
            destroy,
            []() constexpr -> DiagnosticCode (*)(void*, State&) noexcept
            {
                if constexpr (
                    requires(OwnedState& state) { state.prepareTaskState(); } ||
                    requires(OwnedState& state) { state.isolateTaskState(); } ||
                    requires(Registers& values, State& parent, State& state) { values.prepareWorker(parent, state); })
                {
                    return [](void* raw, State& parent) noexcept
                    {
                        auto& task = self(raw);
                        if constexpr (requires(OwnedState& state) { state.prepareTaskState(); })
                        {
                            if (!task.ownedState.prepareTaskState())
                            {
                                return DiagnosticCode::InternalFailure;
                            }
                        }
                        if constexpr (requires(OwnedState& state) { state.isolateTaskState(); })
                        {
                            task.ownedState.isolateTaskState();
                            task.FrameControl::invocation_ = &task.taskState().invocation;
                            task.ownedState.finishTaskIsolation();
                        }
                        if constexpr (requires(Registers& values, State& source, State& target) {
                                          values.prepareWorker(source, target);
                                      })
                        {
                            const auto ready = task.value().prepareWorker(parent, task.taskState());
                            return ready ? DiagnosticCode::None : ready.error();
                        }
                        else
                        {
                            return DiagnosticCode::None;
                        }
                    };
                }
                else
                {
                    return nullptr;
                }
            }(),
            []() constexpr -> DiagnosticCode (*)(void*, State&) noexcept
            {
                if constexpr (WorkerSnapshot::kNeedsVisit<StoredResult>)
                {
                    return [](void* raw, State& parent) noexcept
                    {
                        return self(raw).transferResult(parent);
                    };
                }
                else
                {
                    return nullptr;
                }
            }(),
            []() constexpr
            {
                if constexpr (requires { Registers::kBlocking; })
                {
                    return Registers::kBlocking;
                }
                return false;
            }()};
        return kOperations;
    }
};
}

template <typename State> class TaskSlot
{
public:
    TaskSlot() noexcept = default;
    TaskSlot(const TaskSlot&) = delete;
    TaskSlot& operator=(const TaskSlot&) = delete;

    [[nodiscard]] bool empty() const noexcept
    {
        return value_ == nullptr;
    }

    ~TaskSlot()
    {
        if (value_ != nullptr)
        {
            // Compiler/scheduler ownership violation, never a recoverable source
            // trap: freeing this storage could invalidate a running borrower.
            if (value_->schedulerOwned_)
            {
                std::terminate();
            }
            value_->operations_.destroy(value_);
        }
    }

    template <typename Registers, typename Result, typename OwnedState = State>
    [[nodiscard]] std::expected<Registers*, DiagnosticCode>
    create(State& parent,
           std::expected<FrameStep, Failure> (*dispatch)(State&, FrameControl&) noexcept,
           Location location,
           std::uint32_t caller,
           const FrameControl* traceParent = nullptr) noexcept
    {
        if (value_ != nullptr || parent.tasks.failed())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        using Storage = detail::CompiledTaskStorage<State, Registers, Result, OwnedState>;
        return containAllocation(
            [&]() -> std::expected<Registers*, DiagnosticCode>
            {
                auto* raw = parent.memory.allocate(sizeof(Storage), alignof(Storage));
                auto* storage = ::new (raw) Storage(parent, &value_, dispatch, location, caller, traceParent);
                value_ = storage;
                return std::addressof(storage->value());
            });
    }

    [[nodiscard]] std::expected<void, Failure> runRoot(Location location, std::uint32_t function) noexcept
    {
        if (value_ == nullptr || value_->scheduled_)
        {
            return std::unexpected(Failure{DiagnosticCode::InternalFailure, location, function});
        }
        value_->scheduled_ = true;
        const auto result = value_->runtime_.run(value_->body(), location, function);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        return {};
    }

    [[nodiscard]] std::expected<concurrency::JobHandle, concurrency::SchedulerError>
    start(State& state, bool spawned, Location location, std::uint32_t caller, bool aggregate = false) noexcept
    {
        if (value_ == nullptr || state.job == nullptr || &state.tasks != &value_->runtime_ ||
            !value_->runtime_.owns(*state.job))
        {
            return std::unexpected(concurrency::SchedulerError::InvalidState);
        }
        auto& parent = *state.job;
        if (value_->runtime_.failed() || parent.cancellationPoint())
        {
            return std::unexpected(concurrency::SchedulerError::Cancelled);
        }
        if (value_->scheduled_)
        {
            return spawned ? std::unexpected(concurrency::SchedulerError::InvalidState)
                           : std::expected<concurrency::JobHandle, concurrency::SchedulerError>{value_->handle_};
        }
        // Deferred call admission diagnoses the consuming await/spawn site;
        // initial stack storage failure uses the callee definition, as in the VM.
        value_->location_ = location;
        value_->caller_ = caller;
        const bool blocking = value_->operations_.blocking;
        if ((spawned || aggregate || blocking) && value_->operations_.prepareWorker != nullptr)
        {
            const auto ready = value_->operations_.prepareWorker(value_, state);
            if (ready != DiagnosticCode::None)
            {
                value_->runtime_.fail({ready, location, caller});
                return std::unexpected(concurrency::SchedulerError::Cancelled);
            }
        }
        if (spawned || aggregate || blocking)
        {
            const auto ready = value_->runtime_.readyForParallel(blocking);
            if (!ready)
            {
                return std::unexpected(ready.error());
            }
        }
        value_->scheduled_ = true;
        value_->schedulerOwned_ = true;
        const auto admitted = blocking               ? parent.startBlocking(value_->body(), !(spawned || aggregate))
                              : spawned || aggregate ? parent.spawn(value_->body())
                                                     : parent.start(value_->body());
        if (!admitted)
        {
            value_->scheduled_ = false;
            value_->schedulerOwned_ = false;
            return std::unexpected(admitted.error());
        }
        value_->handle_ = *admitted;
        return *admitted;
    }

    template <typename Result> [[nodiscard]] std::expected<Result*, DiagnosticCode> result() noexcept
    {
        if (value_ == nullptr || !value_->terminal_ || value_->outcome_ != concurrency::OperationOutcome::Completed ||
            value_->resultType_ != &detail::kTaskResultIdentity<Result>)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return static_cast<Result*>(value_->output_);
    }

    template <typename Result> [[nodiscard]] std::expected<Result*, DiagnosticCode> result(State& parent) noexcept
    {
        const auto output = result<Result>();
        if (!output || &parent.tasks != &value_->runtime_ ||
            (value_->schedulerOwned_ && (parent.job == nullptr || !value_->runtime_.owns(*parent.job))))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (value_->operations_.prepareResult != nullptr)
        {
            const auto ready = value_->operations_.prepareResult(value_, parent);
            if (ready != DiagnosticCode::None)
            {
                return std::unexpected(ready);
            }
        }
        return output;
    }

    [[nodiscard]] std::expected<void, concurrency::SchedulerError> join(concurrency::JobContext& parent) noexcept
    {
        if (value_ == nullptr || !value_->scheduled_ || !value_->runtime_.owns(parent))
        {
            return std::unexpected(concurrency::SchedulerError::InvalidState);
        }
        auto& runtime = value_->runtime_;
        const auto location = value_->location_;
        const auto caller = value_->caller_;
        const auto joined = parent.join(value_->handle_);
        if (!joined)
        {
            return std::unexpected(joined.error());
        }
        if (!runtime.validStorage())
        {
            // Payload destruction has returned from the scheduler's reclaim
            // callback. Publish/cancel here without reentering that callback.
            runtime.fail({DiagnosticCode::InternalFailure, location, caller});
            return std::unexpected(concurrency::SchedulerError::Cancelled);
        }
        return *joined == concurrency::OperationOutcome::Completed
                   ? std::expected<void, concurrency::SchedulerError>{}
                   : std::unexpected(concurrency::SchedulerError::Cancelled);
    }

private:
    detail::TaskControl<State>* value_ = nullptr;
};

template <typename Elements, typename Value>
[[nodiscard]] std::expected<void, DiagnosticCode> appendTaskResult(Elements& elements, Value& value) noexcept
{
    if constexpr (requires { elements.appendMove(value); })
    {
        return elements.appendMove(value);
    }
    else
    {
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                elements.emplace_back(std::move(value));
                return {};
            });
    }
}

}
