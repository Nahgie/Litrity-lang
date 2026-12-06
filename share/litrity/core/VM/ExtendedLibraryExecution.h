#pragma once

#include "VM/ScanExecution.h"
#include "VM/CharacterDescriptorExecution.h"
#include "VM/FileBufferExecution.h"
#include "VM/CollationExecution.h"
#include "VM/TimeZoneExecution.h"
#include "VM/InputExecution.h"
#include "VM/StreamResultExecution.h"
#include "VM/TextFormatExecution.h"
#include "VM/Utf8PrefixExecution.h"

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeExtendedLibrary(const BytecodeProgram& program,
                                                                      const BytecodeInstruction& instruction,
                                                                      std::pmr::memory_resource* memory,
                                                                      Read&& read,
                                                                      Write&& write,
                                                                      Resolve&& resolve,
                                                                      Trap&& trap,
                                                                      Checkpoint checkpoint)
{
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (signature)
    {
        switch (signature->arguments)
        {
        case runtime::LibraryArguments::Utf8Prefix:
            return executeUtf8Prefix(program, instruction, memory, read, write, resolve, trap, checkpoint);
        case runtime::LibraryArguments::CharacterDescriptor:
            return executeCharacterDescriptor(program, instruction, memory, read, write, resolve, trap, checkpoint);
        case runtime::LibraryArguments::TextFormat:
            return executeTextFormat(program, instruction, memory, read, write, resolve, trap, checkpoint);
        case runtime::LibraryArguments::Scan:
            return executeScan(program, instruction, memory, read, write, resolve, trap, checkpoint);
        case runtime::LibraryArguments::Input:
            return executeInput(program, instruction, memory, read, write, resolve, trap, checkpoint);
        case runtime::LibraryArguments::StreamResult:
            return executeStreamResult(program, instruction, memory, read, write, resolve, trap, checkpoint);
        case runtime::LibraryArguments::FileBuffer:
            return executeFileBuffer(program, instruction, memory, read, write, resolve, trap, checkpoint);
        case runtime::LibraryArguments::Collation:
            return executeCollation(program, instruction, memory, read, write, resolve, trap, checkpoint);
        case runtime::LibraryArguments::TimeZone:
            return executeTimeZone(program, instruction, memory, read, write, resolve, trap, checkpoint);
        default:
            break;
        }
    }
    return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, "invalid extended library call"));
}
}
