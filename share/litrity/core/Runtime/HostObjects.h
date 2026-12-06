#pragma once

#include "Runtime/RuntimeAllocator.h"
#include "Interop/HostEffects.h"

#include <atomic>
#include <array>
#include <cstdint>
#include <expected>
#include <limits>

namespace litrity::runtime
{

enum class HostObjectError : std::uint8_t
{
    InvalidArgument,
    WrongContext,
    WrongType,
    Expired,
    PermissionDenied,
    WrongThread,
    BorrowConflict,
    ResourceLimit,
    OutOfMemory,
    InternalFailure,
    InvalidState,
    WrongExecutor,
};

inline constexpr std::uint32_t kHostRead = 1;
inline constexpr std::uint32_t kHostWrite = 2;

// Compiler/adapter-private token. Never a source integer/pointer or disk ABI.
struct HostObjectToken
{
    std::uint64_t table = 0;
    std::uint64_t generation = 0;
    std::uint32_t slot = 0;
    std::uint32_t type = 0;
};

struct HostObjectDescriptor
{
    void* object = nullptr;
    std::uint32_t type = 0;
    std::uint32_t permissions = kHostRead;
    bool threadAffine = true;
    interop::HostExecutor executor = interop::HostExecutor::Caller;
    // Provider warranty covers reachable state, not just a const pointer view.
    bool immutable = false;
    // Affinity belongs to the insertion thread's lifetime, not a reusable OS
    // thread ID. An owned affine object must be reclaimed before that thread
    // exits; no other thread may impersonate its cleanup authority.
    // Null = provider-owned borrowed lifetime. Non-null = ownership transfers
    // only after successful insertion. Release consumes the object exactly
    // once and returns LITRITY_HOST_OK or LITRITY_HOST_INTERNAL_FAILURE.
    LitrityHostReleaseObject* release = nullptr;
    void* userData = nullptr;
};

class HostObjectTable;
class HostObjectExecution;
class HostObjectValue;
class HostObjectTransfer;

struct HostObjectAccess
{
    interop::HostExecutor executor = interop::HostExecutor::Caller;
    bool concurrentSafe = false;
};

class HostObjectLease
{
public:
    HostObjectLease() noexcept = default;
    ~HostObjectLease();
    HostObjectLease(HostObjectLease&& other) noexcept;
    HostObjectLease& operator=(HostObjectLease&& other) noexcept;
    HostObjectLease(const HostObjectLease&) = delete;
    HostObjectLease& operator=(const HostObjectLease&) = delete;
    // Only the trusted generated adapter uses this address, for this lease.
    [[nodiscard]] void* data() const noexcept;

private:
    friend class HostObjectTable;
    HostObjectTable* owner_ = nullptr;
    std::uint32_t slot_ = 0;
    void* object_ = nullptr;
    bool mutable_ = false;
    bool parallel_ = false;
    std::uint64_t thread_ = 0;
};

// An invocation pins slot layout before publishing jobs. This view admits
// callback borrows, unique ownership transfers and immutable owner retention.
// Last releases retire slots; finish reclaims them after structured child join.
// Keep the view stable while jobs call borrow. Move/finish/destruction requires
// those calls to be quiescent; returned leases can still prevent completion.
class HostObjectExecution
{
public:
    HostObjectExecution() noexcept = default;
    ~HostObjectExecution();
    HostObjectExecution(HostObjectExecution&& other) noexcept;
    HostObjectExecution& operator=(HostObjectExecution&& other) noexcept;
    HostObjectExecution(const HostObjectExecution&) = delete;
    HostObjectExecution& operator=(const HostObjectExecution&) = delete;
    [[nodiscard]] std::expected<HostObjectLease, HostObjectError> borrow(HostObjectToken token,
                                                                         std::uint32_t exactType,
                                                                         std::uint32_t permissions,
                                                                         HostObjectAccess access = {}) const noexcept;
    [[nodiscard]] std::expected<HostObjectToken, HostObjectError>
    transferOwnership(HostObjectToken token, HostObjectAccess destination) const noexcept;
    [[nodiscard]] std::expected<HostObjectToken, HostObjectError> clone(HostObjectToken token) const noexcept;
    [[nodiscard]] std::expected<void, HostObjectError> release(HostObjectToken token) const noexcept;
    // Rejection state, when supplied, belongs to a serialized caller. Parallel
    // adapters pass null, never an unsynchronized shared Boolean.
    [[nodiscard]] std::expected<HostObjectToken, HostObjectError> insert(HostObjectDescriptor descriptor,
                                                                         const bool* rejected = nullptr) const noexcept;
    [[nodiscard]] std::expected<void, HostObjectError> finish() noexcept;

