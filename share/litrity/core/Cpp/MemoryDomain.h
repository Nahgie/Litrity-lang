#pragma once

#include "Cpp/ScalarRuntime.h"
#include "Runtime/FloatingEnvironment.h"
#include "Runtime/OperationFailure.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>

namespace litrity::cpp_runtime
{

// Storage can survive synchronous calls; an active call alone owns the floating
// environment. All values die before finish, including on failed initialization.
class MemoryDomain final : public std::pmr::memory_resource
{
    struct ContainerScratch
    {
        std::byte* begin;
        std::size_t used = 0;
        static constexpr std::size_t kBytes = 2048;

        void* take(std::size_t bytes, std::size_t alignment) noexcept
        {
            auto space = kBytes - used;
            void* next = begin + used;
            const auto count = std::max(bytes, std::size_t{1});
            if (!std::align(alignment, count, next, space))
            {
                return nullptr;
            }
            used = kBytes - space + count;
            return next;
        }

        [[nodiscard]] bool owns(const void* address) const noexcept
        {
            const std::less<const void*> less;
            return !less(address, begin) && less(address, begin + kBytes);
        }
    };

public:
    // Only generated, nonescaping integer-container leaves may install this.
    // The guard is declared before their first owner and outlives all cursors.
    template <bool Metered> class ContainerFrame
    {
    public:
        explicit ContainerFrame(MemoryDomain& memory) noexcept
            : memory_(memory)
            , scratch_{bytes_.data()}
        {
            if constexpr (!Metered)
            {
                if (memory.permitsBoundedLocalReserve() && memory.scratch_ == nullptr && memory.retainStorage_)
                {
                    memory_.scratch_ = &scratch_;
                    installed_ = true;
                }
            }
        }

        ContainerFrame(const ContainerFrame&) = delete;
        ContainerFrame& operator=(const ContainerFrame&) = delete;

        ~ContainerFrame()
        {
            if (installed_)
            {
                memory_.scratch_ = nullptr;
            }
        }

    private:
        MemoryDomain& memory_;
        alignas(std::max_align_t) std::array<std::byte, Metered ? 0 : ContainerScratch::kBytes> bytes_;
        ContainerScratch scratch_;
        bool installed_ = false;
    };
    // A direct Blocking reference borrows its suspended parent's domain. The
    // task owns this guard, attaching before publication and destroying it only
    // after join. Both transitions require exclusive domain ownership. Normal
    // domains retain only a null pointer, without a per-domain mutex allocation.
    class SharedAccess
    {
    public:
        explicit SharedAccess(MemoryDomain& domain) noexcept
            : domain_(domain)
        {
            if (domain.shared_ != nullptr)
            {
                domain.shared_->failed_.store(true, std::memory_order_release);
                failed_.store(true, std::memory_order_relaxed);
                return;
            }
            if (!domain.valid())
            {
                failed_.store(true, std::memory_order_relaxed);
                return;
            }
            try
            {
                mutex_.emplace();
            }
            catch (...)
            {
                domain.recordCleanupFailure();
                failed_.store(true, std::memory_order_relaxed);
                return;
            }
            domain.exclusiveReady_ = false;
            domain.shared_ = this;
            attached_ = true;
        }

        SharedAccess(const SharedAccess&) = delete;
        SharedAccess& operator=(const SharedAccess&) = delete;

        ~SharedAccess()
        {
            if (attached_)
            {
                // Joined users have released every lock. Preserve an otherwise
                // lockless failure before removing the borrowed guard pointer.
                domain_.cleanupFailed_ |= failed_.load(std::memory_order_acquire);
                domain_.shared_ = nullptr;
                domain_.exclusiveReady_ = domain_.validLocked();
            }
        }

        [[nodiscard]] bool valid() const noexcept
        {
            return attached_ && !failed_.load(std::memory_order_acquire);
        }

