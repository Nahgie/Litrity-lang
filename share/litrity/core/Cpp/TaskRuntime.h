#pragma once

#include "Concurrency/StructuredScheduler.h"
#include "Cpp/FailureTrace.h"
#include "Cpp/TaskMemory.h"
#include "Interop/HostEffects.h"

#include <atomic>
#include <optional>

namespace litrity::cpp_runtime
{

// Compiler-private structured root. Jobs retain their typed result separately;
// scheduler cleanup joins descendants before releasing any borrowed parent value.
// Physical publication follows typed capture preparation and independent task
// storage. The caller-pump count is private deterministic harness configuration.
class TaskRuntime
{
public:
    static constexpr std::uint32_t kCallerPumpWorkers = std::numeric_limits<std::uint32_t>::max();

    // Each dispatched task exclusively owns its domain until this scope closes.
    // A nested Caller pump inherits the physical caller's saved host environment;
    // a worker with no enclosing scope captures its own actual environment.
    class ExecutionScope
    {
    public:
        ExecutionScope(TaskRuntime& runtime, MemoryDomain& memory) noexcept
            : memory_(memory)
        {
            if (!memory.valid() || !runtime.schedulerMemory_.valid())
            {
                return;
            }
            auto* previous = runtime.schedulerMemory_.currentDomain();
            if (memory.activeHost() == nullptr)
            {
                const auto* host = previous != nullptr ? previous->activeHost() : nullptr;
                if (host != nullptr)
                {
                    restoreOuter_ = outer_.capture();
                    if (!restoreOuter_ || !host->restore())
                    {
                        return;
                    }
                }
                resumed_ = memory.resume();
                if (!resumed_)
                {
                    return;
                }
            }
            if (previous != &memory)
            {
                allocation_.emplace(runtime.schedulerMemory_, memory);
            }
            valid_ = true;
        }

        ExecutionScope(const ExecutionScope&) = delete;
        ExecutionScope& operator=(const ExecutionScope&) = delete;

        ~ExecutionScope()
        {
            static_cast<void>(finish());
        }

        [[nodiscard]] bool valid() const noexcept
        {
            return valid_;
        }

        [[nodiscard]] bool finish() noexcept
        {
            if (finished_)
            {
                return valid_;
            }
            allocation_.reset();
            if (std::exchange(resumed_, false) && !memory_.suspend())
            {
                valid_ = false;
            }
            if (std::exchange(restoreOuter_, false) && !outer_.restore())
            {
                valid_ = false;
            }
            valid_ = valid_ && memory_.valid();
            // Explicit completion and RAII cleanup share one final result.
            // Do not repeat domain access after the scope released ownership.
            finished_ = true;
            return valid_;
        }

    private:
        MemoryDomain& memory_;
        runtime::FloatingEnvironment outer_;
        std::optional<TaskSchedulerMemory::Scope> allocation_;
        bool resumed_ = false;
        bool restoreOuter_ = false;
        bool valid_ = false;
        bool finished_ = false;
    };

    TaskRuntime(MemoryDomain& memory,
                TaskMemory& backing,
                std::uint32_t maximumJobs = concurrency::kDefaultConcurrentJobs,
                std::uint32_t workerCount = 0,
                FailureTrace* trace = nullptr) noexcept
        : memory_(memory)
        , schedulerMemory_(backing)
        , maximumJobs_(maximumJobs)
        , workerCount_(workerCount)
        , trace_(trace)
    {
    }

    TaskRuntime(const TaskRuntime&) = delete;
    TaskRuntime& operator=(const TaskRuntime&) = delete;

    ~TaskRuntime()
    {
        static_cast<void>(close());
    }

    [[nodiscard]] bool failed() const noexcept
    {
        return failureState_.load(std::memory_order_acquire) != FailureState::Healthy;
    }

    [[nodiscard]] TaskMemory& taskMemory() noexcept
    {
        return schedulerMemory_.backing();
    }

    [[nodiscard]] bool validStorage() const noexcept
    {
        return schedulerMemory_.valid();
    }

    // The outer invocation owns this immutable snapshot until every task joins.
    // Each physical worker separately saves/restores its actual thread state;
    // foreign callbacks use the enclosing invocation's captured host contract.
    [[nodiscard]] const runtime::FloatingEnvironment* callbackHost() const noexcept
    {
        return callbackHost_;
    }

