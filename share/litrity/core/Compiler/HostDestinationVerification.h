#pragma once

#include "Compiler/TypedIRVerifier.h"
#include "Bytecode/BytecodeVerifier.h"

#include <stop_token>

namespace litrity::runtime
{
class HostOwnershipTypes;
}

namespace litrity::detail
{
class VerificationBudget;
[[nodiscard]] std::expected<void, TypedIRVerificationError> verifyHostDestinations(
    const TypedProgram& program, const runtime::HostOwnershipTypes& ownership, const std::stop_token& stop = {});
[[nodiscard]] std::expected<void, BytecodeVerificationError>
verifyHostDestinations(const BytecodeProgram& program,
                       const runtime::HostOwnershipTypes& ownership,
                       VerificationBudget& budget,
                       std::uint64_t persistentScratchBytes);
}
