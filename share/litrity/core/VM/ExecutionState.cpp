#include "VM/ExecutionState.h"
#include "Runtime/ResourceObject.h"
#include "VM/TaskState.h"

namespace litrity::detail
{
VmExecutionState::VmExecutionState(const BytecodeProgram& program,
                                   std::pmr::memory_resource* resource,
                                   std::pmr::memory_resource* frameResource,
                                   FrameRegisterPool* sharedRegisters) noexcept
    : nativeArguments(resource)
    , nativeText(nullptr, runtime::ResourceDelete<interop::NativeTextStorage>{resource})
    , nativeReferences(nullptr, runtime::ResourceDelete<interop::NativeReferenceStorage>{resource})
    , nativeBuffers(nullptr, runtime::ResourceDelete<interop::NativeBufferStorage>{resource})
    , registerPool(sharedRegisters ? *sharedRegisters : localRegisters.emplace(program, resource))
    , domain(frameResource ? frameResource : resource)
    , initialArguments(runtime::ResourceAllocator<VmValue>(resource))
    , program_(program)
    , resource_(resource)
{
}

VmExecutionState* VmExecutionState::createChild(IrFunctionId function)
{
    auto child = runtime::makeResourceObject<VmExecutionState>(resource_, program_, resource_);
    child->initialFunction = function;
    child->owner_ = this;
    child->nextSibling_ = firstChild_;

    if (firstChild_)
    {
        firstChild_->previousSibling_ = child.get();
    }

    firstChild_ = child.release();
    return firstChild_;
}

void VmExecutionState::unlink() noexcept
{
    if (previousSibling_)
    {
        previousSibling_->nextSibling_ = nextSibling_;
    }
    else if (owner_)
    {
        owner_->firstChild_ = nextSibling_;
    }

    if (nextSibling_)
    {
        nextSibling_->previousSibling_ = previousSibling_;
    }

    owner_ = nullptr;
    previousSibling_ = nextSibling_ = nullptr;
}

void VmExecutionState::destroyChild(VmExecutionState* child) noexcept
{
    if (!child)
    {
        return;
    }

    child->unlink();
    runtime::ResourceDelete<VmExecutionState>{child->resource_}(child);
}

VmExecutionState::~VmExecutionState()
{
    clearChildren();
}

void VmExecutionState::clearChildren() noexcept
{
    // Intrusive postorder destruction is allocation-free and bounded in C++
    // stack space, including a trap with thousands of suspended generators.
    // Each leaf destructor sees an empty child list.
    auto* current = firstChild_;
    while (current)
    {
        if (current->firstChild_)
        {
            current = current->firstChild_;
            continue;
        }

        auto* parent = current->owner_;
        destroyChild(current);
        current = parent == this ? firstChild_ : parent;
    }
}
}