    private:
        friend class MemoryDomain;
        MemoryDomain& domain_;
        std::optional<std::recursive_mutex> mutex_;
        std::atomic<bool> failed_{false};
        bool attached_ = false;
    };

    // Compiler-owned caches retain no live values. A budget-constrained new
    // allocation may reclaim their idle storage before reporting exhaustion.
    struct StorageCache
    {
        void* owner;
        void (*release)(void*) noexcept;
        StorageCache* next = nullptr;
    };

    void attach(StorageCache& cache) noexcept
    {
        const Access access(*this);
        if (!access.valid())
        {
            return;
        }
        cache.next = caches_;
        caches_ = &cache;
    }

    void detach(StorageCache& cache) noexcept
    {
        const Access access(*this);
        if (!access.valid())
        {
            return;
        }
        // Structured frame teardown normally removes the newest attachment.
        // Keep that ownership restoration explicit and avoid a list traversal.
        if (caches_ == &cache)
        {
            caches_ = cache.next;
            cache.next = nullptr;
            return;
        }
        auto** link = &caches_;
        while (*link != nullptr && *link != &cache)
        {
            link = &(*link)->next;
        }
        if (*link == nullptr)
        {
            recordCleanupFailure();
            return;
        }
        *link = cache.next;
        cache.next = nullptr;
    }

    static constexpr std::size_t kMaximumCachedBytes = 4096;

    [[nodiscard]] static constexpr std::size_t allocationBytes(std::size_t bytes) noexcept
    {
        return storageBytes(bytes);
    }

    // A string header records its actual capacity and can return the entire
    // block even when its logical result uses fewer bytes. Sample idle storage
    // only in an exclusive, unrestricted standard domain, before allocation.
    [[nodiscard]] std::size_t reusableStringBytes(std::size_t minimum, std::size_t alignment) const noexcept
    {
        if (minimum > kMaximumCachedBytes || !standardUnbounded_ || !exclusivelyValid() || !retainStorage_)
        {
            return minimum;
        }
        for (auto index = cachedCount_; index != 0; --index)
        {
            const auto& buffer = cached_[index - 1];
            // Limit slack in a string that may outlive this invocation.
            if (buffer.bytes >= minimum && buffer.bytes - minimum <= minimum / 4 && buffer.alignment == alignment)
            {
                return buffer.bytes;
            }
        }
        return minimum;
    }

    // One variable-size result may borrow the complete returned block. While
    // it has live owners, other results keep their ordinary bounded capacity.
    [[nodiscard]] bool idleFormatFits(std::size_t bytes, std::size_t alignment) const noexcept
    {
        // For an oversized request the unsigned difference exceeds the block
        // size and therefore its allowed slack. Large slots require an exact fit.
        return permitsBoundedLocalReserve() && retainStorage_ && formatIdle_ &&
               formatBlock_.bytes - bytes <= formatSlack_ &&
               formatBlock_.alignment == alignment;
    }

    [[nodiscard]] void* allocateFormatResult(std::size_t& bytes, std::size_t alignment)
    {
        bytes = storageBytes(bytes);
        if (idleFormatFits(bytes, alignment))
        {
            bytes = formatBlock_.bytes;
            return takeIdleFormat();
        }
        return allocateFormatMiss(bytes, alignment);
    }

    struct DeferredEnvironment
    {
    };

    enum class StorageRetention : std::uint8_t
    {
        Enabled,
        Disabled
    };

    explicit MemoryDomain(std::pmr::memory_resource& upstream,
                          std::size_t maximumBytes = std::numeric_limits<std::size_t>::max()) noexcept
        : MemoryDomain(DeferredEnvironment{}, upstream, maximumBytes)
    {
        static_cast<void>(resume());
    }

