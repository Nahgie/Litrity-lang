#pragma once

#include "Runtime/PhysicalSize.h"

#include "Compiler/TypedIR.h"
#include "Runtime/OperationFailure.h"

#include <expected>
#include <memory_resource>
#include <cstdint>

namespace litrity
{
// Shared source interface metadata, independent of opcodes and .litb layout.
enum class PublicNominalKind : std::uint8_t
{
    Enum = 1,
    FlagsEnum = 2,
    Struct = 3,
};

enum class PublicFunctionKind : std::uint8_t
{
    Free = 1,
    StaticMethod = 2,
    MutableInstanceMethod = 3,
    ConstInstanceMethod = 4,
};

enum class PublicArgumentMode : std::uint8_t
{
    Value = 1,
    MutableReference = 2,
    ConstReference = 3,
    MutableReceiver = 4,
    ConstReceiver = 5,
};

// Stable source identity for a nominal type referenced by the host-callable
// surface. The provider is the manifest project/unit name, never an include
// alias. typeId addresses enumTypes or structTypes according to kind.
struct PublicNominalType
{
    PublicNominalKind kind = PublicNominalKind::Enum;
    std::uint32_t typeId = 0xffffffffU;
    runtime::ResourceString provider;
    runtime::ResourceString module;
    runtime::ResourceString name;
    // Declaration-order ASCII names, each terminated by NUL. Types/domains
    // remain in the type schema; both parts are required for cross-module use.
    runtime::ResourceString memberNames;
    bool hasMemberNames = false; // Legacy section 1.0 did not carry names.
};

// Invocation carriers contain the logical target type. Reference/receiver
// modes describe the temporary borrow applied to that carrier; they do not
// expose a storable reference value through the module boundary.
struct PublicArgument
{
    PublicArgumentMode mode = PublicArgumentMode::Value;
    IrTypeMetadata type;
};

struct PublicFunction
{
    runtime::ResourceString canonicalSignature;
    IrFunctionId function = kInvalidIrFunctionId;
    IrStructId ownerStruct = kInvalidIrStructId;
    PublicFunctionKind kind = PublicFunctionKind::Free;
    FunctionKind executionKind = FunctionKind::Ordinary;
    IrTypeMetadata returnType{.type = ValueType::Void};
    // Instance receivers, when present, are the first invocation argument.
    // They are intentionally absent from canonicalSignature's parameter list.
    runtime::ResourceVector<PublicArgument> arguments;
};

struct PublicInterface
{
    explicit PublicInterface(std::pmr::memory_resource* resource)
        : nominalTypes(runtime::ResourceAllocator<PublicNominalType>{resource})
        , functions(runtime::ResourceAllocator<PublicFunction>{resource})
    {
    }

    runtime::ResourceVector<PublicNominalType> nominalTypes;
    runtime::ResourceVector<PublicFunction> functions;
};
enum class PublicInterfaceErrorKind : std::uint8_t
{
    InvalidMetadata,
    ResourceLimit,
    OutOfMemory,
    InternalFailure
};

struct PublicInterfaceError
{
    PublicInterfaceErrorKind kind;
    const char* message;
    IrFunctionId function = kInvalidIrFunctionId;
};

[[nodiscard]] inline PublicInterfaceError publicInterfaceFailure(const runtime::OperationFailure& failure) noexcept
{
    switch (failure.kind)
    {
    case runtime::OperationFailureKind::OutOfMemory:
        return {PublicInterfaceErrorKind::OutOfMemory, failure.message};
    case runtime::OperationFailureKind::ResourceLimit:
        return {PublicInterfaceErrorKind::ResourceLimit, failure.message};
    default:
        return {PublicInterfaceErrorKind::InternalFailure, failure.message};
    }
}

struct PublicInterfaceLimits
{
    std::size_t maximumBytes = runtime::physicalSizeLimit(std::uint64_t{16} * 1024U * 1024U);
    std::uint64_t maximumWork = std::uint64_t{4} * 1024U * 1024U;
};

// Constructed directly from verified Typed IR. Root ownership and recursive
// nominal visibility are shared by bytecode and explicit C++ interface selection.
[[nodiscard]] std::expected<PublicInterface, PublicInterfaceError>
buildPublicInterface(const TypedProgram& program,
                     std::uint32_t rootProject = 0,
                     std::pmr::memory_resource* resource = std::pmr::get_default_resource(),
                     PublicInterfaceLimits limits = {}) noexcept;
}
