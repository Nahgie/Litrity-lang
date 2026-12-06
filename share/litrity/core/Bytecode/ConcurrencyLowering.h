#pragma once

#include "Bytecode/Bytecode.h"

#include <span>

namespace litrity::detail
{
// Project verified IR into immutable function-local operation/frame metadata.
// instructionOffsets maps every emitted IR instruction to its function's code
// offset; unreachable instructions retain the invalid sentinel. Metadata and
// instruction operands are committed only after the full projection succeeds.
[[nodiscard]] std::expected<void, BytecodeGenerationError> lowerBytecodeConcurrency(
    const TypedProgram& source, BytecodeProgram& destination, std::span<const BytecodeOffset> instructionOffsets);
}
