#pragma once

#include "Runtime/CallLimits.h"

#include "Runtime/ResourceAllocator.h"

#include "Compiler/SourceManager.h"
#include "Compiler/TypedIR.h"
#include "Compiler/PublicInterface.h"
#include "Runtime/TypeSchema.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace litrity
{

using BytecodeOffset = std::size_t;
inline constexpr BytecodeOffset kInvalidBytecodeOffset = std::numeric_limits<BytecodeOffset>::max();

enum class BytecodeOpcode : std::uint8_t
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
};

struct BytecodeInstruction
{
    BytecodeOpcode opcode = BytecodeOpcode::LoadI32;
    ReferenceRole referenceRole = ReferenceRole::Loan;
    SourceRange range;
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
    BytecodeOffset target = kInvalidBytecodeOffset;
    IrFunctionId callee = kInvalidIrFunctionId;
    IrGlobalId global = kInvalidIrGlobalId;
    std::uint32_t argumentOffset = 0;
    std::uint32_t argumentCount = 0;
    // Local to this function's concurrency metadata, never a value register.
    IrOperationId operation = kInvalidIrOperationId;
};

using BytecodeEnumType = runtime::EnumType;
using BytecodeStructType = runtime::StructType;
using BytecodeArrayType = runtime::ArrayType;
using BytecodeContainerType = runtime::ContainerType;
using BytecodeReferenceType = runtime::ReferenceType;

struct BytecodeSuspension
{
    // Independently verified live-out at GeneratorYield; live-in at retry sites.
    BytecodeOffset instruction = kInvalidBytecodeOffset;
    BytecodeOffset resume = kInvalidBytecodeOffset;
    std::uint32_t liveOffset = 0;
    std::uint32_t liveCount = 0;
    std::uint32_t cleanupOffset = 0;
    std::uint32_t cleanupCount = 0;
};

// Allocated only for a function that uses concurrency. Published metadata is
// immutable, so copying a program cannot create mutable shared runtime state.
struct BytecodeConcurrency
{
    explicit BytecodeConcurrency(std::pmr::memory_resource* resource)
        : callees(runtime::ResourceAllocator<IrFunctionId>(resource))
        , arguments(runtime::ResourceAllocator<IrOperationId>(resource))
        , suspensions(runtime::ResourceAllocator<BytecodeSuspension>(resource))
        , liveRegisters(runtime::ResourceAllocator<IrRegister>(resource))
        , cleanup(runtime::ResourceAllocator<IrOperationId>(resource))
    {
    }

    FunctionKind kind = FunctionKind::Ordinary;
    runtime::ResourceVector<IrFunctionId> callees;
    runtime::ResourceVector<IrOperationId> arguments;
    runtime::ResourceVector<BytecodeSuspension> suspensions;
    runtime::ResourceVector<IrRegister> liveRegisters;
    runtime::ResourceVector<IrOperationId> cleanup;
};

struct BytecodeFunction
{
    runtime::ResourceString name;
    SourceRange range;
    BytecodeOffset entryOffset = kInvalidBytecodeOffset;
    IrRegister firstRegister = kInvalidIrRegister;
    std::uint32_t registerCount = 0;
    ValueType returnType = ValueType::Void;
    IrEnumId returnEnumType = kInvalidIrEnumId;
    IrStructId returnStructType = kInvalidIrStructId;
    IrArrayId returnArrayType = kInvalidIrArrayId;
    IrContainerId returnContainerType = kInvalidIrContainerId;
    runtime::ResourceVector<IrRegister> parameterRegisters;
    runtime::ResourceVector<BytecodeInstruction> instructions;
    std::shared_ptr<const BytecodeConcurrency> concurrency;
    bool isInitializerDispatcher = false;
};

using BytecodePublicNominalKind = PublicNominalKind;
using BytecodePublicFunctionKind = PublicFunctionKind;
using BytecodePublicArgumentMode = PublicArgumentMode;
using BytecodePublicNominalType = PublicNominalType;
using BytecodePublicArgument = PublicArgument;
using BytecodePublicFunction = PublicFunction;

struct BytecodeProgram
{
    runtime::CallLimits callLimits;
    runtime::ResourceVector<ValueType> registerTypes;
    runtime::ResourceVector<IrEnumId> registerEnumTypes;
    runtime::ResourceVector<IrStructId> registerStructTypes;
    runtime::ResourceVector<IrArrayId> registerArrayTypes;
    runtime::ResourceVector<IrContainerId> registerContainerTypes;
    runtime::ResourceVector<IrReferenceId> registerReferenceTypes;
    runtime::ResourceVector<IrRegister> callArguments;
    runtime::ResourceVector<IrFieldPathStep> fieldPathSteps;
    runtime::ResourceVector<BytecodeFunction> functions;
    runtime::ResourceVector<ValueType> globalTypes;
    runtime::ResourceVector<IrEnumId> globalEnumTypes;
    runtime::ResourceVector<IrStructId> globalStructTypes;
    runtime::ResourceVector<IrArrayId> globalArrayTypes;
    runtime::ResourceVector<IrContainerId> globalContainerTypes;
    runtime::ResourceVector<IrReferenceId> globalReferenceTypes;
    runtime::ResourceVector<runtime::ResourceString> stringConstants;
    runtime::ResourceVector<BytecodeEnumType> enumTypes;
    runtime::ResourceVector<BytecodeStructType> structTypes;
    runtime::ResourceVector<BytecodeArrayType> arrayTypes;
    runtime::ResourceVector<BytecodeContainerType> containerTypes;
    runtime::ResourceVector<BytecodeReferenceType> referenceTypes;
    runtime::ResourceVector<BytecodePublicNominalType> publicNominalTypes;
    runtime::ResourceVector<BytecodePublicFunction> publicFunctions;
    runtime::ResourceVector<interop::NativeBinding> nativeBindings;
    runtime::ResourceVector<IrHostBinding> hostBindings;
    IrFunctionId entryFunction = kInvalidIrFunctionId;
    IrFunctionId initializerFunction = kInvalidIrFunctionId;

    [[nodiscard]] bool requiresConcurrency() const noexcept
    {
        for (const auto& function : functions)
        {
            if (function.concurrency)
            {
                return true;
            }
        }
        return false;
    }
};

struct BytecodeGenerationError
{
    SourceRange range;
    std::string message;
};

[[nodiscard]] inline runtime::TypeSchemaView typeSchemaView(const BytecodeProgram& program) noexcept
{
    return {program.enumTypes,
            program.structTypes,
            program.arrayTypes,
            program.containerTypes,
            program.referenceTypes,
            program.publicNominalTypes};
}

} // namespace litrity
