#pragma once

#include "Cpp/HostExecution.h"
#include "Cpp/MemoryDomain.h"
#include "Runtime/HostObjects.h"

#include <vector>

namespace litrity::cpp_runtime
{

class HostObjectBorrow;
class HostObjectTransfers;

// One instance's object owners, distinct from the shared context table. Affine
// adoption follows the context's permanent creation thread, not the current
// invocation thread. This domain outlives all of its values and lease pins.
class HostObjectDomain
{
public:
    using Transfers = HostObjectTransfers;

    HostObjectDomain(MemoryDomain& memory,
                     HostExecution& execution,
                     runtime::HostObjectTable& table,
                     std::uint64_t mainThread) noexcept
        : memory(memory)
        , execution(execution)
        , table(table)
        , mainThread_(mainThread)
    {
    }

    // Structured children borrow the root's stable table execution view. The
    // root joins them before finishing that view; local owners and allocations
    // still belong exclusively to this domain and its execution boundary.
    HostObjectDomain(MemoryDomain& memory, HostExecution& execution, HostObjectDomain& parent) noexcept
        : memory(memory)
        , execution(execution)
        , table(parent.table)
        , mainThread_(parent.mainThread_)
        , view_(parent.view_)
    {
    }

    HostObjectDomain(const HostObjectDomain&) = delete;
    HostObjectDomain& operator=(const HostObjectDomain&) = delete;
    ~HostObjectDomain();

    [[nodiscard]] std::expected<void, DiagnosticCode> begin() noexcept;
    [[nodiscard]] bool finish() noexcept;

    [[nodiscard]] bool canReleaseOnCurrentThread() const noexcept
    {
        return affineOwners_ == 0 || onCreationThread();
    }

    MemoryDomain& memory;
    HostExecution& execution;
    runtime::HostObjectTable& table;

private:
    friend class HostObjectValue;
    friend class HostObjectTransfers;
    const std::uint64_t mainThread_;
    std::size_t affineOwners_ = 0;
    runtime::HostObjectExecution active_;
    const runtime::HostObjectExecution* view_ = &active_;

    [[nodiscard]] bool onCreationThread() const noexcept
    {
        return mainThread_ != 0 && mainThread_ == runtime::currentThreadIdentity();
    }
};

// Private, serialized generated storage. Internal aliases keep ONE underlying
// host owner alive, as VM register aliases do. shareStorage is not a public clone
// and grants neither another owning task nor cross-context/executor permission.
// The memory domain, execution and table outlive every value and borrowed lease.
// An active root pins the table until all temporary owners and callback leases
// end, then reclaims retired objects under its saved host floating environment.
// Direct awaited Caller children remain in this serialized execution domain;
// structured joins pin parent storage until child cleanup. Spawned ownership and
// cross-executor publication require a separate transfer bridge.
class HostObjectValue
{
public:
    HostObjectValue() noexcept = default;
    HostObjectValue(const HostObjectValue&) = delete;
    HostObjectValue& operator=(const HostObjectValue&) = delete;
    HostObjectValue(HostObjectValue&& other) noexcept;
    HostObjectValue& operator=(HostObjectValue&& other) noexcept;
    ~HostObjectValue();

    // Allocate control storage before accepting the provider's pointer. All
    // validation/allocation failures preserve its ownership. The enclosing
    // checked adapter owns callback phase, registration and type-ID resolution.
    [[nodiscard]] static std::expected<HostObjectValue, DiagnosticCode>
    adopt(HostObjectDomain& domain,
          std::uint32_t exactType,
          interop::HostObjectType contract,
          runtime::HostObjectDescriptor descriptor) noexcept;

    [[nodiscard]] std::expected<HostObjectValue, DiagnosticCode> shareStorage() const noexcept;

    // A lease pins this storage so even deferred final release runs under the
    // same checked cleanup environment. Only a trusted scoped accessor uses data.
    [[nodiscard]] std::expected<HostObjectBorrow, runtime::HostObjectError>
    borrow(const runtime::HostObjectTable& table,
           std::uint32_t exactType,
           std::uint32_t permissions,
           runtime::HostObjectAccess access = {}) const noexcept;

    [[nodiscard]] bool belongsTo(const HostObjectDomain& domain) const noexcept;
    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] const void* storageIdentity() const noexcept;
    [[nodiscard]] std::size_t referenceCount() const noexcept;
    [[nodiscard]] std::expected<void, DiagnosticCode> checkReplacement(bool finalStorage = false) const noexcept;
    [[nodiscard]] bool reset() noexcept;

private:
    friend class HostObjectTransfers;
    struct Storage;
    Storage* storage_ = nullptr;
};

// Prepare every captured owner before publishing a Worker task. A reservation
// pins its source and cancellation preserves its generation. Target register
// storage outlives this scoped plan; only commit makes unique targets usable.
class HostObjectTransfers
{
public:
    enum class Purpose : std::uint8_t
    {
        WorkerCapture,
        BlockingCapture,
        CompletedResult
    };

    explicit HostObjectTransfers(HostObjectDomain& domain) noexcept
        : HostObjectTransfers(domain, domain)
    {
    }

    HostObjectTransfers(HostObjectDomain& source,
                        HostObjectDomain& target,
                        Purpose purpose = Purpose::WorkerCapture) noexcept
        : source_(source)
        , target_(target)
        , pending_(&source.memory)
        , purpose_(purpose)
    {
    }

    HostObjectTransfers(const HostObjectTransfers&) = delete;
    HostObjectTransfers& operator=(const HostObjectTransfers&) = delete;
    [[nodiscard]] std::expected<void, DiagnosticCode> reserve(std::size_t uniqueOwners) noexcept;
    [[nodiscard]] std::expected<void, DiagnosticCode> prepare(HostObjectValue& captured) noexcept;
    [[nodiscard]] std::expected<void, DiagnosticCode> commit() noexcept;

    [[nodiscard]] MemoryDomain& sourceMemory() const noexcept
    {
        return source_.memory;
    }

private:
    struct Pending
    {
        HostObjectValue source;
        HostObjectValue::Storage* target = nullptr;
        // Cancel before dropping the pin, including when vector growth fails.
        runtime::HostObjectTransfer transfer;
    };

    HostObjectDomain& source_;
    HostObjectDomain& target_;
    // Common single-owner captures need no separate plan allocation. Overflow
    // remains charged and bounded by the verified parameter count, not the stack.
    Pending first_;
    std::pmr::vector<Pending> pending_;
    Purpose purpose_;
    bool committed_ = false;

    [[nodiscard]] std::expected<void, DiagnosticCode> prepareStorage(HostObjectValue& captured) noexcept;
};

class HostObjectBorrow
{
public:
    HostObjectBorrow(const HostObjectBorrow&) = delete;
    HostObjectBorrow& operator=(const HostObjectBorrow&) = delete;
    HostObjectBorrow(HostObjectBorrow&& other) noexcept;
    HostObjectBorrow& operator=(HostObjectBorrow&& other) noexcept;
    ~HostObjectBorrow() = default;

    [[nodiscard]] void* data() const noexcept
    {
        return lease_.data();
    }

private:
    friend class HostObjectValue;
    HostObjectBorrow(HostObjectValue&& value, runtime::HostObjectLease&& lease) noexcept;
    // Destruction closes the lease BEFORE dropping its storage pin.
    HostObjectValue value_;
    runtime::HostObjectLease lease_;
};

}
