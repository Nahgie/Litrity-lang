#pragma once

#include "Compiler/TypedIRVerifier.h"

namespace litrity::detail
{
class VerificationCancellation;
// Called by the independent Typed IR verifier. Ordinary register/type and CFG
// bounds are checked by that verifier; opaque operation bounds are checked here.
[[nodiscard]] std::expected<void, TypedIRVerificationError>
verifyConcurrencyInstruction(const TypedProgram& program,
                             IrFunctionId owner,
                             const IrInstruction& instruction,
                             VerificationCancellation& cancellation);
[[nodiscard]] std::expected<void, TypedIRVerificationError> verifyConcurrencyProgram(const TypedProgram& program,
                                                                                     std::stop_token stop = {});
}
