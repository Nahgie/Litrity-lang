#include "Runtime/RuntimeMemoryResource.h"
#include "Runtime/OperationFailure.h"
#include <algorithm>
#include <exception>
#include <limits>
#include <memory>
#include <utility>

namespace litrity::runtime
{
struct RuntimeMemoryResource::Block
{
    RuntimeAllocation allocation;
    std::size_t bytes;
    std::size_t alignment;
    RuntimeMemoryResource* resource;
};

struct RuntimeMemoryResource::PendingBlock
{
    RuntimeAllocation allocation;
    PendingBlock* next = nullptr;
};

namespace
{
[[noreturn]] void allocationFailure(AllocationError error)
{
    switch (error)
    {
    case AllocationError::OutOfMemory:
        throw runtime::OperationFailure{runtime::OperationFailureKind::OutOfMemory, "runtime allocation failed"};
    case AllocationError::ResourceLimit:
        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                        "runtime allocation budget exceeded"};
    default:
        throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                        "runtime allocator contract failure"};
    }
}
}

RuntimeMemoryResource::~RuntimeMemoryResource()
{
    const auto closed = close();
    if ((!closed && closed.error() == AllocationError::Reentrant) || pending_.load(std::memory_order_relaxed))
    {
        // Returning from final destruction would discard the remaining owner.
        // Ordinary deallocation instead leaves it in this resource for retry.
        std::terminate();
    }
}

std::expected<void, AllocationError> RuntimeMemoryResource::close() noexcept
{
    if (const auto checked = allocator_.check(); !checked && checked.error() == AllocationError::Reentrant)
    {
        return std::unexpected(AllocationError::Reentrant);
    }
    closed_.store(true, std::memory_order_relaxed);
    bool failed = false;
    // Joined users exclude pending writers until a release callback runs.
    // Detach once; denied owners requeue for a later close, without an empty-path RMW.
    auto* block = pending_.load(std::memory_order_acquire);
    pending_.store(nullptr, std::memory_order_relaxed);
    while (block)
    {
        auto* next = block->next;
        auto allocation = std::move(block->allocation);
        std::destroy_at(block);
        failed |= !allocator_.release(allocation);
        if (allocation.data())
        {
            defer(allocation, block);
        }
        block = next;
    }
    return failed ? std::unexpected(AllocationError::InternalFailure) : std::expected<void, AllocationError>{};
}

void RuntimeMemoryResource::defer(RuntimeAllocation& allocation, void* storage) noexcept
{
    // No provider call was entered. The original storage remains live and
    // its former header can carry the pending owner without extra storage.
    static_assert(sizeof(PendingBlock) <= sizeof(Block));
    static_assert(alignof(PendingBlock) <= alignof(Block));
    auto* block = std::construct_at(static_cast<PendingBlock*>(storage), std::move(allocation));
    auto* head = pending_.load(std::memory_order_relaxed);
    do
    {
        block->next = head;
    } while (!pending_.compare_exchange_weak(head, block, std::memory_order_release, std::memory_order_relaxed));
}

void* RuntimeMemoryResource::do_allocate(std::size_t bytes, std::size_t alignment)
{
    if (closed_.load(std::memory_order_relaxed))
    {
        allocationFailure(AllocationError::InternalFailure);
    }
    if (alignment == 0 || (alignment & (alignment - 1)) != 0)
    {
        throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                        "invalid internal allocation alignment"};
    }
    const auto blockAlignment = std::max(alignment, alignof(Block));
    constexpr auto maximum = static_cast<std::size_t>((std::numeric_limits<std::ptrdiff_t>::max)());
    if (blockAlignment > maximum || sizeof(Block) > maximum - (blockAlignment - 1))
    {
        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                        "runtime allocation shape overflow"};
    }
    const auto prefix = (sizeof(Block) + blockAlignment - 1) & ~(blockAlignment - 1);
    // PMR callers may assume successful allocation is non-null even for zero
    // bytes. Retain the original size in Block for matching deallocation.
    const auto payloadBytes = std::max(bytes, std::size_t{1});
    if (payloadBytes > maximum - prefix)
    {
        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                        "runtime allocation size overflow"};
    }
    auto allocation = allocator_.allocate(payloadBytes + prefix, blockAlignment);
    if (!allocation)
    {
        allocationFailure(allocation.error());
    }
    auto* result = static_cast<std::byte*>(allocation->data()) + prefix;
    std::construct_at(reinterpret_cast<Block*>(result - sizeof(Block)), std::move(*allocation), bytes, alignment, this);
    return result;
}

void RuntimeMemoryResource::do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment)
{
    if (!pointer)
    {
        return;
    }
    auto* block = reinterpret_cast<Block*>(static_cast<std::byte*>(pointer) - sizeof(Block));
    // All pointers here originate in this private adapter. Host pointers are
    // never routed through PMR deallocation. Mismatches are runtime invariants.
    if (!block->allocation.data() || block->resource != this || block->bytes != bytes || block->alignment != alignment)
    {
        allocator_.poisoned_.store(true);
        return; // Quarantine inconsistent ownership; never guess/retry a free.
    }
    // A violating callback poisons the shared allocator, but must not throw
    // from container destructors. The enclosing context observes poison.
    auto allocation = std::move(block->allocation);
    // Keep the moved-empty header alive until the provider frees its storage.
    // Same-pointer callback reentry is rejected above before consuming again.
    // Its empty allocation destructor has no remaining cleanup obligation.
    static_cast<void>(allocator_.release(allocation));
    if (allocation.data())
    {
        std::destroy_at(block);
        defer(allocation, block);
    }
}
}
