#include "Runtime/HostObjects.h"
#include "Runtime/FloatingEnvironment.h"
#include "Runtime/ThreadIdentity.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <exception>
#include <limits>
#include <memory>
#include <utility>
#include <cstdint>

namespace litrity::runtime
{
namespace
{
std::atomic<std::uint64_t> nextIdentity{1};
constexpr std::uint64_t kTransferring = std::numeric_limits<std::uint64_t>::max();

std::uint32_t pageStart(std::uint32_t page) noexcept
{
    return page ? std::uint32_t{1} << (page + 2U) : std::uint32_t{0};
}

std::uint32_t pageIndex(std::uint32_t index) noexcept
{
    return std::bit_width(index | 7U) - 3U;
}

std::uint32_t wordCount(std::uint32_t count) noexcept
{
    return static_cast<std::uint32_t>((std::uint64_t{count} + 63) / 64);
}

std::uint64_t newIdentity() noexcept
{
    auto value = nextIdentity.load();
    for (;;)
    {
        if (value == std::numeric_limits<std::uint64_t>::max())
        {
            return 0; // Never reuse a table identity.
        }
        if (nextIdentity.compare_exchange_weak(value, value + 1))
        {
            return value;
        }
    }
}

HostObjectError allocationError(AllocationError error)
{
    if (error == AllocationError::ResourceLimit)
    {
        return HostObjectError::ResourceLimit;
    }
    if (error == AllocationError::OutOfMemory)
    {
        return HostObjectError::OutOfMemory;
    }
    return HostObjectError::InternalFailure;
}
} // namespace

struct HostObjectTable::Slot
{
    Slot() noexcept = default;
    HostObjectDescriptor descriptor;
    std::uint64_t thread = 0;
    std::atomic<std::uint64_t> generation{1};
    std::atomic<std::uint64_t> references{0};
    std::uint64_t leases = 0;
    bool mutableLease = false;
    std::uint32_t nextRetired = std::numeric_limits<std::uint32_t>::max();
    std::atomic<std::uint32_t> parallelAccess{0};
};

struct HostObjectTable::PendingPage
{
    RuntimeAllocation allocation;
    PendingPage* next;
};

struct HostObjectTable::CallbackScope
{
    static thread_local CallbackScope* current;
    HostObjectTable* owner;
    CallbackScope* previous = current;

    explicit CallbackScope(HostObjectTable& table) noexcept
        : owner(&table)
    {
        current = this;
    }

    ~CallbackScope()
    {
        current = previous;
    }
};

thread_local HostObjectTable::CallbackScope* HostObjectTable::CallbackScope::current = nullptr;

bool HostObjectTable::inCallback() const noexcept
{
    for (auto* scope = CallbackScope::current; scope; scope = scope->previous)
    {
        if (scope->owner == this)
        {
            return true;
        }
    }
    return false;
}

HostObjectLease::~HostObjectLease()
{
    if (owner_ != nullptr)
    {
        owner_->endBorrow(slot_, mutable_, parallel_, thread_);
    }
}

void* HostObjectLease::data() const noexcept
{
    if (!owner_)
    {
        return nullptr;
    }
    if (owner_->inCallback())
    {
        owner_->poisoned_ = true;
        return nullptr;
    }
    if (parallel_)
    {
        if (thread_ != runtime::currentThreadIdentity())
        {
            owner_->poisoned_ = true;
            return nullptr;
        }
        return owner_->poisoned() ? nullptr : object_;
    }
    // Allocator callbacks can run during slot replacement. Reject before even
    // forming a reference into that storage, just like table lookup does.
    if (owner_->poisoned())
    {
        return nullptr;
    }
    const auto& slot = *owner_->findSlot(slot_);
    if (slot.descriptor.threadAffine && slot.thread != runtime::currentThreadIdentity())
    {
        owner_->poisoned_ = true;
        return nullptr;
    }
    return object_;
}

HostObjectLease::HostObjectLease(HostObjectLease&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr))
    , slot_(other.slot_)
    , object_(std::exchange(other.object_, nullptr))
    , mutable_(other.mutable_)
    , parallel_(other.parallel_)
    , thread_(other.thread_)
{
}

HostObjectLease& HostObjectLease::operator=(HostObjectLease&& other) noexcept
{
    if (this == &other)
    {
        return *this;
    }
    if (owner_ != nullptr)
    {
        owner_->endBorrow(slot_, mutable_, parallel_, thread_);
    }
    owner_ = std::exchange(other.owner_, nullptr);
    slot_ = other.slot_;
    object_ = std::exchange(other.object_, nullptr);
    mutable_ = other.mutable_;
    parallel_ = other.parallel_;
    thread_ = other.thread_;
    return *this;
}

HostObjectExecution::~HostObjectExecution()
{
    close();
}

HostObjectExecution::HostObjectExecution(HostObjectExecution&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr))
{
}

HostObjectExecution& HostObjectExecution::operator=(HostObjectExecution&& other) noexcept
{
    if (this != &other)
    {
        close();
        owner_ = std::exchange(other.owner_, nullptr);
    }
    return *this;
}

std::expected<HostObjectLease, HostObjectError> HostObjectExecution::borrow(HostObjectToken token,
                                                                            std::uint32_t exactType,
                                                                            std::uint32_t permissions,
                                                                            HostObjectAccess access) const noexcept
{
    if (!owner_)
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    return owner_->borrowConcurrent(token, exactType, permissions, access);
}

std::expected<void, HostObjectError> HostObjectExecution::finish() noexcept
{
    if (!owner_)
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    auto expected = HostObjectTable::kExecuting;
    if (!owner_->execution_.compare_exchange_strong(expected, 0, std::memory_order_acq_rel))
    {
        return std::unexpected(HostObjectError::BorrowConflict);
    }
    auto* owner = std::exchange(owner_, nullptr);
    owner->reclaimRetired();
    if (owner->poisoned())
    {
        return std::unexpected(HostObjectError::InternalFailure);
    }
    return {};
}

std::expected<HostObjectToken, HostObjectError>
HostObjectExecution::transferOwnership(HostObjectToken token, HostObjectAccess destination) const noexcept
{
    if (!owner_)
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    return owner_->transferConcurrent(token, destination);
}

std::expected<HostObjectToken, HostObjectError> HostObjectExecution::clone(HostObjectToken token) const noexcept
{
    if (!owner_)
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    return owner_->cloneConcurrent(token);
}

std::expected<void, HostObjectError> HostObjectExecution::release(HostObjectToken token) const noexcept
{
    if (!owner_)
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    return owner_->releaseConcurrent(token);
}