    [[nodiscard]] HostObjectTable* table() const noexcept
    {
        return owner_;
    }

private:
    friend class HostObjectTable;
    friend class HostObjectValue;
    friend class HostObjectTransfer;
    void close() noexcept;
    HostObjectTable* owner_ = nullptr;
};

// One context-owned table. Mutations and ordinary borrows use the serialized
// context gate; execution views keep storage alive until callbacks close.
// Ownership generations and references change without relocating slots.
// The table must outlive every view and lease. Handles survive storage growth.
class HostObjectTable
{
public:
    explicit HostObjectTable(RuntimeAllocator& allocator, std::uint32_t maximumObjects = 65536) noexcept;
    HostObjectTable(RuntimeAllocator& allocator, std::uint32_t maximumObjects, std::uint64_t mainThread) noexcept;
    ~HostObjectTable();
    HostObjectTable(const HostObjectTable&) = delete;
    HostObjectTable& operator=(const HostObjectTable&) = delete;

    [[nodiscard]] std::expected<HostObjectToken, HostObjectError> insert(HostObjectDescriptor descriptor) noexcept;
    [[nodiscard]] std::expected<HostObjectToken, HostObjectError> clone(HostObjectToken token) noexcept;
    [[nodiscard]] std::expected<HostObjectToken, HostObjectError>
    transferOwnership(HostObjectToken token, HostObjectAccess destination) noexcept;
    [[nodiscard]] std::expected<void, HostObjectError> release(HostObjectToken token) noexcept;
    [[nodiscard]] std::expected<HostObjectLease, HostObjectError>
    borrow(HostObjectToken token, std::uint32_t exactType, std::uint32_t permissions) noexcept;
    [[nodiscard]] std::expected<HostObjectExecution, HostObjectError> beginExecution() noexcept;

    [[nodiscard]] bool poisoned() const noexcept
    {
        return poisoned_.load(std::memory_order_relaxed) || allocator_.poisoned();
    }

