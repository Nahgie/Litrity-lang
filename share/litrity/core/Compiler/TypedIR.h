#pragma once

#include "Runtime/LibraryType.h"

#include "Compiler/SourceManager.h"
#include "Compiler/InternIndex.h"
#include "Compiler/FunctionKind.h"
#include "Runtime/ContainerKind.h"
#include "Runtime/ContainerOperation.h"
#include "Interop/NativeBindings.h"
#include "Interop/NativeConfiguration.h"
#include "Interop/HostEffects.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <memory_resource>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace litrity
{

// A bounded concat plan can name each of its fields with one byte.
inline constexpr std::uint32_t kMaxStringConcatParts = 256;

enum class ValueType : std::uint8_t
{
    Invalid,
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
    Char,
    String,
    StringBytesView,
    StringCodepointsView,
    Struct,
    FixedArray,
    DynamicArray,
    Container,
    Reference,
    StringGraphemesView,
    // Compiler-owned local cursor; forbidden in source and stored/public types.
    ContainerCursor,
};

[[nodiscard]] constexpr bool isStringViewType(ValueType type) noexcept
{
    return type == ValueType::StringBytesView || type == ValueType::StringCodepointsView ||
           type == ValueType::StringGraphemesView;
}

[[nodiscard]] std::string_view valueTypeName(ValueType type) noexcept;
[[nodiscard]] bool isSignedIntegerType(ValueType type) noexcept;
[[nodiscard]] bool isUnsignedIntegerType(ValueType type) noexcept;
[[nodiscard]] bool isIntegerType(ValueType type) noexcept;
[[nodiscard]] bool isFloatingType(ValueType type) noexcept;
[[nodiscard]] std::uint32_t integerBitWidth(ValueType type) noexcept;
[[nodiscard]] std::int64_t signedIntegerMinimum(ValueType type) noexcept;
[[nodiscard]] std::int64_t signedIntegerMaximum(ValueType type) noexcept;
[[nodiscard]] std::uint64_t unsignedIntegerMaximum(ValueType type) noexcept;

using IrRegister = std::uint32_t;
using IrBlockId = std::uint32_t;
using IrInstructionId = std::uint32_t;
using IrFunctionId = std::uint32_t;
using IrGlobalId = std::uint32_t;
using IrStringId = std::uint32_t;
using IrEnumId = std::uint32_t;
using IrStructId = std::uint32_t;
using IrArrayId = std::uint32_t;
using IrContainerId = std::uint32_t;
using IrReferenceId = std::uint32_t;
using IrOperationId = std::uint32_t;
using IrNativeHeaderId = std::uint32_t;

inline constexpr IrRegister kInvalidIrRegister = static_cast<IrRegister>(-1);
inline constexpr IrBlockId kInvalidIrBlockId = static_cast<IrBlockId>(-1);
inline constexpr IrInstructionId kInvalidIrInstructionId = static_cast<IrInstructionId>(-1);
inline constexpr IrFunctionId kInvalidIrFunctionId = static_cast<IrFunctionId>(-1);
inline constexpr IrNativeHeaderId kInvalidIrNativeHeaderId = static_cast<IrNativeHeaderId>(-1);
inline constexpr IrGlobalId kInvalidIrGlobalId = static_cast<IrGlobalId>(-1);
inline constexpr IrStringId kInvalidIrStringId = static_cast<IrStringId>(-1);
inline constexpr IrEnumId kInvalidIrEnumId = static_cast<IrEnumId>(-1);
inline constexpr IrStructId kInvalidIrStructId = static_cast<IrStructId>(-1);
inline constexpr IrArrayId kInvalidIrArrayId = static_cast<IrArrayId>(-1);
inline constexpr IrContainerId kInvalidIrContainerId = static_cast<IrContainerId>(-1);
inline constexpr IrReferenceId kInvalidIrReferenceId = static_cast<IrReferenceId>(-1);
inline constexpr IrOperationId kInvalidIrOperationId = static_cast<IrOperationId>(-1);

enum class IrOpcode : std::uint8_t
{
    LoadI32,
    LoadBool,
    LoadFloat,
    LoadChar,
    LoadString,
    Move,
    LoadGlobal,
    StoreGlobal,

    AddI32Checked,
    SubtractI32Checked,
    MultiplyI32Checked,
    DivideI32Checked,
    RemainderI32Checked,
    NegateI32Checked,
    BitwiseAndI32,
    BitwiseOrI32,
    BitwiseXorI32,
    BitwiseNotI32,
    ShiftLeftChecked,
    ShiftRightChecked,
    ConvertIntegerChecked,
    ConvertNumericChecked,
    ConvertCharChecked,
    ValidateEnum,
    MakeStruct,
    LoadStructField,
    StoreStructField,
    MakeArray,
    LoadArrayElement,
    StoreArrayElement,
    ConvertArray,
    ArrayLength,
    ArrayCapacity,
    ArrayPush,
    ArrayPop,
    ArrayRemove,
    ArrayResize,
    ArrayReserve,
    ArrayClear,
    MakeMap,
    LoadMapValue,
    StoreMapValue,
    MapLength,
    MapContains,
    MapTryGet,
    MapRemove,
    MapClear,
    LoadMapKeyAt,
    LoadMapValueAt,
    MakeReference,
    LoadReference,
    StoreReference,
    ReferenceArrayElement,
    ReferenceStructField,

    AddFloat,
    SubtractFloat,
    MultiplyFloat,
    DivideFloat,
    NegateFloat,
    FloatFloor,
    FloatCeil,
    FloatTruncate,
    FloatRoundTiesToEven,
    FloatRoundTiesAwayFromZero,
    EqualFloat,
    FloatIsNaN,
    FloatIsFinite,
    FloatIsInfinity,
    FloatTryFromIntegerExact,

    ConcatString,
    ScalarToString,
    ConcatStrings,
    StringFormat,
    StringContains,
    StringStartsWith,
    StringEndsWith,
    StringTrim,
    StringTrimStart,
    StringTrimEnd,
    MakeStringBytesView,
    MakeStringCodepointsView,
    StringViewLength,
    StringViewIndex,

    EqualI32,
    NotEqualI32,
    LessI32,
    LessEqualI32,
    GreaterI32,
    GreaterEqualI32,
    LessFloat,
    LessEqualFloat,
    GreaterFloat,
    GreaterEqualFloat,
    EqualChar,
    NotEqualChar,
    LessChar,
    LessEqualChar,
    GreaterChar,
    GreaterEqualChar,
    EqualString,
    NotEqualString,
    LessString,
    LessEqualString,
    GreaterString,
    GreaterEqualString,
    EqualBool,
    NotEqualBool,
    NotBool,

    Jump,
    JumpIfFalse,
    Call,
    Assert,
    Return,
    NativeCall,
    FloatApproxEqual,
    StringReplace,
    StringReplaceFirst,
    StringCodepointNext,
    StringViewSubstring,
    StringViewFind,
    StringViewFindLast,
    StringSplit,
    StringToUpper,
    StringToLower,
    UnicodeNormalizeNfc,
    UnicodeNormalizeNfd,
    UnicodeIsNormalizedNfc,
    UnicodeIsNormalizedNfd,
    MakeStringGraphemesView,
    StringGraphemeNext,
    HostCall,
    CreateOperation,
    SpawnOperation,
    AwaitOperation,
    AwaitAll,
    YieldTask,
    GeneratorCreate,
    GeneratorNext,
    GeneratorYield,
    GeneratorClose,
    OperationScopeEnd,
    MakeContainer,
    ContainerCall,
    ReferenceContainerElement,
    ContainerCursorBegin,
    ContainerCursorNext,
    ContainerCursorRead,
    ContainerCursorReference,
    ContainerCursorEnd,
    EndValueLifetime,
    LoadReferenceFieldPath,
    LibraryCall,
    Count,
};

struct IrFieldPathStep
{
    std::uint32_t fieldIndex = 0;
    SourceId sourceId = kInvalidSourceId;
    std::size_t beginOffset = 0;
    std::size_t endOffset = 0;

    IrFieldPathStep() = default;

    IrFieldPathStep(std::uint32_t index, SourceRange source) noexcept
        : fieldIndex(index)
        , sourceId(source.sourceId)
        , beginOffset(source.beginOffset)
        , endOffset(source.endOffset)
    {
    }

    [[nodiscard]] SourceRange range() const noexcept
    {
        return {.sourceId = sourceId, .beginOffset = beginOffset, .endOffset = endOffset};
    }
};

// Loan values carry lexical exclusion. Locators are compiler-internal paths
// whose restricted uses and conflicts with loans are independently verified.
enum class ReferenceRole : std::uint8_t
{
    Loan,
    Locator,
};

template <class Opcode> [[nodiscard]] constexpr bool isReferenceDefinition(Opcode opcode) noexcept
{
    switch (opcode)
    {
    case Opcode::MakeReference:
    case Opcode::ReferenceArrayElement:
    case Opcode::ReferenceStructField:
    case Opcode::ReferenceContainerElement:
    case Opcode::ContainerCursorReference:
        return true;
    default:
        return false;
    }
}

template <class Opcode> [[nodiscard]] constexpr bool validReferenceRole(Opcode opcode, ReferenceRole role) noexcept
{
    return role == ReferenceRole::Loan || (role == ReferenceRole::Locator && isReferenceDefinition(opcode));
}

struct IrInstruction
{
    IrOpcode opcode = IrOpcode::LoadI32;
    ReferenceRole referenceRole = ReferenceRole::Loan;
    SourceRange range;
    IrInstructionId next = kInvalidIrInstructionId;
    IrRegister result = kInvalidIrRegister;
    IrRegister first = kInvalidIrRegister;
    IrRegister second = kInvalidIrRegister;
    IrRegister third = kInvalidIrRegister;
    std::int64_t immediate = 0;
    std::uint64_t unsignedImmediate = 0;
    double floatImmediate = 0.0;
    IrStringId stringConstant = kInvalidIrStringId;
    IrEnumId enumType = kInvalidIrEnumId;
    IrStructId structType = kInvalidIrStructId;
    IrArrayId arrayType = kInvalidIrArrayId;
    IrContainerId containerType = kInvalidIrContainerId;
    IrReferenceId referenceType = kInvalidIrReferenceId;
    std::uint32_t fieldIndex = 0;
    IrBlockId target = kInvalidIrBlockId;
    IrFunctionId callee = kInvalidIrFunctionId;
    IrGlobalId global = kInvalidIrGlobalId;
    std::uint32_t argumentOffset = 0;
    std::uint32_t argumentCount = 0;
    // Opaque operations never occupy ordinary value registers or containers.
    IrOperationId operation = kInvalidIrOperationId;
};

struct IrEnumType
{
    std::string_view name;
    ValueType underlyingType = ValueType::Invalid;
    std::uint32_t valueOffset = 0;
    std::uint32_t valueCount = 0;
    std::uint64_t knownBits = 0;
    bool isFlags = false;
    runtime::LibraryEnumKind libraryKind = runtime::LibraryEnumKind::None;
};

struct IrTypeMetadata
{
    ValueType type = ValueType::Invalid;
    IrEnumId enumType = kInvalidIrEnumId;
    IrStructId structType = kInvalidIrStructId;
    IrArrayId arrayType = kInvalidIrArrayId;
    IrContainerId containerType = kInvalidIrContainerId;
    IrReferenceId referenceType = kInvalidIrReferenceId;
    bool operator==(const IrTypeMetadata&) const = default;
};

struct IrStructType
{
    std::string_view name;
    std::uint32_t fieldOffset = 0;
    std::uint32_t fieldCount = 0;
    interop::HostObjectType hostObject;
    runtime::LibraryStructKind libraryKind = runtime::LibraryStructKind::None;
};

// Exact compiler-owned host import. Type IDs refer to this program; source
// projection and registration identity are deliberately separate from code IDs.
struct IrHostBinding
{
    explicit IrHostBinding(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
        : provider(runtime::ResourceAllocator<char>(resource))
        , signature(runtime::ResourceAllocator<char>(resource))
        , parameters(runtime::ResourceAllocator<IrTypeMetadata>(resource))
    {
    }

    runtime::ResourceString provider;
    runtime::ResourceString signature;
    runtime::ResourceVector<IrTypeMetadata> parameters;
    IrTypeMetadata result{.type = ValueType::Void};
    std::uint32_t effects = 0;
    interop::HostExecutor executor = interop::HostExecutor::Caller;
    bool operator==(const IrHostBinding&) const = default;
};

struct IrArrayType
{
    IrTypeMetadata element;
    std::uint64_t length = 0;
    bool dynamic = false;
};

struct IrContainerType
{
    ContainerKind kind = ContainerKind::Invalid;
    // Maps have a key; every family stores its element/mapped type in value.
    IrTypeMetadata key;
    IrTypeMetadata value;
};

struct IrReferenceType
{
    IrTypeMetadata target;
    bool readOnly = false;
};

struct IrBlock
{
    IrInstructionId firstInstruction = kInvalidIrInstructionId;
    IrInstructionId lastInstruction = kInvalidIrInstructionId;
    bool reachable = false;
    bool terminated = false;
};

struct IrFunction
{
    std::string_view name;
    SourceRange range;
    IrBlockId entryBlock = kInvalidIrBlockId;
    IrBlockId firstBlock = kInvalidIrBlockId;
    std::uint32_t blockCount = 0;
    IrRegister firstRegister = kInvalidIrRegister;
    std::uint32_t registerCount = 0;
    ValueType returnType = ValueType::Void;
    IrEnumId returnEnumType = kInvalidIrEnumId;
    IrStructId returnStructType = kInvalidIrStructId;
    IrArrayId returnArrayType = kInvalidIrArrayId;
    IrContainerId returnContainerType = kInvalidIrContainerId;
    std::uint32_t parameterOffset = 0;
    std::uint32_t parameterCount = 0;
    // Build-only source module ownership. This is used to partition one
    // semantically analysed dependency closure into disjoint link units.
    std::uint32_t module = 0;
    bool isEntry = false;
    bool isInitializer = false;
    FunctionKind kind = FunctionKind::Ordinary;
};

struct IrOperation
{
    IrFunctionId owner = kInvalidIrFunctionId;
    IrFunctionId callee = kInvalidIrFunctionId;
    SourceRange range;
};

// A resume identity uses IR indices, never a pointer into movable VM storage.
// Cleanup candidates are guarded by each frame's operation state at runtime.
// GeneratorYield retains live-out values; other suspension sites retain the
// inputs needed to retry the instruction as well as values used afterward.
struct IrSuspension
{
    IrFunctionId owner = kInvalidIrFunctionId;
    IrInstructionId instruction = kInvalidIrInstructionId;
    IrInstructionId resume = kInvalidIrInstructionId;
    std::uint32_t liveOffset = 0;
    std::uint32_t liveCount = 0;
    std::uint32_t cleanupOffset = 0;
    std::uint32_t cleanupCount = 0;
};

struct IrDebugVariable
{
    IrRegister reg = kInvalidIrRegister;
    std::string_view name;
    SourceRange range;
    IrTypeMetadata type;
    bool parameter = false;
};

// Build-only source identity retained beside executable Typed IR. This is not
// part of the language ABI; it lets the bytecode artifact builder emit exact
// format-1.1 interfaces without reconstructing names from lowered bytecode.
struct IrLinkNamedType
{
    std::string_view name;
    IrTypeMetadata type;
};

struct IrLinkEnumMember
{
    std::string_view name;
    std::uint64_t value = 0;
};

struct IrLinkModule
{
    std::string_view name;
    std::string_view provider;
    std::uint32_t project = 0;
};

struct IrLinkProjectDependency
{
    std::uint32_t consumerProject = 0;
    std::uint32_t providerProject = 0;
};

struct IrLinkFunction
{
    IrFunctionId function = kInvalidIrFunctionId;
    std::uint32_t module = 0;
    IrTypeMetadata returnType;
    IrStructId ownerStruct = kInvalidIrStructId;
    std::uint32_t parameterOffset = 0;
    std::uint32_t parameterCount = 0;
    bool isGlobal = false;
    bool isStaticMethod = false;
    bool isConstMethod = false;
};

struct IrLinkGlobal
{
    IrGlobalId global = kInvalidIrGlobalId;
    std::uint32_t module = 0;
    std::string_view name;
    IrTypeMetadata type;
    bool isGlobal = false;
    bool isConstant = false;
};

struct IrLinkEnum
{
    IrEnumId type = kInvalidIrEnumId;
    std::uint32_t module = 0;
    std::string_view name;
    std::uint32_t memberOffset = 0;
    std::uint32_t memberCount = 0;
    // Source-level nominal visibility retained for link-interface emission.
    bool isGlobal = false;
};

struct IrLinkStruct
{
    IrStructId type = kInvalidIrStructId;
    std::uint32_t module = 0;
    std::string_view name;
    std::uint32_t fieldOffset = 0;
    std::uint32_t fieldCount = 0;
    // Source-level nominal visibility retained for link-interface emission.
    bool isGlobal = false;
    // Generated host types retain their descriptor provider, independently of
    // the importing source project's module provider.
    std::string_view provider;
};

struct IrNativeHeader
{
    std::string_view provider;
    std::string_view include;
    IrNativeHeaderId id = kInvalidIrNativeHeaderId;
};

struct IrNativeBindingHeader
{
    std::uint32_t binding = 0;
    IrNativeHeaderId header = kInvalidIrNativeHeaderId;
};

enum class IntegerOverflowMode : std::uint8_t
{
    Checked,
    Wrapping,
};

class TypedProgram
{
public:
    TypedProgram()
        : TypedProgram(IntegerOverflowMode::Checked)
    {
    }

    explicit TypedProgram(IntegerOverflowMode integerOverflowMode)
        : integerOverflowMode_(integerOverflowMode)
        , instructions_(std::size_t{0}, std::pmr::get_default_resource())
        , blocks_(std::size_t{0}, &arena_)
        , registers_(std::size_t{0}, std::pmr::get_default_resource())
        , extendedRegisterTypes_(std::size_t{0}, &arena_)
        , functionNames_(&arena_)
        , functions_(std::size_t{0}, &arena_)
        , parameterRegisters_(std::size_t{0}, &arena_)
        , callArguments_(std::size_t{0}, &arena_)
        , fieldPathSteps_(std::size_t{0}, &arena_)
        , globalTypes_(std::size_t{0}, &arena_)
        , globalEnumTypes_(std::size_t{0}, &arena_)
        , stringConstants_(std::size_t{0}, &arena_)
        , enumTypeNames_(&arena_)
        , enumTypes_(std::size_t{0}, &arena_)
        , enumValues_(std::size_t{0}, &arena_)
        , globalStructTypes_(std::size_t{0}, &arena_)
        , structTypeNames_(&arena_)
        , structTypes_(std::size_t{0}, &arena_)
        , structFieldTypes_(std::size_t{0}, &arena_)
        , globalArrayTypes_(std::size_t{0}, &arena_)
        , arrayTypes_(std::size_t{0}, &arena_)
        , globalContainerTypes_(std::size_t{0}, &arena_)
        , containerTypes_(std::size_t{0}, &arena_)
        , globalReferenceTypes_(std::size_t{0}, &arena_)
        , referenceTypes_(std::size_t{0}, &arena_)
        , debugVariableNames_(&arena_)
        , debugVariables_(std::size_t{0}, &arena_)
        , linkNames_(&arena_)
        , linkModules_(std::size_t{0}, &arena_)
        , linkProjectDependencies_(std::size_t{0}, &arena_)
        , linkFunctions_(std::size_t{0}, &arena_)
        , linkFunctionParameters_(std::size_t{0}, &arena_)
        , linkGlobals_(std::size_t{0}, &arena_)
        , linkEnums_(std::size_t{0}, &arena_)
        , linkEnumMembers_(std::size_t{0}, &arena_)
        , linkStructs_(std::size_t{0}, &arena_)
        , linkStructFields_(std::size_t{0}, &arena_)
        , nativeHeaders_(std::size_t{0}, &arena_)
        , nativeBindingFirstHeaders_(std::size_t{0}, &arena_)
        , nativeBindingExtraHeaders_(std::size_t{0}, &arena_)
        , hostBindings_(std::size_t{0}, &arena_)
        , operations_(std::size_t{0}, &arena_)
        , operationArguments_(std::size_t{0}, &arena_)
        , suspensions_(std::size_t{0}, &arena_)
        , suspensionRegisters_(std::size_t{0}, &arena_)
        , suspensionCleanup_(std::size_t{0}, &arena_)
    {
    }

    TypedProgram(const TypedProgram&) = delete;
    TypedProgram& operator=(const TypedProgram&) = delete;

    // Selected before analysis: folded constants and emitted arithmetic must
    // share one policy, independently of the compiler executable's build flags.
    [[nodiscard]] IntegerOverflowMode integerOverflowMode() const noexcept
    {
        return integerOverflowMode_;
    }

    IrBlockId addBlock(bool reachable = false);
    IrRegister addRegister(ValueType type);
    IrRegister addRegister(ValueType type,
                           IrStructId structType,
                           IrArrayId arrayType = kInvalidIrArrayId,
                           IrContainerId containerType = kInvalidIrContainerId,
                           IrReferenceId referenceType = kInvalidIrReferenceId,
                           IrEnumId enumType = kInvalidIrEnumId);
    // Finalize a reserved register's built-in type before emitting its uses.
    void setRegisterType(IrRegister id, ValueType type);
    IrInstructionId append(IrBlockId blockId, IrInstruction instruction);
    void reserveAdditionalInstructions(std::size_t count);
    void markReachable(IrBlockId blockId);

    IrFunctionId addFunction(IrFunction function);
    std::uint32_t addNativeBinding(interop::NativeBinding binding);
    IrNativeHeaderId addNativeHeader(std::string_view provider, std::string_view include);
    void addNativeBindingHeader(std::uint32_t binding, IrNativeHeaderId header);
    std::uint32_t addHostBinding(const IrHostBinding& binding);

    [[nodiscard]] const std::pmr::vector<IrHostBinding>& hostBindings() const noexcept
    {
        return hostBindings_;
    }

    [[nodiscard]] const std::vector<interop::NativeBinding>& nativeBindings() const noexcept
    {
        return nativeBindings_;
    }

    // Source-only closure: providers are project-qualified and paths are
    // declaration-relative resolved paths. Move ownership once after analysis.
    void setNativeConfigurations(std::vector<interop::NativeHeaderConfiguration> headers) noexcept
    {
        nativeConfigurations_ = std::move(headers);
    }

    [[nodiscard]] std::span<const interop::NativeHeaderConfiguration> nativeConfigurations() const noexcept
    {
        return nativeConfigurations_;
    }

    // Compiler-only provenance; owns each required header once and stays sorted
    // by provider/include. It does not enter VM artifacts or executable bindings.
    [[nodiscard]] std::span<const IrNativeHeader> nativeHeaders() const noexcept
    {
        return nativeHeaders_;
    }

    // A sole header is implicit. With multiple headers, the primary IDs stop
    // at the last assigned binding. Unassigned trailing bindings have no origin.
    [[nodiscard]] IrNativeHeaderId nativeBindingHeader(std::uint32_t binding) const noexcept
    {
        if (binding >= nativeBindings_.size())
        {
            return kInvalidIrNativeHeaderId;
        }
        switch (nativeHeaders_.size())
        {
        case 0:
            return kInvalidIrNativeHeaderId;
        case 1:
            return IrNativeHeaderId{0};
        default:
            return binding < nativeBindingFirstHeaders_.size() ? nativeBindingFirstHeaders_[binding]
                                                               : kInvalidIrNativeHeaderId;
        }
    }

    [[nodiscard]] std::span<const IrNativeBindingHeader> nativeBindingExtraHeaders() const noexcept
    {
        return nativeBindingExtraHeaders_;
    }

    void setFunction(IrFunctionId id, const IrFunction& function);
    std::uint32_t appendParameterRegister(IrRegister reg);
    std::uint32_t appendCallArguments(std::span<const IrRegister> arguments);

    void reserveAdditionalCallArguments(std::size_t count)
    {
        // Superseded storage stays in the arena. Skip small extensions of a large table.
        const auto spare = callArguments_.capacity() - callArguments_.size();
        if (count > spare && count - spare >= callArguments_.capacity() / 2 &&
            count <= callArguments_.max_size() - callArguments_.size())
        {
            callArguments_.reserve(callArguments_.size() + count);
        }
    }

    template <typename RegisterAt> std::uint32_t appendProjectedCallArguments(std::size_t count, RegisterAt registerAt)
    {
        const auto offset = static_cast<std::uint32_t>(callArguments_.size());
        callArguments_.append_range(std::views::iota(std::size_t{0}, count) | std::views::transform(registerAt));
        return offset;
    }

    std::uint32_t appendFieldPathStep(IrFieldPathStep step);

    std::uint32_t appendCallArguments(std::initializer_list<IrRegister> arguments)
    {
        return appendCallArguments(std::span<const IrRegister>(arguments.begin(), arguments.size()));
    }

    IrOperationId addOperation(IrOperation operation);
    std::uint32_t appendOperationArguments(std::span<const IrOperationId> operations);

    [[nodiscard]] const IrOperation& operation(IrOperationId id) const
    {
        return operations_[id];
    }

    [[nodiscard]] IrOperationId operationArgument(std::uint32_t index) const
    {
        return operationArguments_[index];
    }

    [[nodiscard]] std::size_t operationCount() const noexcept
    {
        return operations_.size();
    }

    [[nodiscard]] std::size_t operationArgumentCount() const noexcept
    {
        return operationArguments_.size();
    }

    [[nodiscard]] bool requiresConcurrency() const noexcept;
    void
    addSuspension(IrSuspension suspension, std::span<const IrRegister> live, std::span<const IrOperationId> cleanup);

    [[nodiscard]] const IrSuspension& suspension(std::size_t index) const
    {
        return suspensions_[index];
    }

    [[nodiscard]] IrRegister suspensionRegister(std::size_t index) const
    {
        return suspensionRegisters_[index];
    }

    [[nodiscard]] IrOperationId suspensionCleanup(std::size_t index) const
    {
        return suspensionCleanup_[index];
    }

    [[nodiscard]] std::size_t suspensionCount() const noexcept
    {
        return suspensions_.size();
    }

    [[nodiscard]] std::size_t suspensionRegisterCount() const noexcept
    {
        return suspensionRegisters_.size();
    }

    [[nodiscard]] std::size_t suspensionCleanupCount() const noexcept
    {
        return suspensionCleanup_.size();
    }

    IrGlobalId addGlobal(ValueType type,
                         IrStructId structType = kInvalidIrStructId,
                         IrArrayId arrayType = kInvalidIrArrayId,
                         IrContainerId containerType = kInvalidIrContainerId,
                         IrReferenceId referenceType = kInvalidIrReferenceId,
                         IrEnumId enumType = kInvalidIrEnumId);
    IrStringId addStringConstant(std::string_view value);
    IrEnumId addEnumType(std::string_view name,
                         ValueType underlyingType,
                         bool isFlags,
                         const std::vector<std::uint64_t>& values,
                         std::uint64_t knownBits,
                         runtime::LibraryEnumKind libraryKind = runtime::LibraryEnumKind::None);
    IrStructId addStructType(std::string_view name,
                             const std::vector<IrTypeMetadata>& fields,
                             interop::HostObjectType hostObject = {},
                             runtime::LibraryStructKind libraryKind = runtime::LibraryStructKind::None);
    IrArrayId addArrayType(IrTypeMetadata element, std::uint64_t length, bool dynamic);
    IrContainerId addContainerType(ContainerKind kind, IrTypeMetadata key, IrTypeMetadata value);
    IrReferenceId addReferenceType(IrTypeMetadata target, bool readOnly);
    void
    addDebugVariable(IrRegister reg, std::string_view name, SourceRange range, IrTypeMetadata type, bool parameter);
    void addLinkModule(std::string_view name, std::string_view provider, std::uint32_t project);
    void addLinkProjectDependency(std::uint32_t consumerProject, std::uint32_t providerProject);
    void addLinkFunction(IrLinkFunction function, std::span<const IrLinkNamedType> parameters);
    void addLinkGlobal(IrLinkGlobal global);
    void addLinkEnum(IrLinkEnum type, std::span<const IrLinkEnumMember> members);
    void addLinkStruct(IrLinkStruct type, std::span<const IrLinkNamedType> fields);

    [[nodiscard]] const IrFunction& function(IrFunctionId id) const;
    [[nodiscard]] IrRegister parameterRegister(std::uint32_t index) const;
    [[nodiscard]] IrRegister callArgument(std::uint32_t index) const;

    [[nodiscard]] std::span<const IrRegister> callArguments() const noexcept
    {
        return callArguments_;
    }

    [[nodiscard]] const IrFieldPathStep& fieldPathStep(std::uint32_t index) const;
    [[nodiscard]] const IrBlock& block(IrBlockId id) const;
    [[nodiscard]] IrBlock& block(IrBlockId id);
    [[nodiscard]] const IrInstruction& instruction(IrInstructionId id) const;

    [[nodiscard]] std::span<const IrInstruction> instructions() const noexcept
    {
        return instructions_;
    }

    void
    finalizeReferenceProjection(IrInstructionId id, IrRegister first, IrRegister result, IrReferenceId referenceType);
    [[nodiscard]] std::size_t instructionCount() const noexcept;
    [[nodiscard]] ValueType registerType(IrRegister id) const;
    [[nodiscard]] IrTypeMetadata registerMetadata(IrRegister id) const;
    [[nodiscard]] bool registerTypesMatch(IrRegister left, IrRegister right) const noexcept;
    [[nodiscard]] IrEnumId registerEnumType(IrRegister id) const;
    [[nodiscard]] IrStructId registerStructType(IrRegister id) const;
    [[nodiscard]] IrArrayId registerArrayType(IrRegister id) const;
    [[nodiscard]] IrContainerId registerContainerType(IrRegister id) const;
    [[nodiscard]] IrReferenceId registerReferenceType(IrRegister id) const;
    [[nodiscard]] std::size_t blockCount() const noexcept;
    [[nodiscard]] std::size_t registerCount() const noexcept;
    [[nodiscard]] std::size_t functionCount() const noexcept;
    [[nodiscard]] std::size_t parameterRegisterCount() const noexcept;
    [[nodiscard]] std::size_t callArgumentCount() const noexcept;
    [[nodiscard]] std::size_t fieldPathStepCount() const noexcept;
    [[nodiscard]] ValueType globalType(IrGlobalId id) const;
    [[nodiscard]] IrEnumId globalEnumType(IrGlobalId id) const;
    [[nodiscard]] IrStructId globalStructType(IrGlobalId id) const;
    [[nodiscard]] IrArrayId globalArrayType(IrGlobalId id) const;
    [[nodiscard]] IrContainerId globalContainerType(IrGlobalId id) const;
    [[nodiscard]] IrReferenceId globalReferenceType(IrGlobalId id) const;
    [[nodiscard]] std::size_t globalCount() const noexcept;
    [[nodiscard]] std::string_view stringConstant(IrStringId id) const;
    [[nodiscard]] std::size_t stringConstantCount() const noexcept;
    [[nodiscard]] const IrEnumType& enumType(IrEnumId id) const;
    [[nodiscard]] std::uint64_t enumValue(std::uint32_t index) const;
    [[nodiscard]] std::size_t enumTypeCount() const noexcept;
    [[nodiscard]] std::size_t enumValueCount() const noexcept;
    [[nodiscard]] const IrStructType& structType(IrStructId id) const;
    [[nodiscard]] const IrTypeMetadata& structFieldType(std::uint32_t index) const;
    [[nodiscard]] std::size_t structTypeCount() const noexcept;
    [[nodiscard]] std::size_t structFieldTypeCount() const noexcept;
    [[nodiscard]] const IrArrayType& arrayType(IrArrayId id) const;
    [[nodiscard]] std::size_t arrayTypeCount() const noexcept;
    [[nodiscard]] const IrContainerType& containerType(IrContainerId id) const;
    [[nodiscard]] std::size_t containerTypeCount() const noexcept;
    [[nodiscard]] const IrReferenceType& referenceType(IrReferenceId id) const;
    [[nodiscard]] std::size_t referenceTypeCount() const noexcept;
    [[nodiscard]] const IrDebugVariable& debugVariable(std::size_t index) const;
    [[nodiscard]] std::size_t debugVariableCount() const noexcept;
    [[nodiscard]] const IrLinkModule& linkModule(std::size_t index) const;
    [[nodiscard]] std::size_t linkModuleCount() const noexcept;
    [[nodiscard]] const IrLinkProjectDependency& linkProjectDependency(std::size_t index) const;
    [[nodiscard]] std::size_t linkProjectDependencyCount() const noexcept;
    [[nodiscard]] const IrLinkFunction& linkFunction(std::size_t index) const;
    [[nodiscard]] std::size_t linkFunctionCount() const noexcept;
    [[nodiscard]] const IrLinkNamedType& linkFunctionParameter(std::size_t index) const;
    [[nodiscard]] std::size_t linkFunctionParameterCount() const noexcept;
    [[nodiscard]] const IrLinkGlobal& linkGlobal(std::size_t index) const;
    [[nodiscard]] std::size_t linkGlobalCount() const noexcept;
    [[nodiscard]] const IrLinkEnum& linkEnum(std::size_t index) const;
    [[nodiscard]] std::size_t linkEnumCount() const noexcept;
    [[nodiscard]] const IrLinkEnumMember& linkEnumMember(std::size_t index) const;
    [[nodiscard]] std::size_t linkEnumMemberCount() const noexcept;
    [[nodiscard]] const IrLinkStruct& linkStruct(std::size_t index) const;
    [[nodiscard]] std::size_t linkStructCount() const noexcept;
    [[nodiscard]] const IrLinkNamedType& linkStructField(std::size_t index) const;
    [[nodiscard]] std::size_t linkStructFieldCount() const noexcept;

private:
    const IntegerOverflowMode integerOverflowMode_;
    std::pmr::monotonic_buffer_resource arena_;
    // Return superseded instruction buffers immediately; they are much larger
    // than the metadata that shares the program's monotonic arena.
    std::pmr::vector<IrInstruction> instructions_;
    std::pmr::vector<IrBlock> blocks_;

    enum RegisterField : std::uint8_t
    {
        EnumField = 1,
        StructField = 2,
        ArrayField = 4,
        ContainerField = 8,
        ReferenceField = 16,
    };

    struct RegisterType
    {
        ValueType type;
        std::uint8_t fields = 0;
        // A single field holds its full-width ID inline. Multiple fields refer
        // to an unmodified metadata row so the verifier can diagnose conflicts.
        std::uint32_t payload = 0;
    };

    [[nodiscard]] std::uint32_t
    registerField(IrRegister id, RegisterField field, std::uint32_t IrTypeMetadata::* member) const;
    std::pmr::vector<RegisterType> registers_;
    std::pmr::vector<IrTypeMetadata> extendedRegisterTypes_;
    std::pmr::deque<std::pmr::string> functionNames_;
    std::pmr::vector<IrFunction> functions_;
    std::pmr::vector<IrRegister> parameterRegisters_;
    std::pmr::vector<IrRegister> callArguments_;
    std::pmr::vector<IrFieldPathStep> fieldPathSteps_;
    std::pmr::vector<ValueType> globalTypes_;
    std::pmr::vector<IrEnumId> globalEnumTypes_;
    // Immutable bytes live in arena_; trivially movable views cannot lose old
    // strings when a checked STL allocator-aware move fails during growth.
    std::pmr::vector<std::string_view> stringConstants_;
    detail::InternIndex stringIndex_;
    std::pmr::deque<std::pmr::string> enumTypeNames_;
    std::pmr::vector<IrEnumType> enumTypes_;
    std::pmr::vector<std::uint64_t> enumValues_;
    std::pmr::vector<IrStructId> globalStructTypes_;
    std::pmr::deque<std::pmr::string> structTypeNames_;
    std::pmr::vector<IrStructType> structTypes_;
    std::pmr::vector<IrTypeMetadata> structFieldTypes_;
    std::pmr::vector<IrArrayId> globalArrayTypes_;
    std::pmr::vector<IrArrayType> arrayTypes_;
    std::pmr::vector<IrContainerId> globalContainerTypes_;
    std::pmr::vector<IrContainerType> containerTypes_;
    std::pmr::vector<IrReferenceId> globalReferenceTypes_;
    std::pmr::vector<IrReferenceType> referenceTypes_;
    detail::InternIndex referenceIndex_;
    std::pmr::deque<std::pmr::string> debugVariableNames_;
    std::pmr::vector<IrDebugVariable> debugVariables_;
    std::pmr::deque<std::pmr::string> linkNames_;
    std::pmr::vector<IrLinkModule> linkModules_;
    std::pmr::vector<IrLinkProjectDependency> linkProjectDependencies_;
    std::pmr::vector<IrLinkFunction> linkFunctions_;
    std::pmr::vector<IrLinkNamedType> linkFunctionParameters_;
    std::pmr::vector<IrLinkGlobal> linkGlobals_;
    std::pmr::vector<IrLinkEnum> linkEnums_;
    std::pmr::vector<IrLinkEnumMember> linkEnumMembers_;
    std::pmr::vector<IrLinkStruct> linkStructs_;
    std::pmr::vector<IrLinkNamedType> linkStructFields_;
    std::vector<interop::NativeBinding> nativeBindings_;
    std::vector<interop::NativeHeaderConfiguration> nativeConfigurations_;
    std::pmr::vector<IrNativeHeader> nativeHeaders_;
    std::pmr::vector<IrNativeHeaderId> nativeBindingFirstHeaders_;
    std::pmr::vector<IrNativeBindingHeader> nativeBindingExtraHeaders_;
    std::pmr::vector<IrHostBinding> hostBindings_;
    std::pmr::vector<IrOperation> operations_;
    std::pmr::vector<IrOperationId> operationArguments_;
    std::pmr::vector<IrSuspension> suspensions_;
    std::pmr::vector<IrRegister> suspensionRegisters_;
    std::pmr::vector<IrOperationId> suspensionCleanup_;
};

} // namespace litrity
