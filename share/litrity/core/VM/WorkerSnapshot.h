#pragma once

#include "VM/Value.h"
#include "VM/VirtualMachine.h"

namespace litrity::detail
{
class WorkerHostTransfers
{
public:
    // Destroy this plan after any preparation failure. Commit once, after all
    // snapshots and task storage are ready, before publishing any target value.
    WorkerHostTransfers(std::pmr::memory_resource* resource,
                        const runtime::HostObjectExecution* execution,
                        runtime::HostObjectAccess destination) noexcept
        : resource_(resource)
        , execution_(execution)
        , destination_(destination)
        , pending_(runtime::ResourceAllocator<Pending>(resource))
    {
    }

    [[nodiscard]] std::expected<VmManagedPayload::HostObject, VmExecutionError>
    prepare(const VmManagedPayload::HostObject& source) noexcept;
    [[nodiscard]] std::expected<void, VmExecutionError> commit() noexcept;

private:
    struct Pending
    {
        VmManagedPayload::HostObject source;
        VmManagedPayload::HostObject target;
        // Cancel the reservation before releasing its source lifetime pin.
        runtime::HostObjectTransfer transfer;
    };

    std::pmr::memory_resource* resource_;
    const runtime::HostObjectExecution* execution_;
    runtime::HostObjectAccess destination_;
    runtime::ResourceVector<Pending> pending_;
    bool committed_ = false;
};

// Prepare before publishing a parallel child. Mutable container storage becomes
// independent, including nested fields and map keys/values. Only immutable
// strings already allocated by the explicitly thread-safe target may be shared.
// The source remains pinned and unchanged on every failed preparation path.
// Opaque targets remain inaccessible until their supplied transfer plan commits.
[[nodiscard]] std::expected<VmValue, VmExecutionError> snapshotForWorker(
    const VmValue& source, std::pmr::memory_resource* target, WorkerHostTransfers* hostTransfers = nullptr) noexcept;
}