    MemoryDomain(DeferredEnvironment,
                 std::pmr::memory_resource& upstream,
                 std::size_t maximumBytes = std::numeric_limits<std::size_t>::max(),
                 StorageRetention retention = StorageRetention::Enabled) noexcept
        : upstream_(upstream)
        , maximumBytes_(maximumBytes)
        , standardUnbounded_(maximumBytes == std::numeric_limits<std::size_t>::max() &&
                             &upstream == std::pmr::new_delete_resource())
        , retainStorage_(retention == StorageRetention::Enabled)
    {
    }

    MemoryDomain(const MemoryDomain&) = delete;
    MemoryDomain& operator=(const MemoryDomain&) = delete;

    ~MemoryDomain() override
    {
        static_cast<void>(finish());
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return exclusiveReady_ || (shared_ != nullptr && validShared());
    }

    // A speculative generated fast-path gate must reject sharing without a
    // lock attempt or a new failure observation. Attachment transitions still
    // require exclusive domain ownership, as documented by SharedAccess.
    [[nodiscard]] bool exclusivelyValid() const noexcept
    {
        return exclusiveReady_;
    }

    // Compiler-proved bounded locals may omit physical reserve only in an
    // unrestricted standard domain. Preserve every custom allocation callback,
    // finite-budget charge and shared validity observation on the ordinary path.
    [[nodiscard]] bool permitsBoundedLocalReserve() const noexcept
    {
        return standardUnbounded_ && exclusivelyValid();
    }

    [[nodiscard]] bool inPrivateContainerFrame() const noexcept
    {
        return scratch_ != nullptr && exclusivelyValid();
    }

    [[nodiscard]] std::size_t privateContainerBytesLeft() const noexcept
    {
        return inPrivateContainerFrame() ? ContainerScratch::kBytes - scratch_->used : 0;
    }

    // Sample before the first reserve callback. For a small uncached build a
    // scalar insertion loop avoids entering the bulk range machinery on first
    // use. The hint neither acquires a lock nor changes allocation policy.
    [[nodiscard]] std::size_t coldArrayBuildBytes() const noexcept
    {
        return standardUnbounded_ && shared_ == nullptr && retainStorage_ && cachedCount_ == 0 && smallBytes_ == 0
                   ? kMaximumCachedBytes
                   : 0;
    }

    [[nodiscard]] bool hasStandardUnboundedUpstream() const noexcept
    {
        return standardUnbounded_;
    }

    // Compiler-owned observation at an existing validity boundary. A generated
    // no-domain-effect proof may retain only ExclusiveValid until its next
    // effect/lifetime boundary. Shared validity must always be observed again.
    enum class Validity : std::uint8_t
    {
        Invalid,
        SharedValid,
        ExclusiveValid
    };

    [[nodiscard]] Validity classifyValidity() const noexcept
    {
        if (exclusiveReady_)
        {
            return Validity::ExclusiveValid;
        }
        return shared_ != nullptr && validShared() ? Validity::SharedValid : Validity::Invalid;
    }

    [[nodiscard]] bool retainsStorage() const noexcept
    {
        // Exclusive ownership needs no shared admission. This remains only a
        // retention-policy query; callers separately observe domain validity.
        return shared_ == nullptr ? retainStorage_ : retainsStorageShared();
    }

    // Only the current exclusive owner may reclaim these idle caches. Shared
    // backing can exhaust its budget before this domain's local limit is hit.
    [[nodiscard]] bool reclaimIdleStorage() noexcept
    {
        const Access access(*this);
        if (!access.valid() || !validLocked())
        {
            return false;
        }
        releaseStorageCaches();
        releaseCached();
        return validLocked();
    }

    // Called under exclusive domain ownership before sharing a finite physical
    // budget. Idle local storage cannot reserve credit needed by another task.
    // This never touches live values or another concurrently active domain.
    [[nodiscard]] bool disableStorageRetention() noexcept
    {
        const Access access(*this);
        if (!access.valid())
        {
            return false;
        }
        if (retainStorage_)
        {
            retainStorage_ = false;
            releaseStorageCaches();
            releaseCached();
        }
        return validLocked();
    }