    [[nodiscard]] std::expected<void, concurrency::SchedulerError> readyForParallel(bool blocking = false) noexcept
    {
        if (!blocking && workerCount_ == kCallerPumpWorkers)
        {
            return {};
        }
        if (!blocking && !std::in_range<std::size_t>(workerCount_))
        {
            return std::unexpected(concurrency::SchedulerError::ResourceLimit);
        }
        auto& backing = taskMemory();
        if (!backing.concurrent())
        {
            // Before the first pool is published, only Caller can own the root.
            // Live root storage remains charged; only idle cache credit is freed.
            if (backing.bounded() && !memory_.disableStorageRetention())
            {
                return std::unexpected(concurrency::SchedulerError::InternalFailure);
            }
            backing.activate();
        }
        return blocking ? std::expected<void, concurrency::SchedulerError>{} : scheduler_->ensureWorkers(workerCount_);
    }

    [[nodiscard]] bool owns(const concurrency::JobContext& context) const noexcept
    {
        return active_ && scheduler_ && context.self().owner == &*scheduler_;
    }

    [[nodiscard]] static interop::HostExecutor hostExecutor(const concurrency::JobContext* context) noexcept
    {
        if (context != nullptr)
        {
            switch (context->executor())
            {
            case concurrency::JobExecutor::Worker:
                return interop::HostExecutor::Worker;
            case concurrency::JobExecutor::Blocking:
                return interop::HostExecutor::Blocking;
            default:
                break;
            }
        }
        return interop::HostExecutor::Caller;
    }

    // Only the compiler-private, serialized engine brackets invocations here,
    // matching VmExecutionSession. Public LibraryInstance rejects every call
    // after a fatal result before entering this engine; it has no reset API.
    [[nodiscard]] DiagnosticCode beginInvocation() noexcept
    {
        if (invocationActive_ || active_ || root_.owner != nullptr)
        {
            return DiagnosticCode::ApiBusyOrReentrant;
        }
        const auto status = failureState_.load(std::memory_order_acquire);
        if (!memory_.valid() || !schedulerMemory_.valid() || status == FailureState::Writing)
        {
            return DiagnosticCode::InternalFailure;
        }
        // A failed invocation must already have discarded its joined scheduler.
        // Never clear an error while an earlier dispatch or payload can survive.
        if (status == FailureState::Published)
        {
            if (failure_.code == DiagnosticCode::InternalFailure || scheduler_)
            {
                return failure_.code;
            }
            failure_ = {};
            failureTrace_.reset();
            hostStatus_ = 0;
            failureState_.store(FailureState::Healthy, std::memory_order_release);
        }
        invocationActive_ = true;
        return DiagnosticCode::None;
    }

    // Materialize diagnostic transport only on failure, never for a healthy
    // admission. Reading a retained diagnostic requires joined private ownership.
    [[nodiscard]] Failure invocationFailure(DiagnosticCode code) const noexcept
    {
        if (failureState_.load(std::memory_order_acquire) == FailureState::Published && failure_.code == code)
        {
            return failure_;
        }
        return {code, {}, 0};
    }

    [[nodiscard]] bool endInvocation(bool succeeded) noexcept
    {
        if (!invocationActive_ || active_ || root_.owner != nullptr)
        {
            return false;
        }
        invocationActive_ = false;
        return (succeeded && !failed() ? true : close()) && memory_.valid() && schedulerMemory_.valid();
    }

    // The first claimant owns the diagnostic. Readers inspect it only after all
    // dispatches have joined; claiming failure immediately closes user admission.
    void fail(Failure failure, std::int32_t hostStatus = 0) noexcept
    {
        auto expected = FailureState::Healthy;
        if (failureState_.compare_exchange_strong(expected, FailureState::Writing, std::memory_order_acq_rel))
        {
            failure_ = failure;
            hostStatus_ = hostStatus;
            if (trace_ != nullptr)
            {
                if (auto* child = FailureTrace::active(); child != nullptr && child != trace_)
                {
                    failureTrace_.emplace(child->release());
                }
            }
            failureState_.store(FailureState::Published, std::memory_order_release);
            if (root_.owner != nullptr)
            {
                static_cast<void>(scheduler_->cancel(root_));
            }
        }
    }

    [[nodiscard]] const FailureTrace* trace() const noexcept
    {
        return trace_;
    }

    // Read only after the structured root has joined every diagnostic writer.
    [[nodiscard]] std::int32_t failureHostStatus() const noexcept
    {
        return hostStatus_;
    }

