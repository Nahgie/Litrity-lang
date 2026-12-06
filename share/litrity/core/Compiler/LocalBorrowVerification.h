#pragma once

#include "Bytecode/BytecodeVerifier.h"
#include "Compiler/TypedIRVerifier.h"
#include "Runtime/HostOwnership.h"

namespace litrity::detail
{
class VerificationBudget;
[[nodiscard]] std::expected<void, TypedIRVerificationError> verifyLocalBorrows(
    const TypedProgram& program, const runtime::HostOwnershipTypes& ownership, const std::stop_token& stop = {});
[[nodiscard]] std::expected<void, BytecodeVerificationError>
verifyLocalBorrows(const BytecodeProgram& program,
                   const runtime::HostOwnershipTypes& ownership,
                   VerificationBudget& budget,
                   std::uint64_t persistentScratchBytes);
}