    // Borrowed only by the active root's host adapter, before suspend/finish.
    // Idle instances never expose a previous caller's snapshot.
    [[nodiscard]] const runtime::FloatingEnvironment* activeHost() const noexcept
    {
        const Access access(*this);
        // The snapshot is immutable while a shared borrower runs. Serialized
        // resume/suspend/finish remain outside concurrent invocation lifetimes.
        return access.valid() && active_ && validLocked() ? &host_ : nullptr;
    }

    // Teardown must restore the current caller for every independent allocator
    // release, even after an earlier release failed. This grants no execution
    // or allocation admission and never exposes an idle caller's snapshot.
    [[nodiscard]] const runtime::FloatingEnvironment* activeHostForCleanup() const noexcept
    {
        const Access access(*this);
        return access.valid() && active_ && !finished_ ? &host_ : nullptr;
    }

    // Only the serialized root calls these. No host thread state is retained
    // across idle transfer; each invocation captures its actual caller anew.
    [[nodiscard]] bool resume() noexcept
    {
        return shared_ == nullptr ? resumeLocked() : resumeShared();
    }

    [[nodiscard]] bool suspend() noexcept
    {
        return shared_ == nullptr ? suspendLocked() : suspendShared();
    }

    [[nodiscard]] bool finish() noexcept
    {
        const Access access(*this);
        if (!access.valid())
        {
            return false;
        }
        releaseStorageCaches();
        releaseCached();
        if (!finished_)
        {
            if (active_)
            {
                static_cast<void>(suspend());
            }
            finished_ = true;
            if (shared_ == nullptr)
            {
                exclusiveReady_ = false;
            }
        }
        return liveBytes_ == 0 && !cleanupFailed_;
    }

private:
    friend class String;

    // An idle slot contains a constructed string header with zero references.
    // No allocator callback or shared access occurs on either transition.
    // Both callers check idleFormatFits immediately before consuming the slot.
    [[nodiscard]] void* takeIdleFormat() noexcept
    {
        formatIdle_ = false;
        retainedBytes_ -= formatBlock_.bytes;
        liveBytes_ += formatBlock_.bytes;
        return formatBlock_.storage;
    }

    [[nodiscard]] bool retireFormatOwner(void* storage, std::size_t bytes) noexcept
    {
        if (!exclusivelyValid() || formatBlock_.storage != storage || !retainStorage_ ||
            retainedBytes_ > formatReturnAllowance_ || bytes > liveBytes_)
        {
            return false;
        }
        liveBytes_ -= bytes;
        retainedBytes_ += bytes;
        formatBlock_.storage = storage;
        formatIdle_ = true;
        return true;
    }

    // Failure to acquire a standard mutex cannot safely mutate ordinary domain
    // fields. Publish only to the guard's atomic channel; detach makes it sticky.
    class Access
    {
    public:
        explicit Access(const MemoryDomain& domain) noexcept
            : shared_(domain.shared_)
        {
            if (shared_ == nullptr)
            {
                valid_ = true;
                return;
            }
            if (shared_->failed_.load(std::memory_order_acquire))
            {
                return;
            }
            try
            {
                shared_->mutex_->lock();
                locked_ = true;
                valid_ = !shared_->failed_.load(std::memory_order_acquire);
            }
            catch (...)
            {
                shared_->failed_.store(true, std::memory_order_release);
            }
        }

        Access(const Access&) = delete;
        Access& operator=(const Access&) = delete;

        ~Access()
        {
            if (locked_)
            {
                shared_->mutex_->unlock();
            }
        }

        [[nodiscard]] bool valid() const noexcept
        {
            return valid_;
        }

    private:
        SharedAccess* shared_;
        bool locked_ = false;
        bool valid_ = false;
    };

    struct Buffer
    {
        void* storage;
        std::size_t bytes;
        std::size_t alignment;
    };

