#pragma once

#include "Bytecode/VerificationBudget.h"

namespace litrity::detail
{
[[nodiscard]] inline FunctionKind functionKind(const BytecodeFunction& function) noexcept
{
    return function.concurrency ? function.concurrency->kind : FunctionKind::Ordinary;
}

// Instruction bounds/types are checked before data flow. These checks never
// grant executable admission on their own; frame/borrow verification follows.
[[nodiscard]] VerificationResult verifyConcurrencyInstruction(const BytecodeProgram& program,
                                                              IrFunctionId owner,
                                                              BytecodeOffset offset,
                                                              VerificationBudget& budget);
[[nodiscard]] VerificationResult verifyConcurrencyFunction(const BytecodeProgram& program,
                                                           IrFunctionId owner,
                                                           VerificationBudget& budget,
                                                           std::uint64_t persistentScratchBytes);
[[nodiscard]] VerificationResult verifyConcurrencyEffects(const BytecodeProgram& program,
                                                          VerificationBudget& budget,
                                                          std::uint64_t persistentScratchBytes);
}
