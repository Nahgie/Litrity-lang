#pragma once

#include <cstdint>
#include "Runtime/PhysicalSize.h"
#include "Cpp/MemoryDomain.h"

#include <atomic>
#include <mutex>

namespace litrity::cpp_runtime
{

// Instance-owned physical backing for exclusive task-local MemoryDomains.
// It outlives all domains and their cached buffers. Activation occurs under
// unique caller ownership, before publishing the first physical worker.
class TaskMemory final : public std::pmr::memory_resource
{
public:
    // Only independent domains use this resource. The shared cache contains
    // destroyed raw storage, never a value, reference count or object owner.
    class ReusableResource final : public std::pmr::memory_resource
    {
    public:
        explicit ReusableResource(TaskMemory& backing) noexcept
            : backing_(backing)
        {
        }

    private:
        TaskMemory& backing_;

        void* do_allocate(std::size_t bytes, std::size_t alignment) override
        {
            return backing_.allocateReusable(bytes, alignment);
        }

        void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override
        {
            backing_.deallocateReusable(pointer, bytes, alignment);
        }

        [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
        {
            return this == &other;
        }
    };

    TaskMemory(std::pmr::memory_resource& upstream, std::size_t maximumBytes) noexcept
        : upstream_(upstream)
        , maximumBytes_(maximumBytes)
        , reusable_(*this)
    {
    }

    TaskMemory(const TaskMemory&) = delete;
    TaskMemory& operator=(const TaskMemory&) = delete;

    ~TaskMemory() override
    {
        static_cast<void>(releaseReusableStorage());
    }

    // Structured joins precede final release. Repeated close is harmless; a
    // private engine can later create a fresh scheduler without reviving owners.
    [[nodiscard]] bool releaseReusableStorage() noexcept
    {
        if (cached_ == nullptr)
        {
            return valid();
        }
        try
        {
            Callback callback(*this, false);
            releaseCached();
        }
        catch (...)
        {
            failed_.store(true, std::memory_order_release);
        }
        return valid();
    }

    void activate() noexcept
    {
        concurrent_.store(true, std::memory_order_release);
    }

    [[nodiscard]] bool concurrent() const noexcept
    {
        return concurrent_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return !failed_.load(std::memory_order_acquire);
    }

    void invalidate() noexcept
    {
        failed_.store(true, std::memory_order_release);
    }

    [[nodiscard]] bool bounded() const noexcept
    {
        return maximumBytes_ != std::numeric_limits<std::size_t>::max();
    }

    [[nodiscard]] std::pmr::memory_resource& reusableResource() noexcept
    {
        return reusable_;
    }

private:
    friend class TaskSchedulerMemory;

    // Detect allocator reentry before taking the instance lock, including an
    // A -> B -> A callback chain. The thread-local chain has no heap allocation.
    class Callback
    {
    public:
        Callback(TaskMemory& memory, bool allocation)
            : memory_(memory)
            , previous_(active_)
            , lock_(memory.mutex_, std::defer_lock)
        {
            for (auto* callback = previous_; callback != nullptr; callback = callback->previous_)
            {
                if (std::addressof(callback->memory_) == std::addressof(memory_))
                {
                    throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                                    "reentrant task allocator callback"};
                }
            }
            if (memory_.concurrent_.load(std::memory_order_acquire))
            {
                lock_.lock();
            }
            if (allocation && !memory_.valid())
            {
                throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                                "invalid task allocator callback"};
            }
            active_ = this;
        }

        Callback(const Callback&) = delete;
        Callback& operator=(const Callback&) = delete;

        ~Callback()
        {
            active_ = previous_;
        }

    private:
        TaskMemory& memory_;
        Callback* previous_;
        std::unique_lock<std::mutex> lock_;
        inline static thread_local Callback* active_ = nullptr;
    };

    std::pmr::memory_resource& upstream_;
    const std::size_t maximumBytes_;
    std::mutex mutex_;
    std::atomic<bool> concurrent_{false};
    std::atomic<bool> failed_{false};
    std::size_t bytes_ = 0;
    ReusableResource reusable_;

    struct CachedBlock
    {
        CachedBlock* next;
        std::size_t bytes;
        std::size_t alignment;
    };

    static constexpr std::size_t kMaximumCachedBlocks = 8;
    static constexpr std::size_t kMaximumCachedBytes = ::litrity::runtime::physicalSizeLimit(std::uint64_t{64} * 1024);
    CachedBlock* cached_ = nullptr;
    std::size_t cachedBytes_ = 0;
    std::size_t cachedCount_ = 0;

