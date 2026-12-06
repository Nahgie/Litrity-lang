#pragma once

#include "Runtime/FloatingEnvironment.h"
#include "VM/VirtualMachine.h"

#include <new>
#include <stdexcept>
#include <utility>

namespace litrity::detail
{

[[nodiscard]] inline VmExecutionError vmBoundaryError(VmInvocationErrorKind kind) noexcept
{
    // Failure containment must remain usable when the allocator itself is
    // unavailable. The ordinary diagnostic paths provide messages; this
    // emergency value deliberately owns only empty, non-allocating storage.
    return VmInvocationError{
        .kind = kind,
    };
}

template <typename Value, typename Operation, typename Failure = decltype(&vmBoundaryError)>
[[nodiscard]] std::expected<Value, VmExecutionError> containVmBoundary(Operation&& operation,
                                                                       Failure failure = vmBoundaryError) noexcept
{
    try
    {
        return std::forward<Operation>(operation)();
    }
    catch (const runtime::OperationFailure& cause)
    {
        return std::unexpected(failure(vmOperationFailureKind(cause.kind)));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(failure(VmInvocationErrorKind::ResourceLimitExceeded));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(failure(VmInvocationErrorKind::OutOfMemory));
    }
    catch (...)
    {
        return std::unexpected(failure(VmInvocationErrorKind::InternalFailure));
    }
}

// The host can consume the result only after the calling environment has
// been restored. Contain throws inside the scope so errors take the same exit.
template <class Value, class Scope = runtime::ScopedFloatingEnvironment, class Operation>
[[nodiscard]] std::expected<Value, VmExecutionError> withVmFloatingEnvironment(bool* poisoned,
                                                                               Operation&& operation) noexcept
{
    if (poisoned && *poisoned)
    {
        return std::unexpected(vmBoundaryError(VmInvocationErrorKind::InternalFailure));
    }
    Scope scope;
    if (!scope.valid())
    {
        if (poisoned && scope.entryRollbackFailed())
        {
            *poisoned = true;
        }
        return std::unexpected(vmBoundaryError(VmInvocationErrorKind::InternalFailure));
    }
    auto result = containVmBoundary<Value>(
        [&]
        {
            return std::forward<Operation>(operation)(scope);
        });
    if (!scope.finish())
    {
        if (poisoned)
        {
            *poisoned = true;
        }
        if (result)
        {
            return std::unexpected(vmBoundaryError(VmInvocationErrorKind::InternalFailure));
        }
        // Keep the original failure when the body and restoration both fail.
    }
    return result;
}

} // namespace litrity::detail
