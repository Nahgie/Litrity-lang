#pragma once

#include "Bytecode/BytecodeLinker.h"
#include "Compiler/TypedIR.h"

#include <cstdint>
#include <expected>
#include <string>
#include <vector>

namespace litrity
{

enum class BytecodeProjectPartitionErrorKind : std::uint8_t
{
    ValidationFailed = 1,
    ResourceLimitExceeded = 2,
    OutOfMemory = 3,
    InternalFailure = 4,
};

struct BytecodeProjectPartitionError
{
    SourceRange range;
    std::string message;
    BytecodeProjectPartitionErrorKind kind = BytecodeProjectPartitionErrorKind::ValidationFailed;
};

// A verified dependency closure is analysed as one TypedProgram so source
// overload resolution and visibility have one semantic authority. This result
// is the later build boundary: project zero is an import-aware executable root
// that is never serialized, while every remaining project is an independently
// verifiable format-1.1 library.
struct BytecodeProjectPartition
{
    BytecodeLinkRoot root;
    std::vector<BytecodeArtifact> libraries;
};

// Project zero is the requested library output. Dependency artifacts are
// exposed only to build-time callers that need to complete a later static
// link; compileVmProjectArtifact deliberately emits only `library`.
struct BytecodeLibraryProjectPartition
{
    BytecodeArtifact library;
    std::vector<BytecodeArtifact> dependencies;
};

[[nodiscard]] std::expected<BytecodeProjectPartition, BytecodeProjectPartitionError> partitionBytecodeProjectClosure(
    const TypedProgram& typedProgram, BytecodeProgram bytecodeProgram, BytecodeFileLimits limits = {}) noexcept;

[[nodiscard]] std::expected<BytecodeLibraryProjectPartition, BytecodeProjectPartitionError>
partitionBytecodeLibraryProjectClosure(const TypedProgram& typedProgram,
                                       BytecodeProgram bytecodeProgram,
                                       BytecodeFileLimits limits = {}) noexcept;

} // namespace litrity