    void releaseCached()
    {
        // Continue releasing independently owned blocks after a violating
        // deallocator. Never retry a block whose provider state is unknown.
        while (cached_ != nullptr)
        {
            runtime::FloatingEnvironment environment;
            if (!environment.capture())
            {
                failed_.store(true, std::memory_order_release);
                throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                                "reusable task storage environment failed"};
            }
            auto* block = cached_;
            const auto bytes = block->bytes;
            const auto alignment = block->alignment;
            cached_ = block->next;
            cachedBytes_ -= bytes;
            --cachedCount_;
            std::destroy_at(block);
            try
            {
                releaseUpstream(block, bytes, alignment);
            }
            catch (...)
            {
                failed_.store(true, std::memory_order_release);
            }
            if (!environment.restore())
            {
                failed_.store(true, std::memory_order_release);
            }
        }
        if (!valid())
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                            "reusable task storage cleanup failed"};
        }
    }

    void* allocateReusable(std::size_t bytes, std::size_t alignment)
    {
        Callback callback(*this, true);
        for (auto** position = &cached_; *position != nullptr; position = &(*position)->next)
        {
            auto* block = *position;
            if (block->bytes == bytes && block->alignment == alignment)
            {
                *position = block->next;
                cachedBytes_ -= bytes;
                --cachedCount_;
                std::destroy_at(block);
                return block;
            }
        }
        return allocateStorage(bytes, alignment);
    }

    void deallocateReusable(void* pointer, std::size_t bytes, std::size_t alignment)
    {
        Callback callback(*this, false);
        if (bytes > bytes_)
        {
            failed_.store(true, std::memory_order_release);
            throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                            "invalid task allocation accounting"};
        }
        if (valid() && bytes >= sizeof(CachedBlock) && alignment >= alignof(CachedBlock) &&
            cachedCount_ < kMaximumCachedBlocks && bytes <= kMaximumCachedBytes - cachedBytes_)
        {
            cached_ = std::construct_at(static_cast<CachedBlock*>(pointer), cached_, bytes, alignment);
            cachedBytes_ += bytes;
            ++cachedCount_;
            return;
        }
        releaseUpstream(pointer, bytes, alignment);
    }

    void* allocateStorage(std::size_t bytes, std::size_t alignment)
    {
        if (bytes > maximumBytes_ - bytes_)
        {
            releaseCached();
            if (bytes > maximumBytes_ - bytes_)
            {
                throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                "shared generated storage limit"};
            }
        }
        if (cached_ == nullptr)
        {
            return allocateUpstream(bytes, alignment);
        }
        // A failed provider may change FP state. Restore the entering host
        // environment before eviction callbacks and the single allocation retry.
        runtime::FloatingEnvironment environment;
        if (!environment.capture())
        {
            failed_.store(true, std::memory_order_release);
            throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                            "task allocator environment failed"};
        }
        try
        {
            return allocateUpstream(bytes, alignment);
        }
        catch (const std::bad_alloc&)
        {
        }
        catch (const runtime::OperationFailure& error)
        {
            if (error.kind != runtime::OperationFailureKind::OutOfMemory &&
                error.kind != runtime::OperationFailureKind::ResourceLimit)
            {
                throw;
            }
        }
        if (!environment.restore())
        {
            failed_.store(true, std::memory_order_release);
            throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                            "task allocator environment failed"};
        }
        releaseCached();
        return allocateUpstream(bytes, alignment);
    }

    void* allocateUpstream(std::size_t bytes, std::size_t alignment)
    {
        auto* result = upstream_.allocate(bytes, alignment);
        if (result == nullptr)
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure, "null allocator result"};
        }
        bytes_ += bytes;
        return result;
    }

    void releaseUpstream(void* pointer, std::size_t bytes, std::size_t alignment)
    {
        if (bytes > bytes_)
        {
            failed_.store(true, std::memory_order_release);
            throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                            "invalid task allocation accounting"};
        }
        try
        {
            upstream_.deallocate(pointer, bytes, alignment);
        }
        catch (...)
        {
            // A failed release has unknown provider state. Quarantine its
            // physical credit and never permit another allocation afterward.
            failed_.store(true, std::memory_order_release);
            throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                            "task allocator cleanup failed"};
        }
        bytes_ -= bytes;
    }

    void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        Callback callback(*this, true);
        return allocateStorage(bytes, alignment);
    }

    void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override
    {
        Callback callback(*this, false);
        releaseUpstream(pointer, bytes, alignment);
    }

    [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
    {
        return this == &other;
    }
};

// Scheduler pages/queues can be accessed by multiple executors. They bypass
// task-local caches and accounting, while sharing the instance's physical budget.
// Scope exposes only the current thread's exclusively owned domain; no worker
// reads a caller's MemoryDomain or a previous invocation's floating environment.
class TaskSchedulerMemory final : public std::pmr::memory_resource
{
public:
    class Scope
    {
    public:
        Scope(TaskSchedulerMemory& resource, MemoryDomain& domain) noexcept
            : resource_(resource)
            , domain_(domain)
            , previous_(active_)
        {
            active_ = this;
        }

        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

        ~Scope()
        {
            active_ = previous_;
        }

    private:
        friend class TaskSchedulerMemory;
        TaskSchedulerMemory& resource_;
        MemoryDomain& domain_;
        Scope* previous_;
        inline static thread_local Scope* active_ = nullptr;
    };

