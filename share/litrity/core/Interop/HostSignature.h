#pragma once

#include "Runtime/PhysicalSize.h"
#include "Compiler/TypedIR.h"
#include "Runtime/ResourceAllocator.h"

#include <expected>
#include <limits>
#include <memory_resource>
#include <cstdint>

namespace litrity::interop
{
// Private parsed form of the C_INTEROP section 2 metadata key.
// This is not a new source/descriptor grammar, serialized layout or host ABI.
using HostTypeId = std::uint32_t;
inline constexpr HostTypeId kInvalidHostType = std::numeric_limits<std::uint32_t>::max();
enum class HostTypeKind : std::uint8_t
{
    Scalar,
    FixedArray,
    DynamicArray,
    Map,
    Nominal
};
enum class HostArgumentMode : std::uint8_t
{
    Value,
    MutableReference,
    ConstReference
};

struct HostSignatureType
{
    HostTypeKind kind = HostTypeKind::Scalar;
    ValueType scalar = ValueType::Invalid;
    HostTypeId first = kInvalidHostType;
    HostTypeId second = kInvalidHostType;
    std::uint64_t length = 0;
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
};

struct HostSignatureArgument
{
    HostArgumentMode mode = HostArgumentMode::Value;
    HostTypeId type = kInvalidHostType;
};

struct ParsedHostSignature
{
    explicit ParsedHostSignature(std::pmr::memory_resource* resource)
        : text(runtime::ResourceAllocator<char>(resource))
        , types(runtime::ResourceAllocator<HostSignatureType>(resource))
        , arguments(runtime::ResourceAllocator<HostSignatureArgument>(resource))
    {
    }

    runtime::ResourceString text;
    runtime::ResourceVector<HostSignatureType> types;
    runtime::ResourceVector<HostSignatureArgument> arguments;
    HostTypeId result = kInvalidHostType;
    std::uint32_t moduleEnd = 0;
    std::uint32_t callableBegin = 0;
    std::uint32_t callableEnd = 0;

    [[nodiscard]] std::string_view module() const noexcept
    {
        return std::string_view(text).substr(0, moduleEnd);
    }

    [[nodiscard]] std::string_view callable() const noexcept
    {
        return std::string_view(text).substr(callableBegin, callableEnd - callableBegin);
    }
};

struct HostSignatureLimits
{
    std::size_t maximumBytes = ::litrity::runtime::physicalSizeLimit(std::uint64_t{1024} * 1024U);
    std::uint32_t maximumTypes = 65536;
    std::uint32_t maximumArguments = 1024;
    std::pmr::memory_resource* memoryResource = std::pmr::get_default_resource();
};
enum class HostSignatureError : std::uint8_t
{
    InvalidSignature,
    ResourceLimit,
    OutOfMemory,
    InternalFailure
};
[[nodiscard]] bool isCanonicalHostIdentifier(std::string_view identifier) noexcept;
[[nodiscard]] bool isCanonicalHostProvider(std::string_view provider) noexcept;

// Validates the same grammar and limits as parsing without copying text or
// materializing nodes. The supplied resource is checked but never allocated.
[[nodiscard]] std::expected<void, HostSignatureError> validateHostSignature(std::string_view signature,
                                                                            HostSignatureLimits limits = {}) noexcept;

// Litrity module identity adds family-bearing container and closed library
// tokens. Selected C++ exports use these signatures for lookup, then separately
// validate supported boundary mappings. Foreign descriptors and Host bindings
// retain the host grammar. Module consumers independently rebuild the exact
// spelling from verified type metadata; only validation is needed here.
[[nodiscard]] std::expected<void, HostSignatureError> validateModuleSignature(std::string_view signature,
                                                                              HostSignatureLimits limits = {}) noexcept;

// Uses the same parser as isCanonicalHostSignature (which stays allocation-free).
// Nodes are postorder, own no pointers, and all text slices refer to owned text.
// Nominal tokens preserve provider/module/type spelling for later exact lookup;
// parsing alone does not validate a supplied module's nominal kind or layout.
[[nodiscard]] std::expected<ParsedHostSignature, HostSignatureError>
parseHostSignature(std::string_view signature, HostSignatureLimits limits = {}) noexcept;
}

namespace litrity
{
[[nodiscard]] bool isCanonicalHostSignature(std::string_view signature) noexcept;
}