    [[nodiscard]] bool canDestroyOnCurrentThread() const noexcept;
    // Private terminal drain. It closes admission and retains descriptors or
    // backing allocations whose release callback could not be entered. Their
    // table, allocator and provider remain alive for retry. Destruction requires
    // no outstanding execution/lease and no owner left after the final drain.
    [[nodiscard]] std::expected<void, HostObjectError> close() noexcept;

private:
    friend class HostObjectLease;
    friend class HostObjectExecution;
    friend class HostObjectValue;
    friend class HostObjectTransfer;
    struct Slot;
    struct PendingPage;
    struct CallbackScope;
    [[nodiscard]] std::expected<Slot*, HostObjectError> find(HostObjectToken token, bool cleanup = false) noexcept;
    [[nodiscard]] std::expected<void*, HostObjectError> grow(std::uint32_t page) noexcept;
    void retainPage(RuntimeAllocation&& allocation) noexcept;
    [[nodiscard]] std::expected<HostObjectToken, HostObjectError>
    insertObject(HostObjectDescriptor descriptor, bool parallel, const bool* rejected = nullptr) noexcept;
    [[nodiscard]] std::expected<HostObjectToken, HostObjectError>
    insertConcurrent(HostObjectDescriptor descriptor, const bool* rejected = nullptr) noexcept;
    [[nodiscard]] std::expected<HostObjectLease, HostObjectError> borrowConcurrent(HostObjectToken token,
                                                                                   std::uint32_t exactType,
                                                                                   std::uint32_t permissions,
                                                                                   HostObjectAccess access) noexcept;
    [[nodiscard]] std::expected<HostObjectToken, HostObjectError>
    transferConcurrent(HostObjectToken token, HostObjectAccess destination) noexcept;
    [[nodiscard]] std::expected<HostObjectTransfer, HostObjectError>
    prepareTransferConcurrent(HostObjectToken token, HostObjectAccess destination) noexcept;
    [[nodiscard]] std::expected<HostObjectToken, HostObjectError>
    cloneConcurrent(HostObjectToken token, const HostObjectAccess* destination = nullptr) noexcept;
    [[nodiscard]] std::expected<void, HostObjectError> releaseSerial(HostObjectToken token, bool cleanup) noexcept;
    [[nodiscard]] std::expected<void, HostObjectError> releaseConcurrent(HostObjectToken token,
                                                                         bool cleanup = false) noexcept;
    [[nodiscard]] std::expected<void, HostObjectError> releaseValue(HostObjectToken token) noexcept;
    [[nodiscard]] std::expected<void, HostObjectError> acquireExecutionPin() noexcept;
    [[nodiscard]] std::expected<Slot*, HostObjectError> findConcurrent(HostObjectToken token,
                                                                       bool cleanup = false) noexcept;
    [[nodiscard]] std::expected<void, HostObjectError>
    checkAccess(const Slot& slot, std::uint32_t permissions, HostObjectAccess access) const noexcept;
    [[nodiscard]] std::expected<void, HostObjectError> checkDestination(const Slot& slot,
                                                                        HostObjectAccess access) const noexcept;
    void endBorrow(std::uint32_t slot, bool mutableLease, bool parallel, std::uint64_t thread) noexcept;
    void releaseExecutionPin() noexcept;
    void retire(std::uint32_t slot) noexcept;
    void reclaimRetired() noexcept;
    bool reclaim(std::uint32_t slot) noexcept;
    [[nodiscard]] Slot* findSlot(std::uint32_t index) const noexcept;
    [[nodiscard]] std::uint32_t pageSize(std::uint32_t page) const noexcept;
    [[nodiscard]] static Slot* pageSlots(void* storage, std::uint32_t count) noexcept;
    [[nodiscard]] bool inCallback() const noexcept;

    RuntimeAllocator& allocator_;
    static constexpr std::size_t kPageCount = 30;
    std::array<RuntimeAllocation, kPageCount> storage_;
    std::array<std::atomic<void*>, kPageCount> pages_{};
    std::array<std::atomic<std::uint32_t>, kPageCount> wordHints_{};
    std::atomic<PendingPage*> pendingPages_{nullptr};
    std::uint64_t identity_ = 0;
    std::uint32_t maximumObjects_ = 0;
    static constexpr std::uint32_t kExecuting = std::uint32_t{1} << 31;
    static constexpr std::uint32_t kClosing = std::uint32_t{1} << 30;
    static constexpr std::uint32_t kExecutionPins = kClosing - 1;
    std::atomic<std::uint32_t> execution_{0};
    std::atomic<std::uint32_t> retiredHead_{std::numeric_limits<std::uint32_t>::max()};
    std::atomic<bool> poisoned_{false};
    std::uint64_t serialLeases_ = 0;
    const std::uint64_t mainThread_;
};

// Private owning value. The context/table outlives it. Execution views are
// temporary admission scopes, so an owner must never retain a view's address.
class HostObjectValue
{
public:
    HostObjectValue() noexcept = default;
    ~HostObjectValue();
    HostObjectValue(HostObjectValue&& other) noexcept;
    HostObjectValue& operator=(HostObjectValue&& other) noexcept;
    HostObjectValue(const HostObjectValue&) = delete;
    HostObjectValue& operator=(const HostObjectValue&) = delete;
    [[nodiscard]] static std::expected<HostObjectValue, HostObjectError>
    create(HostObjectTable& table, HostObjectDescriptor descriptor, const bool* rejected = nullptr) noexcept;
    [[nodiscard]] static std::expected<HostObjectValue, HostObjectError> create(
        const HostObjectExecution& execution, HostObjectDescriptor descriptor, const bool* rejected = nullptr) noexcept;
    [[nodiscard]] std::expected<HostObjectValue, HostObjectError>
    clone(const HostObjectExecution* execution = nullptr) const noexcept;
    [[nodiscard]] std::expected<HostObjectValue, HostObjectError>
    cloneForExecutor(HostObjectAccess destination, const HostObjectExecution& execution) const noexcept;
    [[nodiscard]] std::expected<HostObjectValue, HostObjectError>
    cloneForExecutor(HostObjectAccess destination) const noexcept;
    [[nodiscard]] std::expected<HostObjectValue, HostObjectError>
    transferOwnership(HostObjectAccess destination, const HostObjectExecution* execution = nullptr) noexcept;
    [[nodiscard]] std::expected<HostObjectTransfer, HostObjectError>
    prepareTransfer(HostObjectAccess destination, const HostObjectExecution& execution) noexcept;
    [[nodiscard]] std::expected<HostObjectTransfer, HostObjectError>
    prepareTransfer(HostObjectAccess destination) noexcept;
    [[nodiscard]] std::expected<HostObjectLease, HostObjectError> borrow(std::uint32_t exactType,
                                                                         std::uint32_t permissions,
                                                                         const HostObjectExecution* execution = nullptr,
                                                                         HostObjectAccess access = {}) const noexcept;
    // Validate replacement cleanup before consuming a new owner. Releasing an
    // owner does not require permission to access its provider payload.
    [[nodiscard]] std::expected<void, HostObjectError>
    checkRelease(const HostObjectExecution* execution = nullptr) const noexcept;
    [[nodiscard]] std::expected<void, HostObjectError> reset() noexcept;

