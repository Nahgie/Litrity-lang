#pragma once

#include "Concurrency/OperationControl.h"
#include "Concurrency/Job.h"
#include "Concurrency/ParkEvent.h"
#include "Concurrency/SlotLease.h"
#include "Concurrency/WorkQueue.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory_resource>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <limits>

namespace litrity::concurrency
{
// Internal structured executor. No OS worker is blocked by a job waiting on
// its children. Explicit worker activation is private runtime configuration.
// No allocation until submission; ready/wait/completion paths allocate nothing.
class StructuredScheduler
{
public:
    explicit StructuredScheduler(std::uint32_t limit = kDefaultConcurrentJobs,
                                 std::pmr::memory_resource* resource = std::pmr::get_default_resource());
    ~StructuredScheduler();
    StructuredScheduler(const StructuredScheduler&) = delete;
    StructuredScheduler& operator=(const StructuredScheduler&) = delete;

    [[nodiscard]] std::expected<JobHandle, SchedulerError> submit(JobBody body,
                                                                  JobExecutor executor = JobExecutor::Worker) noexcept;
    // Zero uses hardware_concurrency (one when unknown), with no fixed worker
    // ceiling. Allocation/thread creation can fail. No workers exist by default.
    [[nodiscard]] std::expected<void, SchedulerError> startWorkers(std::size_t count = 0) noexcept;
    [[nodiscard]] std::expected<void, SchedulerError> ensureWorkers(std::size_t count = 0) noexcept;
    // Lazy, idempotent activation of a separate pool. May be requested by a
    // running job; a blocking body never occupies a CPU worker or caller pump.
    [[nodiscard]] std::expected<void, SchedulerError> ensureBlockingWorkers(std::size_t count = 0) noexcept;
    // The currently bound Caller pumps its executor while workers progress.
    [[nodiscard]] std::expected<void, SchedulerError> waitIdle() noexcept;
    [[nodiscard]] std::expected<bool, SchedulerError> runOne() noexcept;
    [[nodiscard]] std::expected<void, SchedulerError> cancel(JobHandle job) noexcept;
    [[nodiscard]] std::expected<OperationSnapshot, SchedulerError> inspect(JobHandle job) const noexcept;
    // Root results must be extracted from their frame before consuming them.
    [[nodiscard]] std::expected<OperationOutcome, SchedulerError> join(JobHandle root) noexcept;
    [[nodiscard]] std::uint32_t liveJobs() const noexcept;
    // Serialized ownership handoff only, with every job joined and reclaimed.
    // Idle workers never access callerThread_ or the caller's fairness cursor.
    [[nodiscard]] bool bindIdleCaller() noexcept;

private:
    struct WorkerPool;
    static constexpr std::uint32_t kNone = std::numeric_limits<std::uint32_t>::max();
    enum class DispatchState : std::uint8_t
    {
        Idle,
        Queued,
        Running,
        Reschedule
    };

    struct Node
    {
        SlotLease leases;
        std::optional<OperationControl> control;
        JobBody body;
        std::uint64_t generation = 1;
        std::uint32_t parent = kNone;
        std::uint64_t parentGeneration = 0;
        std::uint32_t firstChild = kNone;
        std::uint32_t nextSibling = kNone;
        std::uint32_t previousSibling = kNone;
        std::uint32_t firstDeferred = kNone;
        std::uint32_t nextDeferred = kNone;
        OperationOutcome outcome = OperationOutcome::Completed;
        JobExecutor executor = JobExecutor::Worker;
        bool awaited = false;
        bool waiting = false;
        bool closing = false;
        std::atomic<DispatchState> dispatch{DispatchState::Idle};
        std::atomic<bool> fatalDescendant{false};
    };

    class Pin
    {
    public:
        Pin() noexcept = default;

        Pin(StructuredScheduler& owner, std::uint32_t slot, Node& node) noexcept
            : owner_(&owner)
            , slot_(slot)
            , node_(&node)
        {
        }

        ~Pin()
        {
            if (node_)
            {
                owner_->releasePin(slot_, *node_);
            }
        }

