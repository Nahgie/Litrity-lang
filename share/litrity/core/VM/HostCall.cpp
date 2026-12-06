#include "VM/VirtualMachine.h"
#include "Runtime/CallbackScope.h"

#include <stdexcept>
#include <limits>
#include <utility>

namespace litrity
{
namespace
{
VmExecutionError hostError(VmInvocationErrorKind kind) noexcept
{
    return VmInvocationError{.kind = kind};
}

std::uint64_t nextConnectionIdentity() noexcept
{
    // Registration only. Saturation rejects new connections instead of
    // permitting ABA after wraparound. Warm calls perform no atomic operation.
    static std::atomic<std::uint64_t> sequence{1};
    auto value = sequence.load(std::memory_order_relaxed);
    while (value != (std::numeric_limits<std::uint64_t>::max)())
    {
        if (sequence.compare_exchange_weak(value, value + 1, std::memory_order_relaxed))
        {
            return value;
        }
    }
    return 0;
}
}

std::expected<void, VmExecutionError> VmHostCallFrame::writeArgument(std::size_t index,
                                                                     const VmHostValue& value) noexcept
{
    if (index >= arguments_.size() || !value.isCopyable())
    {
        return std::unexpected(hostError(VmInvocationErrorKind::InvalidArgument));
    }
    return writer_(state_, index, false, value);
}

std::expected<void, VmExecutionError> VmHostCallFrame::writeResult(const VmHostValue& value) noexcept
{
    if (!value.isCopyable())
    {
        return std::unexpected(hostError(VmInvocationErrorKind::InvalidArgument));
    }
    return writer_(state_, 0, true, value);
}

std::expected<void, VmExecutionError> VmHostCallFrame::writeOwnedArgument(std::size_t index,
                                                                          VmHostValue&& value) noexcept
{
    if (index >= arguments_.size() || !value.isTransferable())
    {
        return std::unexpected(hostError(VmInvocationErrorKind::InvalidArgument));
    }
    auto result = writer_(state_, index, false, value);
    if (result)
    {
        value = VmHostValue{};
    }
    return result;
}

std::expected<void, VmExecutionError> VmHostCallFrame::writeOwnedResult(VmHostValue&& value) noexcept
{
    if (!value.isTransferable())
    {
        return std::unexpected(hostError(VmInvocationErrorKind::InvalidArgument));
    }
    auto result = writer_(state_, 0, true, value);
    if (result)
    {
        value = VmHostValue{};
    }
    return result;
}

struct VmHostConnection::Storage
{
    explicit Storage(std::pmr::memory_resource* resource)
        : binding(resource)
    {
    }

    ~Storage()
    {
        if (release)
        {
            release(state);
        }
    }