    [[nodiscard]] explicit operator bool() const noexcept
    {
        return owner_ != nullptr;
    }

    [[nodiscard]] HostObjectToken token() const noexcept
    {
        return token_;
    }

    [[nodiscard]] const HostObjectTable* table() const noexcept
    {
        return owner_;
    }

    [[nodiscard]] interop::HostObjectType hostObjectType() const noexcept
    {
        return type_;
    }

    [[nodiscard]] bool threadAffine() const noexcept
    {
        return threadAffine_;
    }

private:
    friend class HostObjectTransfer;

    HostObjectValue(HostObjectTable& owner,
                    HostObjectToken token,
                    interop::HostObjectType type,
                    bool threadAffine) noexcept
        : owner_(&owner)
        , token_(token)
        , type_(type)
        , threadAffine_(threadAffine)
    {
    }

    [[nodiscard]] std::expected<void, HostObjectError>
    checkExecution(const HostObjectExecution* execution) const noexcept;
    HostObjectTable* owner_ = nullptr;
    HostObjectToken token_;
    interop::HostObjectType type_;
    bool threadAffine_ = false;
};

// A reservation pins the invocation and excludes access to one unique owner.
// Cancel leaves its generation unchanged; commit needs no allocation or callback.
// The source value remains alive and stationary until cancellation or commit.
class HostObjectTransfer
{
public:
    HostObjectTransfer() noexcept = default;
    ~HostObjectTransfer();
    HostObjectTransfer(HostObjectTransfer&& other) noexcept;
    HostObjectTransfer& operator=(HostObjectTransfer&& other) noexcept;
    HostObjectTransfer(const HostObjectTransfer&) = delete;
    HostObjectTransfer& operator=(const HostObjectTransfer&) = delete;
    [[nodiscard]] std::expected<HostObjectValue, HostObjectError> commit() && noexcept;

private:
    friend class HostObjectTable;
    friend class HostObjectValue;
    enum class Stage : std::uint8_t
    {
        Empty,
        Invocation,
        Access,
        Ownership
    };
    void cancel() noexcept;
    [[nodiscard]] HostObjectToken commitToken() noexcept;
    HostObjectTable* owner_ = nullptr;
    HostObjectValue* value_ = nullptr;
    HostObjectToken token_;
    Stage stage_ = Stage::Empty;
};

} // namespace litrity::runtime
