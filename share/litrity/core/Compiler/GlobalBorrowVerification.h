#pragma once

#include "Compiler/TypedIRVerifier.h"
#include "Bytecode/BytecodeVerifier.h"

namespace litrity::runtime
{
class HostOwnershipTypes;
}

namespace litrity::detail
{
class VerificationBudget;
[[nodiscard]] std::expected<void, TypedIRVerificationError> verifyGlobalBorrowReferences(
    const TypedProgram& program, const runtime::HostOwnershipTypes& ownership, const std::stop_token& stop = {});
[[nodiscard]] std::expected<void, BytecodeVerificationError>
verifyGlobalBorrowReferences(const BytecodeProgram& program,
                             const runtime::HostOwnershipTypes& ownership,
                             VerificationBudget& budget,
                             std::uint64_t persistentScratchBytes);
}