    explicit TaskSchedulerMemory(TaskMemory& backing) noexcept
        : backing_(backing)
    {
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return backing_.valid();
    }

    [[nodiscard]] TaskMemory& backing() noexcept
    {
        return backing_;
    }

    [[nodiscard]] MemoryDomain* currentDomain() noexcept
    {
        for (auto* scope = Scope::active_; scope != nullptr; scope = scope->previous_)
        {
            if (&scope->resource_ == this)
            {
                return &scope->domain_;
            }
        }
        return nullptr;
    }

    [[nodiscard]] bool releaseReusableStorage() noexcept
    {
        // The caller has joined all dispatches. An empty cache requires no
        // floating-environment transition, including initialization teardown.
        if (backing_.cached_ == nullptr)
        {
            return valid();
        }
        try
        {
            Callback callback(*this, currentDomain(), false);
            const auto released = backing_.releaseReusableStorage();
            return callback.finish() && released;
        }
        catch (...)
        {
            markFailed();
            return false;
        }
    }

private:
    class Callback
    {
    public:
        Callback(TaskSchedulerMemory& resource, MemoryDomain* domain, bool allocation)
            : resource_(resource)
        {
            if (!suspended_.capture())
            {
                resource_.fail();
            }
            active_ = true;
            const auto* host = domain == nullptr ? nullptr
                               : allocation      ? domain->activeHost()
                                                 : domain->activeHostForCleanup();
            if (host != nullptr && !host->restore())
            {
                static_cast<void>(finish());
                resource_.fail();
            }
        }

        Callback(const Callback&) = delete;
        Callback& operator=(const Callback&) = delete;

        ~Callback()
        {
            static_cast<void>(finish());
        }

        [[nodiscard]] bool finish() noexcept
        {
            if (std::exchange(active_, false) && !suspended_.restore())
            {
                resource_.markFailed();
                return false;
            }
            return true;
        }

    private:
        TaskSchedulerMemory& resource_;
        runtime::FloatingEnvironment suspended_;
        bool active_ = false;
    };

    TaskMemory& backing_;

    void markFailed() noexcept
    {
        // One sticky channel covers the backing and all scheduler callbacks.
        // No extra atomic or per-instance state duplicates allocator failure.
        backing_.failed_.store(true, std::memory_order_release);
    }

    [[noreturn]] void fail()
    {
        markFailed();
        throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                        "scheduler allocator boundary failed"};
    }

    [[nodiscard]] void* allocateStorage(std::size_t bytes, std::size_t alignment, MemoryDomain* domain)
    {
        try
        {
            return backing_.allocate(bytes, alignment);
        }
        catch (const runtime::OperationFailure& error)
        {
            if (error.kind != runtime::OperationFailureKind::ResourceLimit || domain == nullptr)
            {
                throw;
            }
            // Retry once after releasing this executor's idle cache only. Never
            // evict from a concurrent task or touch any live captured value.
            if (!domain->reclaimIdleStorage())
            {
                fail();
            }
            return backing_.allocate(bytes, alignment);
        }
    }

    void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        if (!valid())
        {
            fail();
        }
        auto* domain = currentDomain();
        Callback callback(*this, domain, true);
        void* storage = nullptr;
        try
        {
            storage = allocateStorage(bytes, alignment, domain);
        }
        catch (...)
        {
            if (!callback.finish())
            {
                fail();
            }
            throw;
        }
        if (!callback.finish())
        {
            do_deallocate(storage, bytes, alignment);
            fail();
        }
        return storage;
    }

    void do_deallocate(void* storage, std::size_t bytes, std::size_t alignment) noexcept override
    {
        try
        {
            Callback callback(*this, currentDomain(), false);
            backing_.deallocate(storage, bytes, alignment);
            static_cast<void>(callback.finish());
        }
        catch (...)
        {
            // Destructors and scheduler cleanup never unwind through dispatch.
            // Retain the failure for the joined invocation/admission boundary.
            markFailed();
        }
    }

    [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
    {
        return this == &other;
    }
};

template <class Callable>
[[nodiscard]] auto
withTaskMemory(std::pmr::memory_resource* resource, std::size_t maximumBytes, Callable&& callable) noexcept
    -> std::invoke_result_t<Callable, TaskMemory&, MemoryDomain&>
{
    using Result = std::invoke_result_t<Callable, TaskMemory&, MemoryDomain&>;
    static_assert(std::is_nothrow_invocable_v<Callable, TaskMemory&, MemoryDomain&>);
    static_assert(std::same_as<typename Result::value_type, std::int32_t>);
    if (resource == nullptr)
    {
        return std::unexpected(Failure{DiagnosticCode::ApiInvalidArgument, {}, 0});
    }
    TaskMemory backing(*resource, maximumBytes);
    MemoryDomain memory(backing, maximumBytes);
    if (!memory.valid())
    {
        return std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0});
    }
    const auto result = std::forward<Callable>(callable)(backing, memory);
    if (!memory.finish() || !backing.valid())
    {
        return std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0});
    }
    return result;
}

}
