#pragma once

#include "Diagnostics/DiagnosticRegistry.h"
#include "Runtime/ScalarLibrary.h"

namespace litrity::cpp_runtime
{
[[nodiscard]] constexpr DiagnosticCode libraryDiagnostic(runtime::MathError error) noexcept
{
    return error == runtime::MathError::IntegerOverflow ? DiagnosticCode::IntegerOverflow
                                                        : DiagnosticCode::RuntimeInvalidArgument;
}
} // namespace litrity::cpp_runtime
