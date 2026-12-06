#pragma once

#include "Interop/NativeBindings.h"
#include "Runtime/OperationFailure.h"

namespace litrity::interop::detail
{
// Preserve operational causes at the enclosing allocating boundary. The caller
// still owns diagnostics for declaration, type and provider validation failures.
inline void propagateNativeBindingFailure(NativeBindingErrorKind kind)
{
    using enum NativeBindingErrorKind;
    switch (kind)
    {
    case OutOfMemory:
        throw runtime::OperationFailure{runtime::OperationFailureKind::OutOfMemory, "native binding allocation failed"};
    case ResourceLimit:
        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                        "native binding resource limit exceeded"};
    case InternalFailure:
        throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                        "native binding internal failure"};
    default:
        return;
    }
}
}
