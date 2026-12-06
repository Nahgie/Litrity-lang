#pragma once

#include "Interop/NativeCall.h"
#include "Runtime/OperationFailure.h"
#include <new>
#include <stdexcept>
#include <utility>

namespace litrity::interop::detail
{
inline NativeCallError error(NativeCallErrorKind kind, std::string detail = {})
{
    return {kind, std::move(detail)};
}

template <class T, class Operation> std::expected<T, NativeCallError> contain(Operation&& operation) noexcept
{
    try
    {
        return operation();
    }
    catch (const runtime::OperationFailure& cause)
    {
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(error(NativeCallErrorKind::OutOfMemory));
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(error(NativeCallErrorKind::ResourceLimit));
        default:
            return std::unexpected(error(NativeCallErrorKind::InternalFailure));
        }
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(error(NativeCallErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(error(NativeCallErrorKind::ResourceLimit));
    }
    catch (...)
    {
        return std::unexpected(error(NativeCallErrorKind::InternalFailure));
    }
}
}
