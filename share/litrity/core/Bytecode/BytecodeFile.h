#pragma once

#include "Bytecode/Bytecode.h"
#include "Bytecode/BytecodeVerifier.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <utility>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace litrity
{

enum class BytecodeArtifactKind : std::uint32_t
{
    Executable = 1,
    Library = 2,
};

enum class BytecodeLinkSymbolKind : std::uint32_t
{
    Function = 1,
    Global = 2,
    Enum = 3,
    Struct = 4,
    UnitDependency = 5,
};

inline constexpr std::uint32_t kBytecodeImportedIdMask = 0x80000000U;
inline constexpr std::uint32_t kBytecodeLocalIdMaximum = 0x7fffffffU;
inline constexpr std::uint16_t kBytecodeLinkContractMajorVersion = 4;
inline constexpr std::uint16_t kBytecodeLinkContractMinorVersion = 0;

struct BytecodeLinkSymbol
{
    BytecodeLinkSymbolKind kind = BytecodeLinkSymbolKind::Function;
    bool method = false;
    FunctionKind executionKind = FunctionKind::Ordinary;
    std::uint32_t targetId = 0xffffffffU;
    runtime::ResourceString provider;
    runtime::ResourceString module;
    runtime::ResourceString name;
    runtime::ResourceVector<std::byte> interfaceBytes;
};

struct BytecodeLinkSection
{
    runtime::ResourceString unitName;
    runtime::ResourceVector<BytecodeLinkSymbol> symbols;
};

struct BytecodeLinkMetadata
{
    BytecodeLinkSection imports;
    BytecodeLinkSection exports;
};

struct BytecodeArtifact
{
    BytecodeArtifactKind kind = BytecodeArtifactKind::Executable;
    BytecodeProgram program;
    // Present only for a format-2.1 linkable library. A final executable and a
    // format-2.0 core library have no runtime link metadata.
    std::optional<BytecodeLinkMetadata> linkMetadata;
};

struct BytecodeFileLimits
{
    std::uint64_t maximumFileBytes = 256ULL * 1024ULL * 1024ULL;
    std::uint32_t maximumSections = 64;
    std::uint32_t maximumEntriesPerTable = std::uint32_t{16} * 1024U * 1024U;
    std::uint64_t maximumStringBytes = 64ULL * 1024ULL * 1024ULL;
    // Bounds the aggregate BytecodeInstruction storage allocated while
    // structurally decoding the compact Code stream. This is independent of
    // the encoded file-byte limit because compact records expand in memory.
    std::uint64_t maximumDecodedInstructionBytes = 256ULL * 1024ULL * 1024ULL;
    // Separate logical payload ceiling for immutable concurrency descriptors.
    std::uint64_t maximumDecodedConcurrencyBytes = 256ULL * 1024ULL * 1024ULL;
    // Field-path records retain host-sized source offsets after decoding.
    std::uint64_t maximumDecodedFieldPathBytes = 256ULL * 1024ULL * 1024ULL;
    BytecodeVerifierLimits verifierLimits;
    // Private allocation owner, never read from file bytes. It must outlive the
    // decoded artifact. Defaults preserve standalone compiler/tool ownership.
    std::pmr::memory_resource* memoryResource = std::pmr::get_default_resource();
};

// Returns the exact COD1 record size, including its u8 size and u8 opcode
// prefix. Zero means that the opcode has no supported COD1 encoding. Keeping
// this helper shared makes writer/linker preflight use the serializer's exact
// source of truth instead of a worst-case or historical fixed record size.
[[nodiscard]] std::uint8_t encodedBytecodeInstructionSize(BytecodeOpcode opcode) noexcept;

[[nodiscard]] std::uint8_t encodedBytecodeInstructionSize(const BytecodeInstruction& instruction) noexcept;

// Stable internal classification used by non-textual consumers such as the
// diagnostic translation. Keep the explicit values stable and append new kinds.
enum class BytecodeFileErrorKind : std::uint8_t
{
    ArtifactStructureInvalid = 1,
    ArtifactUnsupported = 2,
    BytecodeVerificationFailed = 3,
    ResourceLimitExceeded = 4,
    OutOfMemory = 5,
    FileIoFailure = 6,
    InternalFailure = 7,
};

struct BytecodeFileError
{
    std::uint64_t offset = 0;
    std::string message;
    BytecodeFileErrorKind kind = BytecodeFileErrorKind::ArtifactStructureInvalid;
};

inline constexpr std::uint16_t kBytecodeFormatMajorVersion = 6;
inline constexpr std::uint16_t kBytecodeFormatMinorVersion = 0;
inline constexpr std::uint16_t kBytecodeLinkableLibraryFormatMinorVersion = 1;
inline constexpr std::uint16_t kLitrityLanguageMajorVersion = 1;
inline constexpr std::uint16_t kLitrityLanguageMinorVersion = 0;
inline constexpr std::uint16_t kLitrityRuntimeAbiMajorVersion = 1;
inline constexpr std::uint16_t kLitrityRuntimeAbiMinorVersion = 3;
inline constexpr std::uint64_t kBytecodeFunctionFixedRecordBytes = 60;

// Validates kind, UTF-8 payloads, table limits, and the exact encoded v1 file
// size without allocating section buffers. This does not replace the ordinary
// bytecode verifier.
[[nodiscard]] std::expected<void, BytecodeFileError> validateBytecodeArtifactEncoding(BytecodeArtifactKind kind,
                                                                                      const BytecodeProgram& program,
                                                                                      BytecodeFileLimits limits = {});

[[nodiscard]] std::expected<void, BytecodeFileError> validateBytecodeArtifactEncoding(const BytecodeArtifact& artifact,
                                                                                      BytecodeFileLimits limits = {});

[[nodiscard]] std::expected<std::vector<std::byte>, BytecodeFileError>
serializeBytecodeArtifact(const BytecodeArtifact& artifact);

[[nodiscard]] std::expected<std::vector<std::byte>, BytecodeFileError>
serializeBytecodeArtifact(const BytecodeArtifact& artifact, BytecodeFileLimits limits);

// Performs container and section decoding only. The result remains untrusted
// and must pass verifyBytecodeArtifact before it can be executed. Keeping this
// boundary explicit makes the structural loader independently fuzzable.
[[nodiscard]] std::expected<BytecodeArtifact, BytecodeFileError>
deserializeBytecodeArtifactStructure(std::span<const std::byte> bytes, BytecodeFileLimits limits = {});

[[nodiscard]] std::expected<void, BytecodeFileError> verifyBytecodeArtifact(const BytecodeArtifact& artifact,
                                                                            BytecodeFileLimits limits = {});

// Convenience load path for normal callers: structural decode followed by
// semantic verification. The VM also verifies defensively before execution.
[[nodiscard]] std::expected<BytecodeArtifact, BytecodeFileError>
deserializeBytecodeArtifact(std::span<const std::byte> bytes, BytecodeFileLimits limits = {});

[[nodiscard]] std::expected<void, BytecodeFileError> writeBytecodeArtifactFile(const std::filesystem::path& path,
                                                                               const BytecodeArtifact& artifact);

[[nodiscard]] std::expected<void, BytecodeFileError> writeBytecodeArtifactFile(const std::filesystem::path& path,
                                                                               const BytecodeArtifact& artifact,
                                                                               BytecodeFileLimits limits);

[[nodiscard]] std::expected<BytecodeArtifact, BytecodeFileError>
readBytecodeArtifactFile(const std::filesystem::path& path, BytecodeFileLimits limits = {});

// Internal pipeline ownership, not a public VM/embedding API. Only a fresh
// decode can create this immutable owner; accepting a moved mutable program
// would leave pre-existing mutable aliases to its transferred buffers.
class VerifiedBytecodeArtifact
{
public:
    [[nodiscard]] static std::expected<VerifiedBytecodeArtifact, BytecodeFileError>
    decode(std::span<const std::byte> bytes, BytecodeFileLimits limits = {}) noexcept;

    [[nodiscard]] static std::expected<VerifiedBytecodeArtifact, BytecodeFileError>
    read(const std::filesystem::path& path, BytecodeFileLimits limits = {}) noexcept;

    // Copying also handles rvalues: every successfully constructed handle keeps
    // a valid owner, and sessions retain their own copy independently of it.
    VerifiedBytecodeArtifact(const VerifiedBytecodeArtifact&) noexcept = default;
    VerifiedBytecodeArtifact& operator=(const VerifiedBytecodeArtifact&) noexcept = default;

    [[nodiscard]] const BytecodeArtifact& artifact() const noexcept
    {
        return *artifact_;
    }

private:
    friend class VmExecutionSession;

    VerifiedBytecodeArtifact(std::shared_ptr<const BytecodeArtifact> artifact,
                             BytecodeVerifierLimits verification) noexcept
        : artifact_(std::move(artifact))
        , verification_(verification)
    {
    }

    [[nodiscard]] static std::expected<VerifiedBytecodeArtifact, BytecodeFileError>
    seal(std::expected<BytecodeArtifact, BytecodeFileError> decoded, BytecodeFileLimits limits) noexcept;

    std::shared_ptr<const BytecodeArtifact> artifact_;
    BytecodeVerifierLimits verification_;
};

} // namespace litrity