std::expected<HostObjectToken, HostObjectError> HostObjectExecution::insert(HostObjectDescriptor descriptor,
                                                                            const bool* rejected) const noexcept
{
    if (!owner_)
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    return owner_->insertConcurrent(descriptor, rejected);
}

void HostObjectExecution::close() noexcept
{
    if (!owner_ || finish())
    {
        return;
    }
    if (!owner_)
    {
        return;
    }
    // Misordered scope teardown cannot free metadata still used by a callback.
    // Close admission now; the last lease releases the frozen phase.
    auto* owner = std::exchange(owner_, nullptr);
    owner->poisoned_ = true;
    const auto previous = owner->execution_.fetch_or(HostObjectTable::kClosing, std::memory_order_acq_rel);
    if (!(previous & HostObjectTable::kExecutionPins))
    {
        owner->execution_.store(0, std::memory_order_release);
    }
}

HostObjectTable::HostObjectTable(RuntimeAllocator& allocator, std::uint32_t maximumObjects) noexcept
    : HostObjectTable(allocator, maximumObjects, runtime::currentThreadIdentity())
{
}

HostObjectTable::HostObjectTable(RuntimeAllocator& allocator,
                                 std::uint32_t maximumObjects,
                                 std::uint64_t mainThread) noexcept
    : allocator_(allocator)
    , identity_(newIdentity())
    , maximumObjects_(maximumObjects)
    , mainThread_(mainThread)
{
    poisoned_ = identity_ == 0 || mainThread_ == 0;
}

HostObjectTable::~HostObjectTable()
{
    const auto closed = close();
    if (!closed && closed.error() != HostObjectError::InternalFailure)
    {
        std::terminate();
    }
    if (pendingPages_.load(std::memory_order_relaxed) != nullptr)
    {
        std::terminate();
    }
    for (std::uint32_t page = 0; page < kPageCount; ++page)
    {
        if (storage_[page].data() != nullptr)
        {
            // Explicit close can retain an object or backing allocation for
            // retry. Final destruction must not discard that physical owner.
            std::terminate();
        }
    }
}

std::expected<void, HostObjectError> HostObjectTable::close() noexcept
{
    if (inCallback())
    {
        poisoned_ = true;
        return std::unexpected(HostObjectError::InvalidState);
    }
    if (execution_.load(std::memory_order_acquire) || serialLeases_)
    {
        return std::unexpected(HostObjectError::BorrowConflict);
    }
    if (!canDestroyOnCurrentThread())
    {
        return std::unexpected(HostObjectError::WrongThread);
    }
    poisoned_.store(true, std::memory_order_relaxed);
    bool failed = false;
    for (std::uint32_t page = 0; page < kPageCount; ++page)
    {
        auto* memory = pages_[page].load(std::memory_order_relaxed);
        if (memory)
        {
            const auto count = pageSize(page);
            auto* slots = pageSlots(memory, count);
            bool retained = false;
            for (std::uint32_t index = 0; index < count; ++index)
            {
                auto& descriptor = slots[index].descriptor;
                if (descriptor.release == nullptr)
                {
                    // Borrowed capabilities own no provider payload. Closing
                    // their metadata needs neither a callback nor affinity.
                    descriptor = {};
                }
                else if (descriptor.object != nullptr && !reclaim(pageStart(page) + index))
                {
                    failed = true;
                    retained |= descriptor.object != nullptr;
                }
            }
            if (retained)
            {
                continue;
            }
            for (std::uint32_t index = 0; index < count; ++index)
            {
                std::destroy_at(slots + index);
            }
            auto* words = static_cast<std::atomic<std::uint64_t>*>(memory);
            for (std::uint32_t index = 0; index < wordCount(count); ++index)
            {
                std::destroy_at(words + index);
            }
            // Ended slot lifetimes are never inspected again, even if page
            // deallocation admission fails. storage_ retains that raw owner.
            pages_[page].store(nullptr, std::memory_order_relaxed);
        }
        if (storage_[page].data() != nullptr)
        {
            CallbackScope callback(*this);
            if (!allocator_.release(storage_[page]))
            {
                failed = true;
            }
        }
    }
    // Joined execution and serialized close exclude further page publication.
    // No read-modify-write is needed on the ordinary empty-pending path.
    auto* pending = pendingPages_.load(std::memory_order_acquire);
    pendingPages_.store(nullptr, std::memory_order_relaxed);
    while (pending != nullptr)
    {
        auto* next = pending->next;
        auto allocation = std::move(pending->allocation);
        std::destroy_at(pending);
        {
            CallbackScope callback(*this);
            if (!allocator_.release(allocation))
            {
                failed = true;
            }
        }
        if (allocation.data() != nullptr)
        {
            retainPage(std::move(allocation));
        }
        pending = next;
    }
    return failed ? std::unexpected(HostObjectError::InternalFailure) : std::expected<void, HostObjectError>{};
}

bool HostObjectTable::canDestroyOnCurrentThread() const noexcept
{
    if (execution_.load(std::memory_order_acquire) || serialLeases_)
    {
        return false;
    }
    const auto thread = runtime::currentThreadIdentity();
    for (std::uint32_t page = 0; page < kPageCount; ++page)
    {
        auto* memory = pages_[page].load(std::memory_order_relaxed);
        if (!memory)
        {
            continue;
        }
        const auto count = pageSize(page);
        const auto* slots = pageSlots(memory, count);
        for (std::uint32_t index = 0; index < count; ++index)
        {
            if (slots[index].descriptor.object && slots[index].descriptor.release &&
                slots[index].descriptor.threadAffine && slots[index].thread != thread)
            {
                return false;
            }
        }
    }
    return true;
}

std::uint32_t HostObjectTable::pageSize(std::uint32_t page) const noexcept
{
    const auto start = pageStart(page);
    if (start >= maximumObjects_)
    {
        return 0;
    }
    return std::min<std::uint32_t>(maximumObjects_ - start, page ? start : 8U);
}

HostObjectTable::Slot* HostObjectTable::pageSlots(void* storage, std::uint32_t count) noexcept
{
    const auto masks = std::uint64_t{wordCount(count)} * sizeof(std::atomic<std::uint64_t>);
    const auto offset = (masks + alignof(Slot) - 1) & ~(std::uint64_t{alignof(Slot)} - 1);
    return reinterpret_cast<Slot*>(static_cast<std::byte*>(storage) + static_cast<std::size_t>(offset));
}

HostObjectTable::Slot* HostObjectTable::findSlot(std::uint32_t index) const noexcept
{
    if (index >= maximumObjects_)
    {
        return nullptr;
    }
    const auto page = pageIndex(index);
    auto* storage = pages_[page].load(std::memory_order_acquire);
    return storage ? pageSlots(storage, pageSize(page)) + index - pageStart(page) : nullptr;
}

