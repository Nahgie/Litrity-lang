#include "Runtime/RuntimeAllocator.h"
#include "Runtime/FloatingEnvironment.h"

#include <cstdint>
#include <algorithm>
#include <cstring>
#include <exception>
#include <limits>
#include <new>
#include <utility>

namespace litrity::runtime
{
namespace
{
struct CallbackScope
{
    static thread_local CallbackScope* top;
    RuntimeAllocator* owner;
    CallbackScope* previous = top;

    explicit CallbackScope(RuntimeAllocator* allocator) noexcept
        : owner(allocator)
    {
        top = this;
    }

    ~CallbackScope()
    {
        top = previous;
    }
};

thread_local CallbackScope* CallbackScope::top = nullptr;

bool validShape(std::uint64_t size, std::uint64_t alignment) noexcept
{
    // Bounded to the representable address space, with checked alignment math.
    constexpr auto maximum = static_cast<std::uint64_t>((std::numeric_limits<std::ptrdiff_t>::max)());
    return alignment != 0 && (alignment & (alignment - 1)) == 0 && alignment <= maximum &&
           size <= maximum - (alignment - 1);
}

std::align_val_t nativeAlignment(std::uint64_t alignment) noexcept
{
    return static_cast<std::align_val_t>((std::max)(alignment, static_cast<std::uint64_t>(alignof(std::max_align_t))));
}

bool aligned(void* pointer, std::uint64_t alignment) noexcept
{
    return (reinterpret_cast<std::uintptr_t>(pointer) & (alignment - 1)) == 0;
}

AllocationError failedStatus(litrity_host_status status, std::atomic<bool>& poisoned) noexcept
{
    switch (status)
    {
    case LITRITY_HOST_OUT_OF_MEMORY:
        return AllocationError::OutOfMemory;
    case LITRITY_HOST_ALLOCATOR_LIMIT:
        return AllocationError::ResourceLimit;
    default:
        poisoned.store(true);
        return AllocationError::InternalFailure;
    }
}
} // namespace

RuntimeAllocation::~RuntimeAllocation()
{
    if (owner_ != nullptr)
    {
        static_cast<void>(owner_->release(*this));
        if (owner_ != nullptr)
        {
            // Explicit release can retain ownership for a later retry. Once
            // its carrier dies there is no safe destination for that owner.
            std::terminate();
        }
    }
}

RuntimeAllocation::RuntimeAllocation(RuntimeAllocation&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr))
    , data_(std::exchange(other.data_, nullptr))
    , size_(std::exchange(other.size_, 0))
    , alignment_(std::exchange(other.alignment_, 0))
{
}

RuntimeAllocation& RuntimeAllocation::operator=(RuntimeAllocation&& other) noexcept
{
    if (this == &other)
    {
        return *this;
    }
    if (owner_ != nullptr)
    {
        static_cast<void>(owner_->release(*this));
    }
    if (owner_ != nullptr)
    {
        return *this; // rejected recursive release
    }
    owner_ = std::exchange(other.owner_, nullptr);
    data_ = std::exchange(other.data_, nullptr);
    size_ = std::exchange(other.size_, 0);
    alignment_ = std::exchange(other.alignment_, 0);
    return *this;
}

RuntimeAllocator::RuntimeAllocator(std::uint64_t maximumBytes, AllocatorCallbacks callbacks) noexcept
    : maximumBytes_(maximumBytes)
    , callbacks_(callbacks)
{
    const std::int32_t count =
        (callbacks.allocate != nullptr) + (callbacks.reallocate != nullptr) + (callbacks.deallocate != nullptr);
    configured_ = count == 0 || count == 3;
}

std::expected<void, AllocationError> RuntimeAllocator::check() noexcept
{
    if (!configured_)
    {
        return std::unexpected(AllocationError::InvalidArgument);
    }
    for (auto* frame = CallbackScope::top; frame != nullptr; frame = frame->previous)
    {
        if (frame->owner == this)
        {
            poisoned_.store(true);
            return std::unexpected(AllocationError::Reentrant);
        }
    }
    if (poisoned())
    {
        return std::unexpected(AllocationError::InternalFailure);
    }
    return {};
}

