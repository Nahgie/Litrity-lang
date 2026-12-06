#pragma once

#include "Bytecode/VerificationBudget.h"

namespace litrity::detail
{
// Called after instruction, metadata and operation-ownership verification.
// Recomputes retained values and borrow owners from bytecode control flow.
[[nodiscard]] VerificationResult verifyConcurrencyFrames(const BytecodeProgram& program,
                                                         IrFunctionId owner,
                                                         VerificationBudget& budget,
                                                         std::uint64_t persistentScratchBytes);
}