std::expected<void*, HostObjectError> HostObjectTable::grow(std::uint32_t page) noexcept
{
    CallbackScope callback(*this);
    const auto count = pageSize(page);
    const auto words = wordCount(count);
    const auto masks = std::uint64_t{words} * sizeof(std::atomic<std::uint64_t>);
    const auto offset = (masks + alignof(Slot) - 1) & ~(std::uint64_t{alignof(Slot)} - 1);
    const auto alignment = (std::max)(alignof(Slot), alignof(std::atomic<std::uint64_t>));
    auto allocation = allocator_.allocate(offset + std::uint64_t{count} * sizeof(Slot), alignment);
    if (!allocation)
    {
        return std::unexpected(allocationError(allocation.error()));
    }
    auto* memory = allocation->data();
    auto* available = static_cast<std::atomic<std::uint64_t>*>(memory);
    auto* slots = pageSlots(memory, count);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        std::construct_at(slots + index);
    }
    for (std::uint32_t index = 0; index < words; ++index)
    {
        const std::uint32_t remaining = count - index * 64U;
        std::construct_at(available + index,
                          remaining >= 64 ? std::numeric_limits<std::uint64_t>::max()
                                          : (std::uint64_t{1} << remaining) - 1);
    }
    void* observed = nullptr;
    if (!poisoned() &&
        pages_[page].compare_exchange_strong(observed, memory, std::memory_order_acq_rel, std::memory_order_acquire))
    {
        // Only the publishing thread writes this allocation owner. The phase
        // pin outlives that write; table destruction requires joined calls.
        storage_[page] = std::move(*allocation);
        return memory;
    }
    for (std::uint32_t index = 0; index < count; ++index)
    {
        std::destroy_at(slots + index);
    }
    for (std::uint32_t index = 0; index < words; ++index)
    {
        std::destroy_at(available + index);
    }
    static_cast<void>(allocator_.release(*allocation));
    if (allocation->data() != nullptr)
    {
        // A rejected concurrent page has no published slot owner. Keep its
        // allocation in the page itself until joined table cleanup can retry.
        retainPage(std::move(*allocation));
    }
    if (poisoned())
    {
        return std::unexpected(HostObjectError::InternalFailure);
    }
    return observed;
}

void HostObjectTable::retainPage(RuntimeAllocation&& allocation) noexcept
{
    static_assert(sizeof(PendingPage) <= sizeof(Slot));
    static_assert(alignof(PendingPage) <= alignof(Slot));
    auto* memory = static_cast<PendingPage*>(allocation.data());
    auto* pending = std::construct_at(memory, std::move(allocation), nullptr);
    auto* head = pendingPages_.load(std::memory_order_relaxed);
    do
    {
        pending->next = head;
    } while (!pendingPages_.compare_exchange_weak(head, pending, std::memory_order_release, std::memory_order_relaxed));
}

std::expected<HostObjectToken, HostObjectError> HostObjectTable::insert(HostObjectDescriptor descriptor) noexcept
{
    if (execution_.load(std::memory_order_acquire))
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    return insertObject(descriptor, false);
}

std::expected<HostObjectToken, HostObjectError> HostObjectTable::insertConcurrent(HostObjectDescriptor descriptor,
                                                                                  const bool* rejected) noexcept
{
    auto admitted = acquireExecutionPin();
    if (!admitted)
    {
        return std::unexpected(admitted.error());
    }

    struct Pin
    {
        HostObjectTable& owner;

        ~Pin()
        {
            owner.releaseExecutionPin();
        }
    } pin{*this};

    return insertObject(descriptor, true, rejected);
}

std::expected<HostObjectToken, HostObjectError>
HostObjectTable::insertObject(HostObjectDescriptor descriptor, bool parallel, const bool* rejected) noexcept
{
    if (inCallback())
    {
        poisoned_ = true;
        return std::unexpected(HostObjectError::InternalFailure);
    }
    if (poisoned())
    {
        return std::unexpected(HostObjectError::InternalFailure);
    }
    if (descriptor.object == nullptr || descriptor.type == 0 || descriptor.permissions == 0 ||
        (descriptor.permissions & ~(kHostRead | kHostWrite)) != 0 ||
        (descriptor.immutable && (descriptor.permissions & kHostWrite)) ||
        !interop::supportsHostEffects(descriptor.executor, 0))
    {
        return std::unexpected(HostObjectError::InvalidArgument);
    }
    const std::uint64_t thread = descriptor.threadAffine ? runtime::currentThreadIdentity() : 0;
    if (descriptor.threadAffine && !thread)
    {
        return std::unexpected(HostObjectError::ResourceLimit);
    }
    if (parallel && descriptor.threadAffine &&
        (interop::requiresConcurrentHost(descriptor.executor) || thread != mainThread_))
    {
        return std::unexpected(HostObjectError::WrongThread);
    }
    for (std::uint32_t page = 0; page < kPageCount && pageSize(page); ++page)
    {
        void* memory = pages_[page].load(std::memory_order_acquire);
        if (!memory)
        {
            auto grown = grow(page);
            if (!grown)
            {
                return std::unexpected(grown.error());
            }
            memory = *grown;
        }
        // A serialized caller may be poisoned by the page allocator without
        // violating the allocator/table itself. Observe that failure before
        // claiming a slot or accepting the provider's pointer. No callback runs
        // between this check and publication. Parallel insertions pass null.
        if (rejected && *rejected)
        {
            return std::unexpected(HostObjectError::InternalFailure);
        }
        const auto count = pageSize(page);
        const auto words = wordCount(count);
        auto* available = static_cast<std::atomic<std::uint64_t>*>(memory);
        const std::uint32_t start = wordHints_[page].load(std::memory_order_relaxed) % words;
        for (std::uint32_t step = 0; step < words; ++step)
        {
            const std::uint32_t word = (start + step) % words;
            auto bits = available[word].load(std::memory_order_relaxed);
            while (bits)
            {
                const auto bit = static_cast<std::uint32_t>(std::countr_zero(bits));
                const std::uint64_t reserved = bits & ~(std::uint64_t{1} << bit);
                if (parallel)
                {
                    if (!available[word].compare_exchange_weak(bits, reserved, std::memory_order_acquire))
                    {
                        continue;
                    }
                }
                else
                {
                    available[word].store(reserved, std::memory_order_relaxed);
                }
                const std::uint32_t local = word * 64U + bit;
                auto& slot = pageSlots(memory, count)[local];
                slot.descriptor = descriptor;
                slot.thread = thread;
                slot.leases = 0;
                slot.mutableLease = false;
                const HostObjectToken token{identity_,
                                            slot.generation.load(std::memory_order_relaxed),
                                            pageStart(page) + local,
                                            descriptor.type};
                slot.references.store(1, std::memory_order_release);
                wordHints_[page].store(word, std::memory_order_relaxed);
                return token;
            }
        }
    }
    return std::unexpected(HostObjectError::ResourceLimit);
}