bool RuntimeAllocator::reserve(std::uint64_t bytes) noexcept
{
    auto observed = bytes_.load();
    for (;;)
    {
        if (observed > maximumBytes_ || bytes > maximumBytes_ - observed)
        {
            return false;
        }
        if (bytes_.compare_exchange_weak(observed, observed + bytes))
        {
            return true;
        }
    }
}

void RuntimeAllocator::freeCaptured(void* pointer,
                                    std::uint64_t size,
                                    std::uint64_t alignment,
                                    const FloatingEnvironment& saved) noexcept
{
    if (pointer == nullptr)
    {
        return;
    }
    {
        CallbackScope scope(this);
        if (callbacks_.deallocate != nullptr)
        {
            if (callbacks_.deallocate(callbacks_.userData, pointer, size, alignment) != LITRITY_HOST_OK)
            {
                poisoned_.store(true);
            }
        }
        else
        {
            ::operator delete(pointer, nativeAlignment(alignment));
        }
    }
    if (!saved.restore())
    {
        poisoned_.store(true);
    }
}

std::expected<RuntimeAllocation, AllocationError> RuntimeAllocator::allocate(std::uint64_t size,
                                                                             std::uint64_t alignment) noexcept
{
    if (auto checked = check(); !checked)
    {
        return std::unexpected(checked.error());
    }
    if (!validShape(size, alignment))
    {
        return std::unexpected(AllocationError::InvalidArgument);
    }
    RuntimeAllocation result;
    if (size == 0)
    {
        result.owner_ = this;
        result.alignment_ = alignment;
        return result; // No zero-byte host call; null is success here.
    }
    if (!reserve(size))
    {
        return std::unexpected(AllocationError::ResourceLimit);
    }
    void* pointer = nullptr;
    litrity_host_status status = LITRITY_HOST_OK;
    runtime::FloatingEnvironment saved;
    if (!saved.capture())
    {
        bytes_.fetch_sub(size);
        poisoned_.store(true);
        return std::unexpected(AllocationError::InternalFailure);
    }
    {
        CallbackScope scope(this);
        if (callbacks_.allocate != nullptr)
        {
            status = callbacks_.allocate(callbacks_.userData, size, alignment, &pointer);
        }
        else
        {
            pointer = ::operator new(static_cast<std::size_t>(size), nativeAlignment(alignment), std::nothrow);
            status = pointer ? LITRITY_HOST_OK : LITRITY_HOST_OUT_OF_MEMORY;
        }
    }
    if (!saved.restore())
    {
        poisoned_.store(true);
    }
    if (status != LITRITY_HOST_OK)
    {
        // A failing callback transfers no storage, including malformed output.
        bytes_.fetch_sub(size);
        return std::unexpected(failedStatus(pointer || poisoned() ? LITRITY_HOST_INTERNAL_FAILURE : status, poisoned_));
    }
    if (!pointer || !aligned(pointer, alignment))
    {
        poisoned_.store(true);
    }
    if (poisoned())
    {
        // Allocation already admitted this callback boundary. Reuse its known
        // snapshot rather than risking a second capture that strands pointer.
        freeCaptured(pointer, size, alignment, saved);
        bytes_.fetch_sub(size);
        return std::unexpected(AllocationError::InternalFailure);
    }
    result.owner_ = this;
    result.data_ = pointer;
    result.size_ = size;
    result.alignment_ = alignment;
    return result;
}