    [[nodiscard]] std::expected<concurrency::OperationOutcome, Failure>
    run(concurrency::JobBody body, Location location, std::uint32_t function) noexcept
    {
        if (active_)
        {
            return std::unexpected(Failure{DiagnosticCode::ApiBusyOrReentrant, location, function});
        }
        if (failed())
        {
            return std::unexpected(failure_);
        }
        if (!schedulerMemory_.valid())
        {
            return std::unexpected(Failure{DiagnosticCode::InternalFailure, location, function});
        }
        TaskSchedulerMemory::Scope allocationScope(schedulerMemory_, memory_);
        callbackHost_ = memory_.activeHost();
        const auto result = runScheduled(body, location, function);
        // Only the first failure writer touches its private record. The root
        // diagnostic collector returns to exclusive Caller ownership at join.
        if (trace_ != nullptr && failureTrace_)
        {
            trace_->adopt(std::move(*failureTrace_));
            failureTrace_.reset();
        }
        callbackHost_ = nullptr;
        return result;
    }

    [[nodiscard]] bool close() noexcept
    {
        if (invocationActive_ || active_ || (scheduler_ && !scheduler_->bindIdleCaller()))
        {
            return false;
        }
        if (!scheduler_)
        {
            // Instance initialization failure already closes its memory domain.
            // Repeated destruction has no scheduler resource left to inspect.
            TaskSchedulerMemory::Scope allocationScope(schedulerMemory_, memory_);
            return schedulerMemory_.releaseReusableStorage();
        }
        TaskSchedulerMemory::Scope allocationScope(schedulerMemory_, memory_);
        scheduler_.reset();
        return schedulerMemory_.releaseReusableStorage() && memory_.valid() && schedulerMemory_.valid();
    }

    [[nodiscard]] static Failure
    translate(concurrency::SchedulerError error, Location location, std::uint32_t function) noexcept
    {
        auto code = DiagnosticCode::InternalFailure;
        switch (error)
        {
        case concurrency::SchedulerError::OutOfMemory:
            code = DiagnosticCode::OutOfMemory;
            break;
        case concurrency::SchedulerError::ResourceLimit:
            code = DiagnosticCode::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return {code, location, function};
    }

private:
    [[nodiscard]] std::expected<concurrency::OperationOutcome, Failure>
    runScheduled(concurrency::JobBody body, Location location, std::uint32_t function) noexcept
    {
        active_ = true;
        if (!scheduler_)
        {
            const auto prepared = containAllocation(
                [&]() -> std::expected<void, DiagnosticCode>
                {
                    scheduler_.emplace(maximumJobs_, &schedulerMemory_);
                    return {};
                });
            if (!prepared)
            {
                active_ = false;
                return std::unexpected(Failure{prepared.error(), location, function});
            }
        }
        if (!scheduler_->bindIdleCaller())
        {
            active_ = false;
            return std::unexpected(Failure{DiagnosticCode::ApiBusyOrReentrant, location, function});
        }
        const auto admitted = scheduler_->submit(body, concurrency::JobExecutor::Caller);
        if (!admitted)
        {
            active_ = false;
            return std::unexpected(translate(admitted.error(), location, function));
        }
        root_ = *admitted;
        const auto drained = scheduler_->waitIdle();
        if (!drained)
        {
            fail(translate(drained.error(), location, function));
            static_cast<void>(scheduler_->waitIdle());
        }
        auto joined = scheduler_->join(root_);
        while (!joined && joined.error() == concurrency::SchedulerError::InvalidState)
        {
            // A completed result can still have a retiring dispatch lease.
            std::this_thread::yield();
            joined = scheduler_->join(root_);
        }
        root_ = {};
        active_ = false;
        if (!schedulerMemory_.valid())
        {
            fail({DiagnosticCode::InternalFailure, location, function});
        }
        if (failed())
        {
            return std::unexpected(failure_);
        }
        if (!joined)
        {
            return std::unexpected(translate(joined.error(), location, function));
        }
        if (*joined != concurrency::OperationOutcome::Completed)
        {
            return std::unexpected(Failure{DiagnosticCode::InternalFailure, location, function});
        }
        return *joined;
    }

    enum class FailureState : std::uint8_t
    {
        Healthy,
        Writing,
        Published
    };

    MemoryDomain& memory_;
    TaskSchedulerMemory schedulerMemory_;
    std::uint32_t maximumJobs_;
    const std::uint32_t workerCount_;
    FailureTrace* const trace_;
    std::optional<concurrency::StructuredScheduler> scheduler_;
    concurrency::JobHandle root_;
    std::atomic<FailureState> failureState_{FailureState::Healthy};
    Failure failure_{};
    std::optional<FailureTrace::Records> failureTrace_;
    const runtime::FloatingEnvironment* callbackHost_ = nullptr;
    std::int32_t hostStatus_ = 0;
    bool active_ = false;
    bool invocationActive_ = false;
};

}