        Pin(const Pin&) = delete;
        Pin& operator=(const Pin&) = delete;

        Pin(Pin&& other) noexcept
            : owner_(other.owner_)
            , slot_(other.slot_)
            , node_(std::exchange(other.node_, nullptr))
        {
        }

        [[nodiscard]] explicit operator bool() const noexcept
        {
            return node_ != nullptr;
        }

        [[nodiscard]] Node* operator->() const noexcept
        {
            return node_;
        }

        [[nodiscard]] Node& operator*() const noexcept
        {
            return *node_;
        }

        void disarm() noexcept
        {
            node_ = nullptr;
        }

    private:
        StructuredScheduler* owner_ = nullptr;
        std::uint32_t slot_ = kNone;
        Node* node_ = nullptr;
    };

    struct Storage
    {
        Storage() noexcept
        {
        }

        static constexpr std::uint32_t pageSize = 64;
        std::atomic<Node*>* pages = nullptr;
        std::atomic<std::uint32_t>* available = nullptr;
        std::size_t directoryBytes = 0;
        std::uint32_t pageCount = 0;
        std::atomic<std::uint32_t> capacity{0};
        std::atomic<std::uint32_t> admissionPage{0};
        std::uint32_t limit = 0;
        std::pmr::memory_resource* resource = nullptr;
        WorkQueue ready;
        WorkQueue callerReady;
        WorkQueue blockingReady;
        std::atomic<bool> workerEnabled{false};
        std::atomic<bool> callerEnabled{false};
        std::atomic<bool> blockingEnabled{false};
        ~Storage();
        [[nodiscard]] std::expected<void, SchedulerError> initialize(std::uint32_t limit,
                                                                     std::pmr::memory_resource* resource) noexcept;
        [[nodiscard]] std::expected<void, SchedulerError> grow() noexcept;
        [[nodiscard]] std::uint32_t tryReserve() noexcept;
        void recycle(std::uint32_t slot) noexcept;

        [[nodiscard]] Node& at(std::uint32_t slot) const noexcept
        {
            return pages[slot / pageSize].load(std::memory_order_acquire)[slot % pageSize];
        }
    };

    [[nodiscard]] Pin find(JobHandle job) noexcept;
    [[nodiscard]] JobHandle handle(std::uint32_t slot) const noexcept;
    [[nodiscard]] std::expected<Storage*, SchedulerError> ensureStorage() noexcept;
    [[nodiscard]] std::expected<std::uint32_t, SchedulerError> reserveSlot(Storage& storage) noexcept;
    [[nodiscard]] std::expected<void, SchedulerError> ensureQueue(Storage& storage, JobExecutor executor) noexcept;
    [[nodiscard]] std::expected<JobHandle, SchedulerError>
    submitChild(JobHandle parent, JobBody body, JobExecutor executor, bool deferred = false) noexcept;
    [[nodiscard]] std::expected<JobHandle, SchedulerError>
    create(std::uint32_t parent, JobBody body, JobExecutor executor, bool deferred = false) noexcept;
    void releaseDeferred(Node& parent) noexcept;
    [[nodiscard]] std::expected<bool, SchedulerError> dispatchOne(bool caller,
                                                                  bool worker,
                                                                  bool blocking = false,
                                                                  WorkerPool* registeredPool = nullptr,
                                                                  std::size_t workerIndex = 0) noexcept;
    [[nodiscard]] std::expected<void, SchedulerError>
    startPool(std::size_t count, bool blocking, bool idempotent) noexcept;
    [[nodiscard]] std::expected<bool, SchedulerError> waitFor(JobHandle parent,
                                                              std::span<const JobHandle> children) noexcept;
    [[nodiscard]] std::expected<OperationOutcome, SchedulerError> consume(JobHandle child,
                                                                          std::uint32_t parent) noexcept;
    [[nodiscard]] bool safePoint(JobHandle job) noexcept;
    [[nodiscard]] bool observeCancellation(std::uint32_t slot, Node& node) noexcept;
    [[nodiscard]] bool hasPendingChildren(Node& node, bool all) const noexcept;
    void clearWait(Node& node) noexcept;
    void enqueue(std::uint32_t slot) noexcept;
    void wake(std::uint32_t slot) noexcept;
    void notifyParent(JobHandle parent, bool fatal = false) noexcept;
    void releasePin(std::uint32_t slot, Node& node) noexcept;
    void beginCompletion(std::uint32_t slot, OperationTicket ticket, OperationOutcome outcome) noexcept;
    [[nodiscard]] bool finishCompletion(std::uint32_t slot, OperationTicket ticket) noexcept;
    [[nodiscard]] bool reclaim(std::uint32_t slot, Pin& pin) noexcept;

