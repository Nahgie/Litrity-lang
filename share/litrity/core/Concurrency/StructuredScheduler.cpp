#include "Concurrency/StructuredScheduler.h"
#include "Runtime/OperationFailure.h"
#include "Support/DiagnosticOutput.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <limits>
#include <new>
#include <source_location>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include <cstdint>

namespace litrity::concurrency
{
namespace
{
thread_local StructuredScheduler* currentScheduler = nullptr;
thread_local JobHandle currentJob;

void requireInvariant(bool condition, const std::source_location location = std::source_location::current()) noexcept
{
    if (condition)
    {
        return;
    }
    support::DiagnosticOutput output;
    output.write("error LTR9999: structured scheduler invariant failed at ");
    output.write(location.file_name());
    output.write(":");
    output.write(location.line());
    output.write("\n");
    output.flush();
    std::abort();
}

bool terminal(OperationPhase phase) noexcept
{
    switch (phase)
    {
    case OperationPhase::Completed:
    case OperationPhase::Cancelled:
    case OperationPhase::Fatal:
        return true;
    default:
        return false;
    }
}

SchedulerError allocationError(runtime::OperationFailureKind kind) noexcept
{
    switch (kind)
    {
    case runtime::OperationFailureKind::OutOfMemory:
        return SchedulerError::OutOfMemory;
    case runtime::OperationFailureKind::ResourceLimit:
        return SchedulerError::ResourceLimit;
    default:
        return SchedulerError::InternalFailure;
    }
}

SchedulerError queueError(WorkQueueError error) noexcept
{
    switch (error)
    {
    case WorkQueueError::ResourceLimit:
    case WorkQueueError::InvalidCapacity:
        return SchedulerError::ResourceLimit;
    case WorkQueueError::OutOfMemory:
        return SchedulerError::OutOfMemory;
    default:
        return SchedulerError::InternalFailure;
    }
}
}

struct StructuredScheduler::WorkerPool
{
    WorkerPool(std::size_t count, std::pmr::memory_resource* allocator)
        : resource(allocator)
        , parking(count, allocator)
        , parked(count / kWorkersPerGroup + (count % kWorkersPerGroup != 0), allocator)
        , threads(count, allocator)
    {
    }

    ~WorkerPool()
    {
        stop();
        join();
    }

    std::pmr::memory_resource* resource;

    struct alignas(kCacheIsolationAlignment) ParkSlot
    {
        std::atomic<bool> sleeping{false};
    };

    static constexpr std::size_t kWorkersPerGroup = std::numeric_limits<std::uint32_t>::digits;

    struct ParkGroup
    {
        std::atomic<std::uint32_t> mask{0};
    };

    // Construct every fixed-size buffer before starting threads. These vectors
    // never grow or move their elements while a worker can access them.
    std::pmr::vector<ParkSlot> parking;
    std::pmr::vector<ParkGroup> parked;
    std::atomic<bool> enabled{false};
    std::atomic<bool> stopping{false};
    std::pmr::vector<std::thread> threads;

    void join() noexcept
    {
        for (auto& thread : threads)
        {
            if (thread.joinable())
            {
                thread.join();
            }
        }
    }

    void notify() noexcept
    {
        for (std::size_t group = 0; group < parked.size(); ++group)
        {
            auto& word = parked[group].mask;
            auto mask = word.load(std::memory_order_relaxed);
            for (;;)
            {
                const std::uint32_t remaining = mask == 0 ? 0 : mask & (mask - 1);
                // Even 0 -> 0 must publish a modification in each visited group.
                // Either registration precedes notification, or its RMW acquires
                // our payload publication before rechecking the queue. An empty
                // group cannot end the scan: a later group may already be asleep.
                if (!word.compare_exchange_weak(mask, remaining, std::memory_order_acq_rel))
                {
                    continue;
                }
                if (mask == 0)
                {
                    break;
                }
                const auto index = group * kWorkersPerGroup + static_cast<std::size_t>(std::countr_zero(mask));
                parking[index].sleeping.store(false, std::memory_order_release);
                parking[index].sleeping.notify_one();
                // A real wake transfers responsibility to this worker. If it
                // already claimed work, beginWork relays the wake across groups.
                return;
            }
        }
    }

    void stop() noexcept
    {
        stopping.store(true, std::memory_order_release);
        enabled.store(true, std::memory_order_release);
        enabled.notify_all();
        for (auto& slot : parking)
        {
            slot.sleeping.store(false, std::memory_order_release);
            slot.sleeping.notify_one();
        }
    }

