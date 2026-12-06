#pragma once

#include "Bytecode/BytecodeFile.h"

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace litrity
{

enum class BytecodeLinkInterfaceErrorKind : std::uint8_t
{
    ValidationFailed = 1,
    ResourceLimitExceeded = 2,
    OutOfMemory = 3,
    InternalFailure = 4,
};

struct BytecodeLinkNamedType
{
    std::string name;
    IrTypeMetadata type;
};

struct BytecodeLinkEnumMember
{
    std::string name;
    std::uint64_t value = 0;
};

struct BytecodeLinkInterfaceError
{
    std::string message;
    BytecodeLinkInterfaceErrorKind kind = BytecodeLinkInterfaceErrorKind::ValidationFailed;
};

// These functions are the only writer path for canonical format-1.1 interface
// payloads. A missing owner encodes the all-Invalid non-method owner LinkType.
[[nodiscard]] std::expected<runtime::ResourceVector<std::byte>, BytecodeLinkInterfaceError>
encodeBytecodeFunctionLinkInterface(IrTypeMetadata returnType,
                                    std::optional<IrTypeMetadata> ownerType,
                                    std::span<const BytecodeLinkNamedType> parameters,
                                    BytecodeFileLimits limits = {}) noexcept;

[[nodiscard]] std::expected<runtime::ResourceVector<std::byte>, BytecodeLinkInterfaceError>
encodeBytecodeGlobalLinkInterface(IrTypeMetadata valueType, BytecodeFileLimits limits = {}) noexcept;

[[nodiscard]] std::expected<runtime::ResourceVector<std::byte>, BytecodeLinkInterfaceError>
encodeBytecodeEnumLinkInterface(ValueType underlyingType,
                                bool isFlags,
                                std::span<const BytecodeLinkEnumMember> members,
                                BytecodeFileLimits limits = {}) noexcept;

[[nodiscard]] std::expected<runtime::ResourceVector<std::byte>, BytecodeLinkInterfaceError>
encodeBytecodeStructLinkInterface(std::span<const BytecodeLinkNamedType> fields,
                                  BytecodeFileLimits limits = {},
                                  interop::HostObjectType hostObject = {}) noexcept;

// Builds the canonical format-1.1 contract for one independently generated
// library unit. Dependency-closure partitioning is intentionally a separate
// step; this function rejects a TypedProgram that contains another project.
[[nodiscard]] std::expected<BytecodeArtifact, BytecodeLinkInterfaceError>
buildBytecodeLinkableLibraryArtifact(const TypedProgram& typedProgram,
                                     BytecodeProgram program,
                                     std::uint32_t project = 0,
                                     BytecodeFileLimits limits = {}) noexcept;

} // namespace litrity
