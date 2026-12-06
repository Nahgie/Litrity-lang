#pragma once

#include "Runtime/PhysicalSize.h"
#include "Interop/NativeHeaderCheck.h"

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>
#include <limits>

namespace litrity::interop
{

// Compiler-owned declaration/type models. They contain no foreign frontend
// objects, addresses, process transport or public artifact format.
enum class NativeDeclarationKind : std::uint8_t
{
    Function,
    Method,
    FunctionTemplate,
    Record,
    Enum,
    Alias,
    Namespace,
    NamespaceAlias,
    Using,
    EnumConstant,
    Constructor,
    Destructor,
    Conversion,
    Field,
};

enum class NativeLanguageLinkage : std::uint8_t
{
    Unspecified,
    C,
    Cpp,
};

enum class NativeTypeKind : std::uint8_t
{
    Unknown,
    Void,
    Bool,
    SignedInteger,
    UnsignedInteger,
    Float,
    PlainChar,
    Pointer,
    LValueReference,
    RValueReference,
    Record,
    Enum,
    Function,
    Array,
    WideCharacter,
};

inline constexpr std::uint32_t kInvalidNativeTypeShape = std::numeric_limits<std::uint32_t>::max();

struct NativeTypeDescription
{
    NativeTypeKind kind = NativeTypeKind::Unknown;
    bool isConst = false;
    bool isVolatile = false;
    bool isPlainData = false;
    // An index into the owning snapshot's shapes, never a Clang pointer. The
    // scalar case has no shape storage; the index uses padding on qualified x64 builds.
    std::uint32_t shape = kInvalidNativeTypeShape;
    // Zero means no complete known layout. These are target evidence, never
    // permission to expose C/C++ record layout as a Litrity carrier.
    std::uint64_t size = 0;
    std::uint64_t alignment = 0;
    std::string spelling;
    std::string declarationIdentity;
    std::string pointeeSpelling;
};

enum class NativeTypeShapeKind : std::uint8_t
{
    Indirection,
    Array,
    Enum,
    Function,
};

struct NativeTypeShape
{
    NativeTypeShapeKind kind = NativeTypeShapeKind::Indirection;
    // Pointee, array element, enum underlying type, or function result.
    NativeTypeDescription element;
    // UINT64_MAX denotes a non-constant/incomplete array, not an inferred bound.
    std::uint64_t arrayExtent = std::numeric_limits<std::uint64_t>::max();
    std::uint32_t callingConvention = 0;
    bool variadic = false;
    std::vector<NativeTypeDescription> parameters;
};

enum class NativeMemberAccess : std::uint8_t
{
    Unspecified,
    Public,
    Protected,
    Private,
};

struct NativeDeclaration
{
    NativeDeclarationKind kind = NativeDeclarationKind::Function;
    std::string canonicalIdentity;
    // Semantic parent path, not textual replacement of header filenames/::.
    std::string qualifiedName;
    std::string mangledName;
    std::uint32_t callingConvention = 0;
    bool externalLinkage = false;
    bool variadic = false;
    bool isStaticMethod = false;
    bool isConstMethod = false;
    bool isUnion = false;
    bool isBitField = false;
    NativeMemberAccess access = NativeMemberAccess::Unspecified;
    NativeTypeDescription type;
    NativeTypeDescription result;
    std::vector<NativeTypeDescription> parameters;
    NativeLanguageLinkage languageLinkage = NativeLanguageLinkage::Unspecified;
};

struct NativeDeclarationSet
{
    std::vector<NativeDeclaration> declarations;
    std::vector<NativeTypeShape> shapes;
};

inline constexpr std::size_t kMaximumNativeDeclarations = runtime::physicalSizeLimit(std::uint64_t{65'536});
inline constexpr std::size_t kMaximumNativeParameters = 1024;
inline constexpr std::size_t kMaximumNativeStringBytes =
    ::litrity::runtime::physicalSizeLimit(std::uint64_t{1024} * 1024U);
inline constexpr std::size_t kMaximumNativeDeclarationBytes =
    ::litrity::runtime::physicalSizeLimit(std::uint64_t{16} * std::uint64_t{1024} * 1024U);
inline constexpr std::size_t kMaximumNativeTypeShapes = runtime::physicalSizeLimit(std::uint64_t{65'536});
inline constexpr std::size_t kMaximumNativeTypeDepth = 64;

// Check owned metadata before binding admission. Scalar-only models allocate
// no graph storage. Compound validation is O(nodes + edges), with bounded
// iterative depth and one compact memoization table; no serialized copy exists.
[[nodiscard]] std::expected<void, NativeHeaderError>
validateNativeDeclarations(const NativeDeclarationSet& declarations) noexcept;

} // namespace litrity::interop