    static constexpr std::size_t kCacheCount = 10;
    static constexpr std::size_t kQuantum = 16;
    static constexpr std::size_t kSmallClasses = 4;
    static constexpr std::size_t kSmallBins = 2 * kSmallClasses;
    static constexpr std::size_t kMaximumRetained = kCacheCount * kMaximumCachedBytes;
    static constexpr std::size_t kMaximumRepeatedBlock = 128 * 1024;
    std::pmr::memory_resource& upstream_;
    ContainerScratch* scratch_ = nullptr;
    std::size_t maximumBytes_;
    std::size_t liveBytes_ = 0;
    std::size_t retainedBytes_ = 0;
    // Only initialized slots below cachedCount_ are read. No pool metadata heap
    // allocation or eager buffer initialization. Ordinary caches share 40 KiB.
    std::array<Buffer, kCacheCount> cached_;
    std::size_t cachedCount_ = 0;
    Buffer formatBlock_{};
    std::size_t eviction_ = 0;
    // Free node storage carries its own link. Separate bins preserve the exact upstream alignment.
    std::array<void*, kSmallBins> smallHeads_{};
    std::size_t smallBytes_ = 0;
    runtime::FloatingEnvironment host_;
    const bool standardUnbounded_;
    bool active_ = false;
    // Only the exclusive owner writes this observation. It stays false from
    // SharedAccess attachment until all users have joined and the guard detaches.
    bool exclusiveReady_ = true;
    bool finished_ = false;
    bool cleanupFailed_ = false;
    bool retainStorage_;
    bool formatIdle_ = false;
    bool hostWasCanonical_ = false;
    StorageCache* caches_ = nullptr;
    SharedAccess* shared_ = nullptr;
    std::uint32_t previousLargeFormatBytes_ = 0;
    std::uint16_t formatSlack_ = 0;
    std::uint16_t formatReturnAllowance_ = 0;
    static_assert(kMaximumRetained <= std::numeric_limits<decltype(formatReturnAllowance_)>::max());
    static_assert(kMaximumRetained / 2 <= std::numeric_limits<decltype(formatSlack_)>::max());
    static_assert(kMaximumRepeatedBlock <= std::numeric_limits<decltype(previousLargeFormatBytes_)>::max());

    void recordCleanupFailure() noexcept
    {
        cleanupFailed_ = true;
        if (shared_ == nullptr)
        {
            exclusiveReady_ = false;
        }
    }

    [[nodiscard]] bool validLocked() const noexcept
    {
        return !cleanupFailed_ && !finished_;
    }

    // Keep shared admission outside the inline exclusive validity query.
    [[nodiscard]] bool resumeLocked() noexcept
    {
        if (!validLocked() || active_)
        {
            return false;
        }
        if (host_.captureAndInstallCanonical(&hostWasCanonical_) != runtime::FloatingEnvironment::EntryStatus::Active)
        {
            recordCleanupFailure();
            return false;
        }
        active_ = true;
        return true;
    }

    [[nodiscard]] bool resumeShared() noexcept;

    [[nodiscard]] bool suspendLocked() noexcept
    {
        if (!active_)
        {
            return false;
        }
        active_ = false;
        // Recheck the full snapshot only for a host observed equal on entry.
        // Different controls or flags, opaque snapshots and failed observations use the restore path.
        if (!(hostWasCanonical_ && host_.isCurrent()) && !host_.restore())
        {
            recordCleanupFailure();
        }
        return validLocked();
    }

    [[nodiscard]] bool suspendShared() noexcept;

    [[nodiscard]] bool validShared() const noexcept;

    // Preserve the original lock/failure boundary for every shared query.
    [[nodiscard]] bool retainsStorageShared() const noexcept;

    void releaseStorageCaches() noexcept
    {
        for (auto* cache = caches_; cache != nullptr; cache = cache->next)
        {
            cache->release(cache->owner);
        }
    }

