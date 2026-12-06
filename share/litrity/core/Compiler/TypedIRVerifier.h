#pragma once

#include "Compiler/SourceManager.h"
#include "Compiler/TypedIR.h"
#include "Diagnostics/DiagnosticRegistry.h"

#include <expected>
#include <stop_token>
#include <string>

namespace litrity
{

enum class TypedIRVerificationErrorKind : std::uint8_t
{
    InvalidIr,
    HostOwnership,
    Cancelled
};

struct TypedIRVerificationError
{
    SourceRange range;
    std::string message;
    TypedIRVerificationErrorKind kind = TypedIRVerificationErrorKind::InvalidIr;
    DiagnosticCode code = DiagnosticCode::InternalFailure;
};

[[nodiscard]] std::expected<void, TypedIRVerificationError> verifyTypedProgram(const TypedProgram& program,
                                                                               std::stop_token stop = {});

} // namespace litrity