std::expected<HostObjectTable::Slot*, HostObjectError> HostObjectTable::find(HostObjectToken token,
                                                                             bool cleanup) noexcept
{
    if (execution_.load(std::memory_order_acquire))
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    if (inCallback())
    {
        poisoned_ = true;
        return std::unexpected(HostObjectError::InternalFailure);
    }
    if (!cleanup && poisoned())
    {
        return std::unexpected(HostObjectError::InternalFailure);
    }
    if (token.table != identity_)
    {
        return std::unexpected(HostObjectError::WrongContext);
    }
    auto* stored = findSlot(token.slot);
    if (!stored)
    {
        return std::unexpected(HostObjectError::Expired);
    }
    auto& slot = *stored;
    if (slot.references.load(std::memory_order_relaxed) == 0 ||
        slot.generation.load(std::memory_order_relaxed) != token.generation)
    {
        return std::unexpected(HostObjectError::Expired);
    }
    if (slot.descriptor.type != token.type)
    {
        return std::unexpected(HostObjectError::WrongType);
    }
    if (slot.descriptor.threadAffine && slot.thread != runtime::currentThreadIdentity())
    {
        return std::unexpected(HostObjectError::WrongThread);
    }
    return &slot;
}

std::expected<HostObjectToken, HostObjectError> HostObjectTable::clone(HostObjectToken token) noexcept
{
    auto slot = find(token);
    if (!slot)
    {
        return std::unexpected(slot.error());
    }
    if (!(*slot)->descriptor.immutable)
    {
        return std::unexpected(HostObjectError::PermissionDenied);
    }
    const auto references = (*slot)->references.load(std::memory_order_relaxed);
    if (references == kTransferring - 1)
    {
        return std::unexpected(HostObjectError::ResourceLimit);
    }
    (*slot)->references.store(references + 1, std::memory_order_relaxed);
    return token;
}

std::expected<HostObjectToken, HostObjectError>
HostObjectTable::transferOwnership(HostObjectToken token, HostObjectAccess destination) noexcept
{
    auto found = find(token);
    if (!found)
    {
        return std::unexpected(found.error());
    }
    auto& slot = **found;
    if (slot.descriptor.immutable || slot.references.load(std::memory_order_relaxed) != 1)
    {
        return std::unexpected(HostObjectError::PermissionDenied);
    }
    if (slot.leases)
    {
        return std::unexpected(HostObjectError::BorrowConflict);
    }
    auto allowed = checkDestination(slot, destination);
    if (!allowed)
    {
        return std::unexpected(allowed.error());
    }
    if (token.generation == std::numeric_limits<std::uint64_t>::max())
    {
        return std::unexpected(HostObjectError::ResourceLimit);
    }
    ++token.generation;
    slot.generation.store(token.generation, std::memory_order_relaxed);
    return token;
}

std::expected<void, HostObjectError>
HostObjectTable::checkAccess(const Slot& slot, std::uint32_t permissions, HostObjectAccess access) const noexcept
{
    if (permissions == 0 || (permissions & ~(kHostRead | kHostWrite)) != 0)
    {
        return std::unexpected(HostObjectError::InvalidArgument);
    }
    if ((slot.descriptor.permissions & permissions) != permissions)
    {
        return std::unexpected(HostObjectError::PermissionDenied);
    }
    switch (access.executor)
    {
    case interop::HostExecutor::Caller:
        break;
    case interop::HostExecutor::Worker:
    case interop::HostExecutor::Blocking:
        if (!access.concurrentSafe)
        {
            return std::unexpected(HostObjectError::PermissionDenied);
        }
        break;
    default:
        return std::unexpected(HostObjectError::WrongExecutor);
    }
    switch (slot.descriptor.executor)
    {
    case interop::HostExecutor::Main:
        if (access.executor != interop::HostExecutor::Caller || !mainThread_ ||
            mainThread_ != runtime::currentThreadIdentity())
        {
            return std::unexpected(HostObjectError::WrongExecutor);
        }
        break;
    default:
        if (access.executor != slot.descriptor.executor)
        {
            return std::unexpected(HostObjectError::WrongExecutor);
        }
        break;
    }
    return {};
}

std::expected<void, HostObjectError> HostObjectTable::checkDestination(const Slot& slot,
                                                                       HostObjectAccess access) const noexcept
{
    auto allowed = checkAccess(slot, slot.descriptor.permissions, access);
    if (!allowed)
    {
        return allowed;
    }
    // A pool executor never guarantees a particular physical thread, even if
    // the current worker happens to be the object's insertion thread.
    if (slot.descriptor.threadAffine && interop::requiresConcurrentHost(access.executor))
    {
        return std::unexpected(HostObjectError::WrongThread);
    }
    return {};
}

std::expected<HostObjectExecution, HostObjectError> HostObjectTable::beginExecution() noexcept
{
    if (execution_.load(std::memory_order_acquire))
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    if (inCallback())
    {
        poisoned_ = true;
        return std::unexpected(HostObjectError::InternalFailure);
    }
    if (poisoned())
    {
        return std::unexpected(HostObjectError::InternalFailure);
    }
    if (serialLeases_)
    {
        return std::unexpected(HostObjectError::BorrowConflict);
    }
    execution_.store(kExecuting, std::memory_order_release);
    HostObjectExecution result;
    result.owner_ = this;
    return result;
}

void HostObjectTable::releaseExecutionPin() noexcept
{
    const auto previous = execution_.fetch_sub(1, std::memory_order_acq_rel);
    if ((previous & (kClosing | kExecutionPins)) == (kClosing | 1U))
    {
        execution_.store(0, std::memory_order_release);
    }
}

std::expected<void, HostObjectError> HostObjectTable::acquireExecutionPin() noexcept
{
    if (inCallback())
    {
        poisoned_ = true;
        return std::unexpected(HostObjectError::InternalFailure);
    }
    auto phase = execution_.load(std::memory_order_acquire);
    for (;;)
    {
        if (!(phase & kExecuting) || (phase & kClosing))
        {
            return std::unexpected(HostObjectError::InvalidState);
        }
        if ((phase & kExecutionPins) == kExecutionPins)
        {
            return std::unexpected(HostObjectError::ResourceLimit);
        }
        if (execution_.compare_exchange_weak(phase, phase + 1U, std::memory_order_acq_rel))
        {
            return {};
        }
    }
}