    [[nodiscard]] static constexpr std::size_t storageBytes(std::size_t bytes) noexcept
    {
        // Nearby sizes reuse the same buffer; fewer than 16 padding bytes buy
        // stable warm storage for changing numeric text. Only bounded requests
        // are rounded, so addition/multiplication cannot overflow size_t.
        return bytes <= kMaximumCachedBytes ? ((bytes + kQuantum - 1) / kQuantum) * kQuantum : bytes;
    }

    void release(Buffer buffer) noexcept
    {
        runtime::FloatingEnvironment suspended;
        bool mayMatch = false;
        if (!prepareAllocator(suspended, mayMatch))
        {
            recordCleanupFailure();
            return;
        }
        try
        {
            upstream_.deallocate(buffer.storage, buffer.bytes, buffer.alignment);
        }
        catch (...)
        {
            recordCleanupFailure();
        }
        if (!restoreAllocator(suspended, mayMatch))
        {
            recordCleanupFailure();
        }
    }

    [[nodiscard]] static bool restoreAllocator(const runtime::FloatingEnvironment& suspended, bool mayMatch) noexcept
    {
        // Reuse the entry comparison. Even a matching entry needs a fresh check
        // before skipping a restore: the upstream callback can change controls or flags.
        return mayMatch ? suspended.restoreIfChanged() : suspended.restore();
    }

    [[nodiscard]] bool prepareAllocator(runtime::FloatingEnvironment& suspended, bool& mayMatch) noexcept
    {
        // Upstream resources are foreign callbacks. They see the captured host
        // environment; their changes must not affect resumed generated arithmetic.
        // Cache hits need neither a foreign call nor an environment transition.
        if (!suspended.capture())
        {
            return false;
        }
        // Idle teardown uses its current caller, never the previous invocation's
        // saved thread environment. The callback's own changes are still isolated.
        mayMatch = !active_ || suspended.matches(host_);
        if (!mayMatch && !host_.restore())
        {
            static_cast<void>(suspended.restore());
            return false;
        }
        return true;
    }

    [[nodiscard]] std::size_t smallBin(std::size_t bytes, std::size_t alignment) const noexcept
    {
        if (!standardUnbounded_ || shared_ != nullptr || bytes < sizeof(void*) || bytes > kSmallClasses * kQuantum)
        {
            return kSmallBins;
        }
        const auto sizeClass = (bytes - 1) / kQuantum;
        if (alignment == alignof(void*))
        {
            return sizeClass;
        }
        return alignment == alignof(std::int32_t) ? kSmallClasses + sizeClass : kSmallBins;
    }

    [[nodiscard]] void* takeSmall(std::size_t bin, std::size_t bytes) noexcept
    {
        auto* storage = smallHeads_[bin];
        // Some STL deque blocks have less than pointer alignment.
        std::memcpy(&smallHeads_[bin], storage, sizeof(void*));
        smallBytes_ -= bytes;
        retainedBytes_ -= bytes;
        return storage;
    }

    [[nodiscard]] void* allocateFormatMiss(std::size_t& bytes, std::size_t alignment);

    void releaseIdleFormat() noexcept
    {
        const auto old = formatBlock_;
        formatBlock_ = {};
        formatIdle_ = false;
        retainedBytes_ -= old.bytes;
        release(old);
    }

    void releaseCached() noexcept
    {
        // An upstream release can reenter and return storage to either cache.
        while (smallBytes_ != 0 || cachedCount_ != 0 || formatIdle_)
        {
            if (formatIdle_)
            {
                releaseIdleFormat();
            }
            for (std::size_t bin = 0; bin < kSmallBins && smallBytes_ != 0; ++bin)
            {
                const auto bytes = (1 + bin % kSmallClasses) * kQuantum;
                const auto alignment = bin < kSmallClasses ? alignof(void*) : alignof(std::int32_t);
                while (smallHeads_[bin] != nullptr)
                {
                    release({takeSmall(bin, bytes), bytes, alignment});
                }
            }
            while (cachedCount_ != 0)
            {
                const auto buffer = cached_[--cachedCount_];
                retainedBytes_ -= buffer.bytes;
                release(buffer);
            }
        }
    }