std::expected<void, AllocationError> RuntimeAllocator::resize(RuntimeAllocation& allocation,
                                                              std::uint64_t newSize) noexcept
{
    if (auto checked = check(); !checked)
    {
        return checked;
    }
    if (allocation.owner_ != this)
    {
        return std::unexpected(AllocationError::WrongAllocator);
    }
    if (!validShape(newSize, allocation.alignment_))
    {
        return std::unexpected(AllocationError::InvalidArgument);
    }
    if (newSize == 0)
    {
        return release(allocation);
    }
    if (allocation.data_ == nullptr)
    {
        auto fresh = allocate(newSize, allocation.alignment_);
        if (!fresh)
        {
            return std::unexpected(fresh.error());
        }
        allocation = std::move(*fresh);
        return {};
    }
    if (newSize == allocation.size_)
    {
        return {};
    }
    const auto oldSize = allocation.size_;
    const std::uint64_t growth = newSize > oldSize ? newSize - oldSize : 0;
    // Our fallback holds old + new simultaneously. Account for that temporary
    // storage too; provider-internal realloc bookkeeping remains opaque.
    const std::uint64_t reservation = callbacks_.reallocate != nullptr ? growth : newSize;
    if (!reserve(reservation))
    {
        return std::unexpected(AllocationError::ResourceLimit);
    }
    runtime::FloatingEnvironment saved;
    if (!saved.capture())
    {
        bytes_.fetch_sub(reservation);
        poisoned_.store(true);
        return std::unexpected(AllocationError::InternalFailure);
    }
    void* pointer = nullptr;
    litrity_host_status status = LITRITY_HOST_OK;
    {
        CallbackScope scope(this);
        if (callbacks_.reallocate != nullptr)
        {
            status = callbacks_.reallocate(
                callbacks_.userData, allocation.data_, oldSize, newSize, allocation.alignment_, &pointer);
        }
        else
        {
            pointer =
                ::operator new(static_cast<std::size_t>(newSize), nativeAlignment(allocation.alignment_), std::nothrow);
            status = pointer ? LITRITY_HOST_OK : LITRITY_HOST_OUT_OF_MEMORY;
            if (pointer != nullptr)
            {
                std::memcpy(pointer, allocation.data_, static_cast<std::size_t>((std::min)(oldSize, newSize)));
                ::operator delete(allocation.data_, nativeAlignment(allocation.alignment_));
            }
        }
    }
    if (!saved.restore())
    {
        poisoned_.store(true);
    }
    if (status != LITRITY_HOST_OK)
    {
        // All failed resizes retain the original allocation, including fatal failures.
        bytes_.fetch_sub(reservation);
        return std::unexpected(failedStatus(pointer || poisoned() ? LITRITY_HOST_INTERNAL_FAILURE : status, poisoned_));
    }
    if (!pointer || !aligned(pointer, allocation.alignment_) || poisoned())
    {
        // Success consumes the old input. A null replacement gives us no
        // releasable ownership. Reclaim any reported replacement exactly once.
        poisoned_.store(true);
        const auto alignment = allocation.alignment_;
        allocation.owner_ = nullptr;
        allocation.data_ = nullptr;
        allocation.size_ = 0;
        allocation.alignment_ = 0;
        freeCaptured(pointer, newSize, alignment, saved);
        bytes_.fetch_sub(oldSize + reservation);
        return std::unexpected(AllocationError::InternalFailure);
    }
    // Successful realloc consumes the old pointer, even if a provider then
    // violates alignment or reentrancy. Never free/use the obsolete pointer.
    allocation.data_ = pointer;
    allocation.size_ = newSize;
    if (callbacks_.reallocate == nullptr)
    {
        bytes_.fetch_sub(oldSize);
    }
    else if (newSize < oldSize)
    {
        bytes_.fetch_sub(oldSize - newSize);
    }
    return {};
}

std::expected<void, AllocationError> RuntimeAllocator::release(RuntimeAllocation& allocation) noexcept
{
    if (allocation.owner_ == nullptr && allocation.data_ == nullptr)
    {
        return {};
    }
    if (allocation.owner_ != this)
    {
        return std::unexpected(AllocationError::WrongAllocator);
    }
    // Teardown remains available after poisoning, but recursive release cannot
    // consume the same block while the original callback is still running.
    for (auto* frame = CallbackScope::top; frame != nullptr; frame = frame->previous)
    {
        if (frame->owner == this)
        {
            poisoned_.store(true);
            return std::unexpected(AllocationError::Reentrant);
        }
    }
    // Failed callback admission consumes neither the pointer nor its budget.
    runtime::FloatingEnvironment saved;
    if (allocation.data_ != nullptr && !saved.capture())
    {
        poisoned_.store(true);
        return std::unexpected(AllocationError::InternalFailure);
    }
    // Once admitted, detach before entering the provider. Even a callback that
    // moves the carrier cannot obtain another owner for the consumed pointer.
    auto* pointer = std::exchange(allocation.data_, nullptr);
    const auto size = std::exchange(allocation.size_, 0);
    const auto alignment = std::exchange(allocation.alignment_, 0);
    allocation.owner_ = nullptr;
    freeCaptured(pointer, size, alignment, saved);
    bytes_.fetch_sub(size);
    if (poisoned())
    {
        return std::unexpected(AllocationError::InternalFailure);
    }
    return {};
}

} // namespace litrity::runtime
