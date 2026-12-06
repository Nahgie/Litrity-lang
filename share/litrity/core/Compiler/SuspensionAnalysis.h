#pragma once

#include "Compiler/TypedIRVerifier.h"

#include <stop_token>

namespace litrity::detail
{
[[nodiscard]] bool isSuspensionOpcode(IrOpcode opcode) noexcept;
// Input instruction types, CFG and ownership must already be checked. The
// verifier recomputes liveness from instructions rather than trusting the table.
[[nodiscard]] std::expected<void, TypedIRVerificationError> buildSuspensionMetadata(TypedProgram& program,
                                                                                    std::stop_token stop = {});
[[nodiscard]] std::expected<void, TypedIRVerificationError> verifySuspensionMetadata(const TypedProgram& program,
                                                                                     std::stop_token stop = {});
}
