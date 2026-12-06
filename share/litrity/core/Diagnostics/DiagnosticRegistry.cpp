#include "Diagnostics/DiagnosticRegistry.h"

namespace litrity
{

std::span<const DiagnosticDescriptor> diagnosticRegistry() noexcept
{
    return diagnosticDetails::kRegistry;
}

const DiagnosticDescriptor* findDiagnosticDescriptor(DiagnosticCode code) noexcept
{
    return diagnosticDetails::kIndex.find(code);
}

} // namespace litrity