    // First use and page growth are cold. Published pages never move while a
    // handle or queued lease can exist; reused slots need no allocation or lock.
    std::optional<Storage> storage_;
    std::atomic<Storage*> published_{nullptr};
    std::pmr::memory_resource* resource_;

    struct WorkerPoolDeleter
    {
        void operator()(WorkerPool* pool) const noexcept;
    };

    using WorkerPoolOwner = std::unique_ptr<WorkerPool, WorkerPoolDeleter>;
    WorkerPoolOwner workers_;
    WorkerPoolOwner blockingWorkers_;
    std::mutex lifecycleMutex_;
    std::uint32_t limit_;
    std::atomic<WorkerPool*> workerView_{nullptr};
    std::atomic<WorkerPool*> blockingView_{nullptr};
    std::atomic<std::uint32_t> liveJobs_{0};
    std::atomic<std::uint32_t> runnable_{0};
    std::atomic<bool> shuttingDown_{false};
    std::thread::id callerThread_ = std::this_thread::get_id();
    ParkEvent callerWake_;
    // Accessed only by the bound Caller while pumping caller work.
    // A yielding caller must not indefinitely hide an already ready worker.
    bool preferWorker_ = false;
    friend class JobContext;
};

class JobContext
{
public:
    JobContext(const JobContext&) = delete;
    JobContext& operator=(const JobContext&) = delete;

    [[nodiscard]] std::expected<JobHandle, SchedulerError> spawn(JobBody body) noexcept
    {
        return scheduler_.submitChild(self_, body, JobExecutor::Worker);
    }

    // Direct await inherits its parent's executor; spawn selects worker work.
    [[nodiscard]] std::expected<JobHandle, SchedulerError> start(JobBody body) noexcept
    {
        return scheduler_.submitChild(self_, body, executor_, true);
    }

    // Only direct awaits borrow parent storage; spawn/all snapshots may publish
    // immediately so their callbacks can overlap the parent's remaining work.
    [[nodiscard]] std::expected<JobHandle, SchedulerError> startBlocking(JobBody body, bool borrowed = true) noexcept
    {
        const auto ready = scheduler_.ensureBlockingWorkers();
        if (!ready)
        {
            return std::unexpected(ready.error());
        }
        return scheduler_.submitChild(self_, body, JobExecutor::Blocking, borrowed);
    }

    [[nodiscard]] JobExecutor executor() const noexcept
    {
        return executor_;
    }

    [[nodiscard]] std::expected<bool, SchedulerError> waitFor(std::span<const JobHandle> children) noexcept
    {
        return scheduler_.waitFor(self_, children);
    }

    [[nodiscard]] std::expected<OperationOutcome, SchedulerError> join(JobHandle child) noexcept
    {
        return scheduler_.consume(child, self_.slot);
    }

    [[nodiscard]] bool cancellationPoint() noexcept
    {
        return scheduler_.safePoint(self_);
    }

    [[nodiscard]] JobHandle self() const noexcept
    {
        return self_;
    }

private:
    JobContext(StructuredScheduler& scheduler, JobHandle self, JobExecutor executor) noexcept
        : scheduler_(scheduler)
        , self_(self)
        , executor_(executor)
    {
    }

    StructuredScheduler& scheduler_;
    JobHandle self_;
    JobExecutor executor_;
    friend class StructuredScheduler;
};
} // namespace litrity::concurrency
