#pragma once

#include "Diagnostics/DiagnosticRegistry.h"
#include "Diagnostics/HostInvocationDiagnostic.h"
#include "VM/VirtualMachine.h"

namespace litrity
{

[[nodiscard]] inline DiagnosticCode runtimeTrapDiagnosticCode(RuntimeTrapKind kind) noexcept
{
    switch (kind)
    {
    case RuntimeTrapKind::IntegerOverflow:
        return DiagnosticCode::IntegerOverflow;
    case RuntimeTrapKind::IntegerUnderflow:
        return DiagnosticCode::IntegerUnderflow;
    case RuntimeTrapKind::FloatingOverflow:
        return DiagnosticCode::FloatingOverflow;
    case RuntimeTrapKind::DivisionByZero:
        return DiagnosticCode::DivisionByZero;
    case RuntimeTrapKind::InvalidShiftCount:
        return DiagnosticCode::InvalidShiftCount;
    case RuntimeTrapKind::AssertionFailed:
        return DiagnosticCode::AssertionFailed;
    case RuntimeTrapKind::InvalidConversion:
        return DiagnosticCode::InvalidConversion;
    case RuntimeTrapKind::InvalidUnicodeScalar:
        return DiagnosticCode::InvalidUnicodeScalar;
    case RuntimeTrapKind::InvalidEnumValue:
        return DiagnosticCode::InvalidEnumValue;
    case RuntimeTrapKind::InvalidFlagsValue:
        return DiagnosticCode::InvalidFlagsValue;
    case RuntimeTrapKind::ArrayBounds:
    case RuntimeTrapKind::StringBounds:
        return DiagnosticCode::BoundsViolation;
    case RuntimeTrapKind::EmptyArrayPop:
        return DiagnosticCode::EmptyArrayPop;
    case RuntimeTrapKind::InvalidArrayIndex:
        return DiagnosticCode::InvalidArrayIndex;
    case RuntimeTrapKind::ArrayLengthMismatch:
        return DiagnosticCode::ArrayLengthMismatch;
    case RuntimeTrapKind::MapMissingKey:
        return DiagnosticCode::MissingMapKey;
    case RuntimeTrapKind::MissingMapRemoveKey:
        return DiagnosticCode::MissingMapRemoveKey;
    case RuntimeTrapKind::InvalidReferenceAccess:
        return DiagnosticCode::InvalidReferenceAccess;
    case RuntimeTrapKind::CallStackOverflow:
        return DiagnosticCode::CallDepthExceeded;
    case RuntimeTrapKind::FormatError:
        return DiagnosticCode::FormatError;
    case RuntimeTrapKind::InvalidArgument:
        return DiagnosticCode::RuntimeInvalidArgument;
    case RuntimeTrapKind::InvalidBytecode:
        return DiagnosticCode::InternalFailure;
    }
    return DiagnosticCode::InternalFailure;
}

[[nodiscard]] constexpr DiagnosticCode runtimeInvocationDiagnosticCode(VmInvocationErrorKind kind) noexcept
{
    switch (kind)
    {
    case VmInvocationErrorKind::InvalidArgument:
        return DiagnosticCode::InvalidRuntimeInvocationArgument;
    case VmInvocationErrorKind::TypeMismatch:
        return DiagnosticCode::RuntimeInvocationTypeMismatch;
    case VmInvocationErrorKind::HostCallFailure:
        return DiagnosticCode::RuntimeHostCallFailure;
    case VmInvocationErrorKind::InvalidProgram:
        return DiagnosticCode::BytecodeVerificationFailed;
    case VmInvocationErrorKind::UnsupportedType:
        return DiagnosticCode::UnsupportedRuntimeInvocationType;
    case VmInvocationErrorKind::ResourceLimitExceeded:
        return DiagnosticCode::ResourceLimitExceeded;
    case VmInvocationErrorKind::OutOfMemory:
        return DiagnosticCode::OutOfMemory;
    case VmInvocationErrorKind::InternalFailure:
        return DiagnosticCode::InternalFailure;
    }
    return DiagnosticCode::InternalFailure;
}

[[nodiscard]] inline DiagnosticCode runtimeInvocationDiagnosticCode(const VmInvocationError& error) noexcept
{
    return error.kind == VmInvocationErrorKind::HostCallFailure ? hostInvocationDiagnosticCode(error.hostStatus)
                                                                : runtimeInvocationDiagnosticCode(error.kind);
}

} // namespace litrity
