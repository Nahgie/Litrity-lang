#pragma once

#include "Interop/HostCallback.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>

namespace litrity::runtime
{

using AllocatorCallbacks = litrity_host_allocator_callbacks;

// C++ providers verify their nonthrowing signatures before conversion to the C table.
[[nodiscard]] constexpr AllocatorCallbacks makeAllocatorCallbacks(LitrityHostAllocate* allocate,
                                                                  LitrityHostReallocate* reallocate,
                                                                  LitrityHostDeallocate* deallocate,
                                                                  void* userData) noexcept
{
    return {allocate, reallocate, deallocate, userData};
}

enum class AllocationError : std::uint8_t
{
    InvalidArgument,
    WrongAllocator,
    Reentrant,
    ResourceLimit,
    OutOfMemory,
    InternalFailure,
};

class RuntimeAllocator;
class FloatingEnvironment;

class RuntimeAllocation
{
public:
    RuntimeAllocation() noexcept = default;
    ~RuntimeAllocation();
    RuntimeAllocation(RuntimeAllocation&& other) noexcept;
    RuntimeAllocation& operator=(RuntimeAllocation&& other) noexcept;
    RuntimeAllocation(const RuntimeAllocation&) = delete;
    RuntimeAllocation& operator=(const RuntimeAllocation&) = delete;

    [[nodiscard]] void* data() const noexcept
    {
        return data_;
    }

    [[nodiscard]] std::uint64_t size() const noexcept
    {
        return size_;
    }

    [[nodiscard]] std::uint64_t alignment() const noexcept
    {
        return alignment_;
    }

private:
    friend class RuntimeAllocator;
    RuntimeAllocator* owner_ = nullptr;
    void* data_ = nullptr;
    std::uint64_t size_ = 0;
    std::uint64_t alignment_ = 0;
};

// The runtime outlives every returned allocation. Distinct contexts can share
// this budget; callback providers must support calls from distinct threads.
// The ledger counts requested live payload bytes, not allocator-private costs.
class RuntimeAllocator
{
public:
    explicit RuntimeAllocator(std::uint64_t maximumBytes, AllocatorCallbacks callbacks = {}) noexcept;
    RuntimeAllocator(const RuntimeAllocator&) = delete;
    RuntimeAllocator& operator=(const RuntimeAllocator&) = delete;

    [[nodiscard]] std::expected<RuntimeAllocation, AllocationError> allocate(std::uint64_t size,
                                                                             std::uint64_t alignment) noexcept;
    [[nodiscard]] std::expected<void, AllocationError> resize(RuntimeAllocation& allocation,
                                                              std::uint64_t newSize) noexcept;
    [[nodiscard]] std::expected<void, AllocationError> release(RuntimeAllocation& allocation) noexcept;

    [[nodiscard]] std::uint64_t bytesInUse() const noexcept
    {
        return bytes_.load();
    }

    [[nodiscard]] bool poisoned() const noexcept
    {
        return poisoned_.load();
    }

    [[nodiscard]] const std::atomic<bool>* poisonFlag() const noexcept
    {
        return &poisoned_;
    }

private:
    friend class RuntimeMemoryResource;
    [[nodiscard]] std::expected<void, AllocationError> check() noexcept;
    [[nodiscard]] bool reserve(std::uint64_t bytes) noexcept;
    void
    freeCaptured(void* pointer, std::uint64_t size, std::uint64_t alignment, const FloatingEnvironment& saved) noexcept;

    std::uint64_t maximumBytes_;
    AllocatorCallbacks callbacks_;
    std::atomic<std::uint64_t> bytes_{0};
    std::atomic<bool> poisoned_{false};
    bool configured_ = false;
};

} // namespace litrity::runtime
