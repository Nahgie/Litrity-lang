#pragma once

#include "Diagnostics/DiagnosticRegistry.h"

#include <cstdint>

namespace litrity
{

// Private foreign-call failures preserve known infrastructure causes.
[[nodiscard]] constexpr DiagnosticCode hostInvocationDiagnosticCode(std::int32_t status) noexcept
{
    switch (status)
    {
    case 1:
    case 2:
    case 3:
    case 4:
    case 5:
    case 6:
    case 7:
        return DiagnosticCode::RuntimeHostCallFailure;
    case 8:
        return DiagnosticCode::OutOfMemory;
    case 9:
        return DiagnosticCode::InternalFailure;
    }
    return DiagnosticCode::InternalFailure;
}

} // namespace litrity
