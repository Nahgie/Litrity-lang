#pragma once

#include "Bytecode/Bytecode.h"
#include "Compiler/TypedIR.h"

#include <expected>

namespace litrity
{

class BytecodeGenerator
{
public:
    [[nodiscard]] std::expected<BytecodeProgram, BytecodeGenerationError>
    generate(const TypedProgram& program, bool requireEntry = true, bool emitPublicMetadata = false) const;
};

} // namespace litrity