    void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        if (scratch_ == nullptr)
        {
            return allocateOrdinary(bytes, alignment);
        }
        if (exclusivelyValid())
        {
            if (auto* block = scratch_->take(bytes, alignment))
            {
                return block;
            }
        }
        const SuspendScratch guard(*this);
        return allocateOrdinary(bytes, alignment);
    }

    // A spill can reach a replaceable allocator. Reentrant allocations must
    // have their ordinary lifetime, independent of this leaf's stack storage.
    class SuspendScratch
    {
    public:
        explicit SuspendScratch(MemoryDomain& memory) noexcept
            : memory_(memory)
            , previous_(std::exchange(memory.scratch_, nullptr))
        {
        }

        ~SuspendScratch()
        {
            memory_.scratch_ = previous_;
        }

    private:
        MemoryDomain& memory_;
        ContainerScratch* previous_;
    };

    void* allocateOrdinary(std::size_t bytes, std::size_t alignment)
    {
        const Access access(*this);
        if (!access.valid())
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                            "shared domain lock failed"};
        }
        bytes = storageBytes(bytes);
        if (!validLocked())
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure, "allocator cleanup failed"};
        }
        if (bytes > maximumBytes_ - liveBytes_)
        {
            releaseStorageCaches();
            if (cleanupFailed_)
            {
                throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                                "allocator cleanup failed"};
            }
            if (bytes > maximumBytes_ - liveBytes_)
            {
                throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                "generated storage limit"};
            }
        }
        // Deallocation retains only bounded blocks. Larger requests cannot
        // match any slot; keep their budget and upstream checks in order.
        if (bytes <= kMaximumCachedBytes)
        {
            const auto bin = smallBin(bytes, alignment);
            if (bin != kSmallBins && smallHeads_[bin] != nullptr)
            {
                liveBytes_ += bytes;
                return takeSmall(bin, bytes);
            }
            for (auto index = cachedCount_; index != 0; --index)
            {
                const auto buffer = cached_[index - 1];
                if (buffer.bytes == bytes && buffer.alignment == alignment)
                {
                    cached_[index - 1] = cached_[--cachedCount_];
                    retainedBytes_ -= bytes;
                    liveBytes_ += bytes;
                    return buffer.storage;
                }
            }
        }
        if (bytes > maximumBytes_ - liveBytes_ - retainedBytes_)
        {
            // Reuse must never turn a fitting live allocation into a budget
            // failure. Cached bytes count against the same physical byte limit.
            releaseCached();
            if (cleanupFailed_)
            {
                throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                                "allocator cleanup failed"};
            }
        }
        runtime::FloatingEnvironment suspended;
        bool mayMatch = false;
        if (!prepareAllocator(suspended, mayMatch))
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                            "allocator environment failed"};
        }
        void* storage = nullptr;
        try
        {
            storage = upstream_.allocate(bytes, alignment);
        }
        catch (...)
        {
            if (!restoreAllocator(suspended, mayMatch))
            {
                recordCleanupFailure();
                throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                                "allocator environment failed"};
            }
            throw;
        }
        if (!restoreAllocator(suspended, mayMatch))
        {
            recordCleanupFailure();
            if (storage != nullptr)
            {
                release({storage, bytes, alignment});
            }
            throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                            "allocator environment failed"};
        }
        if (storage == nullptr)
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure, "null allocator result"};
        }
        liveBytes_ += bytes;
        return storage;
    }

    void do_deallocate(void* storage, std::size_t bytes, std::size_t alignment) noexcept override
    {
        if (scratch_ == nullptr)
        {
            deallocateOrdinary(storage, bytes, alignment);
        }
        else if (!scratch_->owns(storage))
        {
            const SuspendScratch guard(*this);
            deallocateOrdinary(storage, bytes, alignment);
        }
    }

    void deallocateOrdinary(void* storage, std::size_t bytes, std::size_t alignment) noexcept
    {
        const Access access(*this);
        if (!access.valid())
        {
            return;
        }
        bytes = storageBytes(bytes);
        if (bytes > liveBytes_)
        {
            recordCleanupFailure();
            return;
        }
        liveBytes_ -= bytes;
        if (formatBlock_.storage == storage)
        {
            // Raw deallocation can also follow failed placement construction.
            // Only the last string owner may publish a typed idle slot.
            formatBlock_ = {};
        }
        if (bytes > kMaximumCachedBytes || !retainStorage_ || cleanupFailed_ || finished_)
        {
            release({storage, bytes, alignment});
            return;
        }
        const auto bin = smallBin(bytes, alignment);
        if (bin != kSmallBins && smallBytes_ <= kMaximumRetained / 2 - bytes &&
            retainedBytes_ <= kMaximumRetained - bytes)
        {
            std::memcpy(storage, &smallHeads_[bin], sizeof(void*));
            smallHeads_[bin] = storage;
            smallBytes_ += bytes;
            retainedBytes_ += bytes;
            return;
        }
        if ((smallBytes_ != 0 || formatIdle_) && retainedBytes_ > kMaximumRetained - bytes)
        {
            release({storage, bytes, alignment});
            return;
        }
        if (cachedCount_ == cached_.size())
        {
            // Publish the incoming owner and all accounting before a foreign
            // callback can consume, clear or reorder the cache. The detached
            // victim is never searchable again, and no slot is written afterward.
            const auto victim = cached_[eviction_];
            cached_[eviction_] = {storage, bytes, alignment};
            retainedBytes_ -= victim.bytes;
            retainedBytes_ += bytes;
            eviction_ = (eviction_ + 1) % kCacheCount;
            release(victim);
            return;
        }
        else
        {
            cached_[cachedCount_++] = {storage, bytes, alignment};
        }
        retainedBytes_ += bytes;
    }

    [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
    {
        return this == &other;
    }
};

