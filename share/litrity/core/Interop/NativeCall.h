#pragma once

#include "Interop/NativeBindings.h"
#include "Runtime/FloatingEnvironment.h"

#include <atomic>

namespace litrity::interop
{

enum class NativeScalarKind : std::uint8_t;

enum class NativeCallErrorKind : std::uint8_t
{
    InvalidArgument,
    PlatformUnavailable,
    MissingSymbol,
    SignatureMismatch,
    FloatingEnvironmentFailure,
    ForeignException,
    Poisoned,
    OutOfMemory,
    ResourceLimit,
    InternalFailure,
    HostFailure,
};

struct NativeCallError
{
    NativeCallErrorKind kind = NativeCallErrorKind::InternalFailure;
    std::string detail;
    // Only HostFailure carries an explicit operational C ABI status (1..8).
    std::int32_t hostStatus = 0;
};

// Private statically registered C++ host adapter. A fresh frame owns each cause.
struct NativeHostFrame
{
    std::span<const std::uint64_t> arguments;
    std::uint64_t* result = nullptr;
    NativeCallErrorKind failureKind = NativeCallErrorKind::HostFailure;
};

class NativeCall
{
public:
    using HostEntry = std::int32_t (*)(void*, NativeHostFrame&) noexcept;
    using HostRelease = void (*)(void*) noexcept;
    NativeCall() noexcept = default;
    ~NativeCall();
    NativeCall(NativeCall&& other) noexcept;
    NativeCall& operator=(NativeCall&& other) noexcept;
    NativeCall(const NativeCall&) = delete;
    NativeCall& operator=(const NativeCall&) = delete;

    // Entry and release obey their noexcept signatures. Adapters report failures
    // through the entry status and frame. State ownership moves on successful
    // connection, and release is called exactly once after the last call.
    [[nodiscard]] static std::expected<NativeCall, NativeCallError>
    connect(const NativeBinding& binding, HostEntry entry, void* state, HostRelease release) noexcept;

    // Caller connections reject overlapping calls; Concurrent connections rely
    // on the user's qualification of the callable and all reachable native state.
    // Calls stay synchronous on their invoking thread without a lock or dispatch.
    // The host keeps its code and state alive through the connection lifetime.
    // A foreign exception reported by the adapter poisons this connection.
    // A failed call preserves the normal result, the caller's floating state is
    // restored, and completed reference writes are preserved.
    // Text slots are process-local Native pointer carriers in foreign parameter order.
    // Derived lengths count UTF-8 bytes or UTF-16 units, excluding the terminator.
    // CString tags exclude embedded NUL; Text tags permit it. The caller owns
    // immutable storage of the exact declared character type through invoke.
    // These private carriers are never bytecode pointer values.
    // Reference slots point to exact-typed invocation-owned scalar storage;
    // the caller validates aliases and commits prepared writes even on failure.
    [[nodiscard]] std::expected<void, NativeCallError> invoke(std::span<const std::uint64_t> arguments,
                                                              std::uint64_t* result,
                                                              const runtime::ScopedFloatingEnvironment& execution,
                                                              const NativeTextResultSink* text = nullptr) noexcept;

    [[nodiscard]] const NativeBinding& binding() const noexcept
    {
        return binding_;
    }

    [[nodiscard]] NativeScalarKind referenceKind(std::size_t sourceArgument) const noexcept;

private:
    void prepareReferenceKinds();
    void release() noexcept;
    void* function_ = nullptr;
    HostEntry hostEntry_ = nullptr;
    HostRelease hostRelease_ = nullptr;
    NativeValueType result_ = NativeValueType::Void;
    runtime::ResourceVector<NativeScalarKind> referenceKinds_;
    std::atomic<bool> poisoned_{false};
    std::atomic<bool> active_{false};
    NativeBinding binding_;
};

} // namespace litrity::interop
