#pragma once

#include "Diagnostics/DiagnosticRegistry.h"
#include "Support/DiagnosticOutput.h"

namespace litrity::cli
{

// Used before diagnostic options are parsed, or when their destination failed.
// Fixed caller messages and the stack code buffer require no C++ allocation.
inline void writeImmediateDiagnostic(DiagnosticCode code, const char* message) noexcept
{
    const auto text = diagnosticCodeText(code);
    support::DiagnosticOutput output;
    output.write("error ");
    output.write(text.data());
    output.write(": ");
    output.write(message);
    output.write("\n");
    output.flush();
}

} // namespace litrity::cli