std::expected<HostObjectTable::Slot*, HostObjectError> HostObjectTable::findConcurrent(HostObjectToken token,
                                                                                       bool cleanup) noexcept
{
    if (!cleanup && poisoned())
    {
        return std::unexpected(HostObjectError::InternalFailure);
    }
    if (token.table != identity_)
    {
        return std::unexpected(HostObjectError::WrongContext);
    }
    auto* stored = findSlot(token.slot);
    if (!stored)
    {
        return std::unexpected(HostObjectError::Expired);
    }
    auto& slot = *stored;
    if (!slot.references.load(std::memory_order_acquire) ||
        slot.generation.load(std::memory_order_acquire) != token.generation)
    {
        return std::unexpected(HostObjectError::Expired);
    }
    if (token.type != slot.descriptor.type)
    {
        return std::unexpected(HostObjectError::WrongType);
    }
    if (slot.descriptor.threadAffine && slot.thread != runtime::currentThreadIdentity())
    {
        return std::unexpected(HostObjectError::WrongThread);
    }
    return &slot;
}

std::expected<HostObjectToken, HostObjectError>
HostObjectTable::cloneConcurrent(HostObjectToken token, const HostObjectAccess* destination) noexcept
{
    auto admitted = acquireExecutionPin();
    if (!admitted)
    {
        return std::unexpected(admitted.error());
    }

    struct Pin
    {
        HostObjectTable& owner;

        ~Pin()
        {
            owner.releaseExecutionPin();
        }
    } pin{*this};

    auto found = findConcurrent(token);
    if (!found)
    {
        return std::unexpected(found.error());
    }
    auto& slot = **found;
    if (!slot.descriptor.immutable)
    {
        return std::unexpected(HostObjectError::PermissionDenied);
    }
    if (destination)
    {
        auto allowed = checkDestination(slot, *destination);
        if (!allowed)
        {
            return std::unexpected(allowed.error());
        }
    }
    auto references = slot.references.load(std::memory_order_relaxed);
    for (;;)
    {
        if (!references)
        {
            return std::unexpected(HostObjectError::Expired);
        }
        if (references >= kTransferring - 1)
        {
            return std::unexpected(HostObjectError::ResourceLimit);
        }
        if (slot.references.compare_exchange_weak(references, references + 1, std::memory_order_relaxed))
        {
            return token;
        }
    }
}

std::expected<void, HostObjectError> HostObjectTable::releaseConcurrent(HostObjectToken token, bool cleanup) noexcept
{
    auto admitted = acquireExecutionPin();
    if (!admitted)
    {
        return std::unexpected(admitted.error());
    }

    struct Pin
    {
        HostObjectTable& owner;

        ~Pin()
        {
            owner.releaseExecutionPin();
        }
    } pin{*this};

    auto found = findConcurrent(token, cleanup);
    if (!found)
    {
        return std::unexpected(found.error());
    }
    auto& slot = **found;
    auto references = slot.references.load(std::memory_order_relaxed);
    if (slot.descriptor.immutable)
    {
        for (;;)
        {
            if (!references)
            {
                return std::unexpected(HostObjectError::Expired);
            }
            if (slot.references.compare_exchange_weak(references, references - 1, std::memory_order_acq_rel))
            {
                break;
            }
        }
    }
    else
    {
        if (references == kTransferring)
        {
            return std::unexpected(HostObjectError::BorrowConflict);
        }
        if (references != 1)
        {
            return std::unexpected(HostObjectError::Expired);
        }
        // Claim the unique capability before rechecking its generation. A
        // stale release may race a completed transfer; it must not drop its owner.
        if (!slot.references.compare_exchange_strong(references, kTransferring, std::memory_order_acquire))
        {
            return std::unexpected(references == kTransferring ? HostObjectError::BorrowConflict
                                                               : HostObjectError::Expired);
        }
        if (slot.generation.load(std::memory_order_relaxed) != token.generation)
        {
            slot.references.store(1, std::memory_order_release);
            return std::unexpected(HostObjectError::Expired);
        }
        slot.references.store(0, std::memory_order_release);
    }
    if (references == 1)
    {
        retire(token.slot);
    }
    return {};
}

void HostObjectTable::retire(std::uint32_t index) noexcept
{
    auto head = retiredHead_.load(std::memory_order_relaxed);
    auto& slot = *findSlot(index);
    // Each slot enters once and cannot be reused until join, so this intrusive
    // list has no ABA cycle and allocates nothing on final worker release.
    do
    {
        slot.nextRetired = head;
    } while (!retiredHead_.compare_exchange_weak(head, index, std::memory_order_release, std::memory_order_relaxed));
}

void HostObjectTable::reclaimRetired() noexcept
{
    auto index = retiredHead_.exchange(std::numeric_limits<std::uint32_t>::max(), std::memory_order_acquire);
    // Retirement uses an allocation-free concurrent stack. Replay its successful
    // publications in release order so joined cleanup does not reverse an
    // aggregate's already ordered destruction. Execution has joined: no producer
    // or borrower can access these dead slots while their links are reversed.
    auto first = std::numeric_limits<std::uint32_t>::max();
    while (index != std::numeric_limits<std::uint32_t>::max())
    {
        auto& slot = *findSlot(index);
        const auto next = slot.nextRetired;
        slot.nextRetired = first;
        first = index;
        index = next;
    }
    index = first;
    while (index != std::numeric_limits<std::uint32_t>::max())
    {
        const auto next = findSlot(index)->nextRetired;
        reclaim(index);
        index = next;
    }
}