    void beginWork(std::size_t index) noexcept
    {
        const std::uint32_t bit = std::uint32_t{1} << (index % kWorkersPerGroup);
        const bool assignedWake =
            (parked[index / kWorkersPerGroup].mask.fetch_and(~bit, std::memory_order_acq_rel) & bit) == 0;
        parking[index].sleeping.store(false, std::memory_order_release);
        // A post-registration claim must retire its wait before entering user
        // code. A wake already assigned to this claimant may belong to another
        // queued job, so pass it to a remaining waiter before this body can block.
        if (assignedWake)
        {
            notify();
        }
    }
};

void StructuredScheduler::WorkerPoolDeleter::operator()(WorkerPool* pool) const noexcept
{
    std::pmr::polymorphic_allocator<WorkerPool>{pool->resource}.delete_object(pool);
}

StructuredScheduler::Storage::~Storage()
{
    if (!pages)
    {
        return;
    }
    for (std::uint32_t page = 0; page < pageCount; ++page)
    {
        if (auto* nodes = pages[page].load(std::memory_order_relaxed))
        {
            const auto count = std::min<std::uint32_t>(pageSize, limit - page * pageSize);
            for (std::uint32_t index = 0; index < count; ++index)
            {
                std::destroy_at(nodes + index);
            }
            resource->deallocate(nodes, sizeof(Node) * count, alignof(Node));
        }
        std::destroy_at(pages + page);
    }
    for (std::uint32_t word = 0; word < pageCount * (pageSize / 32); ++word)
    {
        std::destroy_at(available + word);
    }
    resource->deallocate(pages, directoryBytes, kCacheIsolationAlignment);
}

std::expected<void, SchedulerError>
StructuredScheduler::Storage::initialize(std::uint32_t requested, std::pmr::memory_resource* allocator) noexcept
{
    if (requested == 0 || requested > (std::uint32_t{1} << 30) ||
        std::cmp_greater(requested, std::numeric_limits<std::size_t>::max() / sizeof(Node)))
    {
        return std::unexpected(SchedulerError::ResourceLimit);
    }
    const std::uint32_t count = (requested + pageSize - 1) / pageSize;
    // Read-mostly page pointers must not share cache lines with recycled-slot
    // RMWs. Both arrays still use one allocation and contiguous compact storage.
    constexpr auto alignment = kCacheIsolationAlignment;
    const auto pointerBytes = ((sizeof(*pages) * count + alignment - 1) / alignment) * alignment;
    const auto bytes = pointerBytes + sizeof(*available) * count * (pageSize / 32);
    try
    {
        pages = static_cast<std::atomic<Node*>*>(allocator->allocate(bytes, alignment));
    }
    catch (const runtime::OperationFailure& failure)
    {
        return std::unexpected(allocationError(failure.kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(SchedulerError::OutOfMemory);
    }
    catch (...)
    {
        return std::unexpected(SchedulerError::InternalFailure);
    }
    limit = requested;
    resource = allocator;
    pageCount = count;
    directoryBytes = bytes;
    available = reinterpret_cast<std::atomic<std::uint32_t>*>(reinterpret_cast<std::byte*>(pages) + pointerBytes);
    for (std::uint32_t index = 0; index < pageCount; ++index)
    {
        std::construct_at(pages + index, nullptr);
    }
    for (std::uint32_t word = 0; word < pageCount * (pageSize / 32); ++word)
    {
        std::construct_at(available + word, 0);
    }
    return {};
}

std::expected<void, SchedulerError> StructuredScheduler::Storage::grow() noexcept
{
    // Only cold admission holds the lifecycle mutex. No page can move or be
    // released until scheduler shutdown; lookup never pins a directory buffer.
    const auto allocated = capacity.load(std::memory_order_relaxed);
    if (allocated == limit)
    {
        return std::unexpected(SchedulerError::ResourceLimit);
    }
    const auto count = std::min<std::uint32_t>(pageSize, limit - allocated);
    Node* nodes = nullptr;
    try
    {
        nodes = static_cast<Node*>(resource->allocate(sizeof(Node) * count, alignof(Node)));
    }
    catch (const runtime::OperationFailure& failure)
    {
        return std::unexpected(allocationError(failure.kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(SchedulerError::OutOfMemory);
    }
    catch (...)
    {
        return std::unexpected(SchedulerError::InternalFailure);
    }
    for (std::uint32_t index = 0; index < count; ++index)
    {
        std::construct_at(nodes + index);
    }
    pages[allocated / pageSize].store(nodes, std::memory_order_release);
    for (std::uint32_t word = 0; word < pageSize / 32; ++word)
    {
        const std::uint32_t first = word * 32;
        const std::uint32_t bits = first < count ? std::min<std::uint32_t>(count - first, 32U) : 0U;
        const std::uint32_t mask =
            bits == 32 ? std::numeric_limits<std::uint32_t>::max() : (std::uint32_t{1} << bits) - 1;
        available[allocated / 32 + word].store(mask, std::memory_order_relaxed);
    }
    capacity.store(allocated + count, std::memory_order_release);
    return {};
}

std::uint32_t StructuredScheduler::Storage::tryReserve() noexcept
{
    const std::uint32_t count = (capacity.load(std::memory_order_acquire) + pageSize - 1) / pageSize;
    const auto hint = admissionPage.load(std::memory_order_relaxed);
    const std::uint32_t first = hint < count ? hint : 0;
    auto page = first;
    for (std::uint32_t visited = 0; visited < count; ++visited)
    {
        for (std::uint32_t word = 0; word < pageSize / 32; ++word)
        {
            auto& candidates = available[page * (pageSize / 32) + word];
            auto mask = candidates.load(std::memory_order_relaxed);
            while (mask != 0)
            {
                const auto bit = static_cast<std::uint32_t>(std::countr_zero(mask));
                if (candidates.compare_exchange_weak(
                        mask, mask & (mask - 1), std::memory_order_acquire, std::memory_order_relaxed))
                {
                    // This is only a scan hint, never an availability summary.
                    // It may be stale; a failed scan still visits every page.
                    // Update once per page transition, not once per admission.
                    if (page != first)
                    {
                        admissionPage.store(page, std::memory_order_relaxed);
                    }
                    return page * pageSize + word * 32 + bit;
                }
            }
        }
        if (++page == count)
        {
            page = 0;
        }
    }
    return kNone;
}

void StructuredScheduler::Storage::recycle(std::uint32_t slot) noexcept
{
    // A bit grants ownership only after its successful CAS, so cycling the
    // bitmap cannot expose a stale node payload. Release publishes destruction
    // and the new generation; only the next reservation reads or resets them.
    const std::uint32_t withinPage = slot % pageSize;
    const std::uint32_t bit = std::uint32_t{1} << (withinPage % 32);
    const auto previous = available[slot / 32].fetch_or(bit, std::memory_order_release);
    requireInvariant((previous & bit) == 0);
}

StructuredScheduler::StructuredScheduler(std::uint32_t limit, std::pmr::memory_resource* resource)
    : resource_(resource)
    , limit_(limit)
{
    requireInvariant(resource_ != nullptr);
}

StructuredScheduler::~StructuredScheduler()
{
    requireInvariant(currentScheduler != this);
    shuttingDown_.store(true, std::memory_order_release);
    auto* storage = published_.load(std::memory_order_acquire);
    if (storage)
    {
        for (std::uint32_t slot = 0; slot < storage->capacity.load(std::memory_order_acquire); ++slot)
        {
            Node& node = storage->at(slot);
            if (!node.leases.acquire())
            {
                continue;
            }
            Pin pin(*this, slot, node);
            if (node.parent == kNone)
            {
                static_cast<void>(node.control->requestCancellation());
                wake(slot);
            }
        }
    }
    requireInvariant(waitIdle().has_value());
    if (workers_)
    {
        workers_->stop();
        workers_->join();
        workerView_.store(nullptr, std::memory_order_release);
    }
    if (blockingWorkers_)
    {
        blockingWorkers_->stop();
        blockingWorkers_->join();
        blockingView_.store(nullptr, std::memory_order_release);
    }
    if (storage)
    {
        for (std::uint32_t slot = 0; slot < storage->capacity.load(std::memory_order_acquire); ++slot)
        {
            Node& node = storage->at(slot);
            if (!node.leases.acquire())
            {
                continue;
            }
            Pin pin(*this, slot, node);
            requireInvariant(node.parent == kNone && terminal(node.control->snapshot().phase));
            requireInvariant(reclaim(slot, pin));
        }
    }
    requireInvariant(liveJobs_.load() == 0);
}

std::expected<StructuredScheduler::Storage*, SchedulerError> StructuredScheduler::ensureStorage() noexcept
{
    if (auto* storage = published_.load(std::memory_order_acquire))
    {
        return storage;
    }
    std::lock_guard lifecycle(lifecycleMutex_);
    if (auto* storage = published_.load(std::memory_order_relaxed))
    {
        return storage;
    }
    storage_.emplace();
    if (auto result = storage_->initialize(limit_, resource_); !result)
    {
        storage_.reset();
        return std::unexpected(result.error());
    }
    published_.store(&*storage_, std::memory_order_release);
    return &*storage_;
}

std::expected<std::uint32_t, SchedulerError> StructuredScheduler::reserveSlot(Storage& storage) noexcept
{
    for (;;)
    {
        if (const auto slot = storage.tryReserve(); slot != kNone)
        {
            return slot;
        }
        if (storage.capacity.load(std::memory_order_acquire) == limit_)
        {
            return std::unexpected(SchedulerError::ResourceLimit);
        }
        std::lock_guard lifecycle(lifecycleMutex_);
        // A concurrent admission may have grown or returned a slot while this
        // thread waited. Reuse it before asking the allocation resource to grow.
        if (const auto slot = storage.tryReserve(); slot != kNone)
        {
            return slot;
        }
        if (auto result = storage.grow(); !result)
        {
            return std::unexpected(result.error());
        }
    }
}

std::expected<void, SchedulerError> StructuredScheduler::ensureQueue(Storage& storage, JobExecutor executor) noexcept
{
    WorkQueue* queue = nullptr;
    std::atomic<bool>* enabled = nullptr;
    switch (executor)
    {
    case JobExecutor::Caller:
        queue = &storage.callerReady;
        enabled = &storage.callerEnabled;
        break;
    case JobExecutor::Worker:
        queue = &storage.ready;
        enabled = &storage.workerEnabled;
        break;
    case JobExecutor::Blocking:
        queue = &storage.blockingReady;
        enabled = &storage.blockingEnabled;
        break;
    default:
        return std::unexpected(SchedulerError::InvalidState);
    }
    if (enabled->load(std::memory_order_acquire))
    {
        return {};
    }
    std::lock_guard lifecycle(lifecycleMutex_);
    if (enabled->load(std::memory_order_relaxed))
    {
        return {};
    }
    const auto initialized = queue->initialize(std::bit_ceil(std::max<std::uint32_t>(limit_, 2U)), resource_);
    if (!initialized)
    {
        return std::unexpected(queueError(initialized.error()));
    }
    // Workers may already be polling an otherwise idle scheduler. No reader
    // touches this queue's non-atomic fields before acquiring this publication.
    enabled->store(true, std::memory_order_release);
    return {};
}

StructuredScheduler::Pin StructuredScheduler::find(JobHandle job) noexcept
{
    auto* storage = published_.load(std::memory_order_acquire);
    if (job.owner != this || !storage || job.slot >= storage->capacity.load(std::memory_order_acquire))
    {
        return {};
    }
    Node& node = storage->at(job.slot);
    if (!node.leases.acquire())
    {
        return {};
    }
    Pin pin(*this, job.slot, node);
    if (node.generation != job.generation)
    {
        return {};
    }
    return pin;
}

JobHandle StructuredScheduler::handle(std::uint32_t slot) const noexcept
{
    // Caller owns a lease or the unpublished slot reservation.
    return {this, slot, published_.load(std::memory_order_acquire)->at(slot).generation};
}

void StructuredScheduler::releasePin(std::uint32_t, Node& node) noexcept
{
    const JobHandle parent{this, node.parent, node.parentGeneration};
    const auto released = node.leases.releaseState();
    requireInvariant(released != SlotLease::Release::Invalid);
    // No slot payload access after release: its owner may already recycle it.
    if (released == SlotLease::Release::Terminal && parent.slot != kNone)
    {
        notifyParent(parent);
    }
}

void StructuredScheduler::notifyParent(JobHandle parent, bool fatal) noexcept
{
    auto* storage = published_.load(std::memory_order_acquire);
    // Releasing a final observation may unblock another parent. Walk that
    // notification chain iteratively so deeply nested teardown cannot recurse.
    while (parent.slot != kNone && parent.slot < limit_)
    {
        Node& node = storage->at(parent.slot);
        if (!node.leases.acquire())
        {
            return;
        }
        if (node.generation == parent.generation)
        {
            if (fatal)
            {
                node.fatalDescendant.store(true, std::memory_order_release);
                static_cast<void>(node.control->requestCancellation());
            }
            wake(parent.slot);
        }
        const JobHandle next{this, node.parent, node.parentGeneration};
        const auto released = node.leases.releaseState();
        requireInvariant(released != SlotLease::Release::Invalid);
        if (released != SlotLease::Release::Terminal)
        {
            return;
        }
        parent = next;
        fatal = false;
    }
}

std::expected<JobHandle, SchedulerError> StructuredScheduler::submit(JobBody body, JobExecutor executor) noexcept
{
    if (currentScheduler == this || shuttingDown_.load(std::memory_order_acquire))
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    switch (executor)
    {
    case JobExecutor::Caller:
        if (std::this_thread::get_id() != callerThread_)
        {
            return std::unexpected(SchedulerError::InvalidState);
        }
        break;
    case JobExecutor::Worker:
        break;
    case JobExecutor::Blocking:
        if (const auto started = ensureBlockingWorkers(); !started)
        {
            return std::unexpected(started.error());
        }
        break;
    default:
        return std::unexpected(SchedulerError::InvalidState);
    }
    return create(kNone, body, executor);
}

std::uint32_t StructuredScheduler::liveJobs() const noexcept
{
    return liveJobs_.load(std::memory_order_acquire);
}

std::expected<JobHandle, SchedulerError>
StructuredScheduler::submitChild(JobHandle parent, JobBody body, JobExecutor executor, bool deferred) noexcept
{
    if (currentScheduler != this || currentJob.slot != parent.slot || currentJob.generation != parent.generation)
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    auto node = find(parent);
    if (!node)
    {
        return std::unexpected(SchedulerError::InvalidHandle);
    }
    if (node->control->snapshot().phase != OperationPhase::Running)
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    if (shuttingDown_.load(std::memory_order_acquire) || observeCancellation(parent.slot, *node))
    {
        return std::unexpected(SchedulerError::Cancelled);
    }
    return create(parent.slot, body, executor, deferred);
}

std::expected<JobHandle, SchedulerError>
StructuredScheduler::create(std::uint32_t parent, JobBody body, JobExecutor executor, bool deferred) noexcept
{
    if (!body.resume)
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    if (limit_ == 0)
    {
        return std::unexpected(SchedulerError::ResourceLimit);
    }
    const auto available = ensureStorage();
    if (!available)
    {
        return std::unexpected(available.error());
    }
    Storage& storage = **available;
    if (const auto initialized = ensureQueue(storage, executor); !initialized)
    {
        return std::unexpected(initialized.error());
    }
    const auto reserved = reserveSlot(storage);
    if (!reserved)
    {
        return std::unexpected(reserved.error());
    }
    const auto slot = *reserved;
    Node& node = storage.at(slot);
    node.control.emplace();
    node.body = body;
    node.parent = parent;
    node.parentGeneration = parent == kNone ? 0 : storage.at(parent).generation;
    node.firstChild = node.nextSibling = node.previousSibling = kNone;
    node.firstDeferred = node.nextDeferred = kNone;
    node.awaited = node.waiting = node.closing = false;
    node.outcome = OperationOutcome::Completed;
    node.executor = executor;
    node.dispatch.store(deferred ? DispatchState::Running : DispatchState::Idle, std::memory_order_relaxed);
    node.fatalDescendant.store(false, std::memory_order_relaxed);
    if (parent != kNone)
    {
        Node& owner = storage.at(parent);
        node.nextSibling = owner.firstChild;
        if (owner.firstChild != kNone)
        {
            storage.at(owner.firstChild).previousSibling = slot;
        }
        owner.firstChild = slot;
        if (deferred)
        {
            node.nextDeferred = owner.firstDeferred;
            owner.firstDeferred = slot;
        }
    }
    requireInvariant(node.control->schedule());
    liveJobs_.fetch_add(1, std::memory_order_acq_rel);
    const auto result = handle(slot);
    requireInvariant(node.leases.publish());
    // The structural owner retains the admitted slot. Queue publication takes
    // an execution lease before any worker can access its payload.
    enqueue(slot);
    return result;
}

void StructuredScheduler::releaseDeferred(Node& parent) noexcept
{
    auto* storage = published_.load(std::memory_order_acquire);
    auto child = std::exchange(parent.firstDeferred, kNone);
    while (child != kNone)
    {
        auto& node = storage->at(child);
        const auto next = std::exchange(node.nextDeferred, kNone);
        // start/await may borrow parent storage. Publish only after the parent's
        // resume callback and its local destructors have completely returned.
        // Cancellation notifications coalesce behind the same dispatch gate.
        requireInvariant(node.dispatch.exchange(DispatchState::Idle, std::memory_order_acq_rel) ==
                         DispatchState::Reschedule);
        enqueue(child);
        child = next;
    }
}

void StructuredScheduler::enqueue(std::uint32_t slot) noexcept
{
    Storage& storage = *published_.load(std::memory_order_acquire);
    Node& node = storage.at(slot);
    auto state = node.dispatch.load(std::memory_order_acquire);
    for (;;)
    {
        switch (state)
        {
        case DispatchState::Queued:
        case DispatchState::Reschedule:
            return;
        case DispatchState::Running:
            if (node.dispatch.compare_exchange_weak(state, DispatchState::Reschedule, std::memory_order_acq_rel))
            {
                return;
            }
            break;
        case DispatchState::Idle:
            if (node.dispatch.compare_exchange_weak(state, DispatchState::Queued, std::memory_order_acq_rel))
            {
                goto publish;
            }
            break;
        }
    }
publish:
    requireInvariant(node.leases.acquire());
    runnable_.fetch_add(1, std::memory_order_acq_rel);
    // There is at most one ready entry per admitted slot. A failed reservation
    // can only be a temporary publication/recycle gap, not capacity exhaustion.
    switch (node.executor)
    {
    case JobExecutor::Caller:
        while (!storage.callerReady.tryPush(slot))
        {
            std::this_thread::yield();
        }
        callerWake_.signal();
        break;
    case JobExecutor::Worker:
        while (!storage.ready.tryPush(slot))
        {
            std::this_thread::yield();
        }
        if (auto* pool = workerView_.load(std::memory_order_acquire))
        {
            pool->notify();
        }
        else
        {
            callerWake_.signal();
        }
        break;
    case JobExecutor::Blocking:
        while (!storage.blockingReady.tryPush(slot))
        {
            std::this_thread::yield();
        }
        if (auto* pool = blockingView_.load(std::memory_order_acquire))
        {
            pool->notify();
        }
        break;
    }
}

void StructuredScheduler::wake(std::uint32_t slot) noexcept
{
    Node& node = published_.load(std::memory_order_acquire)->at(slot);
    if (node.control->signal())
    {
        enqueue(slot);
    }
}

bool StructuredScheduler::observeCancellation(std::uint32_t slot, Node& node) noexcept
{
    auto* storage = published_.load(std::memory_order_acquire);
    for (auto ancestor = node.parent; ancestor != kNone; ancestor = storage->at(ancestor).parent)
    {
        if (storage->at(ancestor).control->snapshot().cancellationRequested)
        {
            static_cast<void>(node.control->requestCancellation());
            break;
        }
    }
    const auto state = node.control->snapshot();
    const auto observed = node.control->observeCancellation({&*node.control, state.epoch});
    static_cast<void>(slot);
    return !observed || *observed;
}

bool StructuredScheduler::safePoint(JobHandle job) noexcept
{
    if (currentScheduler != this || currentJob.slot != job.slot || currentJob.generation != job.generation)
    {
        return true;
    }
    return observeCancellation(job.slot, published_.load(std::memory_order_acquire)->at(job.slot));
}

bool StructuredScheduler::hasPendingChildren(Node& node, bool all) const noexcept
{
    auto* storage = published_.load(std::memory_order_acquire);
    for (auto child = node.firstChild; child != kNone; child = storage->at(child).nextSibling)
    {
        const Node& pending = storage->at(child);
        if ((all || pending.awaited) && (!terminal(pending.control->snapshot().phase) || pending.leases.users() != 0))
        {
            return true;
        }
    }
    return false;
}

void StructuredScheduler::clearWait(Node& node) noexcept
{
    if (!node.waiting)
    {
        return;
    }
    auto* storage = published_.load(std::memory_order_acquire);
    for (auto child = node.firstChild; child != kNone; child = storage->at(child).nextSibling)
    {
        storage->at(child).awaited = false;
    }
    node.waiting = false;
}

std::expected<bool, SchedulerError> StructuredScheduler::waitFor(JobHandle parent,
                                                                 std::span<const JobHandle> children) noexcept
{
    if (currentScheduler != this || currentJob.slot != parent.slot || currentJob.generation != parent.generation)
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    auto node = find(parent);
    if (!node)
    {
        return std::unexpected(SchedulerError::InvalidHandle);
    }
    if (node->control->snapshot().phase != OperationPhase::Running || node->waiting || children.empty())
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    if (observeCancellation(parent.slot, *node))
    {
        return std::unexpected(SchedulerError::Cancelled);
    }
    node->waiting = true;
    for (const auto child : children)
    {
        auto pending = find(child);
        const bool valid = pending && pending->parent == parent.slot;
        if (!valid || pending->awaited)
        {
            clearWait(*node);
            return std::unexpected(valid ? SchedulerError::InvalidState : SchedulerError::InvalidHandle);
        }
        pending->awaited = true; // Only the parent touches its children's marks.
    }
    const bool complete = !hasPendingChildren(*node, false);
    if (complete)
    {
        clearWait(*node);
    }
    return complete;
}

std::expected<void, SchedulerError> StructuredScheduler::cancel(JobHandle job) noexcept
{
    auto node = find(job);
    if (!node)
    {
        return std::unexpected(SchedulerError::InvalidHandle);
    }
    static_cast<void>(node->control->requestCancellation());
    wake(job.slot);
    return {};
}

std::expected<OperationSnapshot, SchedulerError> StructuredScheduler::inspect(JobHandle job) const noexcept
{
    auto node = const_cast<StructuredScheduler*>(this)->find(job);
    if (!node)
    {
        return std::unexpected(SchedulerError::InvalidHandle);
    }
    return node->control->snapshot();
}

void StructuredScheduler::beginCompletion(std::uint32_t slot, OperationTicket ticket, OperationOutcome outcome) noexcept
{
    auto* storage = published_.load(std::memory_order_acquire);
    Node& node = storage->at(slot);
    const auto state = node.control->snapshot();
    requireInvariant(ticket.owner == &*node.control && ticket.epoch == state.epoch);
    if (outcome != OperationOutcome::Fatal && state.cancellationObserved)
    {
        outcome = OperationOutcome::Cancelled;
    }
    node.outcome = outcome;
    node.closing = true;
    for (auto child = node.firstChild; child != kNone; child = storage->at(child).nextSibling)
    {
        static_cast<void>(storage->at(child).control->requestCancellation());
        wake(child);
    }
}

bool StructuredScheduler::finishCompletion(std::uint32_t slot, OperationTicket ticket) noexcept
{
    Node& node = published_.load(std::memory_order_acquire)->at(slot);
    if (hasPendingChildren(node, true))
    {
        return false;
    }
    while (node.firstChild != kNone)
    {
        const auto child = node.firstChild;
        auto pin = find(handle(child));
        requireInvariant(static_cast<bool>(pin));
        if (!reclaim(child, pin))
        {
            return false;
        }
    }
    if (node.fatalDescendant.load(std::memory_order_acquire))
    {
        node.outcome = OperationOutcome::Fatal;
    }
    requireInvariant(node.control->beginCleanup(ticket, node.outcome));
    if (node.body.cleanup)
    {
        node.body.cleanup(node.body.frame, node.outcome);
    }
    if (node.outcome == OperationOutcome::Fatal && node.parent != kNone)
    {
        notifyParent({this, node.parent, node.parentGeneration}, true);
    }
    requireInvariant(node.control->publishCompletion(ticket));
    requireInvariant(node.leases.markTerminal());
    return true;
}

bool StructuredScheduler::reclaim(std::uint32_t slot, Pin& pin) noexcept
{
    Node& node = *pin;
    requireInvariant(terminal(node.control->snapshot().phase));
    // Completion may be visible to a host before the dispatch tail retires.
    // Like an outstanding observer lease, that is a retryable join boundary.
    if (node.dispatch.load(std::memory_order_acquire) != DispatchState::Idle)
    {
        return false;
    }
    if (!node.leases.reclaimSoleLease())
    {
        return false;
    }
    requireInvariant(node.control->join().has_value());
    auto* storage = published_.load(std::memory_order_acquire);
    if (node.parent != kNone)
    {
        if (node.previousSibling != kNone)
        {
            storage->at(node.previousSibling).nextSibling = node.nextSibling;
        }
        else
        {
            storage->at(node.parent).firstChild = node.nextSibling;
        }
        if (node.nextSibling != kNone)
        {
            storage->at(node.nextSibling).previousSibling = node.previousSibling;
        }
    }
    if (node.body.destroy)
    {
        node.body.destroy(node.body.frame);
    }
    node.body = {};
    node.control.reset();
    const bool reusable = node.generation != std::numeric_limits<std::uint64_t>::max();
    if (reusable)
    {
        ++node.generation;
    }
    liveJobs_.fetch_sub(1, std::memory_order_acq_rel);
    pin.disarm();
    if (reusable)
    {
        storage->recycle(slot);
    }
    return true;
}

std::expected<OperationOutcome, SchedulerError> StructuredScheduler::consume(JobHandle child,
                                                                             std::uint32_t parent) noexcept
{
    if (parent != kNone && (currentScheduler != this || currentJob.slot != parent))
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    auto pin = find(child);
    if (!pin)
    {
        return std::unexpected(SchedulerError::InvalidHandle);
    }
    if (pin->executor == JobExecutor::Caller && std::this_thread::get_id() != callerThread_)
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    const auto state = pin->control->snapshot();
    if (pin->parent != parent || !terminal(state.phase))
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    const auto outcome = state.phase == OperationPhase::Fatal       ? OperationOutcome::Fatal
                         : state.phase == OperationPhase::Cancelled ? OperationOutcome::Cancelled
                                                                    : OperationOutcome::Completed;
    if (!reclaim(child.slot, pin))
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    return outcome;
}

std::expected<OperationOutcome, SchedulerError> StructuredScheduler::join(JobHandle root) noexcept
{
    if (currentScheduler == this)
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    return consume(root, kNone);
}

std::expected<bool, SchedulerError> StructuredScheduler::runOne() noexcept
{
    if (runnable_.load(std::memory_order_acquire) == 0)
    {
        if (currentScheduler == this)
        {
            return std::unexpected(SchedulerError::InvalidState);
        }
        return false;
    }
    return dispatchOne(std::this_thread::get_id() == callerThread_, true);
}

std::expected<bool, SchedulerError> StructuredScheduler::dispatchOne(
    bool caller, bool worker, bool blocking, WorkerPool* registeredPool, std::size_t workerIndex) noexcept
{
    if (currentScheduler == this)
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    auto* storage = published_.load(std::memory_order_acquire);
    std::uint32_t slot = kNone;
    const auto takeCaller = [&]() noexcept
    {
        if (!caller || !storage->callerEnabled.load(std::memory_order_acquire) || !storage->callerReady.tryPop(slot))
        {
            return false;
        }
        preferWorker_ = true;
        return true;
    };
    const auto takeWorker = [&]() noexcept
    {
        if (!worker || !storage->workerEnabled.load(std::memory_order_acquire) || !storage->ready.tryPop(slot))
        {
            return false;
        }
        if (caller)
        {
            preferWorker_ = false;
        }
        return true;
    };
    const bool available =
        storage &&
        (blocking ? storage->blockingEnabled.load(std::memory_order_acquire) && storage->blockingReady.tryPop(slot)
                  : (caller && worker && preferWorker_ ? takeWorker() || takeCaller() : takeCaller() || takeWorker()));
    if (!available)
    {
        return false;
    }
    if (registeredPool)
    {
        registeredPool->beginWork(workerIndex);
    }
    auto* previousScheduler = currentScheduler;
    const auto previousJob = currentJob;
    currentScheduler = this;
    currentJob = handle(slot);
    {
        Node& node = storage->at(slot);
        Pin running(*this, slot, node); // Adopt the ready queue's retained lease.
        requireInvariant(node.dispatch.exchange(DispatchState::Running, std::memory_order_acq_rel) ==
                         DispatchState::Queued);
        const auto permit = node.control->acquireRun();
        requireInvariant(permit.has_value());
        bool wait = false;
        if (!node.closing && (!permit->enterUserCode || observeCancellation(slot, node)))
        {
            beginCompletion(slot, permit->ticket, OperationOutcome::Cancelled);
        }
        if (!node.closing && node.waiting && hasPendingChildren(node, false))
        {
            wait = true;
        }
        else if (!node.closing)
        {
            clearWait(node);
            JobContext context(*this, handle(slot), node.executor);
            const auto step = node.body.resume(node.body.frame, context);
            switch (step)
            {
            case JobStep::Completed:
                beginCompletion(slot, permit->ticket, OperationOutcome::Completed);
                break;
            case JobStep::Fatal:
                beginCompletion(slot, permit->ticket, OperationOutcome::Fatal);
                break;
            case JobStep::Yield:
            case JobStep::Wait:
                if (observeCancellation(slot, node))
                {
                    beginCompletion(slot, permit->ticket, OperationOutcome::Cancelled);
                }
                else
                {
                    if (step == JobStep::Yield)
                    {
                        clearWait(node);
                    }
                    wait = true;
                }
                break;
            default:
                beginCompletion(slot, permit->ticket, OperationOutcome::Fatal);
                break;
            }
        }
        if (node.closing)
        {
            wait = !finishCompletion(slot, permit->ticket);
        }
        if (wait)
        {
            requireInvariant(node.control->suspend(permit->ticket));
            // Publish suspension before checking completion. A child completing
            // on either side of this check must either enqueue us or be observed.
            if ((!node.closing && node.control->snapshot().cancellationRequested) ||
                (node.closing ? !hasPendingChildren(node, true) : !node.waiting || !hasPendingChildren(node, false)))
            {
                wake(slot);
            }
        }
        releaseDeferred(node);
        // A wake may observe Suspended while this dispatch still reads the
        // frame and child list. Defer queue publication until all such accesses
        // finish; the next worker acquires them through the queue publication.
        const auto dispatch = node.dispatch.exchange(DispatchState::Idle, std::memory_order_acq_rel);
        requireInvariant(dispatch == DispatchState::Running || dispatch == DispatchState::Reschedule);
        if (dispatch == DispatchState::Reschedule)
        {
            enqueue(slot);
        }
    }
    currentScheduler = previousScheduler;
    currentJob = previousJob;
    if (runnable_.fetch_sub(1, std::memory_order_acq_rel) == 1)
    {
        runnable_.notify_all();
        callerWake_.signal();
    }
    return true;
}

std::expected<void, SchedulerError> StructuredScheduler::startWorkers(std::size_t count) noexcept
{
    if (currentScheduler == this)
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    return startPool(count, false, false);
}

std::expected<void, SchedulerError> StructuredScheduler::ensureWorkers(std::size_t count) noexcept
{
    if (workerView_.load(std::memory_order_acquire))
    {
        return {};
    }
    return startPool(count, false, true);
}

std::expected<void, SchedulerError> StructuredScheduler::ensureBlockingWorkers(std::size_t count) noexcept
{
    if (blockingView_.load(std::memory_order_acquire))
    {
        return {};
    }
    return startPool(count, true, true);
}

std::expected<void, SchedulerError>
StructuredScheduler::startPool(std::size_t count, bool blocking, bool idempotent) noexcept
{
    if (count == 0)
    {
        const auto available = std::thread::hardware_concurrency();
        if (!std::in_range<std::size_t>(available))
        {
            return std::unexpected(SchedulerError::ResourceLimit);
        }
        count = available == 0 ? 1 : static_cast<std::size_t>(available);
    }
    std::unique_lock lifecycle(lifecycleMutex_);
    if (shuttingDown_.load())
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    auto& owner = blocking ? blockingWorkers_ : workers_;
    auto& view = blocking ? blockingView_ : workerView_;
    if (owner)
    {
        return idempotent ? std::expected<void, SchedulerError>{} : std::unexpected(SchedulerError::InvalidState);
    }
    WorkerPoolOwner staged;
    auto failure = SchedulerError::InternalFailure;
    try
    {
        staged.reset(std::pmr::polymorphic_allocator<WorkerPool>{resource_}.new_object<WorkerPool>(count, resource_));
        for (std::size_t index = 0; index < count; ++index)
        {
            staged->threads[index] = std::thread(
                [this, pool = staged.get(), index, blocking]() noexcept
                {
                    while (!pool->enabled.load(std::memory_order_acquire))
                    {
                        pool->enabled.wait(false, std::memory_order_acquire);
                    }
                    const std::uint32_t bit = std::uint32_t{1} << (index % WorkerPool::kWorkersPerGroup);
                    auto& parked = pool->parked[index / WorkerPool::kWorkersPerGroup].mask;
                    for (;;)
                    {
                        if (pool->stopping.load(std::memory_order_acquire))
                        {
                            return;
                        }
                        auto ran = dispatchOne(false, !blocking, blocking);
                        requireInvariant(ran.has_value());
                        if (*ran)
                        {
                            continue;
                        }
                        pool->parking[index].sleeping.store(true, std::memory_order_release);
                        parked.fetch_or(bit, std::memory_order_acq_rel);
                        ran = dispatchOne(false, !blocking, blocking, pool, index);
                        requireInvariant(ran.has_value());
                        if (*ran)
                        {
                            continue;
                        }
                        while (pool->parking[index].sleeping.load(std::memory_order_acquire) &&
                               !pool->stopping.load(std::memory_order_acquire))
                        {
                            pool->parking[index].sleeping.wait(true, std::memory_order_acquire);
                        }
                        parked.fetch_and(~bit, std::memory_order_acq_rel);
                        pool->parking[index].sleeping.store(false, std::memory_order_release);
                    }
                });
        }
        owner = std::move(staged);
        view.store(owner.get(), std::memory_order_release);
        owner->enabled.store(true, std::memory_order_release);
        owner->enabled.notify_all();
        return {};
    }
    catch (const runtime::OperationFailure& cause)
    {
        failure = allocationError(cause.kind);
    }
    catch (const std::bad_alloc&)
    {
        failure = SchedulerError::OutOfMemory;
    }
    catch (const std::length_error&)
    {
        failure = SchedulerError::ResourceLimit;
    }
    catch (const std::system_error&)
    {
        failure = SchedulerError::ResourceLimit;
    }
    catch (...)
    {
        failure = SchedulerError::InternalFailure;
    }
    if (staged)
    {
        staged->stop();
    }
    lifecycle.unlock();
    staged.reset();
    return std::unexpected(failure);
}

std::expected<void, SchedulerError> StructuredScheduler::waitIdle() noexcept
{
    if (currentScheduler == this || std::this_thread::get_id() != callerThread_)
    {
        return std::unexpected(SchedulerError::InvalidState);
    }
    for (;;)
    {
        const auto pending = runnable_.load(std::memory_order_acquire);
        if (pending == 0)
        {
            return {};
        }
        const bool workerPool = workerView_.load(std::memory_order_acquire) != nullptr;
        if (workerPool || blockingView_.load(std::memory_order_acquire))
        {
            callerWake_.arm();
            const auto ran = dispatchOne(true, !workerPool);
            if (!ran)
            {
                callerWake_.disarm();
                return std::unexpected(ran.error());
            }
            if (*ran || runnable_.load(std::memory_order_acquire) == 0)
            {
                callerWake_.disarm();
                continue;
            }
            callerWake_.wait();
        }
        else
        {
            const auto ran = dispatchOne(true, true);
            if (!ran)
            {
                return std::unexpected(ran.error());
            }
            if (!*ran)
            {
                std::this_thread::yield();
            }
        }
    }
}

bool StructuredScheduler::bindIdleCaller() noexcept
{
    if (currentScheduler == this || liveJobs_.load(std::memory_order_acquire) != 0 ||
        runnable_.load(std::memory_order_acquire) != 0)
    {
        return false;
    }
    callerThread_ = std::this_thread::get_id();
    preferWorker_ = false;
    return true;
}
}
