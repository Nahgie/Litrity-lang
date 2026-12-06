#pragma once

#include "Compiler/TypedIRVerifier.h"
#include "Bytecode/BytecodeVerifier.h"

namespace litrity::detail
{
class VerificationBudget;
[[nodiscard]] std::expected<void, TypedIRVerificationError> verifyReferenceArguments(const TypedProgram& program,
                                                                                     const std::stop_token& stop = {});
[[nodiscard]] std::expected<void, BytecodeVerificationError> verifyReferenceArguments(
    const BytecodeProgram& program, VerificationBudget& budget, std::uint64_t persistentScratchBytes);
}