std::expected<HostObjectLease, HostObjectError> HostObjectTable::borrowConcurrent(HostObjectToken token,
                                                                                  std::uint32_t exactType,
                                                                                  std::uint32_t permissions,
                                                                                  HostObjectAccess access) noexcept
{
    auto admitted = acquireExecutionPin();
    if (!admitted)
    {
        return std::unexpected(admitted.error());
    }

    struct Pin
    {
        HostObjectTable* owner;

        ~Pin()
        {
            if (owner)
            {
                owner->releaseExecutionPin();
            }
        }
    } pin{this};

    if (poisoned())
    {
        return std::unexpected(HostObjectError::InternalFailure);
    }
    if (token.table != identity_)
    {
        return std::unexpected(HostObjectError::WrongContext);
    }
    auto* stored = findSlot(token.slot);
    if (!stored)
    {
        return std::unexpected(HostObjectError::Expired);
    }
    auto& slot = *stored;
    if (!slot.references.load(std::memory_order_acquire) ||
        slot.generation.load(std::memory_order_acquire) != token.generation)
    {
        return std::unexpected(HostObjectError::Expired);
    }
    if (token.type != slot.descriptor.type || exactType != token.type)
    {
        return std::unexpected(HostObjectError::WrongType);
    }
    const auto thread = runtime::currentThreadIdentity();
    if (!thread)
    {
        return std::unexpected(HostObjectError::ResourceLimit);
    }
    if (slot.descriptor.threadAffine && slot.thread != thread)
    {
        return std::unexpected(HostObjectError::WrongThread);
    }
    auto allowed = checkAccess(slot, permissions, access);
    if (!allowed)
    {
        return std::unexpected(allowed.error());
    }
    constexpr std::uint32_t writer = std::uint32_t{1} << 31;
    const bool mutableLease = !slot.descriptor.immutable || (permissions & kHostWrite) != 0;
    auto readers = slot.parallelAccess.load(std::memory_order_relaxed);
    for (;;)
    {
        if ((readers & writer) || (mutableLease && readers))
        {
            return std::unexpected(HostObjectError::BorrowConflict);
        }
        if (readers == writer - 1U)
        {
            return std::unexpected(HostObjectError::ResourceLimit);
        }
        const std::uint32_t nextAccess = mutableLease ? writer : readers + 1U;
        if (slot.parallelAccess.compare_exchange_weak(readers, nextAccess, std::memory_order_acq_rel))
        {
            break;
        }
    }
    const auto references = slot.references.load(std::memory_order_acquire);
    if (!references || references == kTransferring ||
        slot.generation.load(std::memory_order_acquire) != token.generation)
    {
        slot.parallelAccess.fetch_sub(mutableLease ? writer : 1U, std::memory_order_release);
        return std::unexpected(references == kTransferring ? HostObjectError::BorrowConflict
                                                           : HostObjectError::Expired);
    }
    HostObjectLease result;
    result.owner_ = this;
    result.slot_ = token.slot;
    result.object_ = slot.descriptor.object;
    result.mutable_ = mutableLease;
    result.parallel_ = true;
    result.thread_ = thread;
    pin.owner = nullptr;
    return result;
}

std::expected<HostObjectToken, HostObjectError>
HostObjectTable::transferConcurrent(HostObjectToken token, HostObjectAccess destination) noexcept
{
    auto prepared = prepareTransferConcurrent(token, destination);
    if (!prepared)
    {
        return std::unexpected(prepared.error());
    }
    return prepared->commitToken();
}

std::expected<HostObjectTransfer, HostObjectError>
HostObjectTable::prepareTransferConcurrent(HostObjectToken token, HostObjectAccess destination) noexcept
{
    auto admitted = acquireExecutionPin();
    if (!admitted)
    {
        return std::unexpected(admitted.error());
    }
    HostObjectTransfer prepared;
    prepared.owner_ = this;
    prepared.token_ = token;
    prepared.stage_ = HostObjectTransfer::Stage::Invocation;
    if (poisoned())
    {
        return std::unexpected(HostObjectError::InternalFailure);
    }
    if (token.table != identity_)
    {
        return std::unexpected(HostObjectError::WrongContext);
    }
    auto* stored = findSlot(token.slot);
    if (!stored)
    {
        return std::unexpected(HostObjectError::Expired);
    }
    auto& slot = *stored;
    if (!slot.references.load(std::memory_order_acquire) ||
        slot.generation.load(std::memory_order_acquire) != token.generation)
    {
        return std::unexpected(HostObjectError::Expired);
    }
    if (token.type != slot.descriptor.type)
    {
        return std::unexpected(HostObjectError::WrongType);
    }
    if (slot.descriptor.immutable)
    {
        return std::unexpected(HostObjectError::PermissionDenied);
    }
    if (slot.descriptor.threadAffine && slot.thread != runtime::currentThreadIdentity())
    {
        return std::unexpected(HostObjectError::WrongThread);
    }
    auto allowed = checkDestination(slot, destination);
    if (!allowed)
    {
        return std::unexpected(allowed.error());
    }
    constexpr std::uint32_t writer = std::uint32_t{1} << 31;
    std::uint32_t available = 0;
    if (!slot.parallelAccess.compare_exchange_strong(available, writer, std::memory_order_acquire))
    {
        return std::unexpected(HostObjectError::BorrowConflict);
    }
    prepared.stage_ = HostObjectTransfer::Stage::Access;
    std::uint64_t references = 1;
    if (!slot.references.compare_exchange_strong(references, kTransferring, std::memory_order_acquire))
    {
        return std::unexpected(references == kTransferring ? HostObjectError::BorrowConflict
                                                           : HostObjectError::Expired);
    }
    prepared.stage_ = HostObjectTransfer::Stage::Ownership;
    if (slot.generation.load(std::memory_order_relaxed) != token.generation)
    {
        return std::unexpected(HostObjectError::Expired);
    }
    if (token.generation == std::numeric_limits<std::uint64_t>::max())
    {
        return std::unexpected(HostObjectError::ResourceLimit);
    }
    return prepared;
}

std::expected<HostObjectLease, HostObjectError>
HostObjectTable::borrow(HostObjectToken token, std::uint32_t exactType, std::uint32_t permissions) noexcept
{
    auto slot = find(token);
    if (!slot)
    {
        return std::unexpected(slot.error());
    }
    if (exactType != (*slot)->descriptor.type)
    {
        return std::unexpected(HostObjectError::WrongType);
    }
    auto access = checkAccess(**slot, permissions, {});
    if (!access)
    {
        return std::unexpected(access.error());
    }
    if ((*slot)->leases == std::numeric_limits<std::uint64_t>::max() ||
        serialLeases_ == std::numeric_limits<std::uint64_t>::max())
    {
        return std::unexpected(HostObjectError::ResourceLimit);
    }
    const bool mutableLease = (permissions & kHostWrite) != 0;
    if ((*slot)->mutableLease || (mutableLease && (*slot)->leases != 0))
    {
        return std::unexpected(HostObjectError::BorrowConflict);
    }
    ++(*slot)->leases;
    ++serialLeases_;
    (*slot)->mutableLease = mutableLease;
    HostObjectLease result;
    result.owner_ = this;
    result.slot_ = token.slot;
    result.object_ = (*slot)->descriptor.object;
    result.mutable_ = mutableLease;
    return result;
}

std::expected<void, HostObjectError> HostObjectTable::release(HostObjectToken token) noexcept
{
    return releaseSerial(token, false);
}

