#pragma once

#include "Interop/NativeDeclarations.h"
#include "Interop/NativeConfiguration.h"
#include "Interop/NativeReturn.h"
#include "Runtime/ResourceAllocator.h"

#include <bitset>
#include <span>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace litrity::interop
{

enum class NativeValueType : std::uint8_t
{
    Void,
    Bool,
    I8,
    I16,
    I32,
    I64,
    U8,
    U16,
    U32,
    U64,
    F32,
    F64,
    // Source string; explicit call-borrowed, read-only UTF-8 with no embedded NUL.
    // Only private invocation carriers hold its process-local address.
    Utf8CString,
    // Counted UTF-8; embedded NUL is data, and its byte count is supplied by the compiler.
    Utf8Text,
    Utf16CString,
    Utf16Text,
    WideCString,
    WideText,
};

// Parameter-only reference tags retain the scalar kind in five low bits.
// Each access block admits only Bool..F64; unused combinations remain invalid.
inline constexpr std::uint8_t kNativeReferenceRead = 0x20;
inline constexpr std::uint8_t kNativeReferenceReadWrite = 0x40;
inline constexpr std::uint8_t kNativeReferenceWrite = 0x60;
inline constexpr std::uint8_t kNativeReferenceValueMask = 0x1F;
inline constexpr std::uint8_t kNativeBufferRead = 0x80;
inline constexpr std::uint8_t kNativeBufferReadWrite = 0xA0;
inline constexpr std::uint8_t kNativeBufferWrite = 0xC0;

[[nodiscard]] constexpr bool nativeBufferType(NativeValueType type) noexcept
{
    const auto tag = static_cast<std::uint8_t>(type);
    if (tag < kNativeBufferRead + static_cast<std::uint32_t>(NativeValueType::Bool) ||
        tag > kNativeBufferWrite + static_cast<std::uint32_t>(NativeValueType::F64))
    {
        return false;
    }
    const auto value = static_cast<std::uint32_t>(tag & kNativeReferenceValueMask);
    return value >= static_cast<std::uint32_t>(NativeValueType::Bool) &&
           value <= static_cast<std::uint32_t>(NativeValueType::F64);
}

[[nodiscard]] constexpr bool nativeReferenceType(NativeValueType type) noexcept
{
    const auto tag = static_cast<std::uint8_t>(type);
    // The three adjacent access blocks have identical scalar slots.
    // Reject ordinary scalar/text tags before inspecting those slots.
    if (tag < kNativeReferenceRead + static_cast<std::uint32_t>(NativeValueType::Bool) ||
        tag > kNativeReferenceWrite + static_cast<std::uint32_t>(NativeValueType::F64))
    {
        return false;
    }
    const auto value = static_cast<std::uint32_t>(tag & kNativeReferenceValueMask);
    return value >= static_cast<std::uint32_t>(NativeValueType::Bool) &&
           value <= static_cast<std::uint32_t>(NativeValueType::F64);
}

[[nodiscard]] constexpr NativeValueType nativeReferenceValueType(NativeValueType type) noexcept
{
    return static_cast<NativeValueType>(static_cast<std::uint8_t>(type) & kNativeReferenceValueMask);
}

[[nodiscard]] constexpr bool nativeBorrowedType(NativeValueType type) noexcept
{
    const auto tag = static_cast<std::uint8_t>(type);
    // All six reference/buffer access blocks admit the same scalar slots.
    if (tag < kNativeReferenceRead + static_cast<std::uint32_t>(NativeValueType::Bool) ||
        tag > kNativeBufferWrite + static_cast<std::uint32_t>(NativeValueType::F64))
    {
        return false;
    }
    const auto value = static_cast<std::uint32_t>(tag & kNativeReferenceValueMask);
    return value >= static_cast<std::uint32_t>(NativeValueType::Bool) &&
           value <= static_cast<std::uint32_t>(NativeValueType::F64);
}

[[nodiscard]] constexpr bool nativeBorrowedReadOnly(NativeValueType type) noexcept
{
    const std::uint8_t access = static_cast<std::uint8_t>(type) & ~kNativeReferenceValueMask;
    return access == kNativeReferenceRead || access == kNativeBufferRead;
}

[[nodiscard]] constexpr bool nativeReferenceReadOnly(NativeValueType type) noexcept
{
    return (static_cast<std::uint8_t>(type) & ~kNativeReferenceValueMask) == kNativeReferenceRead;
}

[[nodiscard]] constexpr std::string_view nativeReferenceElementSpelling(std::string_view spelling) noexcept
{
    if (!spelling.ends_with(" *") && !spelling.ends_with(" &"))
    {
        return {};
    }
    spelling.remove_suffix(2);
    if (spelling.starts_with("const "))
    {
        spelling.remove_prefix(6);
    }
    return spelling;
}

[[nodiscard]] constexpr bool nativeTextType(NativeValueType type) noexcept
{
    return type >= NativeValueType::Utf8CString && type <= NativeValueType::WideText;
}

[[nodiscard]] constexpr bool nativeReturnedTextType(NativeValueType type) noexcept
{
    return type >= NativeValueType::Utf8CString && type <= NativeValueType::Utf16Text;
}

[[nodiscard]] constexpr bool nativeTextConverted(NativeValueType type) noexcept
{
    return type >= NativeValueType::Utf16CString && type <= NativeValueType::WideText;
}

[[nodiscard]] constexpr bool nativeTextWide(NativeValueType type) noexcept
{
    return type == NativeValueType::WideCString || type == NativeValueType::WideText;
}

[[nodiscard]] constexpr bool nativeTextCounted(NativeValueType type) noexcept
{
    switch (type)
    {
    case NativeValueType::Utf8Text:
    case NativeValueType::Utf16Text:
    case NativeValueType::WideText:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] constexpr bool nativeCountedType(NativeValueType type) noexcept
{
    return nativeTextCounted(type) || nativeBufferType(type);
}

[[nodiscard]] constexpr std::string_view nativeTextSpelling(NativeValueType type) noexcept
{
    switch (type)
    {
    case NativeValueType::Utf8CString:
    case NativeValueType::Utf8Text:
        return "const char *";
    case NativeValueType::Utf16CString:
    case NativeValueType::Utf16Text:
        return "const char16_t *";
    case NativeValueType::WideCString:
    case NativeValueType::WideText:
        return "const wchar_t *";
    default:
        return {};
    }
}

enum class NativeBindingErrorKind : std::uint8_t
{
    InvalidMetadata,
    NotFound,
    TypeMismatch,
    Unsupported,
    Ambiguous,
    ConflictingDeclaration,
    ConflictingProvider,
    ResourceLimit,
    OutOfMemory,
    InternalFailure,
};

struct NativeBindingError
{
    NativeBindingErrorKind kind = NativeBindingErrorKind::InvalidMetadata;
    std::string detail;
    // Source ordinals for closure diagnostics; no borrowed pointers escape.
    std::size_t firstSource = std::numeric_limits<std::size_t>::max();
    std::size_t secondSource = std::numeric_limits<std::size_t>::max();
};

struct NativeConnection;
struct NativeConnectionParameter;

struct NativeBindingSource
{
    std::string_view provider;
    const NativeDeclarationSet* declarations = nullptr;
    bool registered = false;
    const NativeConnection* connection = nullptr;
    std::string_view target;
    // Caller-owned provenance key, never stored in the runtime binding.
    std::size_t sourceIndex = 0;
    NativeThreading threading = NativeThreading::Caller;
};

inline constexpr std::size_t kMaximumNativeBindingSources = 1024;
using NativeBindingSourceMask = std::bitset<kMaximumNativeBindingSources>;

struct NativeLengthParameter
{
    std::uint16_t position = 0; // Foreign parameter index.
    std::uint16_t source = 0;   // Source argument index.
    NativeValueType type = NativeValueType::Void;
    runtime::ResourceString nativeType;
    bool operator==(const NativeLengthParameter&) const = default;
};

struct NativeBinding
{
    runtime::ResourceString provider;
    runtime::ResourceString declarationIdentity;
    runtime::ResourceString qualifiedName;
    runtime::ResourceString symbol;
    NativeValueType result = NativeValueType::Void;
    // Only counted results name a foreign writable integer-reference parameter.
    std::uint32_t returnLengthParameter = std::numeric_limits<std::uint32_t>::max();
    runtime::ResourceVector<NativeValueType> parameters;
    // Whitelisted exact C/C++ builtin spellings, retained for compiler-owned
    // adapter signatures (e.g. long and int are distinct despite equal width).
    runtime::ResourceString nativeResult;
    runtime::ResourceVector<runtime::ResourceString> nativeParameters;
    // Sorted by foreign position; source parameters omit these compiler-supplied counts.
    runtime::ResourceVector<NativeLengthParameter> lengths;
    bool registered = false;
    // Clang C=1 or explicit Win64=10. Registered adapters use the host C ABI.
    std::uint8_t callingConvention = 1;
    NativeReturnOwnership returnOwnership = NativeReturnOwnership::None;
    std::uint32_t maximumReturnCodeUnits = 0;
    runtime::ResourceString target;
    runtime::ResourceString releaseName;
    NativeLanguageLinkage languageLinkage = NativeLanguageLinkage::Unspecified;
    NativeLanguageLinkage releaseLanguageLinkage = NativeLanguageLinkage::Unspecified;
    NativeThreading threading = NativeThreading::Caller;
    bool operator==(const NativeBinding&) const = default;
};

[[nodiscard]] std::span<const NativeConnectionParameter>
nativeParameterConnections(const NativeBindingSource& source, const NativeDeclaration& declaration) noexcept;
[[nodiscard]] NativeValueType nativeForeignParameterType(const NativeBinding& binding, std::size_t index) noexcept;

[[nodiscard]] constexpr std::uint64_t nativeLengthMaximum(NativeValueType type) noexcept
{
    using enum NativeValueType;
    switch (type)
    {
    case I8:
        return (+std::numeric_limits<std::int8_t>::max());
    case I16:
        return (+std::numeric_limits<std::int16_t>::max());
    case I32:
        return std::numeric_limits<std::int32_t>::max();
    case I64:
        return std::numeric_limits<std::int64_t>::max();
    case U8:
        return (+std::numeric_limits<std::uint8_t>::max());
    case U16:
        return (+std::numeric_limits<std::uint16_t>::max());
    case U32:
        return std::numeric_limits<std::uint32_t>::max();
    case U64:
        return std::numeric_limits<std::uint64_t>::max();
    default:
        return 0;
    }
}

[[nodiscard]] std::expected<NativeValueType, NativeBindingError> nativeScalarType(const NativeTypeDescription& type,
                                                                                  bool allowVoid) noexcept;
[[nodiscard]] std::expected<NativeValueType, NativeBindingError> nativeParameterType(
    const NativeBindingSource& source, const NativeDeclaration& declaration, std::size_t index) noexcept;
[[nodiscard]] std::expected<void, NativeBindingError> validateNativeBinding(const NativeBinding& binding) noexcept;
// Exact typed overload resolution. Conversion/ranking is a frontend concern;
// this layer never falls back to C++ implicit conversions, pointer guesses or
// listing order. Same declaration identity can be repeated, not re-provided.
[[nodiscard]] std::expected<NativeBinding, NativeBindingError>
resolveNativeBinding(std::span<const NativeBindingSource> sources,
                     std::string_view qualifiedName,
                     std::span<const NativeValueType> arguments,
                     NativeBindingSourceMask* matchedSources = nullptr) noexcept;

// Validate the complete selected project closure without widening module
// visibility. Equivalent declarations may have separate project providers;
// their metadata must agree and their runtime ownership remains independent.
[[nodiscard]] std::expected<void, NativeBindingError>
validateNativeClosure(std::span<const NativeBindingSource> sources) noexcept;

// Cross-record checks after individual metadata admission. Scratch uses the
// caller's bounded resource; indices are diagnostic-only and never relocated here.
[[nodiscard]] std::expected<void, NativeBindingError>
validateNativeBindingConsistency(std::span<const NativeBinding> bindings,
                                 std::pmr::memory_resource* resource = std::pmr::get_default_resource()) noexcept;

// Conservative comparison work bound for individually admitted metadata.
[[nodiscard]] std::uint64_t nativeBindingConsistencyWork(std::span<const NativeBinding> bindings) noexcept;

// Metadata remains portable; executable attachment additionally checks the target ABI.
} // namespace litrity::interop
