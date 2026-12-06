#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/ResourceAllocator.h"

namespace litrity::detail
{
// Verified local call graph, including lazily pulled generator bodies. Empty
// means no function needs scheduling. Otherwise entries describe transitive
// use, so an unrelated async declaration cannot initialize the scheduler for a
// synchronous initializer or host invocation.
[[nodiscard]] runtime::ResourceVector<std::uint8_t> schedulingRequirements(const BytecodeProgram& program,
                                                                           std::pmr::memory_resource* resource);
}