std::expected<void, HostObjectError> HostObjectTable::releaseSerial(HostObjectToken token, bool cleanup) noexcept
{
    auto slot = find(token, cleanup);
    if (!slot)
    {
        return std::unexpected(slot.error());
    }
    const std::uint64_t references = (*slot)->references.load(std::memory_order_relaxed) - 1;
    (*slot)->references.store(references, std::memory_order_relaxed);
    if (references == 0 && (*slot)->leases == 0)
    {
        reclaim(token.slot);
    }
    if (poisoned())
    {
        return std::unexpected(HostObjectError::InternalFailure);
    }
    return {};
}

std::expected<void, HostObjectError> HostObjectTable::releaseValue(HostObjectToken token) noexcept
{
    // Context admission and structured join exclude phase transitions while
    // values are being destroyed. Pin concurrent releases before touching slots.
    auto released =
        execution_.load(std::memory_order_acquire) ? releaseConcurrent(token, true) : releaseSerial(token, true);
    if (!released)
    {
        poisoned_ = true;
    }
    if (poisoned())
    {
        return std::unexpected(HostObjectError::InternalFailure);
    }
    return {};
}

void HostObjectTable::endBorrow(std::uint32_t index, bool mutableLease, bool parallel, std::uint64_t thread) noexcept
{
    auto& slot = *findSlot(index);
    if (parallel)
    {
        if (thread != runtime::currentThreadIdentity())
        {
            poisoned_ = true;
        }
        constexpr std::uint32_t writer = std::uint32_t{1} << 31;
        const auto previous = slot.parallelAccess.fetch_sub(mutableLease ? writer : 1U, std::memory_order_acq_rel);
        if ((mutableLease && previous != writer) || (!mutableLease && (previous == 0 || previous >= writer)))
        {
            poisoned_ = true;
        }
        releaseExecutionPin();
        return;
    }
    if (slot.leases == 0)
    {
        poisoned_ = true;
        return;
    }
    --slot.leases;
    --serialLeases_;
    if (mutableLease)
    {
        slot.mutableLease = false;
    }
    if (slot.leases == 0 && slot.references.load(std::memory_order_relaxed) == 0)
    {
        reclaim(index);
    }
    // reclaim checks affinity on the final release. A retained handle or
    // another reader must not hide an invalid completion on a foreign thread.
    else if (slot.descriptor.threadAffine && slot.thread != runtime::currentThreadIdentity())
    {
        poisoned_ = true;
    }
}

bool HostObjectTable::reclaim(std::uint32_t index) noexcept
{
    auto& slot = *findSlot(index);
    // An invalid cross-thread lease destruction cannot invoke a thread-affine
    // provider destructor. Keep the object for owner-thread context teardown.
    if (slot.descriptor.threadAffine && slot.thread != runtime::currentThreadIdentity())
    {
        poisoned_ = true;
        return false;
    }
    // Keep a known-owned descriptor in its existing slot when callback
    // admission fails. Poison blocks reuse; table teardown can still find it.
    runtime::FloatingEnvironment saved;
    if (slot.descriptor.release != nullptr && !saved.capture())
    {
        poisoned_ = true;
        return false;
    }
    const auto descriptor = std::exchange(slot.descriptor, {});
    slot.references.store(0, std::memory_order_relaxed);
    slot.leases = 0;
    const auto generation = slot.generation.load(std::memory_order_relaxed);
    if (generation != std::numeric_limits<std::uint64_t>::max())
    {
        slot.generation.store(generation + 1, std::memory_order_relaxed);
        const auto page = pageIndex(index);
        const std::uint32_t local = index - pageStart(page);
        const std::uint32_t word = local / 64U;
        auto* available = static_cast<std::atomic<std::uint64_t>*>(pages_[page].load(std::memory_order_relaxed));
        available[word].store(available[word].load(std::memory_order_relaxed) | (std::uint64_t{1} << (local % 64U)),
                              std::memory_order_relaxed);
        wordHints_[page].store(word, std::memory_order_relaxed);
    } // Exhausted generations retire the slot permanently.
    if (descriptor.release == nullptr)
    {
        return true;
    }
    CallbackScope callback(*this);
    const bool released = descriptor.release(descriptor.object, descriptor.userData) == LITRITY_HOST_OK;
    const bool restored = saved.restore();
    if (!released || !restored)
    {
        poisoned_ = true;
    }
    return released && restored;
}

HostObjectValue::~HostObjectValue()
{
    static_cast<void>(reset());
}

HostObjectValue::HostObjectValue(HostObjectValue&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr))
    , token_(std::exchange(other.token_, {}))
    , type_(std::exchange(other.type_, {}))
    , threadAffine_(std::exchange(other.threadAffine_, false))
{
}

HostObjectValue& HostObjectValue::operator=(HostObjectValue&& other) noexcept
{
    if (this != &other)
    {
        static_cast<void>(reset());
        owner_ = std::exchange(other.owner_, nullptr);
        token_ = std::exchange(other.token_, {});
        type_ = std::exchange(other.type_, {});
        threadAffine_ = std::exchange(other.threadAffine_, false);
    }
    return *this;
}

std::expected<HostObjectValue, HostObjectError>
HostObjectValue::create(HostObjectTable& table, HostObjectDescriptor descriptor, const bool* rejected) noexcept
{
    if (table.execution_.load(std::memory_order_acquire))
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    auto token = table.insertObject(descriptor, false, rejected);
    if (!token)
    {
        return std::unexpected(token.error());
    }
    return HostObjectValue(table,
                           *token,
                           {descriptor.immutable ? interop::HostObjectKind::Immutable : interop::HostObjectKind::Unique,
                            descriptor.executor},
                           descriptor.threadAffine);
}

std::expected<HostObjectValue, HostObjectError> HostObjectValue::create(const HostObjectExecution& execution,
                                                                        HostObjectDescriptor descriptor,
                                                                        const bool* rejected) noexcept
{
    auto token = execution.insert(descriptor, rejected);
    if (!token)
    {
        return std::unexpected(token.error());
    }
    return HostObjectValue(*execution.owner_,
                           *token,
                           {descriptor.immutable ? interop::HostObjectKind::Immutable : interop::HostObjectKind::Unique,
                            descriptor.executor},
                           descriptor.threadAffine);
}

std::expected<void, HostObjectError>
HostObjectValue::checkExecution(const HostObjectExecution* execution) const noexcept
{
    if (!owner_ || (execution && !execution->owner_))
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    if (execution && execution->owner_ != owner_)
    {
        return std::unexpected(HostObjectError::WrongContext);
    }
    return {};
}

