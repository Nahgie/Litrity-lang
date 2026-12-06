#pragma once

#include "Bytecode/Bytecode.h"

#include <cstdint>
#include <expected>
#include <memory_resource>
#include <string>
#include <string_view>

namespace litrity
{

class TypedProgram;

// Bounded allocation-free syntax check for host registration/query input.
// Exact nominal kind/layout/effects are checked against verified module data.
[[nodiscard]] bool isCanonicalHostSignature(std::string_view signature) noexcept;

// Builds the host-callable surface for explicitly-global functions owned by
// rootProject. The caller supplies the unpartitioned bytecode generated from
// the same TypedProgram.
[[nodiscard]] std::expected<void, std::string>
buildBytecodePublicMetadata(const TypedProgram& typedProgram, BytecodeProgram& program, std::uint32_t rootProject = 0);

// Validates canonical signatures, nominal identities, exact type metadata,
// invocation modes, canonical ordering, and correspondence to function ABI.
// Imported high-bit IDs are accepted only while validating an unresolved root
// partition; final executable verification always passes false.
[[nodiscard]] std::expected<void, std::string>
verifyBytecodePublicMetadata(const BytecodeProgram& program,
                             bool allowImportedIds = false,
                             std::pmr::memory_resource* resource = std::pmr::get_default_resource());

} // namespace litrity
