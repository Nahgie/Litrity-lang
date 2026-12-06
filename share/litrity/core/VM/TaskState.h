#pragma once

#include "Concurrency/Job.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"
#include "VM/LocalState.h"

namespace litrity::detail
{
struct VmExecutionState;

// Allocated only for a scheduled operation. The invocation owns its runtime;
// the structured frame tree keeps this result alive until scheduler join.
struct VmTaskState
{
    explicit VmTaskState(std::pmr::memory_resource* resource)
        : result{.managed = VmManagedPayload(resource)}
        , trapStack(runtime::ResourceAllocator<RuntimeStackFrame>(resource))
        , ancestors(runtime::ResourceAllocator<RuntimeStackFrame>(resource))
        , waiting(runtime::ResourceAllocator<concurrency::JobHandle>(resource))
    {
    }

    void* invocation = nullptr;
    VmLocalState* local = nullptr;
    runtime::ResourceObject<VmLocalState> ownedLocal;
    VmExecutionState* execution = nullptr;
    IrFunctionId function = kInvalidIrFunctionId;
    std::span<const VmValue> arguments;
    concurrency::JobHandle handle;
    bool registered = false;
    VmValue result;
    runtime::ResourceVector<RuntimeStackFrame> trapStack;
    // Immutable trace segment, pinned by structured parent lifetime. A child
    // copies only the creator's current call frames, not the entire ancestry.
    runtime::ResourceVector<RuntimeStackFrame> ancestors;
    const VmTaskState* ancestorOwner = nullptr;
    runtime::ResourceVector<concurrency::JobHandle> waiting;
    std::uint32_t joinedArguments = 0;
};
}