std::expected<void, HostObjectError> HostObjectValue::checkRelease(const HostObjectExecution* execution) const noexcept
{
    const auto checked = checkExecution(execution);
    if (!checked)
    {
        return std::unexpected(checked.error());
    }
    if (!execution)
    {
        const auto found = owner_->find(token_);
        if (!found)
        {
            return std::unexpected(found.error());
        }
        return {};
    }
    const auto admitted = owner_->acquireExecutionPin();
    if (!admitted)
    {
        return std::unexpected(admitted.error());
    }
    const auto found = owner_->findConcurrent(token_);
    const auto result = [&]() noexcept -> std::expected<void, HostObjectError>
    {
        if (!found)
        {
            return std::unexpected(found.error());
        }
        if ((*found)->references.load(std::memory_order_relaxed) == kTransferring)
        {
            return std::unexpected(HostObjectError::BorrowConflict);
        }
        return {};
    }();
    owner_->releaseExecutionPin();
    return result;
}

std::expected<HostObjectValue, HostObjectError>
HostObjectValue::clone(const HostObjectExecution* execution) const noexcept
{
    auto checked = checkExecution(execution);
    if (!checked)
    {
        return std::unexpected(checked.error());
    }
    auto token = execution ? execution->clone(token_) : owner_->clone(token_);
    if (!token)
    {
        return std::unexpected(token.error());
    }
    return HostObjectValue(*owner_, *token, type_, threadAffine_);
}

std::expected<HostObjectValue, HostObjectError>
HostObjectValue::cloneForExecutor(HostObjectAccess destination, const HostObjectExecution& execution) const noexcept
{
    auto checked = checkExecution(&execution);
    if (!checked)
    {
        return std::unexpected(checked.error());
    }
    return cloneForExecutor(destination);
}

std::expected<HostObjectValue, HostObjectError>
HostObjectValue::cloneForExecutor(HostObjectAccess destination) const noexcept
{
    if (!owner_)
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    auto token = owner_->cloneConcurrent(token_, &destination);
    if (!token)
    {
        return std::unexpected(token.error());
    }
    return HostObjectValue(*owner_, *token, type_, threadAffine_);
}

std::expected<HostObjectValue, HostObjectError>
HostObjectValue::transferOwnership(HostObjectAccess destination, const HostObjectExecution* execution) noexcept
{
    auto checked = checkExecution(execution);
    if (!checked)
    {
        return std::unexpected(checked.error());
    }
    auto token =
        execution ? execution->transferOwnership(token_, destination) : owner_->transferOwnership(token_, destination);
    if (!token)
    {
        return std::unexpected(token.error());
    }
    HostObjectValue result(*owner_, *token, type_, threadAffine_);
    owner_ = nullptr;
    token_ = {};
    type_ = {};
    threadAffine_ = false;
    return result;
}

std::expected<HostObjectTransfer, HostObjectError>
HostObjectValue::prepareTransfer(HostObjectAccess destination, const HostObjectExecution& execution) noexcept
{
    auto checked = checkExecution(&execution);
    if (!checked)
    {
        return std::unexpected(checked.error());
    }
    return prepareTransfer(destination);
}

std::expected<HostObjectTransfer, HostObjectError>
HostObjectValue::prepareTransfer(HostObjectAccess destination) noexcept
{
    if (!owner_)
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    auto prepared = owner_->prepareTransferConcurrent(token_, destination);
    if (prepared)
    {
        prepared->value_ = this;
    }
    return prepared;
}

std::expected<HostObjectLease, HostObjectError> HostObjectValue::borrow(std::uint32_t exactType,
                                                                        std::uint32_t permissions,
                                                                        const HostObjectExecution* execution,
                                                                        HostObjectAccess access) const noexcept
{
    auto checked = checkExecution(execution);
    if (!checked)
    {
        return std::unexpected(checked.error());
    }
    if (execution)
    {
        return execution->borrow(token_, exactType, permissions, access);
    }
    if (access.executor != interop::HostExecutor::Caller)
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    return owner_->borrow(token_, exactType, permissions);
}

std::expected<void, HostObjectError> HostObjectValue::reset() noexcept
{
    auto* owner = std::exchange(owner_, nullptr);
    const auto token = std::exchange(token_, {});
    type_ = {};
    threadAffine_ = false;
    return owner ? owner->releaseValue(token) : std::expected<void, HostObjectError>{};
}

HostObjectTransfer::~HostObjectTransfer()
{
    cancel();
}

HostObjectTransfer::HostObjectTransfer(HostObjectTransfer&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr))
    , value_(std::exchange(other.value_, nullptr))
    , token_(std::exchange(other.token_, {}))
    , stage_(std::exchange(other.stage_, Stage::Empty))
{
}

HostObjectTransfer& HostObjectTransfer::operator=(HostObjectTransfer&& other) noexcept
{
    if (this != &other)
    {
        cancel();
        owner_ = std::exchange(other.owner_, nullptr);
        value_ = std::exchange(other.value_, nullptr);
        token_ = std::exchange(other.token_, {});
        stage_ = std::exchange(other.stage_, Stage::Empty);
    }
    return *this;
}

void HostObjectTransfer::cancel() noexcept
{
    switch (stage_)
    {
    case Stage::Ownership:
        owner_->findSlot(token_.slot)->references.store(1, std::memory_order_release);
        [[fallthrough]];
    case Stage::Access:
        owner_->findSlot(token_.slot)->parallelAccess.store(0, std::memory_order_release);
        [[fallthrough]];
    case Stage::Invocation:
        owner_->releaseExecutionPin();
        break;
    case Stage::Empty:
        break;
    }
    owner_ = nullptr;
    value_ = nullptr;
    token_ = {};
    stage_ = Stage::Empty;
}

HostObjectToken HostObjectTransfer::commitToken() noexcept
{
    auto result = token_;
    ++result.generation;
    owner_->findSlot(result.slot)->generation.store(result.generation, std::memory_order_release);
    cancel();
    return result;
}

std::expected<HostObjectValue, HostObjectError> HostObjectTransfer::commit() && noexcept
{
    if (stage_ != Stage::Ownership || !value_ || value_->owner_ != owner_ ||
        value_->token_.generation != token_.generation || value_->token_.slot != token_.slot)
    {
        return std::unexpected(HostObjectError::InvalidState);
    }
    auto* value = value_;
    const auto token = commitToken();
    HostObjectValue result(*value->owner_, token, value->type_, value->threadAffine_);
    value->owner_ = nullptr;
    value->token_ = {};
    value->type_ = {};
    value->threadAffine_ = false;
    return result;
}

} // namespace litrity::runtime
