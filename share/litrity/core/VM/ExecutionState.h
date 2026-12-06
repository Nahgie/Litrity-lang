#pragma once

#include "VM/FrameRegisters.h"
#include "Runtime/ResourceObject.h"
#include "Interop/NativeTextStorage.h"
#include "Interop/NativeReferenceStorage.h"
#include "Interop/NativeBufferStorage.h"

#include <memory_resource>
#include <optional>
#include <span>
#include <vector>

namespace litrity::detail
{
struct QuickenedInstruction;
struct VmExecutionState;
struct VmTaskState;

struct VmCallFrame
{
    IrFunctionId function = kInvalidIrFunctionId;
    BytecodeOffset instructionPointer = 0;
    IrRegister returnDestination = kInvalidIrRegister;
    SourceRange callSite;
    FrameRegisters registers;
    std::span<const QuickenedInstruction> quickened;
    // Function-local affine slots. Empty storage allocates nothing for an
    // ordinary frame; the invocation tree owns the pointed-to states.
    runtime::ResourceVector<VmExecutionState*> operations;
};

// A stable owner of a relocatable call stack. References name this domain plus
// frame/register/path indices, never an element pointer into a vector or slab.
// Structured task ownership must retain a borrowed domain until the child joins.
struct VmFrameDomain
{
    explicit VmFrameDomain(std::pmr::memory_resource* resource) noexcept
        : frames(resource)
    {
    }

    VmFrameDomain(const VmFrameDomain&) = delete;
    VmFrameDomain& operator=(const VmFrameDomain&) = delete;

    [[nodiscard]] VmValue* findRoot(std::size_t frame, std::uint32_t storage) noexcept
    {
        if (frame == static_cast<std::size_t>(-2))
        {
            return storage < hostReferents.size() ? hostReferents[storage] : nullptr;
        }
        if (frame >= frames.size() || !frames[frame].registers.contains(storage))
        {
            return nullptr;
        }
        return &frames[frame].registers.get(storage);
    }

    std::pmr::vector<VmCallFrame> frames;
    std::span<VmValue*> hostReferents;
    std::uint64_t nextContainerCursorIdentity = 1;
};

// Execution storage can live in a stable generated task frame. Constructing it
// does not allocate; synchronous calls still own it directly on their stack.
enum class VmStep : std::uint8_t
{
    Running,
    Completed,
    Yield,
    Wait,
    Element,
    Pull
};

struct VmExecutionState
{
    VmExecutionState(const BytecodeProgram& program,
                     std::pmr::memory_resource* resource,
                     std::pmr::memory_resource* frameResource = nullptr,
                     FrameRegisterPool* sharedRegisters = nullptr) noexcept;
    ~VmExecutionState();
    VmExecutionState(const VmExecutionState&) = delete;
    VmExecutionState& operator=(const VmExecutionState&) = delete;
    std::pmr::vector<std::uint64_t> nativeArguments;
    runtime::ResourceObject<interop::NativeTextStorage> nativeText;
    runtime::ResourceObject<interop::NativeReferenceStorage> nativeReferences;
    runtime::ResourceObject<interop::NativeBufferStorage> nativeBuffers;
    std::optional<FrameRegisterPool> localRegisters;
    FrameRegisterPool& registerPool;
    VmFrameDomain domain;
    IrFunctionId initialFunction = kInvalidIrFunctionId;
    runtime::ResourceVector<VmValue> initialArguments;
    // Only the active pull chain contributes to call depth and diagnostics.
    // Suspended siblings do not consume native C++ stack frames.
    VmExecutionState* pullParent = nullptr;
    VmExecutionState* requestedOperation = nullptr;
    std::size_t parentDepth = 0;
    std::uint64_t parentStackBytes = 0;
    std::uint64_t stackBytes = 0;
    bool initialized = false;
    VmStep step = VmStep::Running;
    runtime::ResourceObject<VmTaskState> task;

    [[nodiscard]] VmExecutionState* createChild(IrFunctionId function);
    static void destroyChild(VmExecutionState* child) noexcept;
    void clearChildren() noexcept;

    [[nodiscard]] bool ownsArguments() const noexcept
    {
        return owner_ != nullptr;
    }

private:
    void unlink() noexcept;
    const BytecodeProgram& program_;
    std::pmr::memory_resource* resource_;
    VmExecutionState* owner_ = nullptr;
    VmExecutionState* firstChild_ = nullptr;
    VmExecutionState* nextSibling_ = nullptr;
    VmExecutionState* previousSibling_ = nullptr;
};
}
