#pragma once

#include "Bytecode/BytecodeFile.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

namespace litrity
{

struct BytecodeLinkUnit
{
    std::string name;
    BytecodeProgram program;
};

// Build-only executable consumer. Its Imports section uses the same canonical
// records and high-bit IDs as a format-1.1 library, but it is never serialized:
// the static linker must resolve every record before emitting format 1.0.
struct BytecodeLinkRoot
{
    std::string name;
    // Kept inert until every import has been resolved. The linker restores the
    // saved entry/initializer for final whole-program verification after resolution.
    BytecodeProgram program;
    IrFunctionId entryFunction = kInvalidIrFunctionId;
    IrFunctionId initializerFunction = kInvalidIrFunctionId;
    BytecodeLinkSection imports;
};

struct BytecodeLinkOffsets
{
    std::uint32_t registerBase = 0;
    std::uint32_t callArgumentBase = 0;
    std::uint32_t fieldPathStepBase = 0;
    std::uint32_t functionBase = 0;
    std::uint32_t globalBase = 0;
    std::uint32_t stringBase = 0;
    std::uint32_t enumBase = 0;
    std::uint32_t structBase = 0;
    std::uint32_t arrayBase = 0;
    std::uint32_t mapBase = 0;
    std::uint32_t referenceBase = 0;
    std::uint32_t nativeBindingBase = 0;
    std::uint32_t hostBindingBase = 0;
};

struct BytecodeLinkResult
{
    BytecodeProgram program;
    std::vector<BytecodeLinkOffsets> unitOffsets;
};

enum class BytecodeLinkErrorKind : std::uint8_t
{
    ValidationFailed = 1,
    ResourceLimitExceeded = 2,
    OutOfMemory = 3,
    InternalFailure = 4,
};

struct BytecodeLinkError
{
    std::size_t unitIndex = static_cast<std::size_t>(-1);
    std::string unitName;
    SourceRange range;
    std::string message;
    BytecodeLinkErrorKind kind = BytecodeLinkErrorKind::ValidationFailed;
};

inline constexpr std::size_t kInvalidBytecodeLinkRecord = static_cast<std::size_t>(-1);

struct BytecodeResolvedImport
{
    std::size_t consumerUnitIndex = kInvalidBytecodeLinkRecord;
    std::size_t importIndex = kInvalidBytecodeLinkRecord;
    std::size_t providerUnitIndex = kInvalidBytecodeLinkRecord;
    std::size_t exportIndex = kInvalidBytecodeLinkRecord;
};

struct BytecodeLinkMetadataResolution
{
    // Input indices in deterministic provider-before-consumer initialization
    // order, with exact unit-name bytes used to break independent ties.
    std::vector<std::size_t> canonicalUnitOrder;
    std::vector<BytecodeResolvedImport> imports;
};

// Verifies one linkable library without resolving external providers. It
// accepts imported IDs only in approved nominal/function/global positions and
// proves that each encoded index refers to the matching import kind.
[[nodiscard]] std::expected<void, BytecodeLinkError> verifyBytecodeLinkableArtifact(const BytecodeArtifact& artifact,
                                                                                    BytecodeFileLimits limits = {});

// Resolves only format-1.1 library metadata. It deliberately remains separate
// from imported-ID use verification and final program-table merging.
[[nodiscard]] std::expected<BytecodeLinkMetadataResolution, BytecodeLinkError>
resolveBytecodeLinkMetadata(std::span<const BytecodeArtifact> libraries, BytecodeFileLimits limits = {});

// Units are merged in the supplied order. The final unit is the executable
// root; every preceding unit must be a library with no entry function.
[[nodiscard]] std::expected<BytecodeLinkResult, BytecodeLinkError>
linkBytecodePrograms(std::vector<BytecodeLinkUnit> units);

[[nodiscard]] std::expected<BytecodeLinkResult, BytecodeLinkError>
linkBytecodePrograms(std::vector<BytecodeLinkUnit> units, BytecodeFileLimits limits);

// Statically resolves format-1.1 libraries and appends the executable root
// last. The returned program is a self-contained format-1.0 executable with no
// unresolved IDs or runtime link metadata.
[[nodiscard]] std::expected<BytecodeLinkResult, BytecodeLinkError> linkBytecodeArtifacts(
    std::vector<BytecodeArtifact> libraries, BytecodeLinkUnit executableRoot, BytecodeFileLimits limits = {});

[[nodiscard]] std::expected<BytecodeLinkResult, BytecodeLinkError> linkBytecodeArtifacts(
    std::vector<BytecodeArtifact> libraries, BytecodeLinkRoot executableRoot, BytecodeFileLimits limits = {});

} // namespace litrity
