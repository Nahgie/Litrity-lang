#include "Bytecode/BytecodeGenerator.h"
#include "Bytecode/BytecodePublicMetadata.h"
#include "Bytecode/ConcurrencyLowering.h"
#include "Compiler/IrCallArguments.h"

#include <array>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace litrity
{
namespace
{

std::optional<BytecodeOpcode> translateOpcode(IrOpcode opcode) noexcept
{
    switch (opcode)
    {
    case IrOpcode::CreateOperation:
        return BytecodeOpcode::CreateOperation;
    case IrOpcode::SpawnOperation:
        return BytecodeOpcode::SpawnOperation;
    case IrOpcode::AwaitOperation:
        return BytecodeOpcode::AwaitOperation;
    case IrOpcode::AwaitAll:
        return BytecodeOpcode::AwaitAll;
    case IrOpcode::YieldTask:
        return BytecodeOpcode::YieldTask;
    case IrOpcode::GeneratorCreate:
        return BytecodeOpcode::GeneratorCreate;
    case IrOpcode::GeneratorNext:
        return BytecodeOpcode::GeneratorNext;
    case IrOpcode::GeneratorYield:
        return BytecodeOpcode::GeneratorYield;
    case IrOpcode::GeneratorClose:
        return BytecodeOpcode::GeneratorClose;
    case IrOpcode::OperationScopeEnd:
        return BytecodeOpcode::OperationScopeEnd;
    case IrOpcode::LoadI32:
        return BytecodeOpcode::LoadI32;
    case IrOpcode::LoadBool:
        return BytecodeOpcode::LoadBool;
    case IrOpcode::LoadFloat:
        return BytecodeOpcode::LoadFloat;
    case IrOpcode::LoadChar:
        return BytecodeOpcode::LoadChar;
    case IrOpcode::LoadString:
        return BytecodeOpcode::LoadString;
    case IrOpcode::Move:
        return BytecodeOpcode::Move;
    case IrOpcode::LoadGlobal:
        return BytecodeOpcode::LoadGlobal;
    case IrOpcode::StoreGlobal:
        return BytecodeOpcode::StoreGlobal;
    case IrOpcode::AddI32Checked:
        return BytecodeOpcode::AddI32Checked;
    case IrOpcode::SubtractI32Checked:
        return BytecodeOpcode::SubtractI32Checked;
    case IrOpcode::MultiplyI32Checked:
        return BytecodeOpcode::MultiplyI32Checked;
    case IrOpcode::DivideI32Checked:
        return BytecodeOpcode::DivideI32Checked;
    case IrOpcode::RemainderI32Checked:
        return BytecodeOpcode::RemainderI32Checked;
    case IrOpcode::NegateI32Checked:
        return BytecodeOpcode::NegateI32Checked;
    case IrOpcode::BitwiseAndI32:
        return BytecodeOpcode::BitwiseAndI32;
    case IrOpcode::BitwiseOrI32:
        return BytecodeOpcode::BitwiseOrI32;
    case IrOpcode::BitwiseXorI32:
        return BytecodeOpcode::BitwiseXorI32;
    case IrOpcode::BitwiseNotI32:
        return BytecodeOpcode::BitwiseNotI32;
    case IrOpcode::ShiftLeftChecked:
        return BytecodeOpcode::ShiftLeftChecked;
    case IrOpcode::ShiftRightChecked:
        return BytecodeOpcode::ShiftRightChecked;
    case IrOpcode::ConvertIntegerChecked:
        return BytecodeOpcode::ConvertIntegerChecked;
    case IrOpcode::ConvertNumericChecked:
        return BytecodeOpcode::ConvertNumericChecked;
    case IrOpcode::ConvertCharChecked:
        return BytecodeOpcode::ConvertCharChecked;
    case IrOpcode::ValidateEnum:
        return BytecodeOpcode::ValidateEnum;
    case IrOpcode::MakeStruct:
        return BytecodeOpcode::MakeStruct;
    case IrOpcode::LoadStructField:
        return BytecodeOpcode::LoadStructField;
    case IrOpcode::StoreStructField:
        return BytecodeOpcode::StoreStructField;
    case IrOpcode::MakeArray:
        return BytecodeOpcode::MakeArray;
    case IrOpcode::LoadArrayElement:
        return BytecodeOpcode::LoadArrayElement;
    case IrOpcode::StoreArrayElement:
        return BytecodeOpcode::StoreArrayElement;
    case IrOpcode::ConvertArray:
        return BytecodeOpcode::ConvertArray;
    case IrOpcode::ArrayLength:
        return BytecodeOpcode::ArrayLength;
    case IrOpcode::ArrayCapacity:
        return BytecodeOpcode::ArrayCapacity;
    case IrOpcode::ArrayPush:
        return BytecodeOpcode::ArrayPush;
    case IrOpcode::ArrayPop:
        return BytecodeOpcode::ArrayPop;
    case IrOpcode::ArrayRemove:
        return BytecodeOpcode::ArrayRemove;
    case IrOpcode::ArrayResize:
        return BytecodeOpcode::ArrayResize;
    case IrOpcode::ArrayReserve:
        return BytecodeOpcode::ArrayReserve;
    case IrOpcode::ArrayClear:
        return BytecodeOpcode::ArrayClear;
    case IrOpcode::MakeMap:
        return BytecodeOpcode::MakeMap;
    case IrOpcode::LoadMapValue:
        return BytecodeOpcode::LoadMapValue;
    case IrOpcode::StoreMapValue:
        return BytecodeOpcode::StoreMapValue;
    case IrOpcode::MapLength:
        return BytecodeOpcode::MapLength;
    case IrOpcode::MapContains:
        return BytecodeOpcode::MapContains;
    case IrOpcode::MapTryGet:
        return BytecodeOpcode::MapTryGet;
    case IrOpcode::MapRemove:
        return BytecodeOpcode::MapRemove;
    case IrOpcode::MapClear:
        return BytecodeOpcode::MapClear;
    case IrOpcode::LoadMapKeyAt:
        return BytecodeOpcode::LoadMapKeyAt;
    case IrOpcode::LoadMapValueAt:
        return BytecodeOpcode::LoadMapValueAt;
    case IrOpcode::MakeReference:
        return BytecodeOpcode::MakeReference;
    case IrOpcode::LoadReference:
        return BytecodeOpcode::LoadReference;
    case IrOpcode::StoreReference:
        return BytecodeOpcode::StoreReference;
    case IrOpcode::ReferenceArrayElement:
        return BytecodeOpcode::ReferenceArrayElement;
    case IrOpcode::ReferenceStructField:
        return BytecodeOpcode::ReferenceStructField;
    case IrOpcode::LoadReferenceFieldPath:
        return BytecodeOpcode::LoadReferenceFieldPath;
    case IrOpcode::AddFloat:
        return BytecodeOpcode::AddFloat;
    case IrOpcode::SubtractFloat:
        return BytecodeOpcode::SubtractFloat;
    case IrOpcode::MultiplyFloat:
        return BytecodeOpcode::MultiplyFloat;
    case IrOpcode::DivideFloat:
        return BytecodeOpcode::DivideFloat;
    case IrOpcode::NegateFloat:
        return BytecodeOpcode::NegateFloat;
    case IrOpcode::FloatFloor:
        return BytecodeOpcode::FloatFloor;
    case IrOpcode::FloatCeil:
        return BytecodeOpcode::FloatCeil;
    case IrOpcode::FloatTruncate:
        return BytecodeOpcode::FloatTruncate;
    case IrOpcode::FloatRoundTiesToEven:
        return BytecodeOpcode::FloatRoundTiesToEven;
    case IrOpcode::FloatRoundTiesAwayFromZero:
        return BytecodeOpcode::FloatRoundTiesAwayFromZero;
    case IrOpcode::EqualFloat:
        return BytecodeOpcode::EqualFloat;
    case IrOpcode::FloatIsNaN:
        return BytecodeOpcode::FloatIsNaN;
    case IrOpcode::FloatIsFinite:
        return BytecodeOpcode::FloatIsFinite;
    case IrOpcode::FloatIsInfinity:
        return BytecodeOpcode::FloatIsInfinity;
    case IrOpcode::FloatTryFromIntegerExact:
        return BytecodeOpcode::FloatTryFromIntegerExact;
    case IrOpcode::ConcatString:
        return BytecodeOpcode::ConcatString;
    case IrOpcode::ScalarToString:
        return BytecodeOpcode::ScalarToString;
    case IrOpcode::ConcatStrings:
        return BytecodeOpcode::ConcatStrings;
    case IrOpcode::FloatApproxEqual:
        return BytecodeOpcode::FloatApproxEqual;
    case IrOpcode::LibraryCall:
        return BytecodeOpcode::LibraryCall;
    case IrOpcode::StringReplace:
        return BytecodeOpcode::StringReplace;
    case IrOpcode::StringReplaceFirst:
        return BytecodeOpcode::StringReplaceFirst;
    case IrOpcode::MakeStringGraphemesView:
        return BytecodeOpcode::MakeStringGraphemesView;
    case IrOpcode::StringGraphemeNext:
        return BytecodeOpcode::StringGraphemeNext;
    case IrOpcode::StringCodepointNext:
        return BytecodeOpcode::StringCodepointNext;
    case IrOpcode::StringViewSubstring:
        return BytecodeOpcode::StringViewSubstring;
    case IrOpcode::StringViewFind:
        return BytecodeOpcode::StringViewFind;
    case IrOpcode::StringViewFindLast:
        return BytecodeOpcode::StringViewFindLast;
    case IrOpcode::StringSplit:
        return BytecodeOpcode::StringSplit;
    case IrOpcode::StringFormat:
        return BytecodeOpcode::StringFormat;
    case IrOpcode::StringContains:
        return BytecodeOpcode::StringContains;
    case IrOpcode::StringStartsWith:
        return BytecodeOpcode::StringStartsWith;
    case IrOpcode::StringEndsWith:
        return BytecodeOpcode::StringEndsWith;
    case IrOpcode::StringTrim:
        return BytecodeOpcode::StringTrim;
    case IrOpcode::StringTrimStart:
        return BytecodeOpcode::StringTrimStart;
    case IrOpcode::StringTrimEnd:
        return BytecodeOpcode::StringTrimEnd;
    case IrOpcode::StringToUpper:
        return BytecodeOpcode::StringToUpper;
    case IrOpcode::StringToLower:
        return BytecodeOpcode::StringToLower;
    case IrOpcode::UnicodeNormalizeNfc:
        return BytecodeOpcode::UnicodeNormalizeNfc;
    case IrOpcode::UnicodeNormalizeNfd:
        return BytecodeOpcode::UnicodeNormalizeNfd;
    case IrOpcode::UnicodeIsNormalizedNfc:
        return BytecodeOpcode::UnicodeIsNormalizedNfc;
    case IrOpcode::UnicodeIsNormalizedNfd:
        return BytecodeOpcode::UnicodeIsNormalizedNfd;
    case IrOpcode::MakeStringBytesView:
        return BytecodeOpcode::MakeStringBytesView;
    case IrOpcode::MakeStringCodepointsView:
        return BytecodeOpcode::MakeStringCodepointsView;
    case IrOpcode::StringViewLength:
        return BytecodeOpcode::StringViewLength;
    case IrOpcode::StringViewIndex:
        return BytecodeOpcode::StringViewIndex;
    case IrOpcode::EqualI32:
        return BytecodeOpcode::EqualI32;
    case IrOpcode::NotEqualI32:
        return BytecodeOpcode::NotEqualI32;
    case IrOpcode::LessI32:
        return BytecodeOpcode::LessI32;
    case IrOpcode::LessEqualI32:
        return BytecodeOpcode::LessEqualI32;
    case IrOpcode::GreaterI32:
        return BytecodeOpcode::GreaterI32;
    case IrOpcode::GreaterEqualI32:
        return BytecodeOpcode::GreaterEqualI32;
    case IrOpcode::LessFloat:
        return BytecodeOpcode::LessFloat;
    case IrOpcode::LessEqualFloat:
        return BytecodeOpcode::LessEqualFloat;
    case IrOpcode::GreaterFloat:
        return BytecodeOpcode::GreaterFloat;
    case IrOpcode::GreaterEqualFloat:
        return BytecodeOpcode::GreaterEqualFloat;
    case IrOpcode::EqualChar:
        return BytecodeOpcode::EqualChar;
    case IrOpcode::NotEqualChar:
        return BytecodeOpcode::NotEqualChar;
    case IrOpcode::LessChar:
        return BytecodeOpcode::LessChar;
    case IrOpcode::LessEqualChar:
        return BytecodeOpcode::LessEqualChar;
    case IrOpcode::GreaterChar:
        return BytecodeOpcode::GreaterChar;
    case IrOpcode::GreaterEqualChar:
        return BytecodeOpcode::GreaterEqualChar;
    case IrOpcode::EqualString:
        return BytecodeOpcode::EqualString;
    case IrOpcode::NotEqualString:
        return BytecodeOpcode::NotEqualString;
    case IrOpcode::LessString:
        return BytecodeOpcode::LessString;
    case IrOpcode::LessEqualString:
        return BytecodeOpcode::LessEqualString;
    case IrOpcode::GreaterString:
        return BytecodeOpcode::GreaterString;
    case IrOpcode::GreaterEqualString:
        return BytecodeOpcode::GreaterEqualString;
    case IrOpcode::EqualBool:
        return BytecodeOpcode::EqualBool;
    case IrOpcode::NotEqualBool:
        return BytecodeOpcode::NotEqualBool;
    case IrOpcode::NotBool:
        return BytecodeOpcode::NotBool;
    case IrOpcode::Jump:
        return BytecodeOpcode::Jump;
    case IrOpcode::JumpIfFalse:
        return BytecodeOpcode::JumpIfFalse;
    case IrOpcode::Call:
        return BytecodeOpcode::Call;
    case IrOpcode::HostCall:
        return BytecodeOpcode::HostCall;
    case IrOpcode::NativeCall:
        return BytecodeOpcode::NativeCall;
    case IrOpcode::Assert:
        return BytecodeOpcode::Assert;
    case IrOpcode::MakeContainer:
        return BytecodeOpcode::MakeContainer;
    case IrOpcode::ContainerCall:
        return BytecodeOpcode::ContainerCall;
    case IrOpcode::ReferenceContainerElement:
        return BytecodeOpcode::ReferenceContainerElement;
    case IrOpcode::ContainerCursorBegin:
        return BytecodeOpcode::ContainerCursorBegin;
    case IrOpcode::ContainerCursorNext:
        return BytecodeOpcode::ContainerCursorNext;
    case IrOpcode::ContainerCursorRead:
        return BytecodeOpcode::ContainerCursorRead;
    case IrOpcode::ContainerCursorReference:
        return BytecodeOpcode::ContainerCursorReference;
    case IrOpcode::ContainerCursorEnd:
        return BytecodeOpcode::ContainerCursorEnd;
    case IrOpcode::EndValueLifetime:
        return BytecodeOpcode::EndValueLifetime;
    case IrOpcode::Return:
        return BytecodeOpcode::Return;
    }
    return std::nullopt;
}

bool isBranch(BytecodeOpcode opcode) noexcept
{
    return opcode == BytecodeOpcode::Jump || opcode == BytecodeOpcode::JumpIfFalse;
}

} // namespace

std::expected<BytecodeProgram, BytecodeGenerationError>
BytecodeGenerator::generate(const TypedProgram& program, bool requireEntry, bool emitPublicMetadata) const
{
    if (program.integerOverflowMode() != IntegerOverflowMode::Checked)
    {
        return std::unexpected(BytecodeGenerationError{.message = "VM bytecode requires checked integer arithmetic"});
    }
    const bool concurrency = program.requiresConcurrency();
    std::vector<BytecodeOffset> instructionOffsets;
    if (concurrency)
    {
        instructionOffsets.assign(program.instructionCount(), kInvalidBytecodeOffset);
    }
    if (!requireEntry && !program.hostBindings().empty())
    {
        return std::unexpected(
            BytecodeGenerationError{.message = "typed host imports belong to the executable build root"});
    }
    BytecodeProgram result;
    if (program.fieldPathStepCount() > std::numeric_limits<std::uint32_t>::max())
    {
        return std::unexpected(BytecodeGenerationError{.message = "field-path step table exceeds the u32 range"});
    }
    // Preserve shared slices and copy the immutable table once out of the IR arena.
    result.fieldPathSteps.reserve(program.fieldPathStepCount());
    for (std::size_t index = 0; index < program.fieldPathStepCount(); ++index)
    {
        result.fieldPathSteps.push_back(program.fieldPathStep(static_cast<std::uint32_t>(index)));
    }
    result.nativeBindings.assign(program.nativeBindings().begin(), program.nativeBindings().end());
    result.hostBindings.reserve(program.hostBindings().size());
    for (const auto& source : program.hostBindings())
    {
        // IR arena storage must never escape into the emitted artifact.
        auto& binding = result.hostBindings.emplace_back(result.hostBindings.get_allocator().resource());
        binding.provider.assign(source.provider.begin(), source.provider.end());
        binding.signature.assign(source.signature.begin(), source.signature.end());
        binding.parameters.assign(source.parameters.begin(), source.parameters.end());
        binding.result = source.result;
        binding.effects = source.effects;
        binding.executor = source.executor;
    }
    const auto registerCount = program.registerCount();
    result.registerTypes.reserve(registerCount);
    result.registerEnumTypes.reserve(registerCount);
    result.registerStructTypes.reserve(registerCount);
    result.registerArrayTypes.reserve(registerCount);
    result.registerContainerTypes.reserve(registerCount);
    result.registerReferenceTypes.reserve(registerCount);
    for (IrRegister reg = 0; reg < registerCount; ++reg)
    {
        const auto type = program.registerMetadata(reg);
        result.registerTypes.push_back(type.type);
        result.registerEnumTypes.push_back(type.enumType);
        result.registerStructTypes.push_back(type.structType);
        result.registerArrayTypes.push_back(type.arrayType);
        result.registerContainerTypes.push_back(type.containerType);
        result.registerReferenceTypes.push_back(type.referenceType);
    }
    const auto globalCount = program.globalCount();
    result.globalTypes.reserve(globalCount);
    result.globalEnumTypes.reserve(globalCount);
    result.globalStructTypes.reserve(globalCount);
    result.globalArrayTypes.reserve(globalCount);
    result.globalContainerTypes.reserve(globalCount);
    result.globalReferenceTypes.reserve(globalCount);
    for (IrGlobalId global = 0; global < globalCount; ++global)
    {
        result.globalTypes.push_back(program.globalType(global));
        result.globalEnumTypes.push_back(program.globalEnumType(global));
        result.globalStructTypes.push_back(program.globalStructType(global));
        result.globalArrayTypes.push_back(program.globalArrayType(global));
        result.globalContainerTypes.push_back(program.globalContainerType(global));
        result.globalReferenceTypes.push_back(program.globalReferenceType(global));
    }
    result.stringConstants.reserve(program.stringConstantCount());
    for (IrStringId id = 0; id < program.stringConstantCount(); ++id)
    {
        result.stringConstants.emplace_back(program.stringConstant(id));
    }
    result.enumTypes.reserve(program.enumTypeCount());
    for (IrEnumId id = 0; id < program.enumTypeCount(); ++id)
    {
        const IrEnumType& source = program.enumType(id);
        auto& destination = result.enumTypes.emplace_back();
        destination.underlyingType = source.underlyingType;
        destination.knownBits = source.knownBits;
        destination.isFlags = source.isFlags;
        destination.libraryKind = source.libraryKind;
        destination.values.reserve(source.valueCount);
        for (std::uint32_t index = 0; index < source.valueCount; ++index)
        {
            destination.values.push_back(program.enumValue(source.valueOffset + index));
        }
    }
    result.structTypes.reserve(program.structTypeCount());
    for (IrStructId id = 0; id < program.structTypeCount(); ++id)
    {
        const IrStructType& source = program.structType(id);
        auto& destination = result.structTypes.emplace_back();
        destination.hostObject = source.hostObject;
        destination.libraryKind = source.libraryKind;
        destination.fields.reserve(source.fieldCount);
        for (std::uint32_t index = 0; index < source.fieldCount; ++index)
        {
            destination.fields.push_back(program.structFieldType(source.fieldOffset + index));
        }
    }
    result.arrayTypes.reserve(program.arrayTypeCount());
    for (IrArrayId id = 0; id < program.arrayTypeCount(); ++id)
    {
        const IrArrayType& source = program.arrayType(id);
        result.arrayTypes.push_back(BytecodeArrayType{
            .element = source.element,
            .length = source.length,
            .dynamic = source.dynamic,
        });
    }
    result.containerTypes.reserve(program.containerTypeCount());
    for (IrContainerId id = 0; id < program.containerTypeCount(); ++id)
    {
        const IrContainerType& source = program.containerType(id);
        result.containerTypes.push_back(
            BytecodeContainerType{.kind = source.kind, .key = source.key, .value = source.value});
    }
    result.referenceTypes.reserve(program.referenceTypeCount());
    for (IrReferenceId id = 0; id < program.referenceTypeCount(); ++id)
    {
        const IrReferenceType& source = program.referenceType(id);
        result.referenceTypes.push_back(BytecodeReferenceType{
            .target = source.target,
            .readOnly = source.readOnly,
        });
    }
    result.functions.reserve(program.functionCount());
    std::vector<IrFunctionId> initializers;
    std::array<BytecodeOffset, 16> localOffsets;
    std::vector<BytecodeOffset> largeOffsets;
    const auto instructions = program.instructions();
    const auto arguments = program.callArguments();
    std::size_t pendingBegin = 0;
    std::size_t pendingCount = 0;
    // IR slices often follow emission order. Copy consecutive slices together, even across functions.
    const auto flushArguments = [&]
    {
        switch (pendingCount)
        {
        case 0:
            return;
        case 1:
            result.callArguments.push_back(arguments[pendingBegin]);
            break;
        default:
        {
            const auto run = arguments.subspan(pendingBegin, pendingCount);
            result.callArguments.insert(result.callArguments.end(), run.begin(), run.end());
            break;
        }
        }
        pendingCount = 0;
    };

    for (IrFunctionId functionId = 0; functionId < program.functionCount(); ++functionId)
    {
        const IrFunction& irFunction = program.function(functionId);
        const auto blockEndWide = static_cast<std::uint64_t>(irFunction.firstBlock) + irFunction.blockCount;
        if (irFunction.blockCount == 0 || blockEndWide > program.blockCount() || blockEndWide > kInvalidIrBlockId ||
            irFunction.entryBlock < irFunction.firstBlock || irFunction.entryBlock >= blockEndWide)
        {
            return std::unexpected(BytecodeGenerationError{
                .range = irFunction.range,
                .message = "Typed IR function has no valid entry block",
            });
        }

        // Reuse only the current function's slice. No offset from an earlier
        // function survives initialization, and all reads prove membership.
        std::span<BytecodeOffset> blockOffsets;
        if (irFunction.blockCount <= localOffsets.size())
        {
            blockOffsets = std::span(localOffsets).first(irFunction.blockCount);
        }
        else
        {
            largeOffsets.resize(irFunction.blockCount);
            blockOffsets = largeOffsets;
        }
        std::size_t instructionCount = 0;
        const auto blockEnd = static_cast<IrBlockId>(blockEndWide);

        for (IrBlockId blockId = irFunction.firstBlock; blockId < blockEnd; ++blockId)
        {
            const IrBlock& block = program.block(blockId);
            if (!block.reachable)
            {
                blockOffsets[blockId - irFunction.firstBlock] = kInvalidBytecodeOffset;
                continue;
            }

            blockOffsets[blockId - irFunction.firstBlock] = instructionCount;
            for (IrInstructionId instructionId = block.firstInstruction; instructionId != kInvalidIrInstructionId;
                 instructionId = instructions[instructionId].next)
            {
                ++instructionCount;
            }
        }

        auto& function = result.functions.emplace_back();
        function.name.assign(irFunction.name);
        function.range = irFunction.range;
        function.entryOffset = blockOffsets[irFunction.entryBlock - irFunction.firstBlock];
        function.firstRegister = irFunction.firstRegister;
        function.registerCount = irFunction.registerCount;
        function.returnType = irFunction.returnType;
        function.returnEnumType = irFunction.returnEnumType;
        function.returnStructType = irFunction.returnStructType;
        function.returnArrayType = irFunction.returnArrayType;
        function.returnContainerType = irFunction.returnContainerType;
        function.parameterRegisters.reserve(irFunction.parameterCount);
        for (std::uint32_t index = 0; index < irFunction.parameterCount; ++index)
        {
            function.parameterRegisters.push_back(program.parameterRegister(irFunction.parameterOffset + index));
        }
        function.instructions.reserve(instructionCount);

        for (IrBlockId blockId = irFunction.firstBlock; blockId < blockEnd; ++blockId)
        {
            const IrBlock& block = program.block(blockId);
            if (!block.reachable)
            {
                continue;
            }

            for (IrInstructionId instructionId = block.firstInstruction; instructionId != kInvalidIrInstructionId;
                 instructionId = instructions[instructionId].next)
            {
                const IrInstruction& instruction = instructions[instructionId];
                const auto opcode = translateOpcode(instruction.opcode);
                if (!opcode)
                {
                    return std::unexpected(BytecodeGenerationError{
                        .range = instruction.range, .message = "Typed IR instruction has no bytecode lowering"});
                }
                if (concurrency)
                {
                    instructionOffsets[instructionId] = function.instructions.size();
                }
                BytecodeOffset target = kInvalidBytecodeOffset;
                if (instruction.opcode == IrOpcode::Jump || instruction.opcode == IrOpcode::JumpIfFalse)
                {
                    const auto localTarget = static_cast<IrBlockId>(instruction.target - irFunction.firstBlock);
                    if (localTarget >= blockOffsets.size() || blockOffsets[localTarget] == kInvalidBytecodeOffset)
                    {
                        return std::unexpected(BytecodeGenerationError{
                            .range = instruction.range,
                            .message = "Typed IR branch targets an unreachable or invalid block",
                        });
                    }
                    target = blockOffsets[localTarget];
                }

                std::uint32_t argumentOffset = 0;
                if (instruction.opcode == IrOpcode::LoadReferenceFieldPath)
                {
                    if (instruction.argumentOffset > result.fieldPathSteps.size() ||
                        instruction.argumentCount > result.fieldPathSteps.size() - instruction.argumentOffset)
                    {
                        return std::unexpected(BytecodeGenerationError{
                            .range = instruction.range,
                            .message = "Typed IR field-path slice is out of bounds",
                        });
                    }
                    argumentOffset = instruction.argumentOffset;
                }
                if (hasCallArguments(instruction.opcode))
                {
                    if (instruction.opcode == IrOpcode::Call && instruction.callee >= program.functionCount())
                    {
                        return std::unexpected(BytecodeGenerationError{
                            .range = instruction.range,
                            .message = "Typed IR call targets an invalid function",
                        });
                    }
                    const auto packedCount = result.callArguments.size() + pendingCount;
                    argumentOffset = static_cast<std::uint32_t>(packedCount);
                    if (instruction.argumentCount != 0)
                    {
                        const auto begin = instruction.argumentOffset;
                        const auto count = instruction.argumentCount;
                        if (begin > arguments.size() || count > arguments.size() - begin ||
                            count > std::numeric_limits<std::uint32_t>::max() - packedCount)
                        {
                            return std::unexpected(
                                BytecodeGenerationError{.range = instruction.range,
                                                        .message = "Typed IR call argument slice is out of bounds"});
                        }
                        if (begin != pendingBegin + pendingCount)
                        {
                            flushArguments();
                            pendingBegin = begin;
                        }
                        pendingCount += count;
                    }
                }

                function.instructions.push_back(BytecodeInstruction{
                    .opcode = *opcode,
                    .referenceRole = instruction.referenceRole,
                    .range = instruction.range,
                    .result = instruction.result,
                    .first = instruction.first,
                    .second = instruction.second,
                    .third = instruction.third,
                    .immediate = instruction.immediate,
                    .unsignedImmediate = instruction.unsignedImmediate,
                    .floatImmediate = instruction.floatImmediate,
                    .stringConstant = instruction.stringConstant,
                    .enumType = instruction.enumType,
                    .structType = instruction.structType,
                    .arrayType = instruction.arrayType,
                    .containerType = instruction.containerType,
                    .referenceType = instruction.referenceType,
                    .fieldIndex = instruction.fieldIndex,
                    .target = target,
                    .callee = instruction.callee,
                    .global = instruction.global,
                    .argumentOffset = argumentOffset,
                    .argumentCount = instruction.argumentCount,
                    .operation = instruction.operation,
                });
            }
        }

        if (function.entryOffset >= function.instructions.size())
        {
            return std::unexpected(BytecodeGenerationError{
                .range = irFunction.range,
                .message = "function entry block contains no executable instruction",
            });
        }

        for (const BytecodeInstruction& instruction : function.instructions)
        {
            if (isBranch(instruction.opcode) && instruction.target >= function.instructions.size())
            {
                return std::unexpected(BytecodeGenerationError{
                    .range = instruction.range,
                    .message = "bytecode branch target is outside the function",
                });
            }
        }

        if (irFunction.isEntry)
        {
            result.entryFunction = functionId;
        }
        if (irFunction.isInitializer)
        {
            initializers.push_back(functionId);
        }
    }

    flushArguments();
    if (concurrency)
    {
        if (const auto projected = detail::lowerBytecodeConcurrency(program, result, instructionOffsets); !projected)
        {
            return std::unexpected(projected.error());
        }
    }

    if (initializers.size() == 1)
    {
        result.initializerFunction = initializers.front();
    }
    else if (!initializers.empty())
    {
        result.initializerFunction = static_cast<IrFunctionId>(result.functions.size());
        auto& dispatcher = result.functions.emplace_back();
        dispatcher.name = "<module-init-dispatch>";
        dispatcher.isInitializerDispatcher = true;
        dispatcher.entryOffset = 0;
        dispatcher.firstRegister = static_cast<IrRegister>(result.registerTypes.size());
        dispatcher.returnType = ValueType::Void;
        dispatcher.instructions.reserve(initializers.size() + 1U);
        for (const IrFunctionId initializer : initializers)
        {
            dispatcher.instructions.push_back(BytecodeInstruction{
                .opcode = BytecodeOpcode::Call,
                .callee = initializer,
                .argumentOffset = static_cast<std::uint32_t>(result.callArguments.size()),
            });
        }
        dispatcher.instructions.push_back(BytecodeInstruction{
            .opcode = BytecodeOpcode::Return,
        });
    }

    if (requireEntry && result.entryFunction == kInvalidIrFunctionId)
    {
        return std::unexpected(BytecodeGenerationError{
            .message = "bytecode program has no entry function",
        });
    }

    if (requireEntry && (emitPublicMetadata || !program.hostBindings().empty()))
    {
        if (auto metadata = buildBytecodePublicMetadata(program, result); !metadata)
        {
            return std::unexpected(BytecodeGenerationError{
                .message = "could not build public function metadata: " + metadata.error(),
            });
        }
    }

    return result;
}

} // namespace litrity