template <class Callable>
[[nodiscard]] auto containAllocation(Callable&& callable) noexcept -> std::invoke_result_t<Callable>
{
    try
    {
        return std::forward<Callable>(callable)();
    }
    catch (const runtime::OperationFailure& error)
    {
        switch (error.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(DiagnosticCode::OutOfMemory);
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        case runtime::OperationFailureKind::InternalFailure:
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    catch (const runtime::CooperativeCancellation&)
    {
        return std::unexpected(DiagnosticCode::CooperativeCancelled);
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(DiagnosticCode::OutOfMemory);
    }
    catch (const std::length_error&)
    {
        return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
    }
    catch (...)
    {
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
}

template <class Callable>
[[nodiscard]] auto withMemoryDomain(std::pmr::memory_resource* resource,
                                    std::size_t maximumBytes,
                                    Callable&& callable) noexcept -> std::invoke_result_t<Callable, MemoryDomain&>
{
    using Result = std::invoke_result_t<Callable, MemoryDomain&>;
    static_assert(std::is_nothrow_invocable_v<Callable, MemoryDomain&>);
    static_assert(std::same_as<typename Result::value_type, std::int32_t>);
    if (resource == nullptr)
    {
        return std::unexpected(Failure{DiagnosticCode::ApiInvalidArgument, {}, 0});
    }
    MemoryDomain memory(*resource, maximumBytes);
    if (!memory.valid())
    {
        return std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0});
    }
    const auto result = std::forward<Callable>(callable)(memory);
    if (!memory.finish())
    {
        return std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0});
    }
    return result;
}

}
