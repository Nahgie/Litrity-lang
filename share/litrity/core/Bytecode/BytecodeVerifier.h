#pragma once

#include "Bytecode/Bytecode.h"

#include <cstdint>
#include <expected>
#include <string>
#include <limits>

namespace litrity
{

enum class BytecodeVerificationErrorKind : std::uint8_t
{
    InvalidBytecode = 1,
    ResourceLimitExceeded = 2,
    OutOfMemory = 3,
    InternalFailure = 4,
};

// Private verifier limits. They bound deterministic verification work and
// logical temporary-storage payloads; they are not serialized in .litb. The
// private execution options can configure their ceilings; unit weights may evolve with
// the private verifier implementation, but a given build is deterministic and
// accepts an exact boundary while rejecting boundary-minus-one.
struct BytecodeVerifierLimits
{
    std::uint64_t maximumWorkUnits = 100'000'000ULL;
    std::uint64_t maximumScratchBytes = 256ULL * 1024ULL * 1024ULL;
    std::pmr::memory_resource* memoryResource = std::pmr::get_default_resource();
};

struct BytecodeVerificationError
{
    SourceRange range;
    std::string message;
    BytecodeVerificationErrorKind kind = BytecodeVerificationErrorKind::InvalidBytecode;
    std::uint32_t firstNativeBinding = std::numeric_limits<std::uint32_t>::max();
    std::uint32_t secondNativeBinding = std::numeric_limits<std::uint32_t>::max();
};

[[nodiscard]] std::expected<void, BytecodeVerificationError> verifyBytecodeProgram(const BytecodeProgram& program,
                                                                                   bool requireEntry = true);

[[nodiscard]] std::expected<void, BytecodeVerificationError>
verifyBytecodeProgram(const BytecodeProgram& program, bool requireEntry, BytecodeVerifierLimits limits);

} // namespace litrity