    IrHostBinding binding;
    Entry entry = nullptr;
    Release release = nullptr;
    void* state = nullptr;
    std::uint64_t identity = 0;
    std::uint64_t mainThread = 0;
    bool concurrentSafe = false;
    std::atomic_flag active;
    std::atomic<bool> poisoned = false;
};

VmHostConnection::VmHostConnection() noexcept = default;
VmHostConnection::~VmHostConnection() = default;
VmHostConnection::VmHostConnection(VmHostConnection&&) noexcept = default;
VmHostConnection& VmHostConnection::operator=(VmHostConnection&&) noexcept = default;

std::expected<VmHostConnection, VmExecutionError> VmHostConnection::connect(const IrHostBinding& binding,
                                                                            Entry entry,
                                                                            void* state,
                                                                            Release release,
                                                                            std::pmr::memory_resource* resource,
                                                                            std::uint64_t mainThread,
                                                                            bool concurrentSafe) noexcept
{
    if (!entry || !resource || !interop::supportsHostEffects(binding.executor, binding.effects))
    {
        return std::unexpected(hostError(VmInvocationErrorKind::InvalidArgument));
    }
    if (binding.executor == interop::HostExecutor::Main && !mainThread)
    {
        return std::unexpected(hostError(VmInvocationErrorKind::ResourceLimitExceeded));
    }
    if (interop::requiresConcurrentHost(binding.executor) && !concurrentSafe)
    {
        return std::unexpected(hostError(VmInvocationErrorKind::InvalidArgument));
    }
    try
    {
        VmHostConnection result;
        result.storage_ = runtime::makeResourceObject<Storage>(resource, resource);
        auto& storage = *result.storage_;
        storage.binding.provider.assign(binding.provider.begin(), binding.provider.end());
        storage.binding.signature.assign(binding.signature.begin(), binding.signature.end());
        storage.binding.parameters.assign(binding.parameters.begin(), binding.parameters.end());
        storage.binding.result = binding.result;
        storage.binding.effects = binding.effects;
        storage.binding.executor = binding.executor;
        storage.mainThread = mainThread;
        storage.concurrentSafe = concurrentSafe;
        storage.identity = nextConnectionIdentity();
        if (!storage.identity)
        {
            return std::unexpected(hostError(VmInvocationErrorKind::ResourceLimitExceeded));
        }
        storage.entry = entry;
        storage.state = state;
        storage.release = release;
        return result;
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(hostError(VmInvocationErrorKind::OutOfMemory));
    }
    catch (const runtime::OperationFailure& cause)
    {
        return std::unexpected(hostError(vmOperationFailureKind(cause.kind)));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(hostError(VmInvocationErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(hostError(VmInvocationErrorKind::InternalFailure));
    }
}

const IrHostBinding* VmHostConnection::binding() const noexcept
{
    return storage_ ? &storage_->binding : nullptr;
}

std::int32_t VmHostConnection::executionStatus(interop::HostExecutor available) const noexcept
{
    if (!storage_ || storage_->poisoned)
    {
        return 9;
    }
    switch (storage_->binding.executor)
    {
    case interop::HostExecutor::Caller:
        return available == interop::HostExecutor::Caller ? 0 : 4;
    case interop::HostExecutor::Main:
        return available == interop::HostExecutor::Caller && storage_->mainThread == runtime::currentThreadIdentity()
                   ? 0
                   : 4;
    case interop::HostExecutor::Worker:
        return available == interop::HostExecutor::Worker && storage_->concurrentSafe ? 0 : 4;
    case interop::HostExecutor::Blocking:
        return available == interop::HostExecutor::Blocking && storage_->concurrentSafe ? 0 : 4;
    default:
        return 4;
    }
}

std::expected<VmHostCallCache, VmExecutionError> VmHostConnection::resolve(const IrHostBinding& binding) const noexcept
{
    if (!storage_ || storage_->poisoned || storage_->binding != binding)
    {
        return std::unexpected(hostError(VmInvocationErrorKind::InvalidArgument));
    }
    return VmHostCallCache(&binding, storage_->identity);
}

std::int32_t VmHostConnection::invoke(VmHostCallFrame& frame,
                                      const runtime::ScopedFloatingEnvironment& execution,
                                      interop::HostExecutor available) noexcept
{
    return invokeMatched(frame, execution, storage_ && storage_->binding == frame.binding(), available);
}

std::int32_t VmHostConnection::invokeResolved(VmHostCallFrame& frame,
                                              const runtime::ScopedFloatingEnvironment& execution,
                                              const VmHostCallCache& cache,
                                              interop::HostExecutor available) noexcept
{
    return invokeMatched(frame,
                         execution,
                         storage_ && storage_->identity == cache.identity_ && &frame.binding() == cache.binding_,
                         available);
}

std::int32_t VmHostConnection::invokeMatched(VmHostCallFrame& frame,
                                             const runtime::ScopedFloatingEnvironment& execution,
                                             bool matches,
                                             interop::HostExecutor available) noexcept
{
    if (!storage_ || storage_->poisoned)
    {
        return 9;
    }
    auto& storage = *storage_;
    if (!storage.entry || !matches)
    {
        storage.poisoned = true;
        return 9;
    }
    frame.adapterFailureKind_ = VmInvocationErrorKind::HostCallFailure;
    if (const auto status = executionStatus(available))
    {
        return status;
    }
    runtime::CallbackScope scope(&storage);
    if (!scope.valid() || (!storage.concurrentSafe && storage.active.test_and_set(std::memory_order_acquire)))
    {
        storage.poisoned = true;
        return 9;
    }

    struct ActiveCall
    {
        Storage& storage;

        ~ActiveCall()
        {
            if (!storage.concurrentSafe)
            {
                storage.active.clear(std::memory_order_release);
            }
        }
    } active{storage};

    runtime::ScopedHostFloatingEnvironment host(execution);
    if (!host.valid())
    {
        storage.poisoned = true;
        return 9;
    }
    const auto status = storage.entry(storage.state, frame);
    // Complete restoration while callback admission is still held, even
    // when the foreign call already failed or poisoned this connection.
    const bool restored = host.finish();
    if (!restored || storage.poisoned || static_cast<std::uint32_t>(status) >= LITRITY_HOST_INTERNAL_FAILURE)
    {
        storage.poisoned = true;
        return LITRITY_HOST_INTERNAL_FAILURE;
    }
    return status;
}
}
