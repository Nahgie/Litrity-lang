#pragma once

#include "Runtime/RuntimeAllocator.h"
#include <atomic>
#include <memory_resource>

namespace litrity::runtime
{
// Private STL/PMR adapter over the checked runtime-owned callback ledger.
// The allocator and this resource outlive every container using the resource.
class RuntimeMemoryResource final : public std::pmr::memory_resource
{
public:
    explicit RuntimeMemoryResource(RuntimeAllocator& allocator) noexcept
        : allocator_(allocator)
    {
    }

    ~RuntimeMemoryResource() override;

    // Private terminal drain. Call after users of this resource have joined;
    // failed callback admission retains allocation ownership for another try.
    // The resource, allocator and provider must outlive every pending block.
    [[nodiscard]] std::expected<void, AllocationError> close() noexcept;

private:
    struct Block;
    struct PendingBlock;
    void defer(RuntimeAllocation& allocation, void* storage) noexcept;
    void* do_allocate(std::size_t bytes, std::size_t alignment) override;
    void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override;

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
    {
        return this == &other;
    }

    RuntimeAllocator& allocator_;
    std::atomic<PendingBlock*> pending_{nullptr};
    std::atomic<bool> closed_{false};
};
}
