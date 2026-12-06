#pragma once

#include "Concurrency/Job.h"

#include "Bytecode/Bytecode.h"
#include "Bytecode/BytecodeVerifier.h"
#include "Interop/NativeCall.h"
#include "Runtime/ResourceObject.h"
#include "Runtime/OperationFailure.h"
#include "Runtime/ThreadIdentity.h"
#include "Runtime/UnicodeComponents.h"
#include "VM/QuickeningPolicy.h"
#include "Runtime/HostObjects.h"

#include <cstddef>
#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace litrity
{
class VerifiedBytecodeArtifact;

enum class RuntimeTrapKind : std::uint8_t
{
    IntegerOverflow,
    IntegerUnderflow,
    FloatingOverflow,
    DivisionByZero,
    InvalidShiftCount,
    AssertionFailed,
    InvalidConversion,
    InvalidUnicodeScalar,
    InvalidEnumValue,
    InvalidFlagsValue,
    ArrayBounds,
    EmptyArrayPop,
    InvalidArrayIndex,
    ArrayLengthMismatch,
    StringBounds,
    MapMissingKey,
    MissingMapRemoveKey,
    InvalidReferenceAccess,
    CallStackOverflow,
    InvalidBytecode,
    FormatError,
    InvalidArgument,
};

[[nodiscard]] std::string_view runtimeTrapCategoryName(RuntimeTrapKind kind) noexcept;

struct RuntimeStackFrame
{
    IrFunctionId function = kInvalidIrFunctionId;
    SourceRange range;
};

struct RuntimeTrap
{
    RuntimeTrapKind kind = RuntimeTrapKind::InvalidBytecode;
    SourceRange range;
    std::string message;
    IrFunctionId function = kInvalidIrFunctionId;
    // The explicit VM resource outlives errors retained by private C++ callers.
    runtime::ResourceVector<RuntimeStackFrame> callStack;
    bool detailsIncomplete = false;
};

// Private typed VM invocation values. These are not a supported external API
// and do not expose the VM register representation.
using VmCallValue = std::variant<std::monostate,
                                 bool,
                                 std::int8_t,
                                 std::int16_t,
                                 std::int32_t,
                                 std::int64_t,
                                 std::uint8_t,
                                 std::uint16_t,
                                 std::uint32_t,
                                 std::uint64_t,
                                 float,
                                 double,
                                 char32_t,
                                 std::string>;

enum class VmInvocationErrorKind : std::uint8_t
{
    InvalidArgument,
    TypeMismatch,
    HostCallFailure,
    InvalidProgram,
    UnsupportedType,
    ResourceLimitExceeded,
    OutOfMemory,
    InternalFailure,
};

[[nodiscard]] inline VmInvocationErrorKind vmOperationFailureKind(runtime::OperationFailureKind kind) noexcept
{
    switch (kind)
    {
    case runtime::OperationFailureKind::OutOfMemory:
        return VmInvocationErrorKind::OutOfMemory;
    case runtime::OperationFailureKind::ResourceLimit:
        return VmInvocationErrorKind::ResourceLimitExceeded;
    default:
        return VmInvocationErrorKind::InternalFailure;
    }
}

struct VmInvocationError
{
    VmInvocationErrorKind kind = VmInvocationErrorKind::InvalidArgument;
    SourceRange range;
    std::string message;
    std::int32_t hostStatus = 0;
    runtime::ResourceVector<RuntimeStackFrame> callStack;
    bool detailsIncomplete = false;
};

using VmExecutionError = std::variant<VmInvocationError, RuntimeTrap>;

// Private exact host-call transport. Nominal/aggregate payloads are opaque,
// immutable to the host except through verified ref/receiver calls. Their type
// snapshot survives module unload; no VM pointer/layout is exposed to the ABI.
class VmHostValue
{
public:
    VmHostValue() noexcept;
    ~VmHostValue();
    VmHostValue(VmHostValue&&) noexcept;
    VmHostValue& operator=(VmHostValue&&) noexcept;
    VmHostValue(const VmHostValue&) = delete;
    VmHostValue& operator=(const VmHostValue&) = delete;
    [[nodiscard]] static std::expected<VmHostValue, VmExecutionError>
    fromScalar(const VmCallValue& value,
               std::pmr::memory_resource* resource = std::pmr::get_default_resource()) noexcept;
    [[nodiscard]] static std::expected<VmHostValue, VmExecutionError>
    fromTypedScalar(const VmCallValue& value,
                    std::shared_ptr<const runtime::TypeSchema> types,
                    IrTypeMetadata type,
                    std::pmr::memory_resource* resource) noexcept;
    [[nodiscard]] static std::expected<VmHostValue, VmExecutionError>
    fromString(std::string_view value, std::pmr::memory_resource* resource = std::pmr::get_default_resource()) noexcept;
    // Compiler-owned factory for one exact aggregate. Children are distinct
    // owning slots in declaration/index order (maps alternate key and value).
    // Failure preserves every input; success consumes them after preparation.
    [[nodiscard]] static std::expected<VmHostValue, VmExecutionError>
    fromAggregate(std::shared_ptr<const runtime::TypeSchema> types,
                  IrTypeMetadata type,
                  std::span<VmHostValue* const> children,
                  std::pmr::memory_resource* resource) noexcept;
    // Trusted adapter supplies the already matched registration/type identity.
    // Allocation and validation failures leave the incoming owner unchanged.
    [[nodiscard]] static std::expected<VmHostValue, VmExecutionError>
    fromHostObject(runtime::HostObjectValue&& value,
                   std::uint32_t registeredType,
                   std::shared_ptr<const runtime::TypeSchema> types,
                   IrStructId type,
                   std::pmr::memory_resource* resource) noexcept;
    [[nodiscard]] std::expected<runtime::HostObjectLease, runtime::HostObjectError>
    borrowHostObject(const runtime::HostObjectTable& table,
                     std::uint32_t registeredType,
                     std::uint32_t permissions,
                     const runtime::HostObjectExecution* execution = nullptr,
                     runtime::HostObjectAccess access = {}) const noexcept;
    // Private flat-array adapter access; no generic value/embedding surface.
    // Elements remain borrowed and are checked only when actually accessed.
    [[nodiscard]] std::expected<std::uint64_t, runtime::HostObjectError> hostObjectArraySize() const noexcept;
    [[nodiscard]] std::expected<runtime::HostObjectLease, runtime::HostObjectError>
    borrowHostObjectElement(std::uint64_t index,
                            const runtime::HostObjectTable& table,
                            std::uint32_t registeredType,
                            const runtime::HostObjectExecution* execution = nullptr,
                            runtime::HostObjectAccess access = {}) const noexcept;
    // Compiler-owned nested input path. Array/map indices and struct fields
    // preserve their verified declaration order; only the final leaf is leased.
    [[nodiscard]] std::expected<runtime::HostObjectLease, runtime::HostObjectError>
    borrowHostObjectPath(std::span<const std::uint64_t> path,
                         IrStructId nominal,
                         const runtime::HostObjectTable& table,
                         std::uint32_t registeredType,
                         const runtime::HostObjectExecution* execution = nullptr,
                         runtime::HostObjectAccess access = {}) const noexcept;
    [[nodiscard]] static std::expected<VmHostValue, VmExecutionError>
    adoptHostObject(runtime::HostObjectTable& table,
                    const runtime::HostObjectExecution* execution,
                    runtime::HostObjectDescriptor descriptor,
                    std::shared_ptr<const runtime::TypeSchema> types,
                    IrStructId type,
                    std::pmr::memory_resource* resource) noexcept;
    [[nodiscard]] std::expected<VmCallValue, VmExecutionError> scalar() const noexcept;
    [[nodiscard]] std::expected<VmHostValue, VmExecutionError> clone() const noexcept;
    [[nodiscard]] bool isCopyable() const noexcept;
    [[nodiscard]] bool isTransferable() const noexcept;
    [[nodiscard]] bool isManaged() const noexcept;
    [[nodiscard]] ValueType type() const noexcept;
    [[nodiscard]] std::string_view stringBytes() const noexcept;
    // No allocation/failure on verified scalar transport. The caller holds a
    // canonical floating scope when narrowing the VM's widened F32 storage.
    [[nodiscard]] std::uint64_t scalarBits() const noexcept;
    [[nodiscard]] IrTypeMetadata metadata() const noexcept;

private:
    struct Storage;
    runtime::ResourceObject<Storage> storage_;
    friend class VmExecutionSession;
};

// Private synchronous callback frame. Borrowed only for one call; writes are
// type checked and committed individually, never a fallible final copy-back.
class VmHostCallFrame
{
public:
    VmHostCallFrame(const VmHostCallFrame&) = delete;
    VmHostCallFrame& operator=(const VmHostCallFrame&) = delete;

    [[nodiscard]] std::size_t argumentCount() const noexcept
    {
        return arguments_.size();
    }

    [[nodiscard]] const VmHostValue* argument(std::size_t index) const noexcept
    {
        return index < arguments_.size() ? &arguments_[index] : nullptr;
    }

    [[nodiscard]] const IrHostBinding& binding() const noexcept
    {
        return *binding_;
    }

    [[nodiscard]] const runtime::HostObjectExecution* hostObjectExecution() const noexcept
    {
        return hostObjects_;
    }

    // Trusted adapter preparation only. Public callbacks cannot access this
    // frame, and helper failures handled by a callback never set this cause.
    [[nodiscard]] std::int32_t resourceLimitFailure() noexcept
    {
        adapterFailureKind_ = VmInvocationErrorKind::ResourceLimitExceeded;
        return 8;
    }

    [[nodiscard]] std::int32_t outOfMemoryFailure() noexcept
    {
        adapterFailureKind_ = VmInvocationErrorKind::OutOfMemory;
        return 8;
    }

    [[nodiscard]] VmInvocationErrorKind adapterFailureKind() const noexcept
    {
        return adapterFailureKind_;
    }

    [[nodiscard]] bool resourceLimited() const noexcept
    {
        return adapterFailureKind_ == VmInvocationErrorKind::ResourceLimitExceeded;
    }

    [[nodiscard]] std::expected<void, VmExecutionError> writeArgument(std::size_t index,
                                                                      const VmHostValue& value) noexcept;
    [[nodiscard]] std::expected<void, VmExecutionError> writeResult(const VmHostValue& value) noexcept;
    [[nodiscard]] std::expected<void, VmExecutionError> writeOwnedArgument(std::size_t index,
                                                                           VmHostValue&& value) noexcept;
    [[nodiscard]] std::expected<void, VmExecutionError> writeOwnedResult(VmHostValue&& value) noexcept;

public:
    using Writer = std::expected<void, VmExecutionError> (*)(void*, std::size_t, bool, const VmHostValue&) noexcept;

    VmHostCallFrame(std::span<const VmHostValue> arguments,
                    const IrHostBinding& binding,
                    void* state,
                    Writer writer,
                    const runtime::HostObjectExecution* hostObjects = nullptr) noexcept
        : arguments_(arguments)
        , binding_(&binding)
        , state_(state)
        , writer_(writer)
        , hostObjects_(hostObjects)
    {
    }

private:
    std::span<const VmHostValue> arguments_;
    const IrHostBinding* binding_;
    void* state_;
    Writer writer_;
    const runtime::HostObjectExecution* hostObjects_;
    VmInvocationErrorKind adapterFailureKind_ = VmInvocationErrorKind::HostCallFailure;
    friend class VmExecutionSession;
    friend class VmHostConnection;
};

// Private proof of an exact connection/import match. The import remains
// immutable and pinned by its session; this object owns no source metadata.
class VmHostCallCache
{
public:
    VmHostCallCache() noexcept = default;

private:
    VmHostCallCache(const IrHostBinding* binding, std::uint64_t identity) noexcept
        : binding_(binding)
        , identity_(identity)
    {
    }

    const IrHostBinding* binding_ = nullptr;
    std::uint64_t identity_ = 0;
    friend class VmHostConnection;
};

// Owns an explicitly registered, pinned connection. No artifact-driven DLL
// discovery. State ownership transfers only after all copies have succeeded.
class VmHostConnection
{
public:
    // Registered callbacks return 0 on success, 1..8 for operational failures
    // and 9 for a fatal failure that poisons the connection.
    using Entry = std::int32_t (*)(void*, VmHostCallFrame&) noexcept;
    using Release = void (*)(void*) noexcept;
    VmHostConnection() noexcept;
    ~VmHostConnection();
    VmHostConnection(VmHostConnection&&) noexcept;
    VmHostConnection& operator=(VmHostConnection&&) noexcept;
    VmHostConnection(const VmHostConnection&) = delete;
    VmHostConnection& operator=(const VmHostConnection&) = delete;
    [[nodiscard]] static std::expected<VmHostConnection, VmExecutionError>
    connect(const IrHostBinding& binding,
            Entry entry,
            void* state,
            Release release,
            std::pmr::memory_resource* resource = std::pmr::get_default_resource(),
            std::uint64_t mainThread = runtime::currentThreadIdentity(),
            bool concurrentSafe = false) noexcept;
    [[nodiscard]] const IrHostBinding* binding() const noexcept;
    // Private connections carry an immutable creation-thread identity.
    // Check before preparing host arguments; rejection neither calls foreign
    // code nor poisons a connection. Actual dispatch checks again as well.
    [[nodiscard]] std::int32_t
    executionStatus(interop::HostExecutor available = interop::HostExecutor::Caller) const noexcept;
    // Cold exact comparison; new connections never reuse an identity, even
    // when allocator reuse gives their storage the same address.
    [[nodiscard]] std::expected<VmHostCallCache, VmExecutionError> resolve(const IrHostBinding& binding) const noexcept;
    [[nodiscard]] std::int32_t invoke(VmHostCallFrame& frame,
                                      const runtime::ScopedFloatingEnvironment& execution,
                                      interop::HostExecutor available = interop::HostExecutor::Caller) noexcept;
    [[nodiscard]] std::int32_t invokeResolved(VmHostCallFrame& frame,
                                              const runtime::ScopedFloatingEnvironment& execution,
                                              const VmHostCallCache& cache,
                                              interop::HostExecutor available = interop::HostExecutor::Caller) noexcept;

private:
    [[nodiscard]] std::int32_t invokeMatched(VmHostCallFrame& frame,
                                             const runtime::ScopedFloatingEnvironment& execution,
                                             bool matches,
                                             interop::HostExecutor available) noexcept;
    struct Storage;
    runtime::ResourceObject<Storage> storage_;
};

struct VmExecutionOptions
{
    // An explicit host ceiling may tighten, but never relax, a project limit.
    std::optional<std::size_t> maximumCallDepth;
    std::uint32_t maximumConcurrentJobs = concurrency::kDefaultConcurrentJobs;
    std::uint64_t maximumExecutionWork = 0;
    // Private defensive-verification budget for admitted bytecode.
    BytecodeVerifierLimits verifierLimits;
    // Explicit authorized connections in verified import-table order. Borrowed
    // instances must outlive the session; no DLL is inferred/loaded from .litb.
    std::span<interop::NativeCall> nativeCalls;
    std::span<VmHostConnection> hostCalls;
    // The table and callback state outlive this session and every returned
    // opaque value. Invocation admission does not transfer table ownership.
    runtime::HostObjectTable* hostObjects = nullptr;
    // Private runtime-owned allocation path. Must outlive the session. Frame,
    // register and global-table storage use it; managed payload conversion is
    // still being migrated and is not a complete public allocator guarantee.
    std::pmr::memory_resource* memoryResource = std::pmr::get_default_resource();
    const std::atomic<bool>* allocationPoison = nullptr;
    detail::QuickeningOptions quickening;
    // Private execution controls: zero chooses automatic workers, UINT32_MAX
    // uses cooperative execution. Other counts request that many workers.
    std::uint32_t workerCount = 0;
    // Standard new_delete_resource is known safe. Any other PMR resource must
    // explicitly promise cross-thread allocate/deallocate, including callbacks.
    // Without that capability the same operations execute cooperatively.
    bool parallelMemoryResource = false;
};

struct VmGeneratorConsumer
{
    void* state = nullptr;
    std::expected<bool, VmExecutionError> (*consume)(void*,
                                                     VmHostValue&&,
                                                     const runtime::HostObjectExecution*) noexcept = nullptr;
    std::expected<bool, VmExecutionError> (*consumeScalar)(void*,
                                                           ValueType,
                                                           std::uint64_t,
                                                           const runtime::HostObjectExecution*) noexcept = nullptr;
};

class VmExecutionSession
{
public:
    // The verified program is borrowed and must outlive the session. The
    // caller must not mutate it while the session exists.
    [[nodiscard]] static std::expected<VmExecutionSession, VmExecutionError>
    create(const BytecodeProgram& program, VmExecutionOptions options = {}) noexcept;

    // Retains the immutable decoded artifact. Reuse requires matching verifier
    // limits/resource; every other input still receives independent verification.
    [[nodiscard]] static std::expected<VmExecutionSession, VmExecutionError>
    create(const VerifiedBytecodeArtifact& artifact, VmExecutionOptions options = {}) noexcept;

    VmExecutionSession(VmExecutionSession&&) noexcept;
    VmExecutionSession& operator=(VmExecutionSession&&) noexcept;
    ~VmExecutionSession();

    VmExecutionSession(const VmExecutionSession&) = delete;
    VmExecutionSession& operator=(const VmExecutionSession&) = delete;

    // Invokes any local function ID. Only exact primitive/string carriers are
    // accepted in this internal prerequisite; aggregate and reference shapes
    // are rejected until their managed carrier contract is implemented.
    [[nodiscard]] std::expected<VmCallValue, VmExecutionError>
    invoke(IrFunctionId function, std::span<const VmCallValue> arguments = {}) noexcept;

    // Index into the verified public-function table, not an unrestricted local
    // function ID. Exact nominal/aggregate types; ref slots preserve completed
    // writes even on traps. No source-visible or retained reference is created.
    [[nodiscard]] std::expected<VmHostValue, VmExecutionError>
    invokeHost(std::size_t publicFunction,
               std::span<VmHostValue> arguments = {},
               FunctionKind expectedKind = FunctionKind::Ordinary,
               const runtime::ScopedFloatingEnvironment* hostEnvironment = nullptr,
               VmGeneratorConsumer generator = {}) noexcept;

    // Repeated entry calls share globals and never rerun the initializer.
    [[nodiscard]] std::expected<std::int32_t, VmExecutionError>
    runEntry(std::span<const std::string_view> arguments = {}) noexcept;

    [[nodiscard]] detail::QuickeningStatistics quickeningStatistics() const noexcept;

private:
    struct Impl;
    explicit VmExecutionSession(runtime::ResourceObject<Impl> impl) noexcept;

    [[nodiscard]] static std::expected<VmExecutionSession, VmExecutionError> createImpl(
        const BytecodeProgram& program, VmExecutionOptions options, const VerifiedBytecodeArtifact* verified) noexcept;

    runtime::ResourceObject<Impl> impl_;
};

class VirtualMachine
{
public:
    [[nodiscard]] std::expected<std::int32_t, RuntimeTrap>
    run(const BytecodeProgram& program, std::span<const std::string_view> arguments = {}) const noexcept;
};

} // namespace litrity
