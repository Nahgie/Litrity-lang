#include "Cpp/CppEmitter.h"
#include "Cpp/CppExports.h"
#include "Cpp/TypeEmitter.h"
#include "Cpp/ContainerEmitter.h"
#include "Cpp/MatrixRowLoopEmitter.h"
#include "Cpp/ContainerExport.h"
#include "Cpp/InstanceEmitter.h"
#include "Cpp/HostEmitter.h"
#include "Cpp/NativeEmitter.h"
#include "Cpp/ExecutionEmitter.h"
#include "Cpp/ExecutionPlan.h"
#include "Cpp/IntegerInvocationPlan.h"
#include "Cpp/ReferenceEmitter.h"
#include "Cpp/BranchedElementEmitter.h"
#include "Cpp/StaticReferencePlan.h"
#include "Cpp/ExactScalarPlan.h"
#include "Cpp/FiniteScalarLoopPlan.h"
#include "Cpp/AggregateReadEmitter.h"
#include "Cpp/ScalarReferenceRegionPlan.h"
#include "Cpp/ScalarReferenceLoopEmitter.h"
#include "Cpp/ScalarArrayLoopEmitter.h"
#include "Cpp/ScalarAppendEmitter.h"
#include "Cpp/IntegerStringAppendEmitter.h"
#include "Cpp/ScalarAppendLoopEmitter.h"
#include "Cpp/AppendReductionEmitter.h"
#include "Cpp/LocalAppendArrayPlan.h"
#include "Cpp/SmallArrayResultPlan.h"
#include "Cpp/LocalInlineArrayPlan.h"
#include "Cpp/LocalAggregateReduction.h"
#include "Cpp/LocalUniqueArrayPlan.h"
#include "Cpp/LocalScalarMapPlan.h"
#include "Cpp/ReadOnlyAggregateLoopEmitter.h"
#include "Cpp/ReadOnlyScalarLoopEmitter.h"
#include "Cpp/SplitReductionPlan.h"
#include "Cpp/LocalResultEmitter.h"
#include "Cpp/ReadOnlyParameterPlan.h"
#include "Cpp/FixedReadOnlyParameterPlan.h"
#include "Cpp/FixedArrayReductionEmitter.h"
#include "Cpp/UniformFixedCopyPlan.h"
#include "Cpp/ReadOnlyCallPlan.h"
#include "Cpp/ReadOnlyLiteralPlan.h"
#include "Cpp/ReadOnlyGlobalPlan.h"
#include "Cpp/ScalarAggregatePlan.h"
#include "Cpp/ScalarTailCallPlan.h"
#include "Cpp/ScalarInvocationPlan.h"
#include "Cpp/StringProjectionEmitter.h"
#include "Cpp/BoundedCowArrayPlan.h"
#include "Cpp/SingleSlotCowReduction.h"
#include "Cpp/SingleSlotCowEmitter.h"
#include "Cpp/TaskEmitter.h"
#include "Cpp/SystemLibraryEmitter.h"
#include "Cpp/PrintLiteralPlan.h"
#include "Cpp/ArrayAlgorithmEmitter.h"
#include "Cpp/TryMathEmitter.h"
#include "Cpp/ClosedNumericEmitter.h"
#include "Cpp/ComplexEmitter.h"
#include "Cpp/ComplexLocalPlan.h"
#include "Cpp/ClosedTextEmitter.h"
#include "Cpp/C99NumericEmitter.h"
#include "Cpp/FileStreamEmitter.h"
#include "Cpp/TextUtilityEmitter.h"
#include "Cpp/ExtendedLibraryEmitter.h"
#include "Cpp/TextSetEmitter.h"
#include "Cpp/ArrayTransferEmitter.h"
#include "Cpp/TimeUtilityEmitter.h"
#include "Cpp/NumericTextEmitter.h"
#include "Cpp/IntegerConversionEmitter.h"
#include "Cpp/BinaryEmitter.h"
#include "Cpp/CharacterEmitter.h"

#include "Compiler/TypedIRVerifier.h"
#include "Runtime/OperationFailure.h"
#include "Runtime/FloatingArithmetic.h"
#include "Runtime/ScalarLibrary.h"
#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <charconv>
#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace litrity
{
namespace
{

using LibraryArguments = runtime::LibraryArguments;

// Express a run of previously emitted fields as one copy. Both ends must be
// completed copy boundaries, so the runtime needs no per-field prefix sums.
using ConcatCopyPlan = std::array<std::array<std::uint8_t, 2>, kMaxStringConcatParts>;

std::size_t planConcatCopies(std::span<const std::uint8_t> order, ConcatCopyPlan& copies)
{
    // A prior run can end only on a completed copy boundary. Its source then
    // fits entirely before the destination, for every set of field lengths.
    std::array<std::size_t, kMaxStringConcatParts + 1> starts;
    std::size_t count = 0;
    for (std::size_t pos = 0; pos < order.size();)
    {
        starts[count] = pos;
        std::size_t best = 1;
        copies[count] = {order[pos], 0};
        for (std::size_t first = 0; first < count; ++first)
        {
            const auto from = starts[first];
            const auto limit = std::min(pos - from, order.size() - pos);
            if (limit <= best)
            {
                continue;
            }
            std::size_t length = 0;
            while (length < limit && order[from + length] == order[pos + length])
            {
                ++length;
            }
            if (length > best)
            {
                const auto end = static_cast<std::size_t>(
                    std::upper_bound(starts.begin() + first + 1, starts.begin() + count + 1, from + length) -
                    starts.begin() - 1);
                if (starts[end] - from > best)
                {
                    best = starts[end] - from;
                    copies[count] = {static_cast<std::uint8_t>(first), static_cast<std::uint8_t>(end)};
                }
            }
        }
        pos += best;
        ++count;
    }
    return count;
}

struct LibraryRuntimeHeader
{
    LibraryArguments arguments;
    std::string_view include;
};

constexpr LibraryRuntimeHeader kLibraryRuntimeHeaders[] = {
    {LibraryArguments::C99Numeric, "#include \"Cpp/C99NumericRuntime.h\"\n"},
    {LibraryArguments::FileStream, "#include \"Cpp/FileStreamRuntime.h\"\n"},
    {LibraryArguments::NumericText, "#include \"Cpp/NumericTextRuntime.h\"\n"},
    {LibraryArguments::IntegerConversion, "#include \"Cpp/IntegerConversionRuntime.h\"\n"},
    {LibraryArguments::TextUtility, "#include \"Cpp/TextUtilityRuntime.h\"\n"},
    {LibraryArguments::Utf8Prefix, "#include \"Cpp/Utf8PrefixRuntime.h\"\n"},
    {LibraryArguments::CharacterDescriptor, "#include \"Cpp/CharacterDescriptorRuntime.h\"\n"},
    {LibraryArguments::TextFormat, "#include \"Cpp/TextFormatRuntime.h\"\n"},
    {LibraryArguments::Scan, "#include \"Cpp/ScanRuntime.h\"\n"},
    {LibraryArguments::StreamResult, "#include \"Cpp/StreamResultRuntime.h\"\n"},
    {LibraryArguments::Input, "#include \"Cpp/InputRuntime.h\"\n"},
    {LibraryArguments::FileBuffer, "#include \"Cpp/FileBufferRuntime.h\"\n"},
    {LibraryArguments::Collation, "#include \"Cpp/CollationRuntime.h\"\n"},
    {LibraryArguments::TimeZone, "#include \"Cpp/TimeZoneRuntime.h\"\n"},
    {LibraryArguments::TextSet, "#include \"Cpp/TextSetRuntime.h\"\n"},
    {LibraryArguments::ArrayTransfer, "#include \"Cpp/ArrayTransferRuntime.h\"\n"},
    {LibraryArguments::TimeUtility, "#include \"Cpp/TimeUtilityRuntime.h\"\n"},
    {LibraryArguments::Binary, "#include \"Cpp/BinaryRuntime.h\"\n"},
    {LibraryArguments::Character, "#include \"Runtime/CharacterFunctions.h\"\n"},
    {LibraryArguments::Complex, "#include \"Cpp/ComplexRuntime.h\"\n"},
    {LibraryArguments::ClosedNumeric, "#include \"Cpp/ClosedNumericRuntime.h\"\n"},
    {LibraryArguments::ClosedText, "#include \"Cpp/ClosedTextRuntime.h\"\n"},
};

bool validHostImplementationPath(std::string_view path) noexcept
{
    if (path.empty() || path.front() == '/' || path.back() == '/' || !unicode::isValidUtf8(path) ||
        path.find_first_of("\\:\"<>|?*;\r\n\t") != std::string_view::npos)
    {
        return false;
    }
    for (const std::uint8_t byte : path)
    {
        if (byte < 32 || byte == 127)
        {
            return false;
        }
    }
    for (std::size_t begin = 0; begin < path.size();)
    {
        const auto end = path.find('/', begin);
        const auto component = path.substr(begin, end == std::string_view::npos ? path.size() - begin : end - begin);
        if (component.empty() || component == "." || component == "..")
        {
            return false;
        }
        if (end == std::string_view::npos)
        {
            break;
        }
        begin = end + 1;
    }
    return true;
}

bool validHostFactoryName(std::string_view name) noexcept
{
    if (name.empty())
    {
        return false;
    }
    while (!name.empty())
    {
        const auto separator = name.find("::");
        if (!cpp_detail::isCppExportName(name.substr(0, separator)))
        {
            return false;
        }
        if (separator == std::string_view::npos)
        {
            return true;
        }
        name.remove_prefix(separator + 2);
    }
    return false;
}

[[nodiscard]] bool inlineType(ValueType type) noexcept
{
    return type == ValueType::FixedArray || type == ValueType::Struct;
}

[[nodiscard]] bool managedType(ValueType type) noexcept
{
    return type == ValueType::String || isStringViewType(type) || type == ValueType::DynamicArray ||
           type == ValueType::Container || type == ValueType::ContainerCursor || inlineType(type);
}

[[nodiscard]] std::string_view cppType(ValueType type) noexcept
{
    switch (type)
    {
    case ValueType::Void:
        return "void";
    case ValueType::Bool:
        return "bool";
    case ValueType::I8:
        return "std::int8_t";
    case ValueType::I16:
        return "std::int16_t";
    case ValueType::I32:
        return "std::int32_t";
    case ValueType::I64:
        return "std::int64_t";
    case ValueType::U8:
        return "std::uint8_t";
    case ValueType::U16:
        return "std::uint16_t";
    case ValueType::U32:
    case ValueType::Char:
        return "std::uint32_t";
    case ValueType::U64:
        return "std::uint64_t";
    case ValueType::F32:
        return "float";
    case ValueType::F64:
        return "double";
    case ValueType::String:
    case ValueType::StringBytesView:
    case ValueType::StringCodepointsView:
    case ValueType::StringGraphemesView:
        return "cpp_runtime::String";
    default:
        return {};
    }
}

class Emitter
{
public:
    Emitter(const TypedProgram& program,
            CppEmissionOptions options,
            std::pmr::memory_resource* resource,
            const std::stop_token& stop)
        : program_(program)
        , options_(options)
        , output_(resource)
        , nativeAdapter_(resource)
        , programSources_(resource)
        , instantiatedFunctions_(resource)
        , nativeMacros_(resource)
        , nativeGroups_(resource)
        , nativeGroupHeaders_(resource)
        , nativeGroupBindings_(resource)
        , objectKinds_(resource)
        , nativeHeaderMask_(resource)
        , printLiterals_(resource)
        , executionPlan_(resource)
        , localFrames_(resource)
        , scalarInvocations_(resource)
        , integerInvocations_(resource)
        , staticReferences_(resource)
        , exactScalars_(resource)
        , finiteScalars_(resource)
        , scalarAggregates_(resource)
        , scalarReferenceRegions_(resource)
        , localScalarMaps_(resource)
        , suspensionCleanup_(resource)
        , stop_(stop)
    {
    }

    [[nodiscard]] std::expected<std::pmr::string, CppEmissionError> generate()
    {
        if (options_.publishManagedReferences && !options_.internalLinkage)
        {
            unsupported("managed reference publication requires a private library engine");
            return std::unexpected(error_);
        }

        hasPathReferences_ = options_.publishManagedReferences;
        hasProjectedReferences_ = options_.publishManagedReferences;
        IrFunctionId previousAsync = kInvalidIrFunctionId;
        for (const auto function : options_.synchronousAsyncFunctions)
        {
            if (!options_.internalLinkage || function >= program_.functionCount() ||
                program_.function(function).kind != FunctionKind::Async ||
                (previousAsync != kInvalidIrFunctionId && function <= previousAsync))
            {
                unsupported("synchronous async adapters require sorted unique async library function IDs");
                return std::unexpected(error_);
            }
            previousAsync = function;
        }

        hasHosts_ = !program_.hostBindings().empty();
        hasNatives_ = !program_.nativeBindings().empty();
        hasForeign_ = hasHosts_ || hasNatives_;
        for (IrStructId id = 0; id < program_.structTypeCount() && !hasHostObjectTypes_ && !stop_.stop_requested();
             ++id)
        {
            hasHostObjectTypes_ |= program_.structType(id).hostObject.kind != interop::HostObjectKind::None;
        }

        bool hostStringArguments = false;
        bool hostStringResults = false;
        bool hostReferences = false;
        bool hostStringReferences = false;
        bool hostAggregates = false;
        bool scheduled = false;
        bool inspectFrames = false;
        hasGlobalInitialization_ = program_.globalCount() != 0;
        for (IrFunctionId id = 0; id < program_.functionCount() && !stop_.stop_requested(); ++id)
        {
            const auto& function = program_.function(id);
            if (function.isEntry)
            {
                entry_ = id;
            }
            hasGlobalInitialization_ |= function.isInitializer;
            scheduled |= function.kind == FunctionKind::Async;
            inspectFrames |= function.kind == FunctionKind::Generator ||
                             function.registerCount > cpp_detail::ExecutionPlan::kMaximumDirectRegisters;
        }

        // Keep one bit for every representable library argument kind. Header
        // selection then visits each used kind once, in stable output order.
        std::bitset<256> libraryArguments;
        for (IrInstructionId id = 0; id < program_.instructionCount() && !stop_.stop_requested(); ++id)
        {
            const auto& operation = program_.instruction(id);
            const auto opcode = operation.opcode;
            if (opcode == IrOpcode::LibraryCall)
            {
                if (const auto* signature = runtime::librarySignature(operation.fieldIndex))
                {
                    libraryArguments[std::to_underlying(signature->arguments)] = true;
                }
                hasFormattedOutput_ |= cpp_detail::PrintLiteralPlan::isPrint(operation);
                hasAdaptiveMath_ |=
                    operation.fieldIndex == static_cast<std::uint32_t>(runtime::LibraryOperation::MathPow) ||
                    operation.fieldIndex == static_cast<std::uint32_t>(runtime::LibraryOperation::MathTryPow);
                hasBeta_ |= operation.fieldIndex == static_cast<std::uint32_t>(runtime::LibraryOperation::MathBeta);
                hasMonotonicClock_ |= operation.fieldIndex ==
                                      static_cast<std::uint32_t>(runtime::LibraryOperation::TimeMonotonicNanoseconds);
            }
            if (opcode == IrOpcode::ReferenceContainerElement &&
                operation.immediate == static_cast<std::int64_t>(ContainerProjection::MappedOwner))
            {
                hasMappedReferences_ = true;
                hasPathReferences_ = true;
                hasProjectedReferences_ = true;
                referenceDepth_ = std::max<std::uint32_t>(referenceDepth_, 1U);
            }
            inspectFrames |= opcode == IrOpcode::Call;
            scheduled |= (opcode >= IrOpcode::CreateOperation && opcode <= IrOpcode::YieldTask) ||
                         opcode == IrOpcode::OperationScopeEnd;
        }
        hasManaged_ |= hasAdaptiveMath_;
        hasScheduled_ = scheduled;
        inspectFrames |= scheduled;

        for (const auto& binding : program_.hostBindings())
        {
            auto boundary = cpp_detail::unsupportedContainerSurface(
                program_, binding.result, binding.signature, std::nullopt, output_.get_allocator().resource(), true);
            if (boundary)
            {
                return std::unexpected(std::move(*boundary));
            }
            for (std::size_t index = 0; index < binding.parameters.size(); ++index)
            {
                boundary = cpp_detail::unsupportedContainerSurface(program_,
                                                                   binding.parameters[index],
                                                                   binding.signature,
                                                                   index,
                                                                   output_.get_allocator().resource(),
                                                                   true);
                if (boundary)
                {
                    return std::unexpected(std::move(*boundary));
                }
            }
        }
        if (!cpp_detail::NativeEmitter<Emitter>(*this).supported() ||
            !cpp_detail::HostEmitter<Emitter>(*this).supported(hostStringArguments,
                                                               hostStringResults,
                                                               hostReferences,
                                                               hostStringReferences,
                                                               hostAggregates,
                                                               hasHostAggregateReferences_))
        {
            unsupported("unsupported Native header/type, host binding or scheduled executor in C++ output");
            return std::unexpected(error_);
        }
        if (inspectFrames && !executionPlan_.prepare(program_, stop_))
        {
            fail(CppEmissionErrorKind::Cancelled, "compiled continuation indexing cancelled");
            return std::unexpected(error_);
        }
        hasFrames_ = executionPlan_.hasFrames();
        partitioned_ = options_.programOutput != nullptr && CppProgramSources::required(program_);
        const bool localLibraryCalls = inspectFrames && options_.programOutput && !partitioned_ && !hasHosts_ &&
                                       !hasHostObjects_ && options_.callLimits.valid();
        const auto localRoots = localLibraryCalls ? options_.externalFunctions : std::span<const IrFunctionId>{};
        if (!scalarInvocations_.prepare(program_,
                                        executionPlan_,
                                        stop_,
                                        (hasFrames_ || !localRoots.empty()) && !hasForeign_ && !hasScheduled_ &&
                                            !hasHostObjectTypes_ && !options_.publishManagedReferences,
                                        localRoots))
        {
            fail(CppEmissionErrorKind::Cancelled, "exclusive scalar invocation analysis cancelled");
            return std::unexpected(error_);
        }
        hasStructs_ = program_.structTypeCount() != 0;
        if (partitioned_ && options_.internalLinkage && options_.sharedNamespace.empty())
        {
            unsupported("partitioned library output requires a unique private namespace");
            return std::unexpected(error_);
        }
        if (!options_.sharedNamespace.empty() &&
            (options_.sharedNamespace.front() != '_' &&
             !(options_.sharedNamespace.front() >= 'a' && options_.sharedNamespace.front() <= 'z')))
        {
            unsupported("invalid shared implementation namespace");
            return std::unexpected(error_);
        }
        for (const char character : options_.sharedNamespace)
        {
            if (character != '_' && !(character >= 'a' && character <= 'z') && !(character >= '0' && character <= '9'))
            {
                unsupported("invalid shared implementation namespace");
                return std::unexpected(error_);
            }
        }

        if (options_.internalLinkage && entry_ != kInvalidIrFunctionId)
        {
            unsupported("private library engine must not define an entry function");
            return std::unexpected(error_);
        }
        if (entry_ != kInvalidIrFunctionId)
        {
            const auto& entry = program_.function(entry_);
            if (entry.returnType != ValueType::I32 || entry.parameterCount > 1)
            {
                unsupported("entry must return i32 with no parameters or one string array");
                return std::unexpected(error_);
            }
            if (entry.parameterCount == 1)
            {
                const auto parameter = program_.parameterRegister(entry.parameterOffset);
                if (program_.registerType(parameter) != ValueType::DynamicArray ||
                    program_.arrayType(program_.registerArrayType(parameter)).element.type != ValueType::String)
                {
                    unsupported("entry parameter must be a dynamic string array");
                    return std::unexpected(error_);
                }
                hasEntryArguments_ = true;
            }
        }
        const bool staticHost = !options_.staticHostHeader.empty() || !options_.staticHostFactory.empty();
        if (staticHost && (!hasHosts_ || !validHostImplementationPath(options_.staticHostHeader) ||
                           !validHostFactoryName(options_.staticHostFactory)))
        {
            unsupported(
                "static Host selection requires a portable header and qualified factory for used Host bindings");
            return std::unexpected(error_);
        }
        if (options_.executable &&
            (entry_ == kInvalidIrFunctionId || (hasHosts_ && !staticHost) || !options_.callLimits.valid()))
        {
            unsupported("executable output requires an entry, valid call limits and resolved static host adapters");
            return std::unexpected(error_);
        }
        hasComplexTypes_ = hasStructs_ || program_.containerTypeCount() != 0 || hostAggregates;
        for (IrArrayId id = 0; id < program_.arrayTypeCount() && !(hasFixed_ && hasComplexTypes_ && hasInlineArrays_) &&
                               !stop_.stop_requested();
             ++id)
        {
            const auto& array = program_.arrayType(id);
            hasFixed_ |= !array.dynamic;
            hasComplexTypes_ |= inlineType(array.element.type) || array.element.type == ValueType::DynamicArray ||
                                array.element.type == ValueType::Container;
            hasInlineArrays_ |= array.dynamic && inlineType(array.element.type);
        }
        for (IrRegister value = 0;
             value < program_.registerCount() && !(hasFloating_ && hasManaged_) && !stop_.stop_requested();
             ++value)
        {
            const auto valueType = program_.registerType(value);
            const auto target = valueType == ValueType::Reference
                                    ? program_.referenceType(program_.registerReferenceType(value)).target.type
                                    : valueType;
            hasFloating_ |= isFloatingType(target);
            hasManaged_ |= managedType(target);
        }
        for (IrGlobalId value = 0;
             value < program_.globalCount() &&
             !(hasFloating_ && hasManaged_ && (hasFixedGlobals_ || !(hasFixed_ || hasStructs_))) &&
             !stop_.stop_requested();
             ++value)
        {
            hasFloating_ |= isFloatingType(program_.globalType(value));
            hasManaged_ |= managedType(program_.globalType(value));
            hasFixedGlobals_ |= framedGlobal(value);
        }
        // Standalone run() includes initialization before its entry function.
        // Only an empty initialization can share the entry's integer proof here.
        const bool nativeExecutable = options_.executable && hasNatives_ && !hasGlobalInitialization_;
        const bool integerRoots = (!options_.externalFunctions.empty() || nativeExecutable) && !hasScheduled_ &&
                                  !hasHostObjectTypes_ && !options_.publishManagedReferences;
        const bool scalarNatives = integerRoots && (options_.internalLinkage || nativeExecutable) &&
                                   options_.programOutput && hasNatives_ && !hasHosts_ && !hasFrames_ && !hasManaged_;
        if (!integerInvocations_.prepare(
                program_, stop_, integerRoots && (!hasForeign_ || scalarNatives), scalarNatives))
        {
            fail(CppEmissionErrorKind::Cancelled, "integer invocation analysis cancelled");
            return std::unexpected(error_);
        }
        integerNativeRoots_ =
            scalarNatives && (!options_.executable || integerInvocations_.environmentIndependent(entry_));
        if (partitioned_)
        {
            indexInstantiations();
            append("#pragma once\n\n");
        }
        append(hasFloating_ || hasForeign_ ? "#include \"Cpp/FloatingRuntime.h\"\n"
                                           : "#include \"Cpp/ScalarRuntime.h\"\n");
        if (program_.integerOverflowMode() == IntegerOverflowMode::Wrapping)
        {
            append("#include \"Runtime/IntegerWrapping.h\"\n");
        }
        append("#include \"Cpp/InstanceRuntime.h\"\n");
        for (IrStructId id = 0; id < program_.structTypeCount(); ++id)
        {
            const auto kind = program_.structType(id).libraryKind;
            if (runtime::opaqueLibraryStruct(kind))
            {
                append("#include \"Cpp/ClosedLibraryValue.h\"\n");
                break;
            }
        }

        for (const auto& header : kLibraryRuntimeHeaders)
        {
            const auto index = std::to_underlying(header.arguments);
            if (libraryArguments[index])
            {
                append(header.include);
                libraryArguments[index] = false;
            }
        }
        const auto systemIndex = std::to_underlying(LibraryArguments::System);
        const auto arrayIndex = std::to_underlying(LibraryArguments::Array);
        const bool hasSystemLibrary = libraryArguments[systemIndex];
        const bool hasArrayAlgorithms = libraryArguments[arrayIndex];
        const bool hasTryMath = libraryArguments[std::to_underlying(LibraryArguments::TryMath)];
        libraryArguments[systemIndex] = false;
        libraryArguments[arrayIndex] = false;

        // TryMath also uses the scalar runtime. Other remaining kinds only
        // need the scalar header.
        if (libraryArguments.any())
        {
            append("#include \"Cpp/ScalarLibraryRuntime.h\"\n");
        }
        if (hasAdaptiveMath_)
        {
            append("#include \"Cpp/MathEvaluationRuntime.h\"\n");
        }
        if (hasSystemLibrary)
        {
            append("#include \"Runtime/StandardLibrary/CppAdapter.h\"\n");
        }
        if (hasArrayAlgorithms)
        {
            append("#include \"Cpp/ArrayAlgorithmRuntime.h\"\n");
            hasArrayAlgorithmHeader_ = true;
        }
        if (hasTryMath)
        {
            append("#include \"Cpp/TryMathRuntime.h\"\n");
        }
        if (hasFrames_)
        {
            append("#include \"Cpp/ExecutionFrame.h\"\n");
        }
        else if (options_.executable)
        {
            append("#include \"Cpp/FailureTrace.h\"\n");
        }
        if (hasScheduled_)
        {
            append("#include \"Cpp/TaskStorage.h\"\n");
        }
        if (entry_ == kInvalidIrFunctionId && (!hasHosts_ || staticHost))
        {
            append("#include \"Cpp/LibraryRuntime.h\"\n");
        }
        if (staticHost)
        {
            append("#include \"Cpp/StaticHost.h\"\n");
        }
        if (hasHostObjectTypes_)
        {
            append(hasHostObjects_ ? "#include \"Cpp/HostObjectOutput.h\"\n" : "#include \"Cpp/HostObject.h\"\n");
            if (hostAggregates)
            {
                append("#include \"Cpp/HostObjectAggregate.h\"\n");
            }
            if (hasScheduled_)
            {
                append("#include \"Cpp/WorkerSnapshot.h\"\n");
            }
        }
        if (hasNatives_)
        {
            cpp_detail::NativeEmitter<Emitter>(*this).emitIncludes();
        }
        if (hasForeign_)
        {
            append("#include \"Cpp/HostExecution.h\"\n");
            if (hostStringArguments)
            {
                append("#include <string_view>\n");
            }
            if (hostStringResults)
            {
                append("#include \"Cpp/HostStringOutput.h\"\n#include <array>\n");
            }
            if (hostReferences)
            {
                append("#include \"Cpp/HostScalarReference.h\"\n");
            }
            if (hostStringReferences)
            {
                append("#include \"Cpp/HostStringReference.h\"\n");
            }
            if (hostAggregates)
            {
                append("#include \"Cpp/HostAggregateValue.h\"\n#include \"Cpp/HostAggregateGraph.h\"\n"
                       "#include \"Runtime/UnicodeCore.h\"\n");
            }
            if (hasHostAggregateReferences_)
            {
                append("#include \"Cpp/HostAggregateReference.h\"\n");
            }
            if (hasHostObjectReferences_)
            {
                append("#include \"Cpp/HostObjectReference.h\"\n");
            }
        }
        if (entry_ != kInvalidIrFunctionId)
        {
            append("#include <span>\n#include <string_view>\n");
            if (hasEntryArguments_)
            {
                append("#include \"Cpp/EntryArguments.h\"\n");
            }
        }
        if (hasManaged_)
        {
            append("#include \"Cpp/StringRuntime.h\"\n");
            emitUnicodeIncludes();
        }
        else
        {
            // A non-returning function can declare a string result without a
            // managed register. Its signature still needs the type, while the
            // entry needs no managed storage or extra floating boundary.
            for (IrFunctionId id = 0; id < program_.functionCount() && !stop_.stop_requested(); ++id)
            {
                if (managedType(program_.function(id).returnType))
                {
                    append("#include \"Cpp/StringValue.h\"\n");
                    break;
                }
            }
        }
        // Reference representation is known only after the metadata pass.
        // Direct scalar pointers need no unused borrowed domain or guard.
        hasBlockingReferences_ = std::ranges::any_of(program_.hostBindings(),
                                                     [&](const auto& binding)
                                                     {
                                                         return blockingBorrowDomain(binding);
                                                     });
        if (program_.arrayTypeCount() != 0 && !hasProjectedReferences_)
        {
            append("#include \"Cpp/ArrayValue.h\"\n");
        }
        if (program_.arrayTypeCount() != 0)
        {
            append("#include \"Cpp/BoundedCowArray.h\"\n");
            append("#include \"Cpp/LocalAppendArray.h\"\n");
            append("#include \"Cpp/LocalInlineArray.h\"\n");
            append("#include \"Cpp/LocalUniqueArray.h\"\n");
            append("#include <ranges>\n");
            append("#include <type_traits>\n");
        }
        if (hasFixed_ || hasStructs_ || hasPathReferences_ || hasFixedGlobals_)
        {
            append("#include \"Cpp/FixedArrayValue.h\"\n#include \"Cpp/FrameStorage.h\"\n");
            if (hasFixed_)
            {
                append("#include <algorithm>\n#include <array>\n");
            }
            if (hasStructs_ || hasFixed_ || (hasPathReferences_ && program_.containerTypeCount() != 0))
            {
                append("#include \"Cpp/BoundedFrameStorage.h\"\n");
            }
        }
        if (hasInlineArrays_)
        {
            append("#include \"Cpp/InlineArrayValue.h\"\n");
        }
        if (program_.containerTypeCount() != 0)
        {
            bool sequences = false;
            bool associative = false;
            bool matrices = false;
            for (IrContainerId id = 0; id < program_.containerTypeCount(); ++id)
            {
                if (stop_.stop_requested())
                {
                    return std::unexpected(
                        CppEmissionError{CppEmissionErrorKind::Cancelled, {}, "container include selection cancelled"});
                }
                const auto kind = program_.containerType(id).kind;
                sequences |= isSequenceContainerKind(kind);
                matrices |= kind == ContainerKind::Matrix;
                associative |= isMapContainerKind(kind) || isSetContainerKind(kind);
            }
            if (sequences)
            {
                append("#include \"Cpp/SequenceValue.h\"\n");
            }
            if (associative)
            {
                append("#include \"Cpp/MapValue.h\"\n");
            }
            if (matrices)
            {
                append("#include \"Cpp/MatrixValue.h\"\n");
            }
            append("#include \"Cpp/ContainerRuntime.h\"\n");
            append("#include \"Cpp/LocalScalarMap.h\"\n");
            if (hasMappedReferences_)
            {
                append("#include \"Cpp/MappedPathReference.h\"\n");
            }
        }
        openNamespace();
        append("using cpp_runtime::Failure;\nusing cpp_runtime::Location;\n\n");
        emitIntegerInvocationPolicies();
        if (hasNatives_)
        {
            if (!hasHosts_)
            {
                append("using cpp_runtime::HostExecutionFailure;\n\n");
            }
            cpp_detail::NativeEmitter<Emitter>(*this).emitBindings();
        }
        if (hasHosts_ && !hostReferences && !hostAggregates)
        {
            cpp_detail::HostEmitter<Emitter>(*this).emitBindings();
        }
        if (hasComplexTypes_ || hasPathReferences_)
        {
            cpp_detail::TypeEmitter<Emitter>(*this).emit(hasHostObjectTypes_);
            hasHostObjects_ |= hasHostObjectGraphs_;
        }
        else if (options_.internalLinkage && program_.arrayTypeCount() != 0)
        {
            // Library adapters name private aliases even for scalar/string
            // arrays. These independent leaves need no aggregate graph work.
            cpp_detail::TypeEmitter<Emitter>(*this).emitArrayAliases();
        }
        if (hostReferences || hostAggregates)
        {
            cpp_detail::HostEmitter<Emitter>(*this).requireObjectBindings();
            cpp_detail::HostEmitter<Emitter>(*this).emitBindings(hostReferences, hostAggregates);
        }
        if (staticHost && !partitioned_)
        {
            emitStaticHost();
        }
        if (hasFixedGlobals_)
        {
            append("struct GlobalValues\n{\n");
            for (IrGlobalId global = 0; global < program_.globalCount() && !failed_; ++global)
            {
                if (framedGlobal(global))
                {
                    append("    ");
                    type(program_.globalType(global),
                         program_.globalArrayType(global),
                         program_.globalStructType(global),
                         program_.globalContainerType(global));
                    append(" g");
                    number(global);
                    append("{};\n");
                }
            }
            append("};\n\n");
        }
        // Non-leaf and generator functions need charged frame storage. Direct leaf
        // scalar programs retain their allocation-free instance representation.
        managedEnvironment_ = hasManaged_ || hasFloating_ || hasForeign_;
        hasManaged_ |= hasFrames_;
        append("struct State\n{\n");
        cpp_detail::InstanceEmitter<Emitter>(*this).emitStateConstructor();
        if (hasManaged_)
        {
            append("    cpp_runtime::MemoryDomain& memory;\n");
        }
        if (hasFixedGlobals_)
        {
            append("    GlobalValues& fixedGlobals;\n");
        }
        if (hasFrames_)
        {
            append("    cpp_runtime::FramePool frames{memory};\n");
        }
        append("    cpp_runtime::Invocation invocation;\n");
        if (hasMonotonicClock_)
        {
            append("    runtime::stdlib::MonotonicClock& clock;\n");
        }
        if (hasScheduled_)
        {
            append("    cpp_runtime::TaskRuntime& tasks;\n    concurrency::JobContext* job = nullptr;\n");
        }
        if (hasForeign_)
        {
            append("    cpp_runtime::HostExecution& host;\n");
        }
        if (hasHosts_)
        {
            append("    const HostBindings& bindings;\n");
        }
        if (hasHostObjects_)
        {
            append("    cpp_runtime::HostObjectDomain& objects;\n");
        }
        for (IrGlobalId global = 0; global < program_.globalCount() && !failed_; ++global)
        {
            if (framedGlobal(global))
            {
                continue;
            }
            append("    ");
            type(program_.globalType(global),
                 program_.globalArrayType(global),
                 program_.globalStructType(global),
                 program_.globalContainerType(global));
            append(" g");
            number(global);
            append("{};\n");
        }
        append("};\n\n");
        cpp_detail::InstanceEmitter<Emitter>(*this).emitTaskState();
        if (hasFrames_)
        {
            cpp_detail::ExecutionEmitter<Emitter>(*this).declarations();
        }
        for (IrFunctionId function = 0; function < program_.functionCount() && !failed_; ++function)
        {
            if (program_.function(function).kind == FunctionKind::Ordinary || synchronousAsync(function))
            {
                signature(function, {}, false, true);
                append(";\n");
            }
            if (executionPlan_.framed(function))
            {
                if (scalarInvocations_.selected(function))
                {
                    signature(function, {}, false, true, ScalarEntry::Exclusive);
                    append(";\n");
                }
                cpp_detail::ExecutionEmitter<Emitter>(*this).signature(function);
                append(";\n");
            }
            if (partitioned_)
            {
                instantiate(function, true);
            }
        }
        if (hasFrames_)
        {
            cpp_detail::ExecutionEmitter<Emitter>(*this).dispatch();
        }
        if (partitioned_)
        {
            closeNamespace();
            output_.swap(programSources_.shared);
            append("#include \"program-shared.h\"\n");
            openNamespace();
            emitImplementationUnits();
            if (staticHost)
            {
                // A selected adapter may define its factory in the header.
                // Only the root owns that factory; function units need the table.
                emitStaticHost();
            }
        }
        else
        {
            for (IrFunctionId function = 0; function < program_.functionCount() && !failed_; ++function)
            {
                emitFunction(function);
                if (scalarInvocations_.localRoot(function) && !failed_)
                {
                    emitLocalScalarRoot(function);
                }
            }
        }
        cpp_detail::InstanceEmitter<Emitter>(*this).emit(!programSources_.totalExactLeaves.empty() ||
                                                        !programSources_.projectedLocalRoots.empty());
        emitRun();
        closeNamespace();
        if (options_.executable)
        {
            emitMain();
        }
        if (!failed_ && nativeMacroHeader_ != std::string_view::npos)
        {
            // The adapter shares the total output budget and allocator. Keep
            // both strings private until all emission and cancellation checks pass.
            const std::size_t count = nativeGroups_.empty() ? 1 : nativeGroups_.size();
            nativeAdapter_.additional.reserve(count - 1);
            for (std::size_t index = 0; index < count && !failed_; ++index)
            {
                if (index != 0)
                {
                    nativeAdapter_.additional.emplace_back(output_.get_allocator().resource());
                }
                auto& adapter = index == 0 ? nativeAdapter_.primary : nativeAdapter_.additional.back().source;
                output_.swap(adapter);
                cpp_detail::NativeEmitter<Emitter>(*this).emitAdapter(index);
                output_.swap(adapter);
            }
        }
        if (failed_)
        {
            return std::unexpected(error_);
        }
        if (options_.nativeAdapterOutput)
        {
            options_.nativeAdapterOutput->swap(nativeAdapter_);
        }
        if (options_.programOutput)
        {
            options_.programOutput->swap(programSources_);
        }
        return std::move(output_); // Ownership transfer from a member, preserving its allocator.
    }

private:
    template <typename> friend class cpp_detail::TypeEmitter;
    template <typename> friend class cpp_detail::ContainerEmitter;
    template <typename> friend class cpp_detail::MatrixRowLoopEmitter;
    template <typename, std::size_t> friend class cpp_detail::MatrixResultEmitter;
    template <typename> friend class cpp_detail::InstanceEmitter;
    template <typename> friend class cpp_detail::HostEmitter;
    template <typename> friend class cpp_detail::NativeEmitter;
    template <typename> friend class cpp_detail::NativeReferenceEmitter;
    template <typename> friend class cpp_detail::NativeBufferEmitter;
    template <typename> friend class cpp_detail::ExecutionEmitter;
    template <typename> friend class cpp_detail::ReferenceEmitter;
    template <typename> friend class cpp_detail::ScalarReferenceLoopEmitter;
    template <typename> friend class cpp_detail::BranchedElementEmitter;
    template <typename> friend class cpp_detail::ScalarArrayLoopEmitter;
    template <typename> friend class cpp_detail::SingleSlotCowEmitter;
    template <typename> friend class cpp_detail::ScalarAppendEmitter;
    template <typename> friend class cpp_detail::IntegerStringAppendEmitter;
    template <typename> friend class cpp_detail::ScalarAppendLoopEmitter;
    template <typename> friend class cpp_detail::LocalResultEmitter;
    template <typename> friend class cpp_detail::AppendReductionEmitter;
    template <typename> friend class cpp_detail::ReadOnlyAggregateLoopEmitter;
    template <typename> friend class cpp_detail::ReadOnlyScalarLoopEmitter;
    template <typename> friend class cpp_detail::FixedArrayReductionEmitter;
    template <typename> friend class cpp_detail::StringProjectionEmitter;
    template <typename> friend class cpp_detail::AggregateReadEmitter;
    template <typename> friend class cpp_detail::TaskEmitter;
    template <typename> friend class cpp_detail::SystemLibraryEmitter;
    template <typename> friend class cpp_detail::ArrayAlgorithmEmitter;
    template <typename> friend class cpp_detail::TryMathEmitter;
    template <typename> friend class cpp_detail::ClosedNumericEmitter;
    template <typename> friend class cpp_detail::ComplexEmitter;
    template <typename> friend class cpp_detail::ClosedTextEmitter;
    template <typename> friend class cpp_detail::C99NumericEmitter;
    template <typename> friend class cpp_detail::FileStreamEmitter;
    template <typename> friend class cpp_detail::TextUtilityEmitter;
    template <typename> friend class cpp_detail::ExtendedLibraryEmitter;
    template <typename> friend class cpp_detail::TextSetEmitter;
    template <typename> friend class cpp_detail::ArrayTransferEmitter;
    template <typename> friend class cpp_detail::TimeUtilityEmitter;
    template <typename> friend class cpp_detail::NumericTextEmitter;
    template <typename> friend class cpp_detail::IntegerConversionEmitter;
    template <typename> friend class cpp_detail::BinaryEmitter;
    template <typename> friend class cpp_detail::CharacterEmitter;
    const TypedProgram& program_;
    CppEmissionOptions options_;
    std::pmr::string output_;
    CppNativeSources nativeAdapter_;
    CppProgramSources programSources_;
    std::pmr::vector<std::uint8_t> instantiatedFunctions_;
    std::size_t outputBytes_ = 0;
    // Limits template/code emission per object without changing value layout.
    static constexpr auto kDefinitionsPerUnit = CppProgramSources::kDefinitionsPerUnit;
    bool partitioned_ = false;
    std::pmr::vector<const interop::NativeHeaderDefinition*> nativeMacros_;
    std::pmr::vector<cpp_detail::NativeMacroGroup> nativeGroups_;
    std::pmr::vector<cpp_detail::NativeHeaderChoice> nativeGroupHeaders_;
    std::pmr::vector<cpp_detail::NativeBindingChoice> nativeGroupBindings_;
    std::size_t nativeMacroHeader_ = std::string_view::npos;
    // Reuse the existing aggregate dependency traversal for callback ownership
    // preflight. Allocated only for programs declaring opaque host types.
    std::pmr::vector<std::uint8_t> objectKinds_;
    // Empty for zero/one configured Native header; multi-header selection is
    // computed once and retained only until this emission finishes.
    std::pmr::vector<std::uint64_t> nativeHeaderMask_;
    cpp_detail::PrintLiteralPlan printLiterals_;
    bool hasFormattedOutput_ = false;
    cpp_detail::ExecutionPlan executionPlan_;
    enum class LocalFrameKind : std::uint8_t
    {
        None,
        Leaf,
        Matrix,
    };
    std::pmr::vector<LocalFrameKind> localFrames_;
    cpp_detail::ScalarInvocationPlan scalarInvocations_;
    cpp_detail::IntegerInvocationPlan integerInvocations_;
    cpp_detail::StaticReferencePlan staticReferences_;
    cpp_detail::ExactScalarPlan exactScalars_;
    bool integerUnits_ = false;
    cpp_detail::ExactScalarRecurrence::AffineRemainder affineRemainder_{};
    bool exactLeaf_ = false;
    cpp_detail::FiniteScalarLoopPlan finiteScalars_;
    bool finiteScalarBody_ = false;
    cpp_detail::ScalarAggregatePlan scalarAggregates_;
    bool complexLocalBody_ = false;
    bool reusePhase_ = false;
    bool emittedNearestDivision_ = false;
    cpp_detail::ScalarReferenceRegionPlan scalarReferenceRegions_;
    cpp_detail::ScalarReferenceLoopPlan scalarReferenceLoops_;
    cpp_detail::ScalarArrayLoopPlan scalarArrayLoops_;
    cpp_detail::ReadOnlyScalarLoopPlan readOnlyScalarLoops_;
    cpp_detail::ReadOnlyParameterPlan readOnlyParameters_;
    cpp_detail::FixedReadOnlyParameterPlan fixedReadOnlyParameters_;
    cpp_detail::FixedArrayLiteralPlan fixedArrayLiterals_;
    cpp_detail::UniformFixedCopyPlan uniformFixedCopy_;
    cpp_detail::FixedArrayReductionPlan fixedArrayReductions_;
    cpp_detail::ReadOnlyCallPlan readOnlyCalls_;
    cpp_detail::ReadOnlyLiteralPlan readOnlyLiterals_;
    cpp_detail::ReadOnlyGlobalPlan readOnlyGlobals_;
    bool readOnlyGlobalSplit_ = false;
    bool readOnlyGlobalContinuation_ = false;
    cpp_detail::StringProjectionPlan stringProjections_;
    bool refreshProjectionValidity_ = false;
    cpp_detail::BoundedCowArrayPlan boundedCowArrays_;
    bool boundedCowBody_ = false;
    IrRegister cowScratchOwner_ = kInvalidIrRegister;
    bool localInlineBody_ = false;
    bool exclusiveInlineBody_ = false;
    cpp_detail::ScalarAppendPlan scalarAppends_;
    cpp_detail::IntegerStringAppendPlan integerStringAppends_;
    cpp_detail::ScalarAppendLoopPlan scalarAppendLoops_;
    cpp_detail::LocalAppendArrayPlan localAppendArrays_;
    cpp_detail::LocalInlineArrayPlan localInlineArrays_;
    cpp_detail::LocalUniqueArrayPlan localUniqueArrays_;
    cpp_detail::LocalScalarMapPlan localScalarMaps_;
    // One reusable list per emitted generator avoids rescanning scalar scratch
    // at every yield. Only managed/path-reference registers need destruction.
    std::pmr::vector<IrRegister> suspensionCleanup_;
    // emitCpp owns the token for this synchronous emitter's entire lifetime.
    const std::stop_token& stop_;
    SourceRange range_{};
    IrFunctionId function_ = kInvalidIrFunctionId;
    IrInstructionId instruction_ = kInvalidIrInstructionId;
    CppEmissionError error_{CppEmissionErrorKind::InternalFailure, {}, "C++ emission failed"};
    bool failed_ = false;
    IrFunctionId entry_ = kInvalidIrFunctionId;
    bool hasEntryArguments_ = false;
    bool hasHosts_ = false;
    bool hasNatives_ = false;
    bool hasNativeTextScratch_ = false;
    bool hasNativeTextResults_ = false;
    bool hasNativeReferences_ = false;
    bool hasNativeBuffers_ = false;
    bool hasForeign_ = false;
    bool integerNativeRoots_ = false;
    bool groupedNativeLeaves_ = false;
    bool hasHostObjectTypes_ = false;
    bool hasHostObjectGraphs_ = false;
    bool hasHostObjects_ = false;
    bool hasHostAggregateReferences_ = false;
    bool hasHostAggregateConstruction_ = false;
    bool hasHostObjectReferences_ = false;
    bool hasHostObjectStores_ = false;
    bool hasFloating_ = false;
    bool hasArrayAlgorithmHeader_ = false;
    bool hasAdaptiveMath_ = false;
    bool hasBeta_ = false;
    bool reuseBeta_ = false;
    bool hasMonotonicClock_ = false;
    bool hasManaged_ = false;
    bool hasProjectedReferences_ = false;
    bool hasBlockingReferences_ = false;
    bool hasFixed_ = false;
    bool hasFixedGlobals_ = false;
    bool hasGlobalInitialization_ = false;
    bool hasStructs_ = false;
    bool hasComplexTypes_ = false;
    bool hasInlineArrays_ = false;
    bool hasPathReferences_ = false;
    bool hasMappedReferences_ = false;
    bool hasFrames_ = false;
    bool hasScheduled_ = false;
    bool managedEnvironment_ = false;
    bool frameBody_ = false;
    bool elideContainerRoots_ = false;
    IrRegister frameScalarFirst_ = kInvalidIrRegister;
    static constexpr auto kFrameScalarWindow = 2U * cpp_detail::ExecutionPlan::kMaximumDirectRegisters;
    std::bitset<kFrameScalarWindow> frameScalarLocals_;
    bool scalarTailRecursion_ = false;
    bool tailTraceReady_ = false;
    std::optional<SourceRange> tailTraceSite_;
    bool exclusiveScalarBody_ = false;
    bool exclusiveTailQuota_ = false;
    std::uint32_t referenceDepth_ = 0;

    [[nodiscard]] static bool isManaged(ValueType type) noexcept
    {
        return managedType(type);
    }

    void emitIntegerInvocationPolicies()
    {
        append("// Private compiler proof; unknown and generic invocations keep the canonical boundary.\n");
        append("template <std::uint32_t Function>\ninline constexpr bool kRequiresFloatingEnvironment = true;\n");
        std::pmr::vector<IrFunctionId> selected(output_.get_allocator().resource());
        for (const auto function : options_.externalFunctions)
        {
            if (stop_.stop_requested())
            {
                fail(CppEmissionErrorKind::Cancelled, "integer invocation policy emission cancelled");
                return;
            }
            if (integerInvocations_.environmentIndependent(function))
            {
                if (selected.empty())
                {
                    selected.reserve(options_.externalFunctions.size());
                }
                selected.push_back(function);
            }
        }
        // Public aliases may select the same root. One specialization per ID,
        // independent of selection order, avoids repeated definitions.
        std::ranges::sort(selected);
        const auto duplicates = std::ranges::unique(selected);
        selected.erase(duplicates.begin(), duplicates.end());
        for (const auto function : selected)
        {
            if (stop_.stop_requested())
            {
                fail(CppEmissionErrorKind::Cancelled, "integer invocation policy emission cancelled");
                return;
            }
            append("template <> [[maybe_unused]] inline constexpr bool kRequiresFloatingEnvironment<");
            number(function);
            append(integerInvocations_.requiresDeclaredPrecision(function) ? "U> = (FLT_EVAL_METHOD != 0);\n"
                                                                           : "U> = false;\n");
            // A Ready public root enters with zero active frames. Preserve the
            // exact direct-frame charge and all physical storage failure points.
            // The integer policy already excludes foreign and scheduled roots.
            if (!hasForeign_ && options_.programOutput && !executionPlan_.framed(function) &&
                !integerInvocations_.requiresDeclaredPrecision(function) && options_.callLimits.valid() &&
                runtime::callFrameFits(options_.callLimits.maximumStackBytes,
                                       0,
                                       runtime::logicalCallFrameBytes(program_.function(function).registerCount, 0)))
            {
                if (const auto parameter = cpp_detail::tryEmptyArrayZeroResult(program_, function))
                {
                    programSources_.smallArrayResults.push_back({function, *parameter});
                }
            }
        }
        append("\n");
    }

    void taskRuntime(std::string_view name, std::string_view memory, std::string_view backing)
    {
        append("    cpp_runtime::TaskRuntime ");
        append(name);
        append("{");
        append(memory);
        append(", ");
        append(backing);
        append(", concurrency::kDefaultConcurrentJobs, ");
        number(options_.taskWorkerCount);
        append(options_.executable ? "U, cpp_runtime::FailureTrace::active()};\n" : "U};\n");
    }

    [[nodiscard]] static bool isInline(ValueType type) noexcept
    {
        return inlineType(type);
    }

    [[nodiscard]] bool hostObject(ValueType type, IrStructId structure) const noexcept
    {
        return type == ValueType::Struct &&
               program_.structType(structure).hostObject.kind != interop::HostObjectKind::None;
    }

    [[nodiscard]] bool framedGlobal(IrGlobalId value) const noexcept
    {
        return hasScheduled_ || (inlineType(program_.globalType(value)) &&
                                 !hostObject(program_.globalType(value), program_.globalStructType(value)));
    }

    [[nodiscard]] bool containsHostObject(IrTypeMetadata type) const noexcept
    {
        if (objectKinds_.empty())
        {
            return false;
        }
        std::size_t index = 0;
        switch (type.type)
        {
        case ValueType::Struct:
            index = type.structType;
            break;
        case ValueType::FixedArray:
        case ValueType::DynamicArray:
            index = program_.structTypeCount() + static_cast<std::size_t>(type.arrayType);
            break;
        case ValueType::Container:
            index =
                program_.structTypeCount() + static_cast<std::size_t>(program_.arrayTypeCount()) + type.containerType;
            break;
        default:
            return false;
        }
        return (objectKinds_[index] & 1U) != 0;
    }

    [[nodiscard]] IrTypeMetadata registerMetadata(IrRegister value) const
    {
        return program_.registerMetadata(value);
    }

    [[nodiscard]] bool blockingBorrowDomain(const IrHostBinding& binding) const noexcept
    {
        if (binding.executor != interop::HostExecutor::Blocking)
        {
            return false;
        }
        for (const auto& parameter : binding.parameters)
        {
            if (parameter.type == ValueType::Reference &&
                (hasProjectedReferences_ || hasPathReferences_ ||
                 isManaged(program_.referenceType(parameter.referenceType).target.type)))
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool blockingBorrowDomain(IrFunctionId function) const noexcept
    {
        if (!isBlockingHostFunction(program_, function))
        {
            return false;
        }
        const auto& body = program_.function(function);
        const auto& call = program_.instruction(program_.block(body.entryBlock).firstInstruction);
        return blockingBorrowDomain(program_.hostBindings()[call.callee]);
    }

    void emitUnicodeIncludes()
    {
        bool casing = false;
        bool normalization = false;
        bool graphemes = false;
        bool split = false;
        bool format = false;
        // One bounded metadata pass keeps unused Unicode tables and engines out
        // of the generated dependency closure, without buffering emitted bodies.
        for (IrInstructionId id = 0; id < program_.instructionCount() &&
                                     !(casing && normalization && graphemes && split && format &&
                                       (hasProjectedReferences_ || program_.arrayTypeCount() == 0) &&
                                       (hasPathReferences_ || !hasComplexTypes_)) &&
                                     !stop_.stop_requested();
             ++id)
        {
            const auto& instruction = program_.instruction(id);
            switch (instruction.opcode)
            {
            case IrOpcode::StringSplit:
                split = true;
                break;
            case IrOpcode::StringFormat:
                format = true;
                break;
            case IrOpcode::ReferenceContainerElement:
            case IrOpcode::ContainerCursorReference:
                hasProjectedReferences_ = true;
                hasPathReferences_ = true;
                referenceDepth_ = std::max<std::uint32_t>(referenceDepth_, 2U);
                break;
            case IrOpcode::ReferenceArrayElement:
                hasProjectedReferences_ |= program_.arrayType(instruction.arrayType).dynamic;
                hasPathReferences_ |= program_.arrayType(instruction.arrayType).dynamic &&
                                      cppType(program_.arrayType(instruction.arrayType).element.type).empty();
                break;
            case IrOpcode::StringToUpper:
            case IrOpcode::StringToLower:
                casing = true;
                break;
            case IrOpcode::UnicodeNormalizeNfc:
            case IrOpcode::UnicodeNormalizeNfd:
            case IrOpcode::UnicodeIsNormalizedNfc:
            case IrOpcode::UnicodeIsNormalizedNfd:
                normalization = true;
                break;
            case IrOpcode::MakeStringGraphemesView:
            case IrOpcode::StringGraphemeNext:
                graphemes = true;
                break;
            case IrOpcode::StringViewLength:
            case IrOpcode::StringViewIndex:
            case IrOpcode::StringViewSubstring:
            case IrOpcode::StringViewFind:
            case IrOpcode::StringViewFindLast:
                graphemes |= program_.registerType(instruction.first) == ValueType::StringGraphemesView;
                break;
            default:
                break;
            }
        }
        if (casing)
        {
            append("#include \"Cpp/CasingRuntime.h\"\n");
        }
        if (normalization)
        {
            append("#include \"Cpp/NormalizationRuntime.h\"\n");
        }
        if (graphemes)
        {
            append("#include \"Cpp/GraphemeRuntime.h\"\n");
        }
        if (hasPathReferences_)
        {
            append("#include \"Cpp/PathReference.h\"\n");
        }
        else if (hasProjectedReferences_)
        {
            append("#include \"Cpp/ReferenceValue.h\"\n");
        }
        if (split)
        {
            append("#include \"Cpp/SplitRuntime.h\"\n");
        }
        if (format)
        {
            append("#include \"Cpp/FormatRuntime.h\"\n");
        }
    }

    void fail(CppEmissionErrorKind kind, const char* message) noexcept
    {
        if (!failed_)
        {
            error_ = {kind, range_, message};
            failed_ = true;
        }
    }

    void unsupported(const char* message) noexcept
    {
        fail(CppEmissionErrorKind::Unsupported, message);
    }

    void openNamespace()
    {
        if (options_.internalLinkage && !partitioned_)
        {
            append("\nnamespace litrity::generated\n{\nnamespace\n{\nnamespace unit");
            number(options_.unitId);
        }
        else
        {
            append("\nnamespace litrity::generated::");
            if (partitioned_ && !options_.sharedNamespace.empty())
            {
                append(options_.sharedNamespace);
            }
            else
            {
                append("unit");
                number(options_.unitId);
            }
        }
        append("\n{\n");
    }

    void closeNamespace()
    {
        append(options_.internalLinkage && !partitioned_ ? "}\n}\n}\n" : "}\n");
    }

    void emitStaticHost()
    {
        closeNamespace();
        if (partitioned_ && options_.internalLinkage)
        {
            // Keep the selected adapter's typed table spelling local to this
            // root. The actual engine types retain their project-unique names.
            append("\nnamespace litrity::generated\n{\nnamespace unit0 = ");
            append(options_.sharedNamespace);
            append(";\n}\n");
        }
        append("\n#include \"");
        append(options_.staticHostHeader);
        append("\"\n");
        openNamespace();
        append("using StaticHostOwner = typename decltype(::");
        append(options_.staticHostFactory);
        append("())::value_type;\n");
        append("static_assert(std::same_as<decltype(std::declval<StaticHostOwner&>().bindings()), HostBindings>);\n\n");
    }

    void indexInstantiations()
    {
        instantiatedFunctions_.resize(program_.functionCount());
        for (IrFunctionId id = 0; id < program_.functionCount(); ++id)
        {
            const auto& function = program_.function(id);
            instantiatedFunctions_[id] = function.isEntry || function.isInitializer;
        }
        for (IrInstructionId id = 0; id < program_.instructionCount(); ++id)
        {
            if (stop_.stop_requested())
            {
                fail(CppEmissionErrorKind::Cancelled, "C++ function selection cancelled");
                return;
            }
            const auto& instruction = program_.instruction(id);
            if (instruction.opcode == IrOpcode::Call &&
                (!executionPlan_.framed(instruction.callee) || scalarInvocations_.selected(instruction.callee)))
            {
                instantiatedFunctions_[instruction.callee] = 1;
            }
        }
        for (const auto function : options_.externalFunctions)
        {
            if (function >= program_.functionCount() ||
                (program_.function(function).kind != FunctionKind::Ordinary && !synchronousAsync(function)))
            {
                fail(CppEmissionErrorKind::InvalidIr, "invalid external C++ function selection");
                return;
            }
            instantiatedFunctions_[function] = 1;
        }
    }

    void instantiate(IrFunctionId function, bool external)
    {
        for (const auto mode : {std::string_view{"false"}, std::string_view{"true"}})
        {
            if (instantiatedFunctions_[function] != 0)
            {
                signature(function, mode, external);
                append(";\n");
            }
            if (executionPlan_.framed(function))
            {
                if (scalarInvocations_.selected(function))
                {
                    signature(function, mode, external, false, ScalarEntry::Exclusive);
                    append(";\n");
                }
                cpp_detail::ExecutionEmitter<Emitter>(*this).signature(function, mode, external);
                append(";\n");
            }
        }
    }

    template <typename Emit> void implementationUnit(Emit&& emit)
    {
        programSources_.units.emplace_back(0, '\0');
        auto& unit = programSources_.units.back();
        output_.swap(unit);
        append("#include \"program-shared.h\"\n");
        openNamespace();
        emit();
        closeNamespace();
        output_.swap(unit);
    }

    void emitImplementationUnits()
    {
        for (IrStructId first = 0; first < program_.structTypeCount() && !failed_;)
        {
            const auto last = static_cast<IrStructId>(
                first + std::min<std::size_t>(kDefinitionsPerUnit, program_.structTypeCount() - first));
            implementationUnit(
                [&]()
                {
                    cpp_detail::TypeEmitter<Emitter>(*this).emitDefinitions(first, last);
                });
            first = last;
        }
        for (IrFunctionId first = 0; first < program_.functionCount() && !failed_;)
        {
            const auto last = static_cast<IrFunctionId>(
                first + std::min<std::size_t>(kDefinitionsPerUnit, program_.functionCount() - first));
            implementationUnit(
                [&]()
                {
                    for (auto function = first; function < last && !failed_; ++function)
                    {
                        emitFunction(function);
                    }
                    for (auto function = first; function < last && !failed_; ++function)
                    {
                        instantiate(function, false);
                    }
                });
            first = last;
        }
    }

    [[nodiscard]] bool growOutput(std::size_t needed)
    {
        // One contiguous, geometrically grown buffer; no per-instruction strings
        // or formatting streams. Both callers have checked the complete addition
        // and needed > capacity, so capacity < needed <= maximum bounds growth.
        // A standard library may round the actual capacity upward.
        const std::size_t maximum = options_.maximumOutputBytes - outputBytes_ + output_.size();
        const auto capacity = output_.capacity();
        const std::size_t growth = capacity + std::min<std::size_t>(capacity, maximum - capacity);
        output_.reserve(std::max(needed, std::min(maximum, std::max<std::size_t>(std::size_t{4096}, growth))));
        // A resource callback may request cancellation while growing the buffer.
        if (stop_.stop_requested())
        {
            fail(CppEmissionErrorKind::Cancelled, "C++ emission cancelled");
            return false;
        }
        return true;
    }

    void append(std::string_view text)
    {
        if (failed_)
        {
            return;
        }
        if (stop_.stop_requested())
        {
            fail(CppEmissionErrorKind::Cancelled, "C++ emission cancelled");
            return;
        }
        if (text.size() > options_.maximumOutputBytes - outputBytes_)
        {
            fail(CppEmissionErrorKind::ResourceLimit, "C++ output byte limit exceeded");
            return;
        }
        const auto needed = output_.size() + text.size();
        if (needed > output_.capacity() && !growOutput(needed))
        {
            return;
        }
        output_.append(text);
        outputBytes_ += text.size();
    }

    void number(std::uint64_t value)
    {
        std::array<char, 20> digits;
        const auto result = std::to_chars(digits.data(), digits.data() + digits.size(), value);
        append(std::string_view(digits.data(), static_cast<std::size_t>(result.ptr - digits.data())));
    }

    void indentOutput(std::size_t first, bool firstLine = true, std::uint32_t levels = 1)
    {
        if (failed_ || first == output_.size() || levels == 0)
        {
            return;
        }
        const auto last = output_.size();
        auto lines = static_cast<std::size_t>(firstLine);
        for (auto index = first; index < last - 1; ++index)
        {
            lines += output_[index] == '\n';
        }
        if (lines == 0)
        {
            return;
        }
        if (stop_.stop_requested())
        {
            fail(CppEmissionErrorKind::Cancelled, "C++ emission cancelled");
            return;
        }
        constexpr std::size_t kIndentSpaces = 4;
        const auto remaining = options_.maximumOutputBytes - outputBytes_;
        if (std::cmp_greater(levels, remaining / kIndentSpaces))
        {
            fail(CppEmissionErrorKind::ResourceLimit, "C++ output byte limit exceeded");
            return;
        }
        const auto spaces = static_cast<std::size_t>(levels) * kIndentSpaces;
        if (lines > remaining / spaces)
        {
            fail(CppEmissionErrorKind::ResourceLimit, "C++ output byte limit exceeded");
            return;
        }
        const auto added = lines * spaces;
        const auto needed = last + added;
        if (needed > output_.capacity() && !growOutput(needed))
        {
            return;
        }
        // Batch every requested level into one backward suffix pass. The callback
        // reads only the preserved prefix and initializes every added byte; no
        // temporary buffer, zero fill, throwing operation or string access occurs.
        output_.resize_and_overwrite(needed,
                                     [first, firstLine, last, spaces, needed](char* data, std::size_t) noexcept
                                     {
                                         auto write = needed;
                                         for (auto read = last; read != first;)
                                         {
                                             const auto value = data[--read];
                                             if (value == '\n' && read + 1 < last)
                                             {
                                                 write -= spaces;
                                                 std::fill_n(data + write, spaces, ' ');
                                             }
                                             data[--write] = value;
                                         }
                                         if (firstLine)
                                         {
                                             write -= spaces;
                                             std::fill_n(data + write, spaces, ' ');
                                         }
                                         return needed;
                                     });
        outputBytes_ += added;
    }

    void type(ValueType value,
              IrArrayId array = kInvalidIrArrayId,
              IrStructId structure = kInvalidIrStructId,
              IrContainerId container = kInvalidIrContainerId)
    {
        if (value == ValueType::Container || value == ValueType::ContainerCursor)
        {
            append("M");
            number(container);
            if (value == ValueType::ContainerCursor)
            {
                append("::Cursor");
            }
            return;
        }
        if (value == ValueType::Struct)
        {
            append("S");
            number(structure);
            return;
        }
        if (value == ValueType::DynamicArray || value == ValueType::FixedArray)
        {
            if (localInlineBody_ && localInlineArrays_.capacity() != 0 && array == localInlineArrays_.arrayType())
            {
                append("LocalA");
                number(array);
                return;
            }
            if (hasComplexTypes_)
            {
                append("A");
                number(array);
                return;
            }
            const auto& element = program_.arrayType(array).element;
            if (cppType(element.type).empty())
            {
                unsupported("aggregate array elements require a later C++ backend slice");
                return;
            }
            append(value == ValueType::FixedArray ? "cpp_runtime::FixedArray<" : "cpp_runtime::DynamicArray<");
            type(element.type);
            if (value == ValueType::FixedArray)
            {
                append(", ");
                number(program_.arrayType(array).length);
                append("ULL");
            }
            append(">");
            return;
        }
        const auto spelling = cppType(value);
        if (spelling.empty())
        {
            unsupported("value type requires a later C++ backend slice");
            return;
        }
        append(spelling);
    }

    void reg(IrRegister value)
    {
        if (frameBody_ && !scalarTailRecursion_ &&
            (value < frameScalarFirst_ || value - frameScalarFirst_ >= frameScalarLocals_.size() ||
             !frameScalarLocals_[value - frameScalarFirst_]))
        {
            append("suspended.");
        }
        registerName(value);
    }

    // The guarded branch has compared the live count to this local backing's extent.
    void localArrayLoopBound(IrRegister limit, std::uint64_t capacity)
    {
        if (capacity == 0)
        {
            reg(limit);
            return;
        }
        number(capacity);
        append("U");
    }

    void registerName(IrRegister value)
    {
        append("r");
        number(value);
    }

    void globalValue(IrGlobalId value)
    {
        append(framedGlobal(value) ? "state.fixedGlobals.g" : "state.g");
        number(value);
    }

    [[nodiscard]] bool projectedReference(IrRegister value) const noexcept
    {
        if (!hasProjectedReferences_ || program_.registerType(value) != ValueType::Reference)
        {
            return false;
        }
        const auto target = program_.referenceType(program_.registerReferenceType(value)).target.type;
        return hasPathReferences_ ||
               (target != ValueType::DynamicArray && target != ValueType::Container && !inlineType(target));
    }

    [[nodiscard]] bool pathReference(IrRegister value) const noexcept
    {
        return hasPathReferences_ && program_.registerType(value) == ValueType::Reference;
    }

    [[nodiscard]] LocalFrameKind localFrame(IrFunctionId id) const noexcept
    {
        return localFrames_.empty() ? LocalFrameKind::None : localFrames_[id];
    }

    [[nodiscard]] bool localMatrixFrame(IrFunctionId id) const noexcept
    {
        return localFrame(id) == LocalFrameKind::Matrix;
    }

    [[nodiscard]] bool framedRegister(IrRegister value) const noexcept
    {
        return (inlineType(program_.registerType(value)) &&
                !hostObject(program_.registerType(value), program_.registerStructType(value))) ||
               pathReference(value);
    }

    [[nodiscard]] bool storedFrameRegister(IrRegister value) const noexcept
    {
        return framedRegister(value) && !fixedReadOnlyParameters_.borrowed(value) &&
               !scalarAggregates_.omitted(value) && !scalarReferenceRegions_.omitted(value) &&
               !localScalarMaps_.omitted(value);
    }

    void registerType(IrRegister value, bool view = false)
    {
        if (localScalarMaps_.owns(value))
        {
            const auto& container = program_.containerType(program_.registerContainerType(value));
            const auto capacity = scalarAppendLoops_.localMapCapacity(value);
            append(capacity == 0 ? "cpp_runtime::LocalScalarMap<" : "cpp_runtime::ProfiledAscendingMap<Metered, ");
            type(container.key.type);
            append(", ");
            type(container.value.type);
            if (capacity != 0)
            {
                append(", ");
                number(capacity);
                append("U");
            }
            append(">");
            return;
        }
        if (boundedCowBody_ && readOnlyLiterals_.owns(value))
        {
            append("ReadOnlyLiteralArray");
            return;
        }
        const std::uint64_t uniqueCapacity = boundedCowBody_ ? localUniqueArrays_.capacity(program_, value) : 0;
        if (uniqueCapacity != 0)
        {
            append("cpp_runtime::ProfiledLocalUniqueArray<Metered, ");
            type(program_.arrayType(program_.registerArrayType(value)).element.type);
            append(", ");
            number(uniqueCapacity);
            append("U>");
            return;
        }
        const std::uint64_t localCapacity = boundedCowBody_ ? localAppendArrays_.capacity(program_, value) : 0;
        if (localCapacity != 0)
        {
            if (localAppendArrays_.runtimeBacking())
            {
                append("PrivateArray");
                return;
            }
            append("cpp_runtime::ProfiledLocalAppendArray<Metered, ");
            type(program_.arrayType(program_.registerArrayType(value)).element.type);
            append(", ");
            number(localCapacity);
            append("U>");
            return;
        }
        const std::uint64_t capacity = boundedCowBody_ ? boundedCowArrays_.capacity(value) : 0;
        if (capacity != 0)
        {
            append("cpp_runtime::ProfiledCowArray<Metered, ");
            type(program_.arrayType(program_.registerArrayType(value)).element.type);
            append(", ");
            number(capacity);
            append("U>");
            return;
        }
        if (program_.registerType(value) != ValueType::Reference)
        {
            type(program_.registerType(value),
                 program_.registerArrayType(value),
                 program_.registerStructType(value),
                 program_.registerContainerType(value));
            return;
        }
        const auto& reference = program_.referenceType(program_.registerReferenceType(value));
        if (projectedReference(value))
        {
            append(hasPathReferences_ ? (view                   ? "cpp_runtime::ReferencePathView<"
                                         : hasMappedReferences_ ? "cpp_runtime::MappedPathReference<"
                                                                : "cpp_runtime::PathReference<")
                                      : "cpp_runtime::Reference<");
        }
        if (reference.readOnly)
        {
            append("const ");
        }
        type(reference.target.type,
             reference.target.arrayType,
             reference.target.structType,
             reference.target.containerType);
        if (options_.publishManagedReferences && pathReference(value))
        {
            append(view ? ", true>" : ", kReferenceDepth, true, true>");
            return;
        }
        append(pathReference(value) && !view
                   ? (hasHostAggregateReferences_ || hasHostObjectStores_ ? ", kReferenceDepth, true>"
                                                                          : ", kReferenceDepth>")
               : projectedReference(value) ? ">"
                                           : "*");
    }

    void location(SourceRange range)
    {
        append("Location{");
        number(range.sourceId);
        append("U, ");
        number(range.beginOffset);
        append("ULL, ");
        number(range.endOffset);
        append("ULL}");
    }

    void failure(std::string_view code, std::string_view indent = "                ")
    {
        if (tailTraceReady_)
        {
            append("(");
            emitTailTrace();
            append(",\n");
            append(indent);
        }
        append("std::unexpected(Failure{\n");
        append(indent);
        append(code);
        append(",\n");
        append(indent);
        location(range_);
        append(",\n");
        append(indent);
        number(function_);
        append("U})");
        if (tailTraceReady_)
        {
            append(")");
        }
    }

    void prepareTailTrace(IrFunctionId id)
    {
        tailTraceReady_ = options_.executable && scalarTailRecursion_;
        tailTraceSite_.reset();
        if (!tailTraceReady_)
        {
            return;
        }
        const auto& body = program_.function(id);
        for (std::uint32_t index = 0; index < body.blockCount; ++index)
        {
            const auto& block = program_.block(body.firstBlock + index);
            if (!block.reachable)
            {
                continue;
            }
            for (auto cursor = block.firstInstruction; cursor != kInvalidIrInstructionId;
                 cursor = program_.instruction(cursor).next)
            {
                const auto& instruction = program_.instruction(cursor);
                if (instruction.opcode == IrOpcode::Call && instruction.callee == id)
                {
                    if (tailTraceSite_)
                    {
                        tailTraceSite_.reset();
                        return;
                    }
                    tailTraceSite_ = instruction.range;
                }
            }
        }
    }

    void emitTailTrace()
    {
        if (tailTraceSite_)
        {
            append("cpp_runtime::FailureTrace::recordRepeated(\n                ");
            location(*tailTraceSite_);
            append(", ");
            number(function_);
            append(exclusiveTailQuota_ ? "U, tailStartRemaining - tailQuota.remaining)" : "U, tailCalls.count())");
        }
        else
        {
            append("tailTrace.record(");
            number(function_);
            append("U)");
        }
    }

    [[nodiscard]] cpp_detail::ReadOnlyLiteralPlan::Leaf readonlyLeafTemplate(IrFunctionId id)
    {
        cpp_detail::ReadOnlyLiteralPlan::Leaf result;
        if (!cpp_detail::ReadOnlyLiteralPlan::leaf(program_,
                                                   id,
                                                   executionPlan_,
                                                   entry_,
                                                   stop_,
                                                   !partitioned_ && !hasForeign_ && !hasScheduled_ &&
                                                       !options_.publishManagedReferences,
                                                   result))
        {
            fail(CppEmissionErrorKind::Cancelled, "readonly leaf signature analysis cancelled");
        }
        return result;
    }

    enum class ScalarEntry : std::int32_t
    {
        Ordinary,
        Exclusive,
        LocalRoot,
    };

    void signature(IrFunctionId id,
                   std::string_view mode = {},
                   bool external = false,
                   bool declaration = false,
                   ScalarEntry entry = ScalarEntry::Ordinary,
                   std::string_view ordinaryName = "f")
    {
        const auto& function = program_.function(id);
        range_ = function.range;
        const bool entryArguments = id == entry_ && hasEntryArguments_;
        const bool exclusive = entry == ScalarEntry::Exclusive;
        const bool root = entry == ScalarEntry::LocalRoot;
        const bool narrow = !root && scalarInvocations_.localBody(id) && (exclusive || !executionPlan_.framed(id));
        const auto leaf = mode.empty() && entry == ScalarEntry::Ordinary ? readonlyLeafTemplate(id)
                                                                         : cpp_detail::ReadOnlyLiteralPlan::Leaf{};
        if (leaf.selected)
        {
            append(declaration ? "template <bool Metered, bool PreservesMemory = false"
                               : "template <bool Metered, bool PreservesMemory");
            if (leaf.local)
            {
                append(", typename ReadOnlyArray");
                if (declaration)
                {
                    append(" = ");
                    type(ValueType::DynamicArray, leaf.array);
                }
            }
            append(">\n[[nodiscard]] ");
        }
        else if (root || narrow)
        {
            append(root ? "template <bool FactoryUnmetered, bool Metered>\n[[nodiscard]] "
                        : "template <bool Metered, typename InvocationState>\n[[nodiscard]] ");
        }
        else
        {
            append(mode.empty() ? "template <bool Metered>\n[[nodiscard]] "
                   : external   ? "extern template "
                                : "template ");
        }
        append("std::expected<");
        type(inlineType(function.returnType) ? ValueType::Void : function.returnType,
             function.returnArrayType,
             function.returnStructType,
             function.returnContainerType);
        append(", Failure>\n");
        append(root ? "localRoot" : exclusive ? "scalar" : ordinaryName);
        number(id);
        if (!mode.empty())
        {
            append("<");
            append(mode);
            append(">");
        }
        append(narrow ? "(InvocationState& state," : "(State& state,");
        append("\n    Location callSite,\n    std::uint32_t caller");
        if (inlineType(function.returnType))
        {
            append(",\n    [[maybe_unused]] ");
            type(function.returnType, function.returnArrayType, function.returnStructType);
            append("& output");
        }
        for (std::uint32_t index = 0; index < function.parameterCount && !failed_; ++index)
        {
            const auto parameter = program_.parameterRegister(function.parameterOffset + index);
            append(",\n    ");
            if (entryArguments)
            {
                registerType(parameter);
                append("&& p0");
                continue;
            }
            if (leaf.local && index == leaf.parameterIndex)
            {
                append("const ReadOnlyArray& p");
                number(index);
                continue;
            }
            const auto managed = managedType(program_.registerType(parameter));
            if (managed)
            {
                append("const ");
            }
            registerType(parameter, pathReference(parameter));
            if (managed)
            {
                append("&");
            }
            append(" p");
            number(index);
        }
        append(") noexcept");
    }

    [[nodiscard]] bool synchronousAsync(IrFunctionId function) const noexcept
    {
        return std::ranges::binary_search(options_.synchronousAsyncFunctions, function);
    }

    [[nodiscard]] bool scalarTailRecursion(IrFunctionId id)
    {
        if (hasScheduled_ || hasForeign_)
        {
            return false;
        }
        const bool selected = cpp_detail::ScalarTailCallPlan::recursive(program_, id, executionPlan_, stop_);
        if (stop_.stop_requested())
        {
            fail(CppEmissionErrorKind::Cancelled, "scalar tail-call analysis cancelled");
        }
        return selected;
    }

    void emitTailCallGuard(IrFunctionId id)
    {
        append("    if (suspended.next != ");
        number(kInvalidIrInstructionId);
        append("U)\n    {\n        return ");
        const auto track = std::exchange(tailTraceReady_, false);
        failure("DiagnosticCode::InternalFailure");
        tailTraceReady_ = track;
        append(";\n    }\n");
        // This body cannot suspend or expose register addresses. Keep its
        // scalar scratch local rather than publishing every intermediate into
        // the physical frame. Only initialized parameters cross that boundary.
        const auto& function = program_.function(id);
        for (std::uint32_t index = 0; index < function.registerCount && !failed_; ++index)
        {
            const std::uint32_t value = function.firstRegister + index;
            append("    [[maybe_unused]] ");
            registerType(value);
            append(" ");
            registerName(value);
            append(";\n");
        }
        for (std::uint32_t index = 0; index < function.parameterCount && !failed_; ++index)
        {
            const auto value = program_.parameterRegister(function.parameterOffset + index);
            append("    ");
            registerName(value);
            append(" = suspended.");
            registerName(value);
            append(";\n");
        }
        // Only verified integer/bool scratch survives between iterations. There
        // are no destructors, references, callbacks or resumable operations.
        // Keep every logical admission and unwind it on all exits; the original
        // physical frame still owns its own admission and output publication.
        emitTailCallCount(id);
        // The scalar tail certificate admits no memory effect or callback,
        // including through its bounded scalar leaves. Establish the exclusive
        // fact only at the first existing post-admission validity boundary.
        append("    bool tailExclusiveValid = false;\n");
    }

    void emitFrameScalarLocals(IrFunctionId id)
    {
        const auto& function = program_.function(id);
        if (function.kind != FunctionKind::Ordinary || function.isInitializer || hasForeign_ || hasScheduled_ ||
            partitioned_ || options_.publishManagedReferences || !executionPlan_.operations(id).empty() ||
            !executionPlan_.resumes(id).empty())
        {
            return;
        }
        // Keep the charged frame and all addressable/owned values intact. A leaf
        // with no continuation can keep a bounded set of scalars on the native
        // stack for its entire step. Parameters still enter through the frame.
        const auto first = function.firstRegister;
        const auto count = std::min(function.registerCount, kFrameScalarWindow);
        decltype(frameScalarLocals_) selected;
        for (std::uint32_t index = 0; index < count; ++index)
        {
            const auto type = program_.registerType(first + index);
            selected[index] = program_.registerEnumType(first + index) == kInvalidIrEnumId &&
                              (isFloatingType(type) || isIntegerType(type) || type == ValueType::Bool);
        }
        const auto keepInFrame = [&](IrRegister reg)
        {
            if (reg >= first && reg - first < count)
            {
                selected.reset(reg - first);
            }
        };
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            keepInFrame(program_.parameterRegister(function.parameterOffset + index));
        }
        for (std::uint32_t index = 0; index < function.blockCount; ++index)
        {
            const auto& block = program_.block(function.firstBlock + index);
            if (!block.reachable)
            {
                continue;
            }
            for (auto op = block.firstInstruction; op != kInvalidIrInstructionId; op = program_.instruction(op).next)
            {
                const auto& value = program_.instruction(op);
                if (stop_.stop_requested() || value.opcode == IrOpcode::Call || value.callee != kInvalidIrFunctionId)
                {
                    return;
                }
                if (value.opcode == IrOpcode::MakeReference && value.global == kInvalidIrGlobalId)
                {
                    keepInFrame(value.first);
                }
            }
        }
        // Managed and address-taken registers consume no scalar slot. Look
        // past them while retaining the existing native stack scratch limit.
        auto remaining = cpp_detail::ExecutionPlan::kMaximumDirectRegisters;
        frameScalarFirst_ = first;
        for (std::uint32_t index = 0; index < count; ++index)
        {
            if (selected[index])
            {
                if (remaining == 0)
                {
                    selected.reset(index);
                    continue;
                }
                --remaining;
                append("    [[maybe_unused]] ");
                registerType(first + index);
                append(" ");
                registerName(first + index);
                append("{};\n");
            }
        }
        frameScalarLocals_ = selected;
    }

    void emitTailCallCount(IrFunctionId id)
    {
        append("    class TailCalls\n    {\n    public:\n");
        append("        explicit TailCalls(cpp_runtime::Invocation& invocation) noexcept\n");
        append("            : invocation_(invocation)\n        {\n        }\n");
        append("        ~TailCalls()\n        {\n            while (count_ != 0)\n            {\n");
        append("                --count_;\n                invocation_.leave(CompiledFrame");
        number(id);
        append("::kFrameBytes);\n            }\n        }\n");
        append("        void entered() noexcept\n        {\n            ++count_;\n        }\n");
        if (tailTraceReady_ && tailTraceSite_)
        {
            append(
                "        [[nodiscard]] std::uint32_t count() const noexcept\n        {\n            return count_;\n        }\n");
        }
        append("    private:\n        cpp_runtime::Invocation& invocation_;\n        std::uint32_t count_ = 0;\n");
        append("    };\n    TailCalls tailCalls(state.invocation);\n");
        if (tailTraceReady_ && !tailTraceSite_)
        {
            append("    cpp_runtime::TailTrace tailTrace;\n");
        }
    }

    void emitExclusiveScalarFunction(IrFunctionId id)
    {
        if (!scalarInvocations_.selected(id))
        {
            return;
        }
        const auto& function = program_.function(id);
        const auto previousRange = range_;
        const auto previousInstruction = instruction_;
        const auto previousFrame = std::exchange(frameBody_, false);
        const auto previousTail = std::exchange(scalarTailRecursion_, scalarInvocations_.tailRecursive(id));
        const auto previousExclusive = std::exchange(exclusiveScalarBody_, true);
        const auto previousQuota = std::exchange(exclusiveTailQuota_, scalarInvocations_.selfOnlyTail(id));
        const auto previousTrace = tailTraceReady_;
        const auto previousTraceSite = tailTraceSite_;
        prepareTailTrace(id);
        range_ = function.range;
        // Only a successful fN gate or another proved scalar body enters here.
        // Keeping the fallback outside lets closed callers inherit that fact.
        signature(id, {}, false, false, ScalarEntry::Exclusive);
        append("\n{\n");
        append("    constexpr auto kFrameBytes = CompiledFrame");
        number(id);
        append("::kFrameBytes;\n    const auto entryStatus = state.invocation.enter(kFrameBytes);\n");
        append("    if (entryStatus != DiagnosticCode::None)\n    {\n");
        append("        return std::unexpected(Failure{entryStatus, callSite, caller});\n    }\n");
        append("    const cpp_runtime::Frame frame(state.invocation, kFrameBytes);\n");
        for (std::uint32_t index = 0; index < function.registerCount && !failed_; ++index)
        {
            const auto value = function.firstRegister + index;
            append("    [[maybe_unused]] ");
            type(program_.registerType(value));
            append(" ");
            registerName(value);
            append(";\n");
        }
        for (std::uint32_t index = 0; index < function.parameterCount && !failed_; ++index)
        {
            append("    ");
            registerName(program_.parameterRegister(function.parameterOffset + index));
            append(" = p");
            number(index);
            append(";\n");
        }
        if (scalarTailRecursion_)
        {
            if (exclusiveTailQuota_)
            {
                // No callee or callback can observe these logical counters.
                // Preserve each original admission point with a local quota;
                // the initial Frame remains the only published admission.
                append("    auto tailQuota = state.invocation.tailQuota(kFrameBytes);\n");
                if (tailTraceReady_)
                {
                    append(tailTraceSite_ ? "    const auto tailStartRemaining = tailQuota.remaining;\n"
                                          : "    cpp_runtime::TailTrace tailTrace;\n");
                }
                const auto affine = cpp_detail::ExactScalarRecurrence::affineTail(program_, id);
                if (affine.multiplier != 0)
                {
                    append(
                        "    if constexpr (!Metered)\n    {\n        if (const auto value = cpp_runtime::affineTailResult<");
                    number(affine.multiplier);
                    append(", ");
                    number(affine.divisor);
                    append(">(p0, p1, tailQuota))\n        {\n            return *value;\n        }\n    }\n");
                }
            }
            else
            {
                // Nested scalar leaves observe real logical ancestry. Later
                // admissions unwind through this guard before the initial Frame.
                emitTailCallCount(id);
            }
            append("tailEntry:\n");
        }
        emitWorkCharge();
        append("    goto b");
        number(function.entryBlock);
        append(";\n");
        // Emit the proved scalar IR directly; unrelated loop/owner plans must
        // not introduce a second specialization or continuation in this arm.
        for (std::uint32_t index = 0; index < function.blockCount && !failed_; ++index)
        {
            const auto blockId = function.firstBlock + index;
            const auto& block = program_.block(blockId);
            if (!block.reachable)
            {
                continue;
            }
            append("b");
            number(blockId);
            append(":\n{\n");
            auto previous = kInvalidIrInstructionId;
            for (auto instruction = block.firstInstruction; instruction != kInvalidIrInstructionId && !failed_;
                 instruction = program_.instruction(instruction).next)
            {
                instruction_ = instruction;
                const auto& value = program_.instruction(instruction);
                if (value.opcode == IrOpcode::FloatTruncate && emitTruncatedIntegerPair(value))
                {
                    instruction = value.next;
                    previous = instruction;
                    continue;
                }
                emitInstruction(value, previous);
                previous = instruction;
                if (scalarTailRecursion_ && value.opcode == IrOpcode::Call && value.callee == id)
                {
                    instruction = value.next;
                }
            }
            append("}\n");
        }
        append("}\n\n");
        range_ = previousRange;
        instruction_ = previousInstruction;
        frameBody_ = previousFrame;
        scalarTailRecursion_ = previousTail;
        exclusiveScalarBody_ = previousExclusive;
        exclusiveTailQuota_ = previousQuota;
        tailTraceReady_ = previousTrace;
        tailTraceSite_ = previousTraceSite;
    }

    void emitLocalScalarRoot(IrFunctionId id)
    {
        // Only direct, verified scalar calls can observe these counters. The public
        // wrapper has admitted a fresh invocation with this factory's immutable limits.
        // Each callee still charges its own frame and reports its original failure site.
        programSources_.localScalarRoots.push_back(id);
        const bool framed = executionPlan_.framed(id);
        signature(id, {}, false, false, ScalarEntry::LocalRoot);
        const auto arguments = [&]()
        {
            append(", callSite, caller");
            for (std::uint32_t index = 0; index < program_.function(id).parameterCount; ++index)
            {
                append(", p");
                number(index);
            }
            append(");\n");
        };
        append("\n{\n    constexpr auto ordinary = &f");
        number(id);
        append(framed ? "<Metered>;\n" : "<Metered, State>;\n");
        append("    if constexpr (!Metered && FactoryUnmetered)\n    {\n");
        if (hasManaged_)
        {
            append("        if (!state.memory.hasStandardUnboundedUpstream() || !state.memory.exclusivelyValid())\n"
                   "        {\n            static constinit auto* const volatile fallback = ordinary;\n"
                   "            return fallback(state");
            arguments();
            append("        }\n");
        }
        append("        struct Counters\n        {\n            cpp_runtime::Invocation invocation;\n        };\n"
               "        Counters local{cpp_runtime::Invocation{runtime::CallLimits{");
        number(options_.callLimits.maximumCallDepth);
        append("U, ");
        number(options_.callLimits.maximumStackBytes);
        append("ULL}}};\n        return ");
        append(framed ? "scalar" : "f");
        number(id);
        append("<false>(local");
        arguments();
        append("    }\n    else\n    {\n        return ordinary(state");
        arguments();
        append("    }\n}\n\n");
    }

    void emitExclusiveScalarCall(IrFunctionId id)
    {
        if (!scalarInvocations_.selected(id))
        {
            return;
        }
        // This gate does not lock, fail or consume work. Its false arm remains
        // the original frame creation/dispatch path, including invalid domains.
        append("    if (state.memory.exclusivelyValid())\n    {\n        return scalar");
        number(id);
        append("<Metered>(state, callSite, caller");
        for (std::uint32_t index = 0; index < program_.function(id).parameterCount; ++index)
        {
            append(", p");
            number(index);
        }
        append(");\n    }\n");
    }

    void stringLengthSignature(IrFunctionId id)
    {
        // The existing projection proof covers the entire body, including both Ends.
        // Keep the complete diagnostic path callable so a successful inline query
        // can return its scalar directly through an inlined ordinary entry.
        signature(id, {}, false, false, ScalarEntry::Ordinary, "stringLengthFallback");
        append(";\n");
        signature(id);
        const auto& function = program_.function(id);
        const auto view = program_.block(function.entryBlock).firstInstruction;
        const auto viewEnd = stringProjections_.region(view)->viewEnd;
        const auto ownerEnd = program_.instruction(viewEnd).next;
        append(
            "\n{\n    if constexpr (!Metered)\n    {\n"
            "        const auto length = p0.inlineScalarCount();\n"
            "        if (length <= cpp_runtime::String::kInlineCapacity && state.invocation.admitsUnboundedLeaf() &&\n"
            "            state.memory.exclusivelyValid()) [[likely]]\n"
            "        {\n            return length;\n        }\n"
            "        constexpr auto bytes = runtime::logicalCallFrameBytes(");
        number(function.registerCount);
        append(
            "U, 0U);\n        const auto result = p0.checkedCodepointContinuations(state.invocation, state.memory, bytes);\n"
            "        using Fault = cpp_runtime::CodepointProjection;\n"
            "        if (result < Fault::OwnerLimit)\n        {\n            return p0.view().size() - std::to_underlying(result);\n        }\n");
        const auto at = [&](std::string_view fault, std::string_view code, SourceRange range)
        {
            append("        if (result == Fault::");
            append(fault);
            append(")\n        {\n            return ");
            range_ = range;
            failure(code);
            append(";\n        }\n");
        };
        at("OwnerLimit", "DiagnosticCode::ResourceLimitExceeded", function.range);
        at("ViewLimit", "DiagnosticCode::ResourceLimitExceeded", program_.instruction(view).range);
        at("ViewEnd", "DiagnosticCode::InternalFailure", program_.instruction(viewEnd).range);
        at("OwnerEnd", "DiagnosticCode::InternalFailure", program_.instruction(ownerEnd).range);
        append("        const auto code = result == Fault::InvalidLimits ? DiagnosticCode::ApiInvalidArgument :\n"
               "                          result == Fault::DepthLimit ? DiagnosticCode::CallDepthExceeded :\n"
               "                          DiagnosticCode::ResourceLimitExceeded;\n"
               "        return std::unexpected(Failure{code, callSite, caller});\n    }\n"
               "    else\n    {\n        return stringLengthFallback");
        number(id);
        append("<Metered>(state, callSite, caller, p0);\n    }\n}\n");
        signature(id, {}, false, false, ScalarEntry::Ordinary, "stringLengthFallback");
    }

    void emitFunction(IrFunctionId id)
    {
        function_ = id;
        const auto& function = program_.function(id);
        if (hasFormattedOutput_ && !printLiterals_.prepare(program_, function, stop_))
        {
            fail(CppEmissionErrorKind::Cancelled, "print literal analysis cancelled");
            return;
        }
        if (!localScalarMaps_.prepare(program_,
                                      id,
                                      stop_,
                                      !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
                                          !hasMappedReferences_ && !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "local scalar map analysis cancelled");
            return;
        }
        bool fusedArrayBody = false;
        std::size_t fusedArrayFallbackStart = 0;
        if (!fixedArrayLiterals_.prepare(program_, id, stop_, !executionPlan_.framed(id)) ||
            !fixedReadOnlyParameters_.prepare(program_,
                                              id,
                                              stop_,
                                              id != entry_ && !executionPlan_.framed(id) && !hasForeign_ &&
                                                  !hasScheduled_ && !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "fixed array storage analysis cancelled");
            return;
        }
        if (fixedReadOnlyParameters_.selected() && !hasArrayAlgorithmHeader_)
        {
            closeNamespace();
            append("#include \"Cpp/ArrayAlgorithmRuntime.h\"\n");
            openNamespace();
            hasArrayAlgorithmHeader_ = true;
        }
        if (!readOnlyParameters_.prepare(program_,
                                         id,
                                         stop_,
                                         id != entry_ && function.kind == FunctionKind::Ordinary &&
                                             !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
                                             !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "readonly parameter analysis cancelled");
            return;
        }
        if (!readOnlyCalls_.prepare(program_,
                                    id,
                                    executionPlan_,
                                    entry_,
                                    stop_,
                                    !partitioned_ && !hasForeign_ && !hasScheduled_ &&
                                        !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "readonly call analysis cancelled");
            return;
        }
        if (!readOnlyLiterals_.prepare(program_,
                                       id,
                                       executionPlan_,
                                       readOnlyCalls_,
                                       entry_,
                                       stop_,
                                       !partitioned_ && !hasForeign_ && !hasScheduled_ &&
                                           !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "readonly literal analysis cancelled");
            return;
        }
        if (!readOnlyGlobals_.prepare(program_,
                                      id,
                                      executionPlan_,
                                      entry_,
                                      stop_,
                                      !partitioned_ && !hasForeign_ && !hasScheduled_ &&
                                          !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "readonly global analysis cancelled");
            return;
        }
        if (!boundedCowArrays_.prepare(program_,
                                       id,
                                       stop_,
                                       !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
                                           !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "bounded COW array analysis cancelled");
            return;
        }
        if (!localUniqueArrays_.prepare(program_,
                                        id,
                                        boundedCowArrays_,
                                        stop_,
                                        !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
                                            !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "local unique array analysis cancelled");
            return;
        }
        boundedCowBody_ = true;
        if (hasFloating_ && !exactScalars_.prepare(program_, id, stop_))
        {
            fail(CppEmissionErrorKind::Cancelled, "exact scalar analysis cancelled");
            return;
        }
        integerUnits_ = hasFloating_ && program_.integerOverflowMode() == IntegerOverflowMode::Wrapping &&
                        !executionPlan_.framed(id) && exactScalars_.canUseIntegerUnits(program_, function);
        finiteScalarBody_ = false;
        if (hasFloating_ && !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
            !options_.publishManagedReferences)
        {
            if (!finiteScalars_.prepare(program_, id, stop_))
            {
                fail(CppEmissionErrorKind::Cancelled, "finite scalar loop analysis cancelled");
                return;
            }
            finiteScalarBody_ = finiteScalars_.enabled();
        }
        elideContainerRoots_ = false;
        const bool privateContainers =
            program_.containerTypeCount() != 0 && !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
            !options_.publishManagedReferences &&
            cpp_detail::ContainerEmitter<Emitter>(*this).privateScalarContainerLeaf(function);
        if (!staticReferences_.prepare(program_,
                                       id,
                                       stop_,
                                       (hasPathReferences_ || privateContainers) && !hasMappedReferences_ &&
                                           !hasForeign_ && !hasScheduled_ && !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "static reference analysis cancelled");
            return;
        }
        // The existing direct plan bounds aggregate-bearing native nesting to
        // four calls and the materialized register chain to 64. Recursive/suspended
        // frames retain their original physical representation.
        if (!scalarAggregates_.prepare(program_,
                                       id,
                                       stop_,
                                       (hasStructs_ || hasFixed_) && !executionPlan_.framed(id) && !hasForeign_ &&
                                           !hasScheduled_ && !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "scalar aggregate storage analysis cancelled");
            return;
        }
        uniformFixedCopy_ = {};
        if (hasFixed_ && !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
            !options_.publishManagedReferences)
        {
            const auto plan = cpp_detail::UniformFixedCopyPlan::analyze(program_, function, stop_);
            if (plan.selected() && scalarAggregates_.constructionDestination(plan.temporary) == plan.owner)
            {
                uniformFixedCopy_ = plan;
            }
        }
        reusePhase_ = false;
        reuseBeta_ = hasBeta_ && function.kind == FunctionKind::Ordinary && !executionPlan_.framed(id) &&
                     program_.integerOverflowMode() == IntegerOverflowMode::Wrapping &&
                     cpp_detail::C99NumericEmitter<Emitter>::reusableBeta(program_, function, stop_);
        complexLocalBody_ =
            hasStructs_ && program_.integerOverflowMode() == IntegerOverflowMode::Wrapping &&
            cpp_detail::ComplexLocalPlan::select(program_, function, scalarAggregates_, reusePhase_, stop_);
        if (complexLocalBody_)
        {
            if (!finiteScalars_.prepareComplexInputs(program_, function, exactScalars_, stop_))
            {
                fail(CppEmissionErrorKind::Cancelled, "complex scalar analysis cancelled");
                return;
            }
            finiteScalarBody_ = finiteScalars_.enabled();
        }
        if (!scalarReferenceRegions_.prepare(program_,
                                             id,
                                             staticReferences_,
                                             stop_,
                                             hasPathReferences_ && !hasMappedReferences_ &&
                                                 !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
                                                 !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "scalar reference region analysis cancelled");
            return;
        }
        if (!scalarReferenceLoops_.prepare(
                program_, id, staticReferences_, scalarReferenceRegions_, scalarAggregates_, stop_))
        {
            fail(CppEmissionErrorKind::Cancelled, "scalar reference loop analysis cancelled");
            return;
        }
        if (!scalarArrayLoops_.prepare(program_,
                                       id,
                                       stop_,
                                       !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
                                           !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "scalar array loop analysis cancelled");
            return;
        }
        if (!readOnlyScalarLoops_.prepare(program_,
                                          id,
                                          stop_,
                                          !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
                                              !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "readonly scalar loop analysis cancelled");
            return;
        }
        if (!fixedArrayReductions_.prepare(program_,
                                           id,
                                           executionPlan_,
                                           stop_,
                                           hasFixed_ && !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
                                               !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "fixed array reduction analysis cancelled");
            return;
        }
        if (hasFixed_ && scalarArrayLoops_.selected() && !hasArrayAlgorithmHeader_)
        {
            for (std::uint32_t block = 0; block < function.blockCount; ++block)
            {
                const auto* loop = scalarArrayLoops_.body(function.firstBlock + block);
                if (loop != nullptr && program_.registerType(loop->owner) == ValueType::FixedArray)
                {
                    closeNamespace();
                    append("#include \"Cpp/ArrayAlgorithmRuntime.h\"\n");
                    openNamespace();
                    hasArrayAlgorithmHeader_ = true;
                    break;
                }
            }
        }
        readOnlyGlobalSplit_ = false;
        readOnlyGlobalContinuation_ = false;
        if (readOnlyScalarLoops_.selected())
        {
            // Publish this dependency only for a selected array access. Reopen the
            // same namespace before the signature; no repeated plan pass or
            // whole-output insertion is needed for rejected global bodies.
            for (std::uint32_t block = 0; block < function.blockCount; ++block)
            {
                const auto* loop = readOnlyScalarLoops_.body(function.firstBlock + block);
                if (loop != nullptr &&
                    (loop->arrayHeader != kInvalidIrBlockId ||
                     readOnlyGlobals_.borrowed(program_.instruction(loop->load).first) ||
                     program_.registerType(program_.instruction(loop->load).first) == ValueType::FixedArray))
                {
                    readOnlyGlobalSplit_ |= readOnlyGlobals_.borrowed(program_.instruction(loop->load).first) &&
                                            readOnlyGlobals_.repeated();
                    if (!hasArrayAlgorithmHeader_)
                    {
                        closeNamespace();
                        append("#include \"Cpp/ArrayAlgorithmRuntime.h\"\n");
                        openNamespace();
                        hasArrayAlgorithmHeader_ = true;
                    }
                }
            }
        }
        if (!stringProjections_.prepare(program_,
                                        id,
                                        stop_,
                                        hasManaged_ && !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
                                            !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "string projection analysis cancelled");
            return;
        }
        if (!integerStringAppends_.prepare(program_,
                                           id,
                                           stop_,
                                           hasManaged_ && !executionPlan_.framed(id) && !hasForeign_ &&
                                               !hasScheduled_ && !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "integer string append analysis cancelled");
            return;
        }
        if (!scalarAppendLoops_.prepare(program_,
                                        id,
                                        stop_,
                                        !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
                                            !options_.publishManagedReferences,
                                        &localScalarMaps_,
                                        &integerStringAppends_))
        {
            fail(CppEmissionErrorKind::Cancelled, "scalar append loop analysis cancelled");
            return;
        }
        if (!localAppendArrays_.prepare(program_,
                                        id,
                                        scalarAppendLoops_,
                                        readOnlyScalarLoops_,
                                        stop_,
                                        !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
                                            !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "local append array analysis cancelled");
            return;
        }
        cpp_detail::AppendReductionEmitter<Emitter> compact(*this);
        if (const auto extent = localAppendArrays_.extentParameter();
            extent && !programSources_.smallArrayResults.empty())
        {
            auto& proofs = programSources_.smallArrayResults;
            const auto proof = std::ranges::lower_bound(proofs, id, {}, &CppProgramSources::SmallArrayResult::function);
            if (proof != proofs.end() && proof->function == id && proof->zeroParameter == *extent)
            {
                // Only this exact compiled representation can avoid allocation at
                // length one. The adapter checks its consumer layout and domain.
                proof->singletonValueParameter = cpp_detail::tryArrayPathResult(program_, id, *extent);
                proof->element = program_.arrayType(localAppendArrays_.arrayType()).element.type;
                proof->localCapacity = localAppendArrays_.capacity();
                proof->compactLocal = !partitioned_ && compact.valid();
            }
        }
        if (!scalarAppends_.prepare(program_,
                                    id,
                                    stop_,
                                    hasStructs_ && !hasForeign_ && !hasScheduled_ && !options_.publishManagedReferences &&
                                        (!executionPlan_.framed(id) || executionPlan_.operations(id).empty())))
        {
            fail(CppEmissionErrorKind::Cancelled, "scalar append analysis cancelled");
            return;
        }
        if (!localInlineArrays_.prepare(program_,
                                        id,
                                        scalarAppends_,
                                        staticReferences_,
                                        scalarReferenceRegions_,
                                        stop_,
                                        hasStructs_ && !executionPlan_.framed(id) && !hasForeign_ && !hasScheduled_ &&
                                            !options_.publishManagedReferences))
        {
            fail(CppEmissionErrorKind::Cancelled, "local inline array analysis cancelled");
            return;
        }
        range_ = function.range;
        append("\n");
        frameBody_ = executionPlan_.framed(id);
        scalarTailRecursion_ = scalarTailRecursion(id);
        prepareTailTrace(id);
        if (failed_)
        {
            return;
        }
        suspensionCleanup_.clear();
        if (function.kind == FunctionKind::Generator || hasScheduled_)
        {
            for (std::uint32_t index = 0; index < function.registerCount; ++index)
            {
                if (stop_.stop_requested())
                {
                    fail(CppEmissionErrorKind::Cancelled, "generator cleanup indexing cancelled");
                    return;
                }
                const std::uint32_t value = function.firstRegister + index;
                if (managedType(program_.registerType(value)) || pathReference(value))
                {
                    suspensionCleanup_.push_back(value);
                }
            }
        }
        bool foldRegularRemainders = !frameBody_ && !scalarTailRecursion_ && !function.isInitializer &&
                                     function.kind == FunctionKind::Ordinary &&
                                     program_.integerOverflowMode() == IntegerOverflowMode::Wrapping;
        std::size_t finiteBodyStart = 0;
        auto affine = cpp_detail::SingleSlotCowReduction::select(program_, function, boundedCowArrays_, stop_);
        if (!affine && localInlineArrays_.capacity() != 0)
        {
            affine = cpp_detail::LocalAggregateReduction::select(program_, function, localInlineArrays_, stop_);
        }
        if (!affine)
        {
            affine = scalarAppendLoops_.affineMapSum(program_, function);
        }
        const bool publicLocal =
            !partitioned_ && options_.programOutput && !hasForeign_ && !hasHosts_ && !hasHostObjects_ &&
            !hasScheduled_ && !hasGlobalInitialization_ &&
            (!frameBody_ || (scalarInvocations_.localRoot(id) && executionPlan_.operations(id).empty())) &&
            integerInvocations_.environmentIndependent(id) && !integerInvocations_.requiresDeclaredPrecision(id) &&
            options_.callLimits.valid() &&
            runtime::callFrameFits(
                options_.callLimits.maximumStackBytes, 0, runtime::logicalCallFrameBytes(function.registerCount, 0)) &&
            std::ranges::find(options_.externalFunctions, id) != options_.externalFunctions.end();
        const bool uniqueSlot = !affine && cpp_detail::LocalResultEmitter<Emitter>(*this).uniqueSlot(publicLocal);
        if (!affine && !uniqueSlot && publicLocal && !options_.publishManagedReferences)
        {
            cpp_detail::LocalResultEmitter<Emitter>(*this).select(compact);
        }
        if (affine)
        {
            append("[[maybe_unused, nodiscard]] constexpr std::int32_t affineLocalResult");
            number(id);
            append("(std::int32_t input) noexcept\n{\n    return static_cast<std::int32_t>(\n"
                   "        static_cast<std::uint32_t>(input) * ");
            number(affine->coefficient);
            append("ULL + ");
            number(affine->offset);
            append("ULL);\n}\n\n");
            if (publicLocal && !frameBody_)
            {
                programSources_.affineLocalRoots.push_back(id);
            }
        }
        exactLeaf_ = !partitioned_ && !frameBody_ && !finiteScalarBody_ && options_.programOutput && !hasForeign_ &&
                     !hasScheduled_ && !hasHosts_ && !hasHostObjects_ &&
                     integerInvocations_.environmentIndependent(id) && options_.callLimits.valid() &&
                     runtime::callFrameFits(options_.callLimits.maximumStackBytes,
                                            0,
                                            runtime::logicalCallFrameBytes(function.registerCount, 0)) &&
                     std::ranges::find(options_.externalFunctions, id) != options_.externalFunctions.end() &&
                     (integerUnits_ ||
                      (program_.integerOverflowMode() == IntegerOverflowMode::Wrapping &&
                       function.returnType == ValueType::I32 &&
                       cpp_detail::ExactScalarRecurrence::hasIntegerRemainder(program_, function, affineRemainder_))) &&
                     totalExactLeaf(function);
        if (exactLeaf_)
        {
            programSources_.totalExactLeaves.push_back(id);
            exactLeafSignature(function);
            append(";\n\n");
        }
        std::size_t localExtentBodyStart = 0;
        const bool publicEmptyFrame = cpp_detail::ScalarArrayLoopEmitter<Emitter>(*this).publicEmptyFrame();
        const auto* projection = programSources_.projection(id);
        const bool sharedFixedFrame =
            publicEmptyFrame || (projection && projection->kind == CppProgramSources::ProjectionKind::FixedCycle);
        std::size_t inlineBodyStart = 0;
        std::size_t nativeBodyStart = 0;
        groupedNativeLeaves_ = !frameBody_ && cpp_detail::NativeEmitter<Emitter>(*this).groupsIntegerLeaves(id);
        if (frameBody_)
        {
            if (localMatrixFrame(id) && options_.programOutput &&
                std::ranges::find(options_.externalFunctions, id) != options_.externalFunctions.end())
            {
                cpp_detail::MatrixRowLoopEmitter<Emitter>::emitLocalRoot(*this, function);
            }
            cpp_detail::ExecutionEmitter<Emitter>(*this).signature(id);
            append("\n{\n");
            if (scalarTailRecursion_)
            {
                emitTailCallGuard(id);
            }
            else
            {
                emitFrameScalarLocals(id);
                cpp_detail::ExecutionEmitter<Emitter>(*this).resumeSwitch(id);
            }
        }
        else
        {
            if (compact.valid())
            {
                compact.helpers();
            }
            if (id != entry_ && function.kind == FunctionKind::Ordinary &&
                stringProjections_.borrowedParameter() != kInvalidIrRegister &&
                program_.instruction(program_.block(function.entryBlock).firstInstruction).opcode ==
                    IrOpcode::MakeStringCodepointsView)
            {
                stringLengthSignature(id);
            }
            else
            {
                signature(id);
            }
            localInlineBody_ = true;
            append("\n{\n");
            if (groupedNativeLeaves_)
            {
                append("    const auto body = [&]<bool AdmittedLeaves>() noexcept -> std::expected<");
                type(function.returnType);
                append(", Failure>\n    {\n");
                nativeBodyStart = output_.size();
            }
            fusedArrayBody = cpp_detail::FixedArrayReductionEmitter<Emitter>(*this).begin();
            fusedArrayFallbackStart = output_.size();
            if (!partitioned_ && readOnlyParameters_.literalCompatible(program_))
            {
                const auto parameter =
                    program_.parameterRegister(function.parameterOffset + readOnlyParameters_.parameterIndex());
                const auto array = program_.registerArrayType(parameter);
                append("    static_assert(std::is_same_v<ReadOnlyArray, ");
                type(ValueType::DynamicArray, array);
                append("> ||\n                  std::is_same_v<ReadOnlyArray, cpp_runtime::LocalUniqueArray<");
                type(program_.arrayType(array).element.type);
                append(", 1U>>);\n");
            }
            if (finiteScalarBody_)
            {
                append("    const auto finiteBody = [&]<bool ProvenFinite>() noexcept -> std::expected<");
                type(function.returnType);
                append(", Failure>\n    {\n");
                finiteBodyStart = output_.size();
            }
            if (id != entry_ && function.kind == FunctionKind::Ordinary && !hasScheduled_ && !hasForeign_ &&
                !options_.publishManagedReferences && !exactLeaf_)
            {
                cpp_detail::TextUtilityEmitter<Emitter>(*this).emitBorrowedRepeat(function);
            }
            append("    constexpr auto kFrameBytes = runtime::logicalCallFrameBytes(");
            number(function.registerCount);
            append("U, 0U);\n    const auto status = state.invocation.enter(kFrameBytes);\n");
            append("    if (status != DiagnosticCode::None)\n    {\n");
            append("        return std::unexpected(Failure{status, callSite, caller});\n    }\n");
            if (readOnlyParameters_.selected() || fixedReadOnlyParameters_.selected() || readOnlyGlobals_.selected() ||
                stringProjections_.borrowedParameter() != kInvalidIrRegister)
            {
                append("    // Closed body: retain logical admission; no body operation observes its counters.\n");
                append("    state.invocation.leave(kFrameBytes);\n");
            }
            else if (groupedNativeLeaves_)
            {
                // Entry above still checks the real limits. Only the admitted
                // body has no child frame or callback that can observe its charge.
                append("    std::optional<cpp_runtime::Frame> frame;\n"
                       "    if constexpr (AdmittedLeaves)\n    {\n        state.invocation.leave(kFrameBytes);\n    }\n"
                       "    else\n    {\n        frame.emplace(state.invocation, kFrameBytes);\n    }\n");
            }
            else
            {
                append("    const cpp_runtime::Frame frame(state.invocation, kFrameBytes);\n");
            }
            if (privateContainers)
            {
                append("    cpp_runtime::MemoryDomain::ContainerFrame<Metered> containerFrame(state.memory);\n");
            }
            if (exactLeaf_)
            {
                // Ordinary calls still enter and leave their real frame. Both
                // entry points execute the very same lowered instructions.
                append("    return exactLeaf");
                number(id);
                append("<Metered>(&state.invocation");
                for (std::size_t index = 0; index < function.parameterCount; ++index)
                {
                    append(", p");
                    number(index);
                }
                append(");\n}\n\n");
                exactLeafSignature(function);
                append("\n{\n");
            }
            if (compact.valid())
            {
                compact.dispatch();
            }
            if (uniqueSlot)
            {
                append("    if constexpr (!Metered)\n    {\n        if (state.memory.permitsBoundedLocalReserve())\n"
                       "        {\n            if (const auto value = projectedLocalResult");
                number(id);
                append("(p0))\n            {\n                return *value;\n            }\n        }\n    }\n");
            }
            if (affine)
            {
                append("    if constexpr (!Metered)\n    {\n        if (state.memory.permitsBoundedLocalReserve())\n"
                       "        {\n            return affineLocalResult");
                number(id);
                append("(p0);\n        }\n    }\n");
            }
            if (readOnlyScalarLoops_.hasByteSnapshot())
            {
                if (const auto split = cpp_detail::SplitReductionPlan::select(program_, function))
                {
                    append(
                        "    if constexpr (!Metered)\n    {\n        if (state.memory.permitsBoundedLocalReserve())\n"
                        "        {\n            constexpr auto tail = cpp_runtime::summarizeSplitSuffix(\n                ");
                    stringViewLiteral(split->suffix);
                    const auto constants = [&]()
                    {
                        for (auto value : {split->separator, split->fieldInitial, split->radix, split->bias})
                        {
                            append(", ");
                            number(value);
                            append("U");
                        }
                    };
                    constants();
                    append(
                        ");\n            const auto delta = cpp_runtime::decimalSplitSum(\n                p0, tail");
                    constants();
                    append(");\n            return static_cast<std::int32_t>(");
                    number(split->initial);
                    append("U + delta * ");
                    number(split->count);
                    append("U);\n        }\n    }\n");
                }
            }
            if (localAppendArrays_.runtimeBacking())
            {
                append("    const auto appendBody = [&]<bool LocalOwners>() noexcept -> std::expected<");
                type(function.returnType);
                append(", Failure>\n    {\n");
                localExtentBodyStart = output_.size();
            }
            if (readOnlyCalls_.enabled())
            {
                append("    bool readonlyExclusiveValid = false;\n");
            }
            if (readOnlyGlobals_.selected())
            {
                append("    bool readonlyGlobalExclusiveValid = false;\n");
            }
            if (readOnlyLiterals_.selected())
            {
                const auto array = readOnlyLiterals_.arrayType();
                const auto element = program_.arrayType(array).element.type;
                append("    // Closed readonly literal: real bounded backing precedes both temporary owner views.\n");
                append("    constexpr bool kReadOnlyLiteralLocal = !Metered && cpp_runtime::LocalUniqueArray<");
                type(element);
                append(", 1U>::kEligible;\n");
                append("    using ReadOnlyLiteralArray = std::conditional_t<kReadOnlyLiteralLocal,\n");
                append("        cpp_runtime::LocalUniqueArray<");
                type(element);
                append(", 1U>, ");
                type(ValueType::DynamicArray, array);
                append(">;\n");
                append("    using ReadOnlyLiteralBacking = std::conditional_t<kReadOnlyLiteralLocal,\n");
                append("        cpp_runtime::LocalUniqueArray<");
                type(element);
                append(", 1U>::Backing, cpp_runtime::EmptyLocalUniqueBacking>;\n");
                append("    ReadOnlyLiteralBacking readonlyLiteralBacking;\n");
            }
            const auto storedOwner = boundedCowArrays_.firstStore();
            if (storedOwner != kInvalidIrRegister && localUniqueArrays_.capacity(program_, storedOwner) == 0 &&
                localAppendArrays_.capacity(program_, storedOwner) == 0)
            {
                cowScratchOwner_ = storedOwner;
                append("    cpp_runtime::ProfiledCowScratch<Metered, ");
                type(program_.arrayType(program_.registerArrayType(storedOwner)).element.type);
                append(", ");
                number(boundedCowArrays_.capacity(storedOwner));
                append("U> cowScratch;\n");
            }
            if (localUniqueArrays_.capacity() != 0)
            {
                append("    // Closed unique array: one fixed resize and no nonempty snapshots.\n");
                append("    cpp_runtime::ProfiledLocalUniqueBacking<Metered, ");
                type(program_.arrayType(localUniqueArrays_.arrayType()).element.type);
                append(", ");
                number(localUniqueArrays_.capacity());
                append("U> localUniqueBacking;\n");
            }
            if (localInlineArrays_.capacity() != 0)
            {
                append("    // Confined full-capacity scalar aggregate array and references.\n");
                append("    using LocalA");
                number(localInlineArrays_.arrayType());
                append(" = cpp_runtime::ProfiledLocalInlineArray<Metered, S");
                number(program_.arrayType(localInlineArrays_.arrayType()).element.structType);
                append(", ");
                number(localInlineArrays_.capacity());
                append("U, true>;\n    using LocalBacking = cpp_runtime::ProfiledLocalInlineBacking<Metered, S");
                number(program_.arrayType(localInlineArrays_.arrayType()).element.structType);
                append(", ");
                number(localInlineArrays_.capacity());
                append("U, true>;\n");
            }
            if (localAppendArrays_.capacity() != 0)
            {
                if (localAppendArrays_.runtimeBacking())
                {
                    append(
                        "    constexpr bool kLocalOwners = !Metered && LocalOwners && cpp_runtime::LocalAppendArray<\n        ");
                    type(program_.arrayType(localAppendArrays_.arrayType()).element.type);
                    append(", ");
                    number(localAppendArrays_.capacity());
                    append("U>::kEligible;\n");
                    append(
                        "    using PrivateArray = cpp_runtime::ProfiledLocalAppendArray<Metered || !LocalOwners,\n        ");
                    type(program_.arrayType(localAppendArrays_.arrayType()).element.type);
                    append(", ");
                    number(localAppendArrays_.capacity());
                    append("U>;\n");
                }
                append("    // Bounded local append backing: closed build then readonly owner group.\n");
                append("    cpp_runtime::ProfiledLocalArrayBacking<");
                append(localAppendArrays_.runtimeBacking() ? "Metered || !LocalOwners, " : "Metered, ");
                type(program_.arrayType(localAppendArrays_.arrayType()).element.type);
                append(", ");
                number(localAppendArrays_.capacity());
                append("U> localArrayBacking;\n");
            }
            if (hasFixed_ || hasStructs_ || hasPathReferences_)
            {
                bool opened = false;
                bool local = true;
                bool containerRoots = !executionPlan_.framed(id);
                bool omitted = fixedReadOnlyParameters_.selected();
                for (std::uint32_t index = 0; index < function.registerCount && !failed_; ++index)
                {
                    const std::uint32_t value = function.firstRegister + index;
                    omitted |= scalarAggregates_.omitted(value) || scalarReferenceRegions_.omitted(value) ||
                               (framedRegister(value) && localScalarMaps_.omitted(value));
                    if (!storedFrameRegister(value))
                    {
                        continue;
                    }
                    // A proven epoch root is a private local PathReference:
                    // its single MakeReference addresses the array owner, not
                    // the descriptor itself. Copies/calls/escapes are excluded
                    // by the region proof; destruction only clears metadata.
                    // Keep the existing whole-holder size/depth bound below.
                    local &= scalarAggregates_.local(value) || scalarReferenceRegions_.epoch(value);
                    containerRoots &= staticReferences_.immediateContainerReceiver(program_, value) ||
                                      staticReferences_.dequeEndpointLoad(program_, value) != kInvalidIrInstructionId;
                    if (!opened)
                    {
                        if (sharedFixedFrame)
                        {
                            append("    using InlineValues = FixedReductionFrame");
                            number(id);
                            append(";\n");
                        }
                        else if (!fusedArrayBody)
                        {
                            append("    struct InlineValues\n    {\n");
                        }
                        opened = true;
                    }
                    if (!fusedArrayBody && !sharedFixedFrame)
                    {
                        append("        ");
                        registerType(value);
                        append(" ");
                        reg(value);
                        append(";\n");
                    }
                }
                if (opened)
                {
                    elideContainerRoots_ = privateContainers && containerRoots && !local && hasPathReferences_ &&
                                           !hasMappedReferences_ && !partitioned_;
                    if (!fusedArrayBody && !sharedFixedFrame)
                    {
                        append("    };\n");
                    }
                    exclusiveInlineBody_ = local && (localInlineArrays_.capacity() != 0 || complexLocalBody_);
                    if (exclusiveInlineBody_)
                    {
                        append("    using InlineFrame = cpp_runtime::BoundedFrameStorage<InlineValues, ");
                        number(cpp_detail::ScalarAggregatePlan::kMaximumLocalBytes);
                        append("U>;\n    const auto inlineBody = [&]<bool Exclusive>() noexcept -> std::expected<");
                        type(function.returnType);
                        append(", Failure>\n    {\n");
                        inlineBodyStart = output_.size();
                    }
                    if (localInlineArrays_.capacity() != 0)
                    {
                        append("    LocalBacking localInlineBacking;\n");
                    }
                    append("    auto aggregates = ");
                    if (exclusiveInlineBody_)
                    {
                        append("[&]() noexcept\n    {\n        if constexpr (Exclusive)\n        {\n"
                               "            using Local = cpp_runtime::LocalFrameStorage<InlineValues>;\n"
                               "            return std::expected<Local, DiagnosticCode>(std::in_place);\n"
                               "        }\n        else\n        {\n"
                               "            return InlineFrame::create(state.memory);\n        }\n    }();\n");
                    }
                    else if (local)
                    {
                        append("cpp_runtime::BoundedFrameStorage<InlineValues, ");
                        number(cpp_detail::ScalarAggregatePlan::kMaximumLocalBytes);
                        append("U>");
                    }
                    else if (elideContainerRoots_)
                    {
                        append("cpp_runtime::reserveElidedRootFrame<InlineValues, ");
                        number(cpp_detail::ScalarAggregatePlan::kMaximumLocalBytes);
                        append("U>(state.memory);\n");
                    }
                    else if (containerRoots)
                    {
                        append("cpp_runtime::BoundedRootReferenceFrame<InlineValues, ");
                        number(cpp_detail::ScalarAggregatePlan::kMaximumLocalBytes);
                        append("U>");
                    }
                    else
                    {
                        append("cpp_runtime::FrameStorage<InlineValues>");
                    }
                    if (!exclusiveInlineBody_ && !elideContainerRoots_)
                    {
                        append("::create(state.memory);\n");
                    }
                    append("    if (!aggregates)\n    {\n");
                    append("        return std::unexpected(Failure{aggregates.error(), callSite, caller});\n    }\n");
                }
                else
                {
                    if (localInlineArrays_.capacity() != 0)
                    {
                        append("    LocalBacking localInlineBacking;\n");
                    }
                    if (omitted)
                    {
                        append("    if (!state.memory.valid())\n    {\n");
                        append(
                            "        return std::unexpected(Failure{DiagnosticCode::InternalFailure, callSite, caller});\n    }\n");
                    }
                }
            }
            if (integerUnits_)
            {
                append("    // Exact dyadic intermediates use signed integer coefficients.\n");
            }
            if (reusePhase_)
            {
                append("    const runtime::standardMath::PhaseEvaluation phase;\n");
            }
            if (reuseBeta_)
            {
                append("    runtime::BetaEvaluation beta;\n");
            }
            if (uniformFixedCopy_.selected())
            {
                append("    // Closed uniform fixed array and its single-index copy.\n    ");
                type(program_.arrayType(program_.registerArrayType(uniformFixedCopy_.owner)).element.type);
                append(" fixedOriginal, fixedCopy;\n    bool fixedExclusiveValid = false;\n");
            }
            // The mandatory IR verifier proves definite initialization along every
            // reachable path. Scalar scratch needs no redundant zero fill; parameter
            // copies below precede the entry jump. Globals retain their defined zero.
            for (std::uint32_t index = 0; index < function.registerCount && !failed_; ++index)
            {
                const std::uint32_t value = function.firstRegister + index;
                const auto valueType = program_.registerType(value);
                foldRegularRemainders =
                    foldRegularRemainders &&
                    (isIntegerType(valueType) || isFloatingType(valueType) || valueType == ValueType::Bool);
                if (fixedArrayLiterals_.load(value) != kInvalidIrInstructionId)
                {
                    continue;
                }
                if (value == stringProjections_.borrowedParameter())
                {
                    append("    const auto& ");
                    reg(value);
                    append(" = p0;\n");
                    continue;
                }
                if (fixedReadOnlyParameters_.borrowed(value))
                {
                    append("    [[maybe_unused]] const auto& ");
                    reg(value);
                    append(" = p");
                    number(fixedReadOnlyParameters_.parameterIndex());
                    append(";\n");
                    continue;
                }
                if (scalarAggregates_.omitted(value) || scalarReferenceRegions_.omitted(value) ||
                    localScalarMaps_.omitted(value) ||
                    ((valueType == ValueType::String || isStringViewType(valueType)) &&
                     stringProjections_.omitted(value)))
                {
                    continue;
                }
                if (framedRegister(value))
                {
                    if (elideContainerRoots_)
                    {
                        continue;
                    }
                    if (complexLocalBody_)
                    {
                        // Retain the original holder and its admission/allocation size. The verified
                        // scalar scratch has block-local lifetime and never escapes this direct frame.
                        append("    [[maybe_unused]] runtime::ComplexValue<");
                        const auto& model = program_.structType(program_.registerStructType(value));
                        type(program_.structFieldType(model.fieldOffset).type);
                        append("> ");
                        reg(value);
                        append("{};\n");
                        continue;
                    }
                    append("    [[maybe_unused]] auto& ");
                    reg(value);
                    append(" = aggregates->value().");
                    reg(value);
                    append(";\n");
                    continue;
                }
                append("    [[maybe_unused]] ");
                if (readOnlyGlobals_.borrowed(value))
                {
                    append("const auto& ");
                    reg(value);
                    append(" = ");
                    globalValue(readOnlyGlobals_.global());
                    append(";\n");
                    continue;
                }
                if (readOnlyParameters_.borrowed(value))
                {
                    append("const auto& ");
                    reg(value);
                    append(" = p");
                    number(readOnlyParameters_.parameterIndex());
                    append(";\n");
                    continue;
                }
                if (integerUnits_ && isFloatingType(valueType))
                {
                    append("std::int32_t");
                }
                else
                {
                    registerType(value);
                }
                append(" ");
                reg(value);
                if (localScalarMaps_.owns(value))
                {
                    append("(state.memory)");
                }
                if (const auto* literal = stringProjections_.literalInitialization();
                    literal != nullptr && literal->owner == value)
                {
                    // A fresh entry literal owns no storage and cannot fail. Its
                    // prvalue constructs directly here without an empty release.
                    const auto previousRange = range_;
                    range_ = program_.instruction(literal->load).range;
                    append(" = ");
                    stringLiteral(program_.stringConstant(program_.instruction(literal->load).stringConstant));
                    range_ = previousRange;
                }
                append(";\n");
            }
            for (std::uint32_t index = 0; index < function.registerCount && !failed_; ++index)
            {
                const std::uint32_t value = function.firstRegister + index;
                if (!scalarReferenceRegions_.epoch(value))
                {
                    continue;
                }
                const auto& target = program_.referenceType(program_.registerReferenceType(value)).target;
                const auto& element = program_.arrayType(target.arrayType).element;
                append("    ");
                type(element.type, element.arrayType, element.structType, element.containerType);
                append("* epochBase");
                number(value);
                append(" = nullptr;\n");
                append("    bool epochExclusiveValid");
                number(value);
                append(" = false;\n");
            }
            cpp_detail::ScalarReferenceLoopEmitter<Emitter>(*this).declareCaches();
            for (std::uint32_t index = 0; index < function.parameterCount && !failed_; ++index)
            {
                const auto parameter = program_.parameterRegister(function.parameterOffset + index);
                if (id == entry_ && hasEntryArguments_)
                {
                    // IR verification forbids ordinary calls to entry. Its only
                    // caller transfers this fresh, unpublished argument array.
                    append("    ");
                    reg(parameter);
                    append(" = std::move(p0);\n");
                    continue;
                }
                if (pathReference(parameter))
                {
                    append("    {\n        const auto value = ");
                    reg(parameter);
                    append(".assign(p");
                    number(index);
                    append(")");
                    finishStatus();
                    continue;
                }
                if (inlineType(program_.registerType(parameter)))
                {
                    if (fixedReadOnlyParameters_.borrowed(parameter))
                    {
                        append(
                            "    // Borrow a closed readonly fixed-array parameter; validate at its original copy.\n");
                        append("    {\n        const auto value = cpp_runtime::ArrayAlgorithmAccess<\n            ");
                        registerType(parameter);
                        append(">::validate(p");
                        number(index);
                        append(")");
                        finishStatus();
                        continue;
                    }
                    append("    {\n        const auto value = ");
                    reg(parameter);
                    append(".copyFrom(p");
                    number(index);
                    append(")");
                    finishStatus();
                    continue;
                }
                if (managedType(program_.registerType(parameter)))
                {
                    if (parameter == stringProjections_.borrowedParameter())
                    {
                        append("    if (!p0.hasCloneCapacity(1U))\n    {\n        return ");
                        failure("DiagnosticCode::ResourceLimitExceeded");
                        append(";\n    }\n");
                        continue;
                    }
                    if (readOnlyParameters_.borrowed(parameter))
                    {
                        append("    // Borrow a closed readonly array parameter; preserve its admission failure.\n");
                        append("    if (p");
                        number(index);
                        append(".referenceCount() == std::numeric_limits<std::size_t>::max())\n    {\n        return ");
                        failure("DiagnosticCode::ResourceLimitExceeded");
                        append(";\n    }\n");
                        continue;
                    }
                    append("    {\n        auto value = p");
                    number(index);
                    append(".clone()");
                    finishValue(parameter);
                    continue;
                }
                append("    ");
                reg(parameter);
                append(" = p");
                number(index);
                append(";\n");
            }
        }
        if (usesStringAppendCursor())
        {
            append("    cpp_runtime::String::AppendCursor appendCursor(");
            reg(stringProjections_.appendOwner());
            append(");\n");
        }
        if (stringProjections_.cachesValidity())
        {
            append("    bool projectionExclusiveValid = false;\n");
            for (std::size_t slot = 0; slot < stringProjections_.cachedOwnerCount(); ++slot)
            {
                append("    bool projectionBorrowed");
                number(slot);
                append(" = false;\n    std::string_view projectionBytes");
                number(slot);
                append(";\n");
            }
        }
        if (readOnlyScalarLoops_.hasByteSnapshot())
        {
            append("    [[maybe_unused]] bool borrowedByteCleanup = false;\n");
        }
        if (scalarTailRecursion_)
        {
            append("tailEntry:\n");
        }
        emitWorkCharge();
        refreshProjectionValidity_ = true;
        emitProjectionEntry(function.entryBlock);
        append("    goto b");
        number(function.entryBlock);
        append(";\n");
        emittedNearestDivision_ = false;
        emitFunctionBlocks(function,
                           foldRegularRemainders,
                           !affine && boundedCowArrays_.firstStore() != kInvalidIrRegister,
                           privateContainers);
        if (exclusiveInlineBody_)
        {
            indentOutput(inlineBodyStart);
            // The local plan excludes calls, managed fields and escaping owners.
            // Require both physical layouts to be local before caching validity.
            // When range admission fails, reuse the body with per-operation validity checks.
            // A second exclusive division loop would duplicate the arithmetic fallback.
            append(emittedNearestDivision_ ? "    };\n    if constexpr (ProvenFinite && !Metered &&\n"
                                           : "    };\n    if constexpr (!Metered &&\n");
            if (localInlineArrays_.capacity() != 0)
            {
                append("                  !std::is_same_v<LocalBacking, cpp_runtime::EmptyLocalInlineBacking> &&\n");
            }
            append(
                "                  std::is_same_v<InlineFrame, cpp_runtime::LocalFrameStorage<InlineValues>>)\n    {\n"
                "        if (state.memory.exclusivelyValid())\n        {\n"
                "            return inlineBody.template operator()<true>();\n        }\n"
                "        auto* volatile fallback = +[](const decltype(inlineBody)& body) noexcept\n"
                "        {\n            return body.template operator()<false>();\n        };\n"
                "        return fallback(inlineBody);\n    }\n"
                "    return inlineBody.template operator()<false>();\n");
            exclusiveInlineBody_ = false;
        }
        if (readOnlyGlobalSplit_)
        {
            readOnlyGlobalContinuation_ = true;
            emitFunctionBlocks(function, false);
            readOnlyGlobalContinuation_ = false;
        }
        if (localAppendArrays_.runtimeBacking())
        {
            indentOutput(localExtentBodyStart);
            append("    };\n");
            if (compact.valid())
            {
                append("    if constexpr (!Metered)\n    {\n");
                append("        // Keep the full owner CFG out of the admitted scalar path.\n");
                append("        auto* volatile fallback = +[](const decltype(appendBody)& body) noexcept\n");
                append("        {\n            return body.template operator()<false>();\n        };\n");
                append("        return fallback(appendBody);\n    }\n");
            }
            else
            {
                append("    if constexpr (!Metered)\n    {\n        if (static_cast<std::uint64_t>(p");
                number(*localAppendArrays_.extentParameter());
                append(") <= ");
                number(localAppendArrays_.capacity());
                append("U && state.memory.permitsBoundedLocalReserve())\n        {\n");
                append("            return appendBody.template operator()<true>();\n        }\n    }\n");
            }
            append("    return appendBody.template operator()<false>();\n");
        }
        if (finiteScalarBody_)
        {
            indentOutput(finiteBodyStart);
            append("    };\n");
            bool guarded = false;
            for (std::uint32_t index = 0; index < function.parameterCount; ++index)
            {
                const auto exponent = finiteScalars_.parameterExponent(index);
                if (exponent == cpp_detail::FiniteScalarLoopPlan::kNoGuard)
                {
                    continue;
                }
                const auto parameter = program_.parameterRegister(function.parameterOffset + index);
                const bool narrow = program_.registerType(parameter) == ValueType::F32;
                append(guarded ? " &&\n        " : "    if (");
                append(narrow ? "(std::bit_cast<std::uint32_t>(p" : "(std::bit_cast<std::uint64_t>(p");
                number(index);
                append(narrow ? ") & 2147483647U) <= " : ") & 9223372036854775807ULL) <= ");
                const auto bias = narrow ? 127 : 1023;
                const auto fraction = narrow ? 23U : 52U;
                number(static_cast<std::uint64_t>(exponent + bias) << fraction);
                append(narrow ? "U" : "ULL");
                guarded = true;
            }
            if (guarded)
            {
                append(")\n    {\n        return finiteBody.template operator()<true>();\n    }\n");
                append("    return finiteBody.template operator()<false>();\n");
            }
            else
            {
                append("    return finiteBody.template operator()<true>();\n");
            }
        }
        if (fusedArrayBody)
        {
            indentOutput(fusedArrayFallbackStart);
            append("    }\n");
        }
        if (groupedNativeLeaves_)
        {
            indentOutput(nativeBodyStart);
            append("    };\n    if constexpr (kAllNativeLeavesProven)\n    {\n"
                   "        return state.host.withVerifiedIntegerLeaves(body);\n    }\n"
                   "    return body.template operator()<false>();\n");
        }
        append("}\n");
        frameBody_ = false;
        elideContainerRoots_ = false;
        frameScalarFirst_ = kInvalidIrRegister;
        frameScalarLocals_.reset();
        scalarTailRecursion_ = false;
        boundedCowBody_ = false;
        cowScratchOwner_ = kInvalidIrRegister;
        localInlineBody_ = false;
        integerUnits_ = false;
        exactLeaf_ = false;
        finiteScalarBody_ = false;
        complexLocalBody_ = false;
        if (executionPlan_.framed(id) && (function.kind == FunctionKind::Ordinary || synchronousAsync(id)))
        {
            range_ = function.range;
            if (hasScheduled_ && (function.isEntry || function.kind == FunctionKind::Async))
            {
                cpp_detail::TaskEmitter<Emitter>(*this).wrapper(id);
            }
            else
            {
                cpp_detail::ExecutionEmitter<Emitter>(*this).wrapper(id);
            }
        }
    }

    void emitProjectionEntry(IrBlockId target)
    {
        if (refreshProjectionValidity_ && stringProjections_.cachesValidity() &&
            stringProjections_.preservesMemory(target))
        {
            // A non-failing gate after the original edge charge. Only an
            // effect-free successor may reuse it; shared/invalid domains keep
            // their original End checks. No loop-carried validity update.
            append("    projectionExclusiveValid = state.memory.exclusivelyValid();\n");
        }
    }

    void blockLabel(IrBlockId block)
    {
        append(readOnlyGlobalContinuation_ ? "readonly_b" : "b");
        number(block);
    }

    void emitAffineRemainder(const cpp_detail::ExactScalarRecurrence::AffineRemainder& affine, std::uint32_t frames = 0)
    {
        if (affine.accumulator == kInvalidIrRegister)
        {
            return;
        }
        append("    if constexpr (!Metered)\n    {\n        if (");
        if (frames != 0)
        {
            append("state.invocation.admitsUnboundedLeaf() && ");
            if (frames > 1)
            {
                append("state.invocation.tailQuota(0).remaining >= ");
                number(frames);
                append("U && ");
            }
        }
        reg(affine.counter);
        append(" == 0)\n        {\n            const auto first = runtime::wrappingAdd(\n"
               "                runtime::wrappingMultiply(");
        reg(affine.accumulator);
        append(", std::int32_t{");
        number(affine.multiplier);
        append("}), std::int32_t{");
        number(affine.increment);
        append("});\n            if (first >= 0)\n            {\n"
               "                const auto composed = static_cast<std::uint64_t>(first) * ");
        number(affine.remainingMultiplier);
        append("ULL + ");
        number(affine.remainingIncrement);
        append("ULL;\n                return static_cast<std::int32_t>(composed % ");
        number(affine.divisor);
        append("ULL);\n            }\n        }\n    }\n");
    }

    // Integer-unit lowering has already passed ExactScalarRecurrence's five-block proof:
    // the signed or unsigned counter advances by one and the body is straight-line.
    // Look for a signed (counter + invariant parameter) % positive literal.
    void emitRemainderRuns(const IrFunction& function, IrBlockId headerId)
    {
        const auto& header = program_.block(headerId);
        const auto& bound = program_.instruction(header.firstInstruction);
        const auto& compare = program_.instruction(bound.next);
        const auto counter = compare.first;
        if (program_.registerType(counter) != ValueType::I32 || bound.immediate <= 0 ||
            bound.immediate > std::numeric_limits<std::int32_t>::max())
        {
            return;
        }
        const auto& body = program_.block(program_.instruction(header.lastInstruction).target);
        auto addId = kInvalidIrInstructionId;
        auto literalId = kInvalidIrInstructionId;
        for (auto id = body.firstInstruction; id != body.lastInstruction; id = program_.instruction(id).next)
        {
            const auto& op = program_.instruction(id);
            if (op.opcode == IrOpcode::RemainderI32Checked && addId != kInvalidIrInstructionId &&
                positiveLiteralDivisor(id, literalId))
            {
                const auto& add = program_.instruction(addId);
                const auto divisor = static_cast<std::uint32_t>(program_.instruction(literalId).immediate);
                if (add.opcode == IrOpcode::AddI32Checked && add.result == op.first &&
                    (add.first == counter || add.second == counter))
                {
                    const auto offset = add.first == counter ? add.second : add.first;
                    for (std::uint32_t p = 0; p < function.parameterCount; ++p)
                    {
                        if (offset != counter && offset == program_.parameterRegister(function.parameterOffset + p) &&
                            exactScalars_.singleDefinition(offset))
                        {
                            if (addId == body.firstInstruction &&
                                emitRemainderSum(function, body, op, counter, offset, bound, divisor))
                            {
                                return;
                            }
                            // Small divisors and powers of two already vectorize cheaply.
                            if (exactLeaf_ && divisor >= 5 && !std::has_single_bit(divisor))
                            {
                                emitRemainderRunBody(header, body, id, offset, divisor);
                                return;
                            }
                        }
                    }
                }
            }
            addId = literalId;
            literalId = id;
        }
    }

    // ExactScalarPlan proved that the entire recurrence is losslessly represented by
    // i32 coefficients. Match the rest of the body before replacing its iterations.
    bool emitRemainderSum(const IrFunction& function,
                          const IrBlock& body,
                          const IrInstruction& remainder,
                          IrRegister counter,
                          IrRegister offset,
                          const IrInstruction& bound,
                          std::uint32_t divisor)
    {
        const auto& convert = program_.instruction(remainder.next);
        if (convert.opcode != IrOpcode::ConvertNumericChecked || convert.first != remainder.result ||
            !isFloatingType(program_.registerType(convert.result)))
        {
            return false;
        }
        auto step = convert.result;
        auto next = convert.next;
        std::int64_t scale = 1;
        if (const auto& literal = program_.instruction(next); literal.opcode == IrOpcode::LoadFloat)
        {
            const auto& product = program_.instruction(literal.next);
            if (product.opcode != IrOpcode::MultiplyFloat || product.first != step || product.second != literal.result)
            {
                return false;
            }
            scale = exactScalars_.literalUnits(program_, literal);
            step = product.result;
            next = product.next;
        }
        const auto& combine = program_.instruction(next);
        if ((combine.opcode != IrOpcode::AddFloat && combine.opcode != IrOpcode::SubtractFloat) ||
            combine.second != step)
        {
            return false;
        }
        const auto& store = program_.instruction(combine.next);
        if (store.opcode != IrOpcode::Move || store.first != combine.result || store.result != combine.first ||
            store.next != body.lastInstruction)
        {
            return false;
        }
        // The verified header can exit before the body runs. Its successor can only
        // observe loop writes to previously defined registers. The recurrence proof
        // limits these to counter and accumulator once parameter writes are excluded.
        for (std::uint32_t p = 0; p < function.parameterCount; ++p)
        {
            if (!exactScalars_.singleDefinition(program_.parameterRegister(function.parameterOffset + p)))
            {
                return false;
            }
        }
        append("    if constexpr (!Metered)\n    {\n        constexpr std::int32_t limit = ");
        number(static_cast<std::uint32_t>(bound.immediate));
        append(";\n        auto& counter = ");
        reg(counter);
        append(";\n        if (counter < limit)\n        {\n"
               "            const auto first = runtime::wrappingAdd(counter, ");
        reg(offset);
        append(");\n            const auto count = static_cast<std::uint32_t>(std::int64_t{limit} - counter);\n"
               "            const auto sum = runtime::consecutiveRemainderSum<");
        number(divisor);
        append("U, ");
        number(static_cast<std::uint32_t>(bound.immediate));
        append("U>(first, count);\n            ");
        reg(store.result);
        // The exact recurrence bounds every prefix and each individual step.
        // Use i64 through the addition: the difference between two i32 values can exceed i32.
        append(" = static_cast<std::int32_t>(");
        reg(store.result);
        append(combine.opcode == IrOpcode::AddFloat ? " + sum * " : " - sum * ");
        if (scale < 0)
        {
            append("-");
        }
        number(static_cast<std::uint64_t>(scale < 0 ? -scale : scale));
        append("LL);\n            counter = limit;\n        }\n    }\n");
        // For every input the only backedge is now exhausted or skipped. The
        // total leaf computes solely on argument copies after public admission.
        if (exactLeaf_ && !hasGlobalInitialization_ && !options_.publishManagedReferences &&
            !programSources_.projection(function_))
        {
            programSources_.projectedLocalRoots.push_back(
                {function_, CppProgramSources::ProjectionKind::ClosedRemainderSum});
        }
        return true;
    }

    void emitRemainderRunBody(
        const IrBlock& header, const IrBlock& body, IrInstructionId remainder, IrRegister offset, std::uint32_t divisor)
    {
        const auto& bound = program_.instruction(header.firstInstruction);
        const auto counter = program_.instruction(bound.next).first;
        const auto savedInstruction = instruction_;
        const auto savedRange = range_;
        append("    if constexpr (!Metered)\n    {\n        auto& counter = ");
        reg(counter);
        append(";\n        constexpr std::int32_t limit = ");
        number(static_cast<std::uint32_t>(bound.immediate));
        append(";\n        constexpr std::int32_t divisor = ");
        number(divisor);
        append(";\n        const auto offset = ");
        reg(offset);
        append(";\n        constexpr auto largestOffset = std::numeric_limits<std::int32_t>::max() - (limit - 1);\n"
               "        if (counter >= 0 && counter < limit && offset >= 0 && offset <= largestOffset)\n"
               "        {\n            const auto residue = (offset + counter) % divisor;\n"
               "            const auto replay = [&](std::int32_t first, std::int32_t run) noexcept\n"
               "                -> std::expected<void, Failure>\n            {\n"
               "                for (std::int32_t index = 0; index < run; ++index)\n                {\n");
        const auto begin = output_.size();
        // Replay every register definition, including header temporaries and the
        // original latch. Only the remainder changes within a run. The ordinary
        // header executes again on exit, restoring the final comparison result.
        instruction_ = header.firstInstruction;
        emitInstruction(bound);
        instruction_ = bound.next;
        emitInstruction(program_.instruction(instruction_));
        const auto& latch = program_.block(program_.instruction(body.lastInstruction).target);
        for (const auto* block : {&body, &latch})
        {
            for (auto id = block->firstInstruction; id != block->lastInstruction; id = program_.instruction(id).next)
            {
                instruction_ = id;
                if (id == remainder)
                {
                    append("    ");
                    reg(program_.instruction(id).result);
                    append(" = first + index;\n");
                }
                else
                {
                    emitInstruction(program_.instruction(id));
                }
            }
        }
        indentOutput(begin, true, 4);
        append(
            "                }\n                return {};\n            };\n"
            "            if (const auto prefix = replay(residue, std::min(limit - counter, divisor - residue)); !prefix)\n"
            "            {\n                return std::unexpected(prefix.error());\n            }\n"
            "            while (limit - counter >= divisor)\n            {\n"
            "                if (const auto period = replay(0, divisor); !period)\n"
            "                {\n                    return std::unexpected(period.error());\n                }\n            }\n"
            "            if (const auto tail = replay(0, limit - counter); !tail)\n"
            "            {\n                return std::unexpected(tail.error());\n            }\n        }\n    }\n");
        instruction_ = savedInstruction;
        range_ = savedRange;
    }

    [[nodiscard]] bool usesStringAppendCursor() const noexcept
    {
        return stringProjections_.appendOwner() != kInvalidIrRegister && !readOnlyCalls_.enabled() &&
               !readOnlyGlobalSplit_ && !scalarTailRecursion_;
    }

    void emitFunctionBlocks(const IrFunction& function,
                            bool foldRegularRemainders,
                            bool projectCowSlots = false,
                            bool privateContainers = false)
    {
        for (std::uint32_t index = 0; index < function.blockCount && !failed_; ++index)
        {
            const std::uint32_t blockId = function.firstBlock + index;
            const auto& block = program_.block(blockId);
            if (!block.reachable)
            {
                continue;
            }
            if (!readOnlyGlobalContinuation_ || readOnlyGlobals_.targeted(blockId))
            {
                blockLabel(blockId);
                append(":\n");
            }
            append("{\n");
            if (readOnlyCalls_.enabled() && !readOnlyCalls_.preservesMemory(blockId))
            {
                // Loop emitters can bypass original instructions. Clear before
                // any such path in an effectful block, as well as at each effect.
                append("    readonlyExclusiveValid = false;\n");
            }
            if (usesStringAppendCursor() && !stringProjections_.preservesAppend(blockId))
            {
                append("    appendCursor.publish();\n");
            }
            refreshProjectionValidity_ = !stringProjections_.preservesMemory(blockId);
            if (stringProjections_.cachesValidity() && !stringProjections_.preservesMemory(blockId))
            {
                append("    projectionExclusiveValid = false;\n");
                for (std::size_t slot = 0; slot < stringProjections_.cachedOwnerCount(); ++slot)
                {
                    append("    projectionBorrowed");
                    number(slot);
                    append(" = false;\n");
                }
            }
            cpp_detail::ScalarArrayLoopEmitter<Emitter>(*this).emit(blockId);
            cpp_detail::ScalarReferenceLoopEmitter<Emitter>(*this).emit(blockId);
            if (block.firstInstruction != kInvalidIrInstructionId &&
                program_.instruction(block.firstInstruction).opcode == IrOpcode::ReferenceArrayElement &&
                frameBody_ && hasPathReferences_ && !hasMappedReferences_ && !hasForeign_ && !hasScheduled_ &&
                !readOnlyGlobalSplit_ && !options_.publishManagedReferences &&
                program_.integerOverflowMode() == IntegerOverflowMode::Wrapping)
            {
                cpp_detail::BranchedElementEmitter<Emitter>(*this).emit(blockId);
            }
            cpp_detail::ReadOnlyAggregateLoopEmitter<Emitter>(*this).emit(blockId);
            cpp_detail::ReadOnlyScalarLoopEmitter<Emitter>(*this).emit(blockId);
            cpp_detail::ScalarAppendLoopEmitter<Emitter>(*this).emit(blockId);
            cpp_detail::ContainerEmitter<Emitter>(*this).emitSnapshotSum(blockId);
            if (block.firstInstruction != kInvalidIrInstructionId &&
                (program_.instruction(block.firstInstruction).opcode == IrOpcode::MakeReference ||
                 program_.instruction(block.firstInstruction).opcode == IrOpcode::AddI32Checked))
            {
                cpp_detail::ContainerEmitter<Emitter>(*this).emitSequenceLoop(blockId, true);
            }
            cpp_detail::MatrixRowLoopEmitter<Emitter>::emit(*this, blockId);
            const auto* byteCleanup = readOnlyScalarLoops_.byteCleanup(blockId);
            std::array<IrInstructionId, 3> previous{
                kInvalidIrInstructionId, kInvalidIrInstructionId, kInvalidIrInstructionId};
            for (auto instruction = block.firstInstruction; instruction != kInvalidIrInstructionId && !failed_;
                 instruction = program_.instruction(instruction).next)
            {
                instruction_ = instruction;
                cpp_detail::ScalarReferenceLoopEmitter<Emitter>(*this).invalidate(program_.instruction(instruction));
                const auto& original = program_.instruction(instruction);
                if (privateContainers && original.opcode == IrOpcode::MakeReference)
                {
                    cpp_detail::ContainerEmitter<Emitter>(*this).emitIntegerMapBuild(blockId, instruction);
                }
                if (projectCowSlots && original.opcode == IrOpcode::Move)
                {
                    cpp_detail::SingleSlotCowEmitter<Emitter>(*this).emit(instruction);
                }
                if (byteCleanup != nullptr && instruction == block.firstInstruction)
                {
                    // Preserve the block prologue and bypass the private slots that stayed empty.
                    append("    if (!Metered && borrowedByteCleanup)\n    {\n"
                           "        borrowedByteCleanup = false;\n        goto ");
                    append(readOnlyGlobalContinuation_ ? "readonly_byteCleanup" : "byteCleanup");
                    number(byteCleanup->byteCleanup);
                    append(";\n    }\n");
                }
                if (original.opcode == IrOpcode::MakeStringBytesView ||
                    (original.opcode == IrOpcode::LoadArrayElement &&
                     program_.registerType(original.result) == ValueType::String))
                {
                    cpp_detail::ReadOnlyScalarLoopEmitter<Emitter>(*this).emitByteSnapshot(instruction);
                }
                if (readOnlyCalls_.enabled() && !readOnlyCalls_.preservesInstruction(program_, original, instruction))
                {
                    append("    readonlyExclusiveValid = false;\n");
                }
                if (const auto* literal = stringProjections_.literalInitialization();
                    literal != nullptr && (instruction == literal->load || instruction == literal->move))
                {
                    continue;
                }
                if (uniformFixedCopy_.selected() && emitUniformFixedInstruction(original))
                {
                    if (instruction == uniformFixedCopy_.make)
                    {
                        instruction = original.next;
                    }
                    continue;
                }
                if (original.opcode == IrOpcode::MakeArray)
                {
                    const auto destination = scalarAggregates_.constructionDestination(original.result);
                    if (destination != kInvalidIrRegister)
                    {
                        auto forwarded = original;
                        forwarded.result = destination;
                        emitInstruction(forwarded);
                        instruction = original.next;
                        continue;
                    }
                }
                const auto projectedString = cpp_detail::StringProjectionEmitter<Emitter>(*this, blockId).emit();
                if (projectedString != kInvalidIrInstructionId)
                {
                    instruction = projectedString;
                    continue;
                }
                const auto appended = cpp_detail::ScalarAppendEmitter<Emitter>(*this).emit();
                if (appended != kInvalidIrInstructionId)
                {
                    instruction = appended;
                    continue;
                }
                const auto integerString = cpp_detail::IntegerStringAppendEmitter<Emitter>(*this).emit();
                if (integerString != kInvalidIrInstructionId)
                {
                    instruction = integerString;
                    continue;
                }
                const auto region =
                    cpp_detail::ReferenceEmitter<Emitter>(*this).emitRegion(program_.instruction(instruction));
                if (region != kInvalidIrInstructionId)
                {
                    instruction = region;
                    continue;
                }
                const auto aggregate =
                    cpp_detail::AggregateReadEmitter<Emitter>(*this).emit(program_.instruction(instruction));
                if (aggregate != kInvalidIrInstructionId)
                {
                    instruction = aggregate;
                    continue;
                }
                const auto adjacent =
                    cpp_detail::ReferenceEmitter<Emitter>(*this).emitAdjacent(program_.instruction(instruction));
                if (adjacent != kInvalidIrInstructionId)
                {
                    instruction = adjacent;
                    continue;
                }
                if (original.opcode == IrOpcode::Jump && original.next == kInvalidIrInstructionId)
                {
                    const auto firstOp = program_.instruction(block.firstInstruction).opcode;
                    cpp_detail::ContainerEmitter<Emitter> containers(*this);
                    if (firstOp == IrOpcode::MakeReference)
                    {
                        containers.emitMatrixWritePrefix(blockId);
                    }
                    if (firstOp == IrOpcode::MakeReference || firstOp == IrOpcode::AddI32Checked)
                    {
                        containers.emitSequenceLoop(blockId, false);
                    }
                }
                if (original.opcode == IrOpcode::FloatTruncate && emitTruncatedIntegerPair(original))
                {
                    previous = {previous[2], instruction, original.next};
                    instruction = original.next;
                    continue;
                }
                // A consuming emitter may have skipped instructions. Only an adjacent ordinary
                // emission can supply the literal; the selector checks its exact IR successor.
                if ((original.opcode != IrOpcode::EqualI32 && original.opcode != IrOpcode::NotEqualI32) ||
                    !emitPowerOfTwoRemainderComparison(original, previous))
                {
                    const bool usePrevious =
                        foldRegularRemainders || original.opcode == IrOpcode::ConvertNumericChecked ||
                        original.opcode == IrOpcode::ContainerCall;
                    emitInstruction(original, usePrevious ? previous.back() : kInvalidIrInstructionId);
                }
                previous = {previous[1], previous[2], instruction};
                if (byteCleanup != nullptr && instruction == byteCleanup->byteCleanup)
                {
                    append("}\n");
                    append(readOnlyGlobalContinuation_ ? "readonly_byteCleanup" : "byteCleanup");
                    number(instruction);
                    append(":\n{\n");
                }
                if (readOnlyGlobalContinuation_ && original.opcode == IrOpcode::EndValueLifetime &&
                    readOnlyGlobals_.borrowed(original.first))
                {
                    // Every persistent register lives outside these scopes.
                    // Enter at the exact original instruction boundary, never
                    // across a C++ temporary's initialization or lifetime.
                    append("}\nreadonly_after");
                    number(instruction);
                    append(":\n{\n");
                }
                if (scalarTailRecursion_ && program_.instruction(instruction).opcode == IrOpcode::Call &&
                    program_.instruction(instruction).callee == function_)
                {
                    // Admission and the parallel parameter transfer replace the
                    // verified Call/Return pair; no suspended result is produced.
                    instruction = program_.instruction(instruction).next;
                }
            }
            append("}\n");
        }
    }

    // The integer-coefficient proof excludes observable floating results. A
    // local invocation additionally requires scalar storage and no possible
    // failure for any input when the compiled wrapping policy is in effect.
    [[nodiscard]] bool totalExactLeaf(const IrFunction& function) const noexcept
    {
        if (function.kind != FunctionKind::Ordinary || function.returnEnumType != kInvalidIrEnumId)
        {
            return false;
        }
        for (std::uint32_t n = 0; n < function.registerCount; ++n)
        {
            const auto value = function.firstRegister + n;
            const auto type = program_.registerType(value);
            if ((!isIntegerType(type) && !isFloatingType(type) && type != ValueType::Bool) ||
                program_.registerEnumType(value) != kInvalidIrEnumId)
            {
                return false;
            }
        }
        for (std::uint32_t n = 0; n < function.blockCount; ++n)
        {
            const auto& block = program_.block(function.firstBlock + n);
            auto previous = kInvalidIrInstructionId;
            for (auto id = block.firstInstruction; id != kInvalidIrInstructionId; id = program_.instruction(id).next)
            {
                const auto& op = program_.instruction(id);
                switch (op.opcode)
                {
                case IrOpcode::LoadI32:
                case IrOpcode::LoadBool:
                case IrOpcode::LoadFloat:
                case IrOpcode::Move:
                case IrOpcode::LessI32:
                case IrOpcode::AddI32Checked:
                case IrOpcode::SubtractI32Checked:
                case IrOpcode::MultiplyI32Checked:
                case IrOpcode::NegateI32Checked:
                case IrOpcode::AddFloat:
                case IrOpcode::SubtractFloat:
                case IrOpcode::MultiplyFloat:
                case IrOpcode::Jump:
                case IrOpcode::JumpIfFalse:
                case IrOpcode::Return:
                    break;
                case IrOpcode::ConvertNumericChecked:
                    if (!integerUnits_ || !exactScalars_.exactConversion(program_, op))
                    {
                        return false;
                    }
                    break;
                case IrOpcode::RemainderI32Checked:
                case IrOpcode::DivideI32Checked:
                    if (!positiveLiteralDivisor(id, previous))
                    {
                        return false;
                    }
                    break;
                default:
                    return false;
                }
                previous = id;
            }
        }
        return true;
    }

    void exactLeafSignature(const IrFunction& function)
    {
        append("template <bool Metered>\n[[nodiscard]] static std::expected<");
        type(function.returnType);
        append(", Failure>\nexactLeaf");
        number(function_);
        append("(cpp_runtime::Invocation* invocation");
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            append(",\n    ");
            registerType(program_.parameterRegister(function.parameterOffset + index));
            append(" p");
            number(index);
        }
        append(") noexcept");
    }

    void emitWorkCharge()
    {
        const auto& function = program_.function(function_);
        append("    if constexpr (Metered)\n    {\n        if (!");
        append(exactLeaf_ ? "invocation->" : "state.invocation.");
        append("consumeWork())\n        {\n");
        if (tailTraceReady_)
        {
            append("            return ");
            failure("DiagnosticCode::ResourceLimitExceeded");
            append(";\n        }\n    }\n");
            return;
        }
        append("            return cpp_runtime::workExhausted<");
        if (frameBody_)
        {
            append("cpp_runtime::FrameStep");
        }
        else if (inlineType(function.returnType))
        {
            append("void");
        }
        else
        {
            type(
                function.returnType, function.returnArrayType, function.returnStructType, function.returnContainerType);
        }
        append(">(\n                ");
        location(range_);
        append(", ");
        number(function_);
        append("U);\n        }\n    }\n");
    }

    void finishValue(IrRegister target, bool dereference = false, IrGlobalId global = kInvalidIrGlobalId)
    {
        append(";\n        if (!value)\n        {\n            return ");
        failure("value.error()");
        append(";\n        }\n        ");
        if (global != kInvalidIrGlobalId)
        {
            globalValue(global);
        }
        else
        {
            if (dereference)
            {
                append("*");
            }
            reg(target);
        }
        const auto resultType = global != kInvalidIrGlobalId ? program_.globalType(global)
                                : dereference
                                    ? program_.referenceType(program_.registerReferenceType(target)).target.type
                                    : program_.registerType(target);
        append(managedType(resultType) ? " = std::move(*value);\n    }\n" : " = *value;\n    }\n");
    }

    void finishStatus()
    {
        append(";\n        if (!value)\n        {\n            return ");
        failure("value.error()");
        append(";\n        }\n    }\n");
    }

    void stringLiteral(std::string_view text)
    {
        append("cpp_runtime::String::literal(");
        stringViewLiteral(text);
        append(")");
    }

    void stringViewLiteral(std::string_view text)
    {
        append("std::string_view(");
        escapedStringLiteral(text);
        append(",\n        ");
        number(text.size());
        append("ULL)");
    }

    void escapedStringLiteral(std::string_view text)
    {
        if (text.size() > (options_.maximumOutputBytes - outputBytes_) / 4)
        {
            fail(CppEmissionErrorKind::ResourceLimit, "escaped string exceeds C++ output byte limit");
            return;
        }
        append("\n        \"");
        std::size_t column = 0;
        for (std::size_t offset = 0; offset < text.size();)
        {
            const auto decoded = unicode::decodeUtf8(text, offset);
            if (!decoded)
            {
                fail(CppEmissionErrorKind::InvalidIr, "invalid UTF-8 string constant");
                return;
            }
            for (std::size_t index = 0; index < decoded->width; ++index)
            {
                if (column == 24)
                {
                    append("\"\n        \"");
                    column = 0;
                }
                const auto byte = static_cast<std::uint8_t>(text[offset++]);
                const std::array<char, 4> escaped{'\\',
                                                  static_cast<char>('0' + (byte >> 6U)),
                                                  static_cast<char>('0' + ((byte >> 3U) & 7U)),
                                                  static_cast<char>('0' + (byte & 7U))};
                append(std::string_view(escaped.data(), escaped.size()));
                ++column;
                if (failed_)
                {
                    return;
                }
            }
        }
        append("\"");
    }

    void checked(const IrInstruction& instruction,
                 std::string_view operation,
                 bool binary = true,
                 bool cast = false,
                 std::string_view scope = "cpp_runtime::")
    {
        append("    {\n        const auto value = ");
        append(scope);
        append(operation);
        if (cast)
        {
            append("<");
            type(program_.registerType(instruction.result));
            append(">");
        }
        append("(");
        reg(instruction.first);
        if (binary)
        {
            // Keep even ten-digit register IDs below the generated width limit.
            append(",\n            ");
            reg(instruction.second);
        }
        append(");\n        if (!value)\n        {\n            return ");
        failure("value.error()");
        append(";\n        }\n        ");
        reg(instruction.result);
        append(" = *value;\n    }\n");
    }

    [[nodiscard]] bool emitTruncatedIntegerPair(const IrInstruction& rounding)
    {
        if (rounding.next == kInvalidIrInstructionId || integerUnits_)
        {
            return false;
        }
        const auto& conversion = program_.instruction(rounding.next);
        if (conversion.opcode != IrOpcode::ConvertNumericChecked || conversion.first != rounding.result ||
            !isIntegerType(program_.registerType(conversion.result)) ||
            exactScalars_.exactConversion(program_, conversion))
        {
            return false;
        }
        range_ = conversion.range;
        append("    if (!cpp_runtime::truncateInteger(");
        reg(rounding.first);
        append(", ");
        reg(rounding.result);
        append(", ");
        reg(conversion.result);
        append("))\n    {\n        return ");
        failure("DiagnosticCode::InvalidConversion");
        append(";\n    }\n");
        return true;
    }

    [[nodiscard]] bool emitRoundedInteger(const IrInstruction& conversion, IrInstructionId previous)
    {
        const auto destination = program_.registerType(conversion.result);
        if (previous == kInvalidIrInstructionId || !isIntegerType(destination))
        {
            return false;
        }
        const auto& rounding = program_.instruction(previous);
        if (rounding.next != instruction_ || rounding.result != conversion.first)
        {
            return false;
        }
        switch (rounding.opcode)
        {
        case IrOpcode::FloatTruncate:
        case IrOpcode::FloatFloor:
        case IrOpcode::FloatCeil:
        case IrOpcode::FloatRoundTiesToEven:
        case IrOpcode::FloatRoundTiesAwayFromZero:
            break;
        default:
            return false;
        }
        // The preceding instruction produced an integer-valued float or a nonfinite value.
        // Both powers of two are exact at either width. Ordered comparisons reject NaN and infinities.
        const bool signedResult = isSignedIntegerType(destination);
        append("    {\n        const auto rounded = ");
        reg(conversion.first);
        append(";\n        constexpr auto limit = 0x1p");
        number(integerBitWidth(destination) - (signedResult ? 1U : 0U));
        append(program_.registerType(conversion.first) == ValueType::F32 ? "f;\n" : ";\n");
        append(signedResult ? "        if (!(rounded >= -limit && rounded < limit))\n"
                            : "        if (!(rounded >= 0 && rounded < limit))\n");
        append("        {\n            return ");
        failure("DiagnosticCode::InvalidConversion");
        append(";\n        }\n        ");
        reg(conversion.result);
        append(" = static_cast<");
        type(destination);
        append(signedResult ? ">(rounded);\n    }\n" : ">(runtime::finiteIntegralToUnsigned(rounded));\n    }\n");
        return true;
    }

    void integerArithmetic(const IrInstruction& instruction,
                           std::string_view checkedOperation,
                           std::string_view wrappingOperation,
                           bool binary = true,
                           bool fallible = false)
    {
        if (program_.integerOverflowMode() == IntegerOverflowMode::Checked)
        {
            checked(instruction, checkedOperation, binary);
        }
        else if (fallible)
        {
            // Division by zero and invalid shift counts remain fatal in both
            // semantic profiles. Only the overflow result is selected here.
            checked(instruction, wrappingOperation, binary, false, "runtime::");
        }
        else
        {
            // The Typed IR owns this choice, including prior constant folding.
            // Never derive language arithmetic from the host compiler's NDEBUG.
            append("    ");
            reg(instruction.result);
            append(" = runtime::");
            append(wrappingOperation);
            append("(\n        ");
            reg(instruction.first);
            if (binary)
            {
                append(", ");
                reg(instruction.second);
            }
            append(");\n");
        }
    }

    // For d just below 2^k, u = q*2^k + low is congruent to low + q*(2^k-d).
    // Bound q so that the folded value is less than 2*d and fits uint32_t.
    // Select only if the algebraic bound covers 256 whole blocks before clipping it to i32.
    [[nodiscard]] bool emitFoldedRemainder(const IrInstruction& instruction, std::uint32_t divisor)
    {
        const auto base = std::bit_ceil(divisor);
        const auto distance = base - divisor;
        if (distance == 0)
        {
            return false;
        }
        const auto maxQuotient = (divisor - distance) / distance;
        if (maxQuotient < 255)
        {
            return false;
        }
        const auto maxInput = std::min<std::uint64_t>((static_cast<std::uint64_t>(maxQuotient) + 1) * base - 1,
                                                      std::numeric_limits<std::int32_t>::max());
        append("    {\n        const auto dividend = static_cast<std::uint32_t>(");
        reg(instruction.first);
        append(");\n        if (dividend <= ");
        number(maxInput);
        append("U)\n        {\n            const auto folded = (dividend & ");
        number(base - 1);
        append("U) + (dividend >> ");
        number(std::countr_zero(base));
        append("U) * ");
        number(distance);
        append("U;\n            ");
        reg(instruction.result);
        append(" = static_cast<std::int32_t>(folded >= ");
        number(divisor);
        append("U ? folded - ");
        number(divisor);
        append("U : folded);\n        }\n        else\n        {\n            ");
        reg(instruction.result);
        append(" = ");
        reg(instruction.first);
        append(" % ");
        reg(instruction.second);
        append(";\n        }\n    }\n");
        return true;
    }

    [[nodiscard]] bool positiveLiteralDivisor(IrInstructionId id, IrInstructionId previous) const noexcept
    {
        if (previous == kInvalidIrInstructionId)
        {
            return false;
        }
        const auto& op = program_.instruction(id);
        const auto& constant = program_.instruction(previous);
        // The immediately preceding local load dominates this use. A positive
        // i32 excludes zero and the exceptional signed minimum divided by -1.
        return program_.registerType(op.second) == ValueType::I32 && constant.opcode == IrOpcode::LoadI32 &&
               constant.result == op.second && constant.next == id && constant.immediate > 0 &&
               constant.immediate <= std::numeric_limits<std::int32_t>::max();
    }

    [[nodiscard]] bool emitPowerOfTwoRemainderComparison(const IrInstruction& comparison,
                                                         const std::array<IrInstructionId, 3>& previous)
    {
        const auto [divisorId, remainderId, matchId] = previous;
        if (divisorId == kInvalidIrInstructionId)
        {
            return false;
        }
        const auto& remainder = program_.instruction(remainderId);
        const auto& match = program_.instruction(matchId);
        if (remainder.opcode != IrOpcode::RemainderI32Checked || remainder.next != matchId ||
            match.opcode != IrOpcode::LoadI32 || match.next != instruction_ ||
            !positiveLiteralDivisor(remainderId, divisorId) ||
            program_.registerType(remainder.first) != ValueType::I32 ||
            program_.registerType(match.result) != ValueType::I32 ||
            program_.registerEnumType(remainder.first) != kInvalidIrEnumId ||
            program_.registerEnumType(match.result) != kInvalidIrEnumId || remainder.first == remainder.result ||
            remainder.first == match.result || remainder.result == match.result ||
            !((comparison.first == remainder.result && comparison.second == match.result) ||
              (comparison.second == remainder.result && comparison.first == match.result)))
        {
            return false;
        }
        const auto divisor = static_cast<std::uint32_t>(program_.instruction(divisorId).immediate);
        if (!std::has_single_bit(divisor) || match.immediate < 0 || match.immediate >= divisor)
        {
            return false;
        }
        // A zero residue is independent of sign. A positive signed residue also
        // requires a nonnegative dividend. Leave the original remainder available to other users.
        const auto mask = (divisor - 1U) | (match.immediate == 0 ? 0U : 0x80000000U);
        range_ = comparison.range;
        append("    ");
        reg(comparison.result);
        append(" = (static_cast<std::uint32_t>(");
        reg(remainder.first);
        append(") & ");
        number(mask);
        append(comparison.opcode == IrOpcode::EqualI32 ? "U) == " : "U) != ");
        number(static_cast<std::uint32_t>(match.immediate));
        append("U;\n");
        return true;
    }

    [[nodiscard]] bool
    emitPositiveScalarRemainder(const IrInstruction& instruction, IrInstructionId previous, bool foldOnly = false)
    {
        if ((!exclusiveTailQuota_ && !foldOnly) || program_.integerOverflowMode() != IntegerOverflowMode::Wrapping ||
            program_.registerType(instruction.first) != ValueType::I32 ||
            program_.registerType(instruction.result) != ValueType::I32 ||
            !positiveLiteralDivisor(instruction_, previous))
        {
            return false;
        }
        const auto& constant = program_.instruction(previous);
        if (emitFoldedRemainder(instruction, static_cast<std::uint32_t>(constant.immediate)))
        {
            return true;
        }
        if (foldOnly)
        {
            return false;
        }
        // For nonnegative i32 operands and a positive i32 divisor, unsigned
        // remainder has the same value, which is representable in i32. Keep
        // the original signed operation and failure wrapper on the other arm.
        append("    if (");
        reg(instruction.first);
        append(" >= 0)\n    {\n        ");
        reg(instruction.result);
        append(" = static_cast<std::int32_t>(\n            static_cast<std::uint32_t>(");
        reg(instruction.first);
        append(") %\n            static_cast<std::uint32_t>(");
        reg(instruction.second);
        append("));\n    }\n    else\n    {\n");
        const auto start = output_.size();
        integerArithmetic(instruction, "remainder", "wrappingRemainder", true, true);
        indentOutput(start);
        append("    }\n");
        return true;
    }

    void expression(const IrInstruction& instruction, std::string_view operation, bool unary = false)
    {
        append("    ");
        reg(instruction.result);
        append(" = static_cast<");
        type(program_.registerType(instruction.result));
        append(">(");
        if (unary)
        {
            append(operation);
            reg(instruction.first);
        }
        else
        {
            reg(instruction.first);
            append(operation);
            reg(instruction.second);
        }
        append(");\n");
    }

    void floatingBinary(const IrInstruction& instruction, std::string_view operation)
    {
        append("    ");
        reg(instruction.result);
        if (exactScalars_.exact(instruction))
        {
            append(" = ");
            reg(instruction.first);
            if (instruction.opcode == IrOpcode::DivideFloat)
            {
                const auto exponent = exactScalars_.reciprocalExponent(program_, instruction);
                append(exponent < 0 ? " * 0x1p-" : " * 0x1p");
                number(static_cast<std::uint64_t>(exponent < 0 ? -exponent : exponent));
                append(program_.registerType(instruction.result) == ValueType::F32 ? "f;\n" : ";\n");
                return;
            }
            append(instruction.opcode == IrOpcode::AddFloat        ? " + "
                   : instruction.opcode == IrOpcode::SubtractFloat ? " - "
                                                                   : " * ");
            reg(instruction.second);
            append(";\n");
            return;
        }
        append(exactScalars_.finiteArithmetic(instruction)
                   ? " = cpp_runtime::finiteFloatingArithmetic<true, runtime::FloatingOperation::"
               : finiteScalarBody_ && finiteScalars_.safe(instruction)
                   ? " = cpp_runtime::finiteFloatingArithmetic<ProvenFinite, runtime::FloatingOperation::"
                   : " = cpp_runtime::floatingArithmetic<runtime::FloatingOperation::");
        append(operation);
        append(">(\n        ");
        reg(instruction.first);
        append(", ");
        reg(instruction.second);
        append(");\n");
    }

    void unaryFunction(const IrInstruction& instruction, std::string_view name)
    {
        append("    ");
        reg(instruction.result);
        append(" = ");
        append(name);
        append("(");
        reg(instruction.first);
        append(");\n");
    }

    void scalarLibrary(const IrInstruction& instruction)
    {
        if (instruction.fieldIndex == static_cast<std::uint32_t>(runtime::LibraryOperation::MathPow))
        {
            append("    {\n        const auto value = cpp_runtime::scalarPower<Metered>(\n            state");
            for (std::uint32_t index = 0; index < instruction.argumentCount && !failed_; ++index)
            {
                append(",\n            ");
                reg(program_.callArgument(instruction.argumentOffset + index));
            }
            append(")");
            finishValue(instruction.result);
            return;
        }
        if (isFloatingType(program_.registerType(instruction.result)) &&
            runtime::scalarLibraryReturnsValue(static_cast<runtime::LibraryOperation>(instruction.fieldIndex)))
        {
            append("    ");
            reg(instruction.result);
            append(" = runtime::scalarLibraryValue<static_cast<runtime::LibraryOperation>(");
            number(instruction.fieldIndex);
            append(")>(\n");
            for (std::uint32_t index = 0; index < instruction.argumentCount && !failed_; ++index)
            {
                append("        ");
                reg(program_.callArgument(instruction.argumentOffset + index));
                append(index + 1 == instruction.argumentCount ? ");\n" : ",\n");
            }
            return;
        }
        append("    {\n        const auto value = runtime::scalarLibraryCall<static_cast<runtime::LibraryOperation>(");
        number(instruction.fieldIndex);
        append(program_.integerOverflowMode() == IntegerOverflowMode::Wrapping ? "), true>(\n" : "), false>(\n");
        for (std::uint32_t index = 0; index < instruction.argumentCount && !failed_; ++index)
        {
            append("            ");
            reg(program_.callArgument(instruction.argumentOffset + index));
            append(index + 1 == instruction.argumentCount ? ");\n" : ",\n");
        }
        append("        if (!value)\n        {\n            return ");
        failure("cpp_runtime::libraryDiagnostic(value.error())");
        append(";\n        }\n        ");
        reg(instruction.result);
        append(" = *value;\n    }\n");
    }

    void approximate(const IrInstruction& instruction)
    {
        append("    {\n        const auto value = cpp_runtime::approximate(\n");
        for (std::uint32_t index = 0; index < 4 && !failed_; ++index)
        {
            append("            ");
            reg(program_.callArgument(instruction.argumentOffset + index));
            append(index == 3 ? ");\n" : ",\n");
        }
        append("        if (!value)\n        {\n            return ");
        failure("value.error()");
        append(";\n        }\n        ");
        reg(instruction.result);
        append(" = *value;\n    }\n");
    }

    void emitReferenceFieldPath(const IrInstruction& instruction)
    {
        // The verifier proves a nonempty scalar path. Resolve the live root once,
        // then preserve each generated aggregate's initialized-field check.
        range_ = program_.fieldPathStep(instruction.argumentOffset).range();
        append("    {\n");
        if (projectedReference(instruction.first))
        {
            if (cpp_detail::ReferenceEmitter<Emitter>(*this).emitPointer(instruction.first, false))
            {
                append("        const auto* path0 = staticLeaf;\n");
            }
            else
            {
                append("        const auto root = ");
                reg(instruction.first);
                append(".readPointer();\n        if (!root)\n        {\n            return ");
                failure("root.error()");
                append(";\n        }\n        const auto* path0 = *root;\n");
            }
        }
        else
        {
            append("        const auto* path0 = ");
            reg(instruction.first);
            append(";\n        if (path0 == nullptr)\n        {\n            return ");
            failure("DiagnosticCode::InvalidReferenceAccess");
            append(";\n        }\n");
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount && !failed_; ++index)
        {
            const auto& step = program_.fieldPathStep(instruction.argumentOffset + index);
            range_ = step.range();
            append("        const auto field");
            number(index);
            append(" = path");
            number(index);
            append("->template field<");
            number(step.fieldIndex);
            append("U>();\n        if (!field");
            number(index);
            append(")\n        {\n            return ");
            append("std::unexpected(Failure{\n                field");
            number(index);
            append(".error(),\n                ");
            location(range_);
            append(",\n                ");
            number(function_);
            append("U});\n        }\n        ");
            if (index + 1 == instruction.argumentCount)
            {
                reg(instruction.result);
                append(" = **field");
            }
            else
            {
                append("const auto* path");
                number(index + 1);
                append(" = *field");
            }
            number(index);
            append(";\n");
        }
        append("    }\n");
        range_ = instruction.range;
    }

    void emitGlobalRetain(bool second)
    {
        if (readOnlyGlobalContinuation_)
        {
            return;
        }
        append("    // Original clone point, including earlier virtual retains of this one global.\n");
        append("    if (");
        globalValue(readOnlyGlobals_.global());
        append(second ? ".referenceCount() >= std::numeric_limits<std::size_t>::max() - 1U)\n"
                      : ".referenceCount() == std::numeric_limits<std::size_t>::max())\n");
        append("    {\n        return ");
        failure("DiagnosticCode::ResourceLimitExceeded");
        append(";\n    }\n");
    }

    [[nodiscard]] bool emitUniformFixedInstruction(const IrInstruction& op)
    {
        range_ = op.range;
        if (instruction_ == uniformFixedCopy_.make)
        {
            const auto element = program_.callArgument(op.argumentOffset);
            append("    fixedOriginal = ");
            const auto literal = fixedArrayLiterals_.load(element);
            if (literal != kInvalidIrInstructionId)
            {
                emitIntegerConstant(program_.instruction(literal));
            }
            else
            {
                reg(element);
            }
            append(";\n");
            return true;
        }
        if (instruction_ == uniformFixedCopy_.snapshot)
        {
            append("    fixedCopy = fixedOriginal;\n");
            return true;
        }
        if (op.opcode == IrOpcode::EndValueLifetime)
        {
            // No physical elements were constructed. The checked frame and
            // every original domain-observation site remain in the normal CFG.
            if (instruction_ == uniformFixedCopy_.firstEnd)
            {
                append("    {\n        const auto validity = state.memory.classifyValidity();\n"
                       "        if (validity == cpp_runtime::MemoryDomain::Validity::Invalid)\n"
                       "        {\n            return ");
                failure("DiagnosticCode::InternalFailure");
                append(";\n        }\n        fixedExclusiveValid =\n"
                       "            validity == cpp_runtime::MemoryDomain::Validity::ExclusiveValid;\n    }\n");
            }
            else
            {
                append("    if (!fixedExclusiveValid && !state.memory.valid())\n    {\n        return ");
                failure("DiagnosticCode::InternalFailure");
                append(";\n    }\n");
            }
            return true;
        }
        if (op.opcode != IrOpcode::LoadArrayElement && op.opcode != IrOpcode::StoreArrayElement)
        {
            return false;
        }
        append("    if (static_cast<std::uint64_t>(");
        reg(op.second);
        append(") >= ");
        number(program_.arrayType(op.arrayType).length);
        append("ULL)\n    {\n        return ");
        failure("DiagnosticCode::BoundsViolation");
        append(";\n    }\n    ");
        if (op.opcode == IrOpcode::StoreArrayElement)
        {
            append("fixedCopy = ");
            reg(op.result);
        }
        else
        {
            reg(op.result);
            append(op.first == uniformFixedCopy_.owner ? " = fixedOriginal" : " = fixedCopy");
        }
        append(";\n");
        return true;
    }

    void emitEndLifetimeState(IrRegister value)
    {
        if (elideContainerRoots_ && storedFrameRegister(value))
        {
            return;
        }
        if (printLiterals_.inlineField(value) || printLiterals_.integer(value) != kInvalidIrRegister)
        {
            return;
        }
        if (complexLocalBody_ && program_.registerType(value) == ValueType::Struct)
        {
            return;
        }
        if (localScalarMaps_.omitted(value))
        {
            return;
        }
        if (localScalarMaps_.owns(value))
        {
            append("    ");
            reg(value);
            append(".reset();\n");
            return;
        }
        if (scalarReferenceRegions_.epoch(value))
        {
            append("    epochBase");
            number(value);
            append(" = nullptr;\n");
            append("    epochExclusiveValid");
            number(value);
            append(" = false;\n");
        }
        const auto valueType = program_.registerType(value);
        if (value != stringProjections_.borrowedParameter() && !readOnlyParameters_.borrowed(value) &&
            !fixedReadOnlyParameters_.borrowed(value) && !readOnlyGlobals_.borrowed(value) &&
            !scalarAggregates_.omitted(value) && !scalarReferenceRegions_.omitted(value) &&
            ((valueType != ValueType::String && !isStringViewType(valueType)) || !stringProjections_.omitted(value)))
        {
            append("    cpp_runtime::endValueLifetime(");
            reg(value);
            append(");\n");
        }
    }

    void emitIntegerConstant(const IrInstruction& instruction)
    {
        append("static_cast<");
        const auto valueType = program_.registerType(instruction.result);
        type(valueType);
        append(">(");
        if (isSignedIntegerType(valueType) && instruction.immediate < 0)
        {
            // Avoid an out-of-range positive signed literal for INT64_MIN.
            append("-");
            number(static_cast<std::uint64_t>(-(instruction.immediate + 1)));
            append("LL - 1LL");
        }
        else
        {
            number(isUnsignedIntegerType(valueType) || valueType == ValueType::Char
                       ? instruction.unsignedImmediate
                       : static_cast<std::uint64_t>(instruction.immediate));
            append("ULL");
        }
        append(")");
    }

    bool emitIndexedConcat(const IrInstruction& instruction)
    {
        // Beyond this working set the ordinary bounded pointer-array join is simpler.
        std::array<IrRegister, 8> fields;
        std::array<std::uint8_t, kMaxStringConcatParts> order;
        std::size_t used = 0;
        for (std::uint32_t i = 0; i < instruction.argumentCount; ++i)
        {
            const auto operand = program_.callArgument(instruction.argumentOffset + i);
            const auto active = std::span(fields).first(used);
            const auto found = std::ranges::find(active, operand);
            const auto slot = static_cast<std::size_t>(found - active.begin());
            if (slot == used)
            {
                if (used == fields.size())
                {
                    return false;
                }
                fields[used++] = operand;
            }
            order[i] = static_cast<std::uint8_t>(slot);
        }
        append("    {\n        static constexpr std::array<std::uint8_t, ");
        number(instruction.argumentCount);
        append("> order{\n            ");
        for (std::uint32_t i = 0; i < instruction.argumentCount; ++i)
        {
            if (i != 0)
            {
                append(i % 24 == 0 ? ",\n            " : ", ");
            }
            number(order[i]);
        }
        append("};\n        static constexpr auto occurrences = cpp_runtime::concatOccurrences<");
        number(used);
        append(">(order);\n");
        ConcatCopyPlan copies;
        const auto count = planConcatCopies(std::span(order).first(instruction.argumentCount), copies);
        const bool useCopies = count * 4 <= instruction.argumentCount * 3;
        if (useCopies)
        {
            append("        static constexpr std::array<cpp_runtime::ConcatCopy, ");
            number(count);
            append("> copies{{\n            ");
            for (std::size_t i = 0; i < count; ++i)
            {
                if (i != 0)
                {
                    append(i % 8 == 0 ? ",\n            " : ", ");
                }
                append("{");
                number(copies[i][0]);
                append(", ");
                number(copies[i][1]);
                append("}");
            }
            append("}};\n");
        }
        append("        auto value = cpp_runtime::concatenateIndexed(\n"
               "            state.memory,\n            std::array<const cpp_runtime::String*, ");
        number(used);
        append(">{\n                ");
        for (std::size_t i = 0; i < used; ++i)
        {
            if (i != 0)
            {
                append(",\n                ");
            }
            append("&");
            reg(fields[i]);
        }
        append(useCopies ? "},\n            copies, occurrences)" : "},\n            order, occurrences)");
        finishValue(instruction.result);
        return true;
    }

    void emitInstruction(const IrInstruction& instruction, IrInstructionId previous = kInvalidIrInstructionId)
    {
        if (instruction.opcode == IrOpcode::LoadArrayElement || instruction.opcode == IrOpcode::ArrayLength)
        {
            const auto source = scalarAggregates_.snapshotSource(instruction.first);
            if (source != kInvalidIrRegister)
            {
                auto forwarded = instruction;
                forwarded.first = source;
                emitInstruction(forwarded);
                return;
            }
        }
        range_ = instruction.range;
        switch (instruction.opcode)
        {
        case IrOpcode::EndValueLifetime:
        {
            const bool cached = scalarReferenceLoops_.cache(instruction.first) != nullptr;
            if (cached)
            {
                append("    {\n");
            }
            const auto first = output_.size();
            if (cached)
            {
                append("    const bool loopEndValid = !loopSpan");
                number(instruction.first);
                append(".empty() &&\n                              loopOwner");
                number(instruction.first);
                append(" == ");
                reg(instruction.first);
                append(".view().root;\n");
            }
            emitEndLifetimeState(instruction.first);
            if (managedType(program_.registerType(instruction.first)) || pathReference(instruction.first))
            {
                if (readOnlyGlobals_.borrowed(instruction.first))
                {
                    if (readOnlyGlobalContinuation_)
                    {
                        break;
                    }
                    append("    if (!readonlyGlobalExclusiveValid)\n    {\n");
                    append("        const auto readonlyEnd = state.memory.classifyValidity();\n");
                    append("        if (readonlyEnd == cpp_runtime::MemoryDomain::Validity::Invalid)\n");
                    append("        {\n            return ");
                    failure("DiagnosticCode::InternalFailure");
                    append(";\n        }\n");
                    if (readOnlyGlobalSplit_)
                    {
                        append("        if constexpr (!Metered)\n        {\n");
                        append("            if (readonlyEnd == cpp_runtime::MemoryDomain::Validity::ExclusiveValid)\n");
                        append("            {\n                goto readonly_after");
                        number(instruction_);
                        append(";\n            }\n        }\n");
                    }
                    append("        readonlyGlobalExclusiveValid =\n");
                    append("            readonlyEnd == cpp_runtime::MemoryDomain::Validity::ExclusiveValid;\n    }\n");
                }
                else if (readOnlyCalls_.enabled())
                {
                    append("    {\n        const auto readonlyEnd = state.memory.classifyValidity();\n");
                    append("        if (readonlyEnd == cpp_runtime::MemoryDomain::Validity::Invalid)\n");
                    append("        {\n            return ");
                    failure("DiagnosticCode::InternalFailure");
                    append(";\n        }\n");
                    append("        readonlyExclusiveValid =\n");
                    append("            readonlyEnd == cpp_runtime::MemoryDomain::Validity::ExclusiveValid;\n    }\n");
                }
                else
                {
                    const bool preserved = !partitioned_ && readOnlyParameters_.borrowed(instruction.first);
                    if (preserved)
                    {
                        append("    if constexpr (!PreservesMemory)\n    {\n");
                    }
                    const auto start = output_.size();
                    append("    if (");
                    if (exclusiveInlineBody_)
                    {
                        append("!Exclusive && ");
                    }
                    if (cached)
                    {
                        append("!loopEndValid && ");
                    }
                    append("!state.memory.valid()");
                    if (hasForeign_)
                    {
                        append(" || state.host.poisoned()");
                    }
                    append(")\n    {\n        return ");
                    failure("DiagnosticCode::InternalFailure");
                    append(";\n    }\n");
                    if (preserved)
                    {
                        indentOutput(start);
                        append("    }\n");
                    }
                }
            }
            if (cached)
            {
                indentOutput(first);
                append("    }\n");
            }
            break;
        }
        case IrOpcode::MakeStruct:
        case IrOpcode::LoadStructField:
        case IrOpcode::StoreStructField:
            emitStruct(instruction);
            break;
        case IrOpcode::MakeContainer:
        case IrOpcode::ContainerCall:
        case IrOpcode::ReferenceContainerElement:
        case IrOpcode::ContainerCursorBegin:
        case IrOpcode::ContainerCursorNext:
        case IrOpcode::ContainerCursorRead:
        case IrOpcode::ContainerCursorReference:
        case IrOpcode::ContainerCursorEnd:
            cpp_detail::ContainerEmitter<Emitter>(*this).emit(instruction, previous);
            break;
        case IrOpcode::MakeMap:
        case IrOpcode::LoadMapValue:
        case IrOpcode::StoreMapValue:
        case IrOpcode::MapLength:
        case IrOpcode::MapContains:
        case IrOpcode::MapTryGet:
        case IrOpcode::MapRemove:
        case IrOpcode::MapClear:
        case IrOpcode::LoadMapKeyAt:
        case IrOpcode::LoadMapValueAt:
            emitMap(instruction);
            break;
        case IrOpcode::StringFormat:
            append("    {\n        auto value = cpp_runtime::stringFormat(state.memory, ");
            reg(instruction.first);
            append(", ");
            reg(instruction.second);
            append(")");
            finishValue(instruction.result);
            break;
        case IrOpcode::MakeArray:
        case IrOpcode::ConvertArray:
        case IrOpcode::LoadArrayElement:
        case IrOpcode::StoreArrayElement:
        case IrOpcode::ArrayLength:
        case IrOpcode::ArrayCapacity:
        case IrOpcode::ArrayPush:
        case IrOpcode::ArrayPop:
        case IrOpcode::ArrayRemove:
        case IrOpcode::ArrayResize:
        case IrOpcode::ArrayReserve:
        case IrOpcode::ArrayClear:
            emitArray(instruction);
            break;
        case IrOpcode::LoadString:
            if (printLiterals_.inlineField(instruction.result))
            {
                break;
            }
            append("    ");
            reg(instruction.result);
            append(" = ");
            stringLiteral(program_.stringConstant(instruction.stringConstant));
            append(";\n");
            break;
        case IrOpcode::LoadFloat:
        {
            const bool single = program_.registerType(instruction.result) == ValueType::F32;
            append("    ");
            reg(instruction.result);
            if (integerUnits_)
            {
                const auto units = exactScalars_.literalUnits(program_, instruction);
                append(units < 0 ? " = -" : " = ");
                number(static_cast<std::uint64_t>(units < 0 ? -units : units));
                append(";\n");
                break;
            }
            append(single ? " = std::bit_cast<float>(std::uint32_t{" : " = std::bit_cast<double>(std::uint64_t{");
            number(single ? std::bit_cast<std::uint32_t>(runtime::narrowFloating(instruction.floatImmediate))
                          : std::bit_cast<std::uint64_t>(instruction.floatImmediate));
            append(single ? "U});\n" : "ULL});\n");
            break;
        }
        case IrOpcode::LoadI32:
        case IrOpcode::LoadChar:
        case IrOpcode::LoadBool:
        {
            if (fixedArrayLiterals_.load(instruction.result) != kInvalidIrInstructionId)
            {
                break;
            }
            if (instruction.opcode == IrOpcode::LoadChar &&
                (instruction.unsignedImmediate > 0x10ffffU ||
                 (instruction.unsignedImmediate >= 0xd800U && instruction.unsignedImmediate <= 0xdfffU)))
            {
                fail(CppEmissionErrorKind::InvalidIr, "invalid Unicode scalar immediate");
                return;
            }
            append("    ");
            reg(instruction.result);
            append(" = ");
            emitIntegerConstant(instruction);
            append(";\n");
            break;
        }
        case IrOpcode::Move:
            if (complexLocalBody_ && program_.registerType(instruction.result) == ValueType::Struct)
            {
                append("    ");
                reg(instruction.result);
                append(" = ");
                reg(instruction.first);
                append(";\n");
                break;
            }
            if (localScalarMaps_.owns(instruction.result) && localScalarMaps_.temporary(instruction.first))
            {
                break;
            }
            if (fixedReadOnlyParameters_.borrowed(instruction.result))
            {
                append("    // The closed fixed-array snapshot aliases its live immutable parameter.\n");
                break;
            }
            if (readOnlyGlobals_.copies(instruction_))
            {
                emitGlobalRetain(true);
                break;
            }
            if (localInlineBody_ && boundedCowBody_ && localAppendArrays_.transfers(instruction_) &&
                localUniqueArrays_.capacity(program_, instruction.first) == 0 &&
                localUniqueArrays_.capacity(program_, instruction.result) == 0)
            {
                append("    // Transfer a proven last-use local owner; retain every original domain End.\n");
                if (localAppendArrays_.runtimeBacking())
                {
                    // Heap-backed aliases retain the original last-owner
                    // retirement and its upstream callback boundary.
                    append("    if constexpr (kLocalOwners)\n    {\n        ");
                }
                else
                {
                    append("    if constexpr (!Metered && cpp_runtime::LocalAppendArray<");
                    type(program_.arrayType(program_.registerArrayType(instruction.first)).element.type);
                    append(", ");
                    number(localAppendArrays_.capacity(program_, instruction.first));
                    append("U>::kEligible)\n    {\n        ");
                }
                reg(instruction.result);
                append(" = std::move(");
                reg(instruction.first);
                append(");\n    }\n    else\n    {\n");
                const auto first = output_.size();
                append("    {\n        auto value = ");
                reg(instruction.first);
                append(".clone()");
                finishValue(instruction.result);
                indentOutput(first);
                append("    }\n");
                break;
            }
            if (scalarAggregates_.snapshotSource(instruction.result) == instruction.first &&
                instruction.first != kInvalidIrRegister)
            {
                append("    // Read a proven fixed snapshot from its unchanged owner.\n");
                break;
            }
            if (inlineType(program_.registerType(instruction.result)))
            {
                append("    {\n        const auto value = ");
                reg(instruction.result);
                append(".copyFrom(");
                reg(instruction.first);
                append(")");
                finishStatus();
                break;
            }
            [[fallthrough]];
        case IrOpcode::MakeStringBytesView:
        case IrOpcode::MakeStringCodepointsView:
        case IrOpcode::MakeStringGraphemesView:
            if (managedType(program_.registerType(instruction.result)))
            {
                append("    {\n        auto value = ");
                reg(instruction.first);
                append(".clone()");
                finishValue(instruction.result);
                break;
            }
            append("    ");
            reg(instruction.result);
            append(" = ");
            reg(instruction.first);
            append(";\n");
            break;
        case IrOpcode::MakeReference:
            if ((elideContainerRoots_ && storedFrameRegister(instruction.result)) ||
                localScalarMaps_.writeOwner(instruction.result) != kInvalidIrRegister)
            {
                break;
            }
            // Verification admits only initialized live roots. Scalar register
            // addresses are stable for the entire function, refs cannot escape
            // through returns/globals/containers, and calls preserve their owner.
            append("    ");
            reg(instruction.result);
            append(pathReference(instruction.result) ? ".setRoot(" : " = ");
            if (projectedReference(instruction.result) && !hasPathReferences_)
            {
                registerType(instruction.result);
                append("::root(");
            }
            else if (!hasPathReferences_)
            {
                append("&");
            }
            if (instruction.global != kInvalidIrGlobalId)
            {
                globalValue(instruction.global);
            }
            else
            {
                reg(instruction.first);
            }
            append(projectedReference(instruction.result) ? ");\n" : ";\n");
            if (scalarReferenceRegions_.epoch(instruction.result))
            {
                append("    epochBase");
                number(instruction.result);
                append(" = nullptr;\n");
                append("    epochExclusiveValid");
                number(instruction.result);
                append(" = false;\n");
            }
            break;
        case IrOpcode::ReferenceArrayElement:
            if (hasPathReferences_)
            {
                append("    {\n        const auto value = ");
                reg(instruction.result);
                append(pathReference(instruction.first) ? ".element(" : ".elementRoot(");
                reg(instruction.first);
                append(", ");
                reg(instruction.second);
                append(")");
                finishStatus();
                break;
            }
            if (!projectedReference(instruction.result))
            {
                append("    {\n        auto value = ");
                reg(instruction.first);
                append("->element(");
                reg(instruction.second);
                append(")");
                finishValue(instruction.result);
                break;
            }
            append("    {\n        auto value = ");
            registerType(instruction.result);
            append("::element(");
            if (program_.registerType(instruction.first) == ValueType::Reference)
            {
                append("*");
            }
            reg(instruction.first);
            append(", ");
            reg(instruction.second);
            append(")");
            finishValue(instruction.result);
            break;
        case IrOpcode::ReferenceStructField:
            if (hasPathReferences_)
            {
                append("    {\n        const auto value = ");
                reg(instruction.result);
                append(".template field<");
                number(instruction.fieldIndex);
                append("U>(");
                reg(instruction.first);
                append(")");
                finishStatus();
                break;
            }
            append("    {\n        auto value = ");
            reg(instruction.first);
            append("->template field<");
            number(instruction.fieldIndex);
            append("U>()");
            if (projectedReference(instruction.result))
            {
                append(";\n        if (!value)\n        {\n            return ");
                failure("value.error()");
                append(";\n        }\n        ");
                reg(instruction.result);
                append(" = ");
                registerType(instruction.result);
                append("::root(**value);\n    }\n");
            }
            else
            {
                finishValue(instruction.result);
            }
            break;
        case IrOpcode::LoadReferenceFieldPath:
            emitReferenceFieldPath(instruction);
            break;
        case IrOpcode::LoadReference:
            if (cpp_detail::ReferenceEmitter<Emitter>(*this).emitLoad(instruction))
            {
                break;
            }
            if (hasPathReferences_ && inlineType(program_.registerType(instruction.result)))
            {
                append("    {\n        const auto value = ");
                reg(instruction.first);
                append(".copyTo(");
                reg(instruction.result);
                append(")");
                finishStatus();
                break;
            }
            if (inlineType(program_.registerType(instruction.result)))
            {
                append("    {\n        const auto value = ");
                reg(instruction.result);
                append(".copyFrom(*");
                reg(instruction.first);
                append(")");
                finishStatus();
                break;
            }
            if (projectedReference(instruction.first))
            {
                append("    {\n        auto value = ");
                reg(instruction.first);
                append(".load()");
                finishValue(instruction.result);
                break;
            }
            if (managedType(program_.registerType(instruction.result)))
            {
                append("    {\n        auto value = ");
                reg(instruction.first);
                append("->clone()");
                finishValue(instruction.result);
                break;
            }
            append("    ");
            reg(instruction.result);
            append(" = *");
            reg(instruction.first);
            append(";\n");
            break;
        case IrOpcode::StoreReference:
            if (cpp_detail::ReferenceEmitter<Emitter>(*this).emitStore(instruction))
            {
                break;
            }
            if (!hasPathReferences_ && inlineType(program_.registerType(instruction.second)))
            {
                append("    {\n        const auto value = ");
                reg(instruction.first);
                append("->copyFrom(");
                reg(instruction.second);
                append(")");
                finishStatus();
                break;
            }
            if (projectedReference(instruction.first))
            {
                append("    {\n        const auto value = ");
                reg(instruction.first);
                append(".store(state.memory, ");
                reg(instruction.second);
                append(");\n        if (!value)\n        {\n            return ");
                failure("value.error()");
                append(";\n        }\n    }\n");
                break;
            }
            if (managedType(program_.registerType(instruction.second)))
            {
                append("    {\n        auto value = ");
                reg(instruction.second);
                append(".clone()");
                finishValue(instruction.first, true);
                break;
            }
            append("    *");
            reg(instruction.first);
            append(" = ");
            reg(instruction.second);
            append(";\n");
            break;
        case IrOpcode::LoadGlobal:
            if (readOnlyGlobals_.loads(instruction_))
            {
                emitGlobalRetain(false);
                break;
            }
            if (inlineType(program_.registerType(instruction.result)))
            {
                append("    {\n        const auto value = ");
                reg(instruction.result);
                append(".copyFrom(");
                globalValue(instruction.global);
                append(")");
                finishStatus();
                break;
            }
            if (managedType(program_.registerType(instruction.result)))
            {
                append("    {\n        auto value = ");
                globalValue(instruction.global);
                append(".clone()");
                finishValue(instruction.result);
                break;
            }
            append("    ");
            reg(instruction.result);
            append(" = ");
            globalValue(instruction.global);
            append(";\n");
            break;
        case IrOpcode::StoreGlobal:
            if (inlineType(program_.registerType(instruction.first)))
            {
                append("    {\n        const auto value = ");
                globalValue(instruction.global);
                append(".copyFrom(");
                reg(instruction.first);
                append(")");
                finishStatus();
                break;
            }
            if (managedType(program_.registerType(instruction.first)))
            {
                append("    {\n        auto value = ");
                reg(instruction.first);
                append(".clone()");
                finishValue(kInvalidIrRegister, false, instruction.global);
                break;
            }
            append("    ");
            globalValue(instruction.global);
            append(" = ");
            reg(instruction.first);
            append(";\n");
            break;
        case IrOpcode::AddI32Checked:
            integerArithmetic(instruction, "add", "wrappingAdd");
            break;
        case IrOpcode::SubtractI32Checked:
            integerArithmetic(instruction, "subtract", "wrappingSubtract");
            break;
        case IrOpcode::MultiplyI32Checked:
            integerArithmetic(instruction, "multiply", "wrappingMultiply");
            break;
        case IrOpcode::DivideI32Checked:
            integerArithmetic(instruction, "divide", "wrappingDivide", true, true);
            break;
        case IrOpcode::RemainderI32Checked:
            if (!emitPositiveScalarRemainder(instruction, previous, !exclusiveScalarBody_))
            {
                integerArithmetic(instruction, "remainder", "wrappingRemainder", true, true);
            }
            break;
        case IrOpcode::NegateI32Checked:
            integerArithmetic(instruction, "negate", "wrappingNegate", false);
            break;
        case IrOpcode::ShiftLeftChecked:
            integerArithmetic(instruction, "shiftLeft", "wrappingShiftLeft", true, true);
            break;
        case IrOpcode::ShiftRightChecked:
            checked(instruction, "shiftRight");
            break;
        case IrOpcode::ConvertIntegerChecked:
            checked(instruction, "convert", false, true);
            break;
        case IrOpcode::ConvertNumericChecked:
            if (isIntegerType(program_.registerType(instruction.first)) &&
                isIntegerType(program_.registerType(instruction.result)))
            {
                // This opcode's VM contract requires at least one floating
                // operand; integer conversions have a distinct checked opcode.
                fail(CppEmissionErrorKind::InvalidIr, "numeric conversion requires a floating operand");
            }
            else if (exactScalars_.exactConversion(program_, instruction))
            {
                append("    ");
                reg(instruction.result);
                append(" = static_cast<");
                if (integerUnits_ && isFloatingType(program_.registerType(instruction.result)))
                {
                    append("std::int32_t");
                }
                else
                {
                    type(program_.registerType(instruction.result));
                }
                append(">(");
                reg(instruction.first);
                append(");\n");
            }
            else if (!emitRoundedInteger(instruction, previous))
            {
                checked(instruction, "numericConvert", false, true);
            }
            break;
        case IrOpcode::AddFloat:
            floatingBinary(instruction, "Add");
            break;
        case IrOpcode::SubtractFloat:
            floatingBinary(instruction, "Subtract");
            break;
        case IrOpcode::MultiplyFloat:
            floatingBinary(instruction, "Multiply");
            break;
        case IrOpcode::DivideFloat:
            floatingBinary(instruction, "Divide");
            break;
        case IrOpcode::NegateFloat:
            expression(instruction, "-", true);
            break;
        case IrOpcode::FloatFloor:
            unaryFunction(instruction, "std::floor");
            break;
        case IrOpcode::FloatCeil:
            unaryFunction(instruction, "std::ceil");
            break;
        case IrOpcode::FloatTruncate:
            unaryFunction(instruction, "std::trunc");
            break;
        case IrOpcode::FloatRoundTiesToEven:
            unaryFunction(instruction, "runtime::roundTiesToEven");
            break;
        case IrOpcode::FloatRoundTiesAwayFromZero:
            unaryFunction(instruction, "std::round");
            break;
        case IrOpcode::FloatIsNaN:
            unaryFunction(instruction, "std::isnan");
            break;
        case IrOpcode::FloatIsFinite:
            unaryFunction(instruction, "std::isfinite");
            break;
        case IrOpcode::FloatIsInfinity:
            unaryFunction(instruction, "std::isinf");
            break;
        case IrOpcode::FloatApproxEqual:
            approximate(instruction);
            break;
        case IrOpcode::LibraryCall:
            if (runtime::extendedLibraryArguments(runtime::librarySignature(instruction.fieldIndex)->arguments))
            {
                cpp_detail::ExtendedLibraryEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                     runtime::LibraryArguments::C99Numeric)
            {
                cpp_detail::C99NumericEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                     runtime::LibraryArguments::FileStream)
            {
                cpp_detail::FileStreamEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                     runtime::LibraryArguments::TextUtility)
            {
                cpp_detail::TextUtilityEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments == runtime::LibraryArguments::TextSet)
            {
                cpp_detail::TextSetEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                     runtime::LibraryArguments::ArrayTransfer)
            {
                cpp_detail::ArrayTransferEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                     runtime::LibraryArguments::TimeUtility)
            {
                cpp_detail::TimeUtilityEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                     runtime::LibraryArguments::NumericText)
            {
                cpp_detail::NumericTextEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                     runtime::LibraryArguments::IntegerConversion)
            {
                cpp_detail::IntegerConversionEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments == runtime::LibraryArguments::Binary)
            {
                cpp_detail::BinaryEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                     runtime::LibraryArguments::Character)
            {
                cpp_detail::CharacterEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                     runtime::LibraryArguments::ClosedText)
            {
                cpp_detail::ClosedTextEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                     runtime::LibraryArguments::ClosedNumeric)
            {
                cpp_detail::ClosedNumericEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments == runtime::LibraryArguments::Complex)
            {
                cpp_detail::ComplexEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments == runtime::LibraryArguments::System)
            {
                cpp_detail::SystemLibraryEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments == runtime::LibraryArguments::Array)
            {
                cpp_detail::ArrayAlgorithmEmitter<Emitter>(*this).emit(instruction);
            }
            else if (runtime::librarySignature(instruction.fieldIndex)->arguments == runtime::LibraryArguments::TryMath)
            {
                cpp_detail::TryMathEmitter<Emitter>(*this).emit(instruction);
            }
            else
            {
                scalarLibrary(instruction);
            }
            break;
        case IrOpcode::FloatTryFromIntegerExact:
            if (projectedReference(instruction.second))
            {
                scalarReferenceOutput(instruction, false, false);
                break;
            }
            append("    ");
            reg(instruction.result);
            append(" = cpp_runtime::tryExact(");
            reg(instruction.first);
            append(", *");
            reg(instruction.second);
            append(");\n");
            break;
        case IrOpcode::ConvertCharChecked:
            if (program_.registerType(instruction.result) == ValueType::Char)
            {
                checked(instruction, "character", false);
            }
            else
            {
                checked(instruction, "convert", false, true);
            }
            break;
        case IrOpcode::BitwiseAndI32:
            expression(instruction, " & ");
            break;
        case IrOpcode::ValidateEnum:
            emitEnum(instruction);
            break;
        case IrOpcode::BitwiseOrI32:
            expression(instruction, " | ");
            break;
        case IrOpcode::BitwiseXorI32:
            expression(instruction, " ^ ");
            break;
        case IrOpcode::BitwiseNotI32:
            expression(instruction, "~", true);
            break;
        case IrOpcode::NotBool:
            expression(instruction, "!", true);
            break;
        case IrOpcode::EqualI32:
        case IrOpcode::EqualFloat:
        case IrOpcode::EqualBool:
        case IrOpcode::EqualChar:
            expression(instruction, " == ");
            break;
        case IrOpcode::NotEqualI32:
        case IrOpcode::NotEqualBool:
        case IrOpcode::NotEqualChar:
            expression(instruction, " != ");
            break;
        case IrOpcode::LessI32:
        case IrOpcode::LessFloat:
        case IrOpcode::LessChar:
            expression(instruction, " < ");
            break;
        case IrOpcode::LessEqualI32:
        case IrOpcode::LessEqualFloat:
        case IrOpcode::LessEqualChar:
            expression(instruction, " <= ");
            break;
        case IrOpcode::GreaterI32:
        case IrOpcode::GreaterFloat:
        case IrOpcode::GreaterChar:
            expression(instruction, " > ");
            break;
        case IrOpcode::GreaterEqualI32:
        case IrOpcode::GreaterEqualFloat:
        case IrOpcode::GreaterEqualChar:
            expression(instruction, " >= ");
            break;
        case IrOpcode::Jump:
            if ((integerUnits_ || exactLeaf_) &&
                instruction_ == program_.block(program_.function(function_).entryBlock).lastInstruction)
            {
                if (integerUnits_)
                {
                    emitRemainderRuns(program_.function(function_), instruction.target);
                }
                else
                {
                    emitAffineRemainder(affineRemainder_);
                }
            }
            else if (!frameBody_ && !exactLeaf_ && !scalarTailRecursion_ &&
                     instruction_ == program_.block(program_.function(function_).entryBlock).lastInstruction)
            {
                const auto reduction = cpp_detail::ExactScalarRecurrence::calls(program_, program_.function(function_));
                if (reduction.frames != 0 &&
                    (reduction.frames == 1
                         ? !executionPlan_.framed(reduction.callee)
                         : exclusiveScalarBody_ && scalarInvocations_.tailRecursive(reduction.callee)))
                {
                    emitAffineRemainder(reduction.affine, reduction.frames);
                }
            }
            emitWorkCharge();
            emitProjectionEntry(instruction.target);
            append("    goto ");
            blockLabel(instruction.target);
            append(";\n");
            break;
        case IrOpcode::JumpIfFalse:
            emitWorkCharge();
            append("    if (!");
            reg(instruction.first);
            append(")\n    {\n");
            {
                const auto begin = output_.size();
                emitProjectionEntry(instruction.target);
                indentOutput(begin);
            }
            append("        goto ");
            blockLabel(instruction.target);
            append(";\n    }\n");
            break;
        case IrOpcode::Assert:
            append("    if (!");
            reg(instruction.first);
            append(")\n    {\n        return ");
            failure("DiagnosticCode::AssertionFailed", "            ");
            append(";\n    }\n");
            break;
        case IrOpcode::Call:
            emitCall(instruction);
            break;
        case IrOpcode::HostCall:
            cpp_detail::HostEmitter<Emitter>(*this).emitCall(instruction);
            break;
        case IrOpcode::NativeCall:
            cpp_detail::NativeEmitter<Emitter>(*this).emitCall(instruction);
            break;
        case IrOpcode::GeneratorCreate:
            cpp_detail::ExecutionEmitter<Emitter>(*this).create(instruction);
            break;
        case IrOpcode::GeneratorNext:
            cpp_detail::ExecutionEmitter<Emitter>(*this).next(instruction);
            break;
        case IrOpcode::GeneratorYield:
            cpp_detail::ExecutionEmitter<Emitter>(*this).yield(instruction, instruction_);
            break;
        case IrOpcode::GeneratorClose:
            cpp_detail::ExecutionEmitter<Emitter>(*this).close(instruction);
            break;
        case IrOpcode::CreateOperation:
        case IrOpcode::SpawnOperation:
            cpp_detail::TaskEmitter<Emitter>(*this).create(instruction);
            break;
        case IrOpcode::AwaitOperation:
        case IrOpcode::AwaitAll:
            cpp_detail::TaskEmitter<Emitter>(*this).await(instruction, instruction_);
            break;
        case IrOpcode::YieldTask:
            cpp_detail::TaskEmitter<Emitter>(*this).yield(instruction, instruction_);
            break;
        case IrOpcode::OperationScopeEnd:
            cpp_detail::TaskEmitter<Emitter>(*this).endScope(instruction.operation);
            break;
        case IrOpcode::ConcatString:
        case IrOpcode::ConcatStrings:
        case IrOpcode::ScalarToString:
        case IrOpcode::StringContains:
        case IrOpcode::StringStartsWith:
        case IrOpcode::StringEndsWith:
        case IrOpcode::StringTrim:
        case IrOpcode::StringTrimStart:
        case IrOpcode::StringTrimEnd:
        case IrOpcode::StringViewLength:
        case IrOpcode::StringViewIndex:
        case IrOpcode::StringViewSubstring:
        case IrOpcode::StringViewFind:
        case IrOpcode::StringViewFindLast:
        case IrOpcode::StringCodepointNext:
        case IrOpcode::StringGraphemeNext:
        case IrOpcode::StringToUpper:
        case IrOpcode::StringToLower:
        case IrOpcode::UnicodeNormalizeNfc:
        case IrOpcode::UnicodeNormalizeNfd:
        case IrOpcode::UnicodeIsNormalizedNfc:
        case IrOpcode::UnicodeIsNormalizedNfd:
        case IrOpcode::StringReplace:
        case IrOpcode::StringReplaceFirst:
        case IrOpcode::StringSplit:
        case IrOpcode::EqualString:
        case IrOpcode::NotEqualString:
        case IrOpcode::LessString:
        case IrOpcode::LessEqualString:
        case IrOpcode::GreaterString:
        case IrOpcode::GreaterEqualString:
            emitString(instruction);
            break;
        case IrOpcode::Return:
            if (frameBody_)
            {
                cpp_detail::ExecutionEmitter<Emitter>(*this).returned(instruction);
                break;
            }
            if (inlineType(program_.function(function_).returnType))
            {
                append("    {\n        const auto value = output.moveFrom(");
                reg(instruction.first);
                append(")");
                finishStatus();
                append("    return {};\n");
                break;
            }
            append("    return ");
            if (instruction.first == kInvalidIrRegister)
            {
                append("{}");
            }
            else
            {
                reg(instruction.first);
            }
            append(";\n");
            break;
        default:
            unsupported("opcode requires a later C++ backend slice");
        }
    }

    void emitString(const IrInstruction& instruction)
    {
        const auto codepoints = instruction.first != kInvalidIrRegister &&
                                program_.registerType(instruction.first) == ValueType::StringCodepointsView;
        const auto graphemes = instruction.first != kInvalidIrRegister &&
                               program_.registerType(instruction.first) == ValueType::StringGraphemesView;
        if ((instruction.opcode == IrOpcode::StringViewFind || instruction.opcode == IrOpcode::StringViewFindLast) &&
            projectedReference(instruction.third))
        {
            scalarReferenceOutput(instruction, codepoints, graphemes);
            return;
        }
        switch (instruction.opcode)
        {
        case IrOpcode::StringViewLength:
            if (graphemes)
            {
                append("    {\n        auto value = cpp_runtime::stringGraphemeLength(");
                reg(instruction.first);
                append(")");
                finishValue(instruction.result);
                return;
            }
            append("    ");
            reg(instruction.result);
            append(" = cpp_runtime::stringLength(");
            reg(instruction.first);
            append(codepoints ? ", true);\n" : ", false);\n");
            return;
        case IrOpcode::StringToUpper:
        case IrOpcode::StringToLower:
        case IrOpcode::UnicodeNormalizeNfc:
        case IrOpcode::UnicodeNormalizeNfd:
        case IrOpcode::UnicodeIsNormalizedNfc:
        case IrOpcode::UnicodeIsNormalizedNfd:
        {
            append("    {\n        auto value = cpp_runtime::");
            switch (instruction.opcode)
            {
            case IrOpcode::StringToUpper:
            case IrOpcode::StringToLower:
                append("stringCase");
                break;
            case IrOpcode::UnicodeNormalizeNfc:
            case IrOpcode::UnicodeNormalizeNfd:
                append("stringNormalize");
                break;
            default:
                append("stringIsNormalized");
                break;
            }
            append("(state.memory,\n            ");
            reg(instruction.first);
            const auto positive = instruction.opcode == IrOpcode::StringToUpper ||
                                  instruction.opcode == IrOpcode::UnicodeNormalizeNfc ||
                                  instruction.opcode == IrOpcode::UnicodeIsNormalizedNfc;
            append(positive ? ", true)" : ", false)");
            finishValue(instruction.result);
            return;
        }
        case IrOpcode::StringStartsWith:
        case IrOpcode::StringEndsWith:
            append("    ");
            reg(instruction.result);
            append(" = ");
            reg(instruction.first);
            append(instruction.opcode == IrOpcode::StringStartsWith ? ".view().starts_with(" : ".view().ends_with(");
            reg(instruction.second);
            append(".view());\n");
            return;
        case IrOpcode::EqualString:
        case IrOpcode::NotEqualString:
        case IrOpcode::LessString:
        case IrOpcode::LessEqualString:
        case IrOpcode::GreaterString:
        case IrOpcode::GreaterEqualString:
        {
            std::string_view operation;
            switch (instruction.opcode)
            {
            case IrOpcode::EqualString:
                operation = " == ";
                break;
            case IrOpcode::NotEqualString:
                operation = " != ";
                break;
            case IrOpcode::LessString:
                operation = " < ";
                break;
            case IrOpcode::LessEqualString:
                operation = " <= ";
                break;
            case IrOpcode::GreaterString:
                operation = " > ";
                break;
            default:
                operation = " >= ";
                break;
            }
            append("    ");
            reg(instruction.result);
            append(" = ");
            reg(instruction.first);
            append(".view()");
            append(operation);
            reg(instruction.second);
            append(".view();\n");
            return;
        }
        case IrOpcode::ConcatString:
        case IrOpcode::ConcatStrings:
        {
            if (cpp_detail::PrintLiteralPlan::joinsPrintFields(program_, instruction))
            {
                append("    {\n        auto value = cpp_runtime::joinPrintFields(state.memory, ");
                reg(instruction.result);
                for (std::uint32_t i = 0; i < instruction.argumentCount; ++i)
                {
                    const auto field = program_.callArgument(instruction.argumentOffset + i);
                    append(",\n            ");
                    if (const auto integer = printLiterals_.integer(field); integer != kInvalidIrRegister)
                    {
                        reg(integer);
                    }
                    else if (printLiterals_.inlineField(field))
                    {
                        append("cpp_runtime::PrintLiteral{");
                        escapedStringLiteral(program_.stringConstant(printLiterals_.literal(field)));
                        append("}");
                    }
                    else
                    {
                        reg(field);
                    }
                }
                append(")");
                finishStatus();
                return;
            }
            const bool pair = instruction.opcode == IrOpcode::ConcatString;
            const std::uint32_t count = pair ? 2U : instruction.argumentCount;
            if (!pair && count >= 16 && emitIndexedConcat(instruction))
            {
                return;
            }
            append("    {\n        const std::array<const cpp_runtime::String*, ");
            number(count);
            append("> parts{\n");
            for (std::uint32_t index = 0; index < count && !failed_; ++index)
            {
                append("            &");
                reg(pair ? (index == 0 ? instruction.first : instruction.second)
                         : program_.callArgument(instruction.argumentOffset + index));
                append(index + 1 == count ? "\n" : ",\n");
            }
            append("        };\n        auto value = cpp_runtime::concatenate(state.memory, parts)");
            finishValue(instruction.result);
            return;
        }
        case IrOpcode::ScalarToString:
        {
            if (printLiterals_.integer(instruction.result) != kInvalidIrRegister)
            {
                return;
            }
            const auto source = program_.registerType(instruction.first);
            if (isIntegerType(source))
            {
                append("    {\n        auto value = cpp_runtime::String::fromInteger(");
                reg(instruction.first);
                append(")");
                finishValue(instruction.result);
                return;
            }
            append("    {\n        auto value = cpp_runtime::scalarString(state.memory,\n            ");
            if (isFloatingType(source))
            {
                append(source == ValueType::F32 ? "std::bit_cast<std::uint32_t>(" : "std::bit_cast<std::uint64_t>(");
                reg(instruction.first);
                append(")");
            }
            else
            {
                append("static_cast<std::uint64_t>(");
                reg(instruction.first);
                append(")");
            }
            append(", runtime::ScalarTextKind::");
            append(source == ValueType::Bool     ? "Boolean"
                   : source == ValueType::Char   ? "Character"
                   : source == ValueType::F32    ? "F32"
                   : source == ValueType::F64    ? "F64"
                   : isSignedIntegerType(source) ? "Signed"
                                                 : "Unsigned");
            append(")");
            finishValue(instruction.result);
            return;
        }
        default:
            break;
        }
        append("    {\n        auto value = cpp_runtime::");
        switch (instruction.opcode)
        {
        case IrOpcode::StringContains:
            append("stringContains(state.memory,\n            ");
            break;
        case IrOpcode::StringSplit:
            append("stringSplit(state.memory,\n            ");
            break;
        case IrOpcode::StringViewSubstring:
            append(graphemes ? "stringGraphemeSubstring(state.memory,\n            "
                             : "stringSubstring(state.memory,\n            ");
            break;
        case IrOpcode::StringViewFind:
        case IrOpcode::StringViewFindLast:
            append(graphemes ? "stringGraphemeFind(state.memory,\n            "
                             : "stringFind(state.memory,\n            ");
            break;
        case IrOpcode::StringReplace:
        case IrOpcode::StringReplaceFirst:
            append("stringReplace(state.memory,\n            ");
            break;
        case IrOpcode::StringTrim:
        case IrOpcode::StringTrimStart:
        case IrOpcode::StringTrimEnd:
            append("stringTrim(state.memory,\n            ");
            break;
        case IrOpcode::StringCodepointNext:
            append("stringNext(");
            break;
        case IrOpcode::StringGraphemeNext:
            append("stringGraphemeNext(state.memory,\n            ");
            break;
        case IrOpcode::StringViewIndex:
            append(graphemes    ? "stringGraphemeIndex(state.memory,\n            "
                   : codepoints ? "stringIndex<true>("
                                : "stringIndex<false>(");
            break;
        default:
            fail(CppEmissionErrorKind::InternalFailure, "unexpected string opcode");
            return;
        }
        reg(instruction.first);
        switch (instruction.opcode)
        {
        case IrOpcode::StringTrim:
            append(", true, true");
            break;
        case IrOpcode::StringTrimStart:
            append(", true, false");
            break;
        case IrOpcode::StringTrimEnd:
            append(", false, true");
            break;
        default:
            append(", ");
            reg(instruction.second);
            break;
        }
        switch (instruction.opcode)
        {
        case IrOpcode::StringViewFind:
        case IrOpcode::StringViewFindLast:
            append(", *");
            reg(instruction.third);
            if (!graphemes)
            {
                append(codepoints ? ", true" : ", false");
            }
            append(instruction.opcode == IrOpcode::StringViewFindLast ? ", true" : ", false");
            break;
        case IrOpcode::StringViewSubstring:
            append(", ");
            reg(instruction.third);
            if (!graphemes)
            {
                append(codepoints ? ", true" : ", false");
            }
            break;
        case IrOpcode::StringReplace:
        case IrOpcode::StringReplaceFirst:
        case IrOpcode::StringCodepointNext:
        case IrOpcode::StringGraphemeNext:
            append(", ");
            reg(instruction.third);
            if (instruction.opcode != IrOpcode::StringCodepointNext &&
                instruction.opcode != IrOpcode::StringGraphemeNext)
            {
                append(instruction.opcode == IrOpcode::StringReplaceFirst ? ", true" : ", false");
            }
            break;
        default:
            break;
        }
        append(")");
        finishValue(instruction.result);
    }

    void scalarReferenceOutput(const IrInstruction& instruction, bool codepoints, bool graphemes)
    {
        const bool conversion = instruction.opcode == IrOpcode::FloatTryFromIntegerExact;
        append("    {\n        auto value = cpp_runtime::writeScalarOnSuccess(state.memory,\n            ");
        reg(conversion ? instruction.second : instruction.third);
        append(", [&](auto& output) noexcept -> std::expected<bool, DiagnosticCode>\n            {\n");
        append("                return cpp_runtime::");
        if (conversion)
        {
            append("tryExact(");
            reg(instruction.first);
            append(", output);\n");
        }
        else
        {
            append(graphemes ? "stringGraphemeFind(state.memory,\n                    "
                             : "stringFind(state.memory,\n                    ");
            reg(instruction.first);
            append(", ");
            reg(instruction.second);
            append(", output");
            if (!graphemes)
            {
                append(codepoints ? ", true" : ", false");
            }
            append(instruction.opcode == IrOpcode::StringViewFindLast ? ", true);\n" : ", false);\n");
        }
        append("            })");
        finishValue(instruction.result);
    }

    void emitStruct(const IrInstruction& instruction)
    {
        if (complexLocalBody_)
        {
            append("    ");
            reg(instruction.result);
            if (instruction.opcode == IrOpcode::MakeStruct)
            {
                append(" = {");
                reg(program_.callArgument(instruction.argumentOffset));
                append(", ");
                reg(program_.callArgument(instruction.argumentOffset + 1));
                append("};\n");
            }
            else
            {
                append(" = ");
                reg(instruction.first);
                append(instruction.fieldIndex == 0 ? ".real;\n" : ".imaginary;\n");
            }
            return;
        }
        if (instruction.opcode == IrOpcode::MakeStruct)
        {
            append("    {\n        const auto value = ");
            reg(instruction.result);
            append(".initialize(\n            [&](auto& fields) noexcept -> std::expected<void, DiagnosticCode>\n");
            append("            {\n                static_cast<void>(fields);\n");
            for (std::uint32_t index = 0; index < instruction.argumentCount && !failed_; ++index)
            {
                append("                {\n                    const auto status = fields.template appendField<");
                number(index);
                append("U>(");
                reg(program_.callArgument(instruction.argumentOffset + index));
                append(");\n                    if (!status)\n                    {\n");
                append("                        return status;\n                    }\n                }\n");
            }
            append("                return {};\n            })");
            finishStatus();
            return;
        }
        const auto load = instruction.opcode == IrOpcode::LoadStructField;
        const auto direct = load && !inlineType(program_.registerType(instruction.result));
        append("    {\n        auto value = cpp_runtime::");
        append(direct ? "readField<" : load ? "copyFieldTo<" : "writeField<");
        number(instruction.fieldIndex);
        append("U>(");
        reg(instruction.first);
        if (!direct)
        {
            append(", ");
            reg(load ? instruction.result : instruction.second);
        }
        append(")");
        if (direct)
        {
            finishValue(instruction.result);
        }
        else
        {
            finishStatus();
        }
    }

    void emitMap(const IrInstruction& instruction)
    {
        if (instruction.opcode == IrOpcode::MakeMap)
        {
            append("    {\n        auto value = ");
            registerType(instruction.result);
            append("::create(state.memory, ");
            number(instruction.argumentCount / 2);
            append("U,\n            [&](auto& entries) noexcept -> std::expected<void, DiagnosticCode>\n");
            append("            {\n                static_cast<void>(entries);\n");
            for (std::uint32_t index = 0; index < instruction.argumentCount && !failed_; index += 2)
            {
                append("                {\n                    const auto status = entries.set(state.memory,\n");
                append("                        ");
                reg(program_.callArgument(instruction.argumentOffset + index));
                append(", ");
                reg(program_.callArgument(instruction.argumentOffset + index + 1));
                append(");\n                    if (!status)\n                    {\n");
                append("                        return status;\n                    }\n                }\n");
            }
            append("                return {};\n            })");
            finishValue(instruction.result);
            return;
        }
        if (instruction.opcode == IrOpcode::MapTryGet)
        {
            append("    {\n        const auto found = ");
            reg(instruction.first);
            append(".findValue(");
            reg(instruction.second);
            append(");\n        if (!found)\n        {\n            return ");
            failure("found.error()");
            append(";\n        }\n        ");
            reg(instruction.result);
            append(" = *found != nullptr;\n        if (*found != nullptr)\n        {\n");
            append("            const auto stored = ");
            if (projectedReference(instruction.third))
            {
                reg(instruction.third);
                append(".store(state.memory, **found)");
            }
            else
            {
                append("cpp_runtime::assignValue(*");
                reg(instruction.third);
                append(", **found)");
            }
            append(";\n            if (!stored)\n            {\n                return ");
            failure("stored.error()", "                    ");
            append(";\n            }\n        }\n    }\n");
            return;
        }
        if (instruction.opcode == IrOpcode::MapLength)
        {
            append("    ");
            reg(instruction.result);
            append(" = static_cast<std::uint64_t>(");
            reg(instruction.first);
            append(".size());\n");
            return;
        }
        const auto path = pathReference(instruction.first);
        const auto receiver = [&]()
        {
            if (path)
            {
                append("entries.");
            }
            else
            {
                reg(instruction.first);
                append(program_.registerType(instruction.first) == ValueType::Reference ? "->" : ".");
            }
        };
        append("    {\n        auto value = ");
        if (path)
        {
            append("cpp_runtime::withReferenceWrite(state.memory, ");
            reg(instruction.first);
            append(",\n            [&](auto& entries) noexcept -> std::expected<void, DiagnosticCode>\n");
            append("            {\n                ");
            append("return ");
        }
        receiver();
        const auto mappedInline = inlineType(program_.containerType(instruction.containerType).value.type);
        switch (instruction.opcode)
        {
        case IrOpcode::LoadMapValue:
            append(mappedInline ? "copyTo(" : "get(");
            reg(instruction.second);
            if (mappedInline)
            {
                append(", ");
                reg(instruction.result);
            }
            break;
        case IrOpcode::StoreMapValue:
            append("set(state.memory, ");
            reg(instruction.second);
            append(", ");
            reg(instruction.result);
            break;
        case IrOpcode::MapContains:
            append("contains(");
            reg(instruction.second);
            break;
        case IrOpcode::MapRemove:
            append("remove(state.memory, ");
            reg(instruction.second);
            break;
        case IrOpcode::MapClear:
            append("clear(");
            break;
        case IrOpcode::LoadMapKeyAt:
            append("keyAt(");
            reg(instruction.second);
            break;
        case IrOpcode::LoadMapValueAt:
            append("valueAtTo(");
            reg(instruction.second);
            append(", ");
            reg(instruction.result);
            break;
        default:
            fail(CppEmissionErrorKind::InternalFailure, "unexpected map opcode");
            return;
        }
        append(")");
        if (path)
        {
            append(";\n            })");
        }
        if (instruction.opcode == IrOpcode::MapContains || instruction.opcode == IrOpcode::LoadMapKeyAt ||
            (instruction.opcode == IrOpcode::LoadMapValue && !mappedInline))
        {
            finishValue(instruction.result);
        }
        else
        {
            finishStatus();
        }
    }

    void emitArray(const IrInstruction& instruction)
    {
        const auto& array = program_.arrayType(instruction.arrayType);
        if (cppType(array.element.type).empty() && !inlineType(array.element.type) &&
            array.element.type != ValueType::DynamicArray && array.element.type != ValueType::Container)
        {
            unsupported("aggregate array elements require a later C++ backend slice");
            return;
        }
        if (instruction.opcode == IrOpcode::ConvertArray)
        {
            append("    {\n        auto value = ");
            if (!array.dynamic)
            {
                reg(instruction.result);
                append(".copyFrom(");
                reg(instruction.first);
                append(")");
                finishStatus();
            }
            else
            {
                registerType(instruction.result);
                append("::create(state.memory, ");
                reg(instruction.first);
                append(".size(),\n            [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>\n");
                append("            {\n                return cpp_runtime::copyArrayElements(elements, ");
                reg(instruction.first);
                append(");\n            })");
                finishValue(instruction.result);
            }
            return;
        }
        if (instruction.opcode == IrOpcode::LoadArrayElement && inlineType(array.element.type) &&
            !pathReference(instruction.first))
        {
            append("    {\n        const auto value = ");
            reg(instruction.first);
            append(".copyElementTo(");
            reg(instruction.second);
            append(", ");
            reg(instruction.result);
            append(")");
            finishStatus();
            return;
        }
        if (instruction.opcode == IrOpcode::MakeArray)
        {
            const bool literal = boundedCowBody_ && readOnlyLiterals_.creates(instruction_);
            std::size_t fallback = 0;
            if (literal)
            {
                append("    if constexpr (kReadOnlyLiteralLocal)\n    {\n");
                const auto begin = output_.size();
                append("    {\n        const auto value = cpp_runtime::resizeLocalUniqueArray(\n            ");
                reg(instruction.result);
                append(", readonlyLiteralBacking, state.memory, 1U, ");
                reg(program_.callArgument(instruction.argumentOffset));
                append(")");
                finishStatus();
                indentOutput(begin);
                append("    }\n    else\n    {\n");
                fallback = output_.size();
            }
            append("    {\n        auto value = ");
            if (array.dynamic)
            {
                registerType(instruction.result);
                append("::create(state.memory, ");
                number(instruction.argumentCount);
                append("U,\n            ");
            }
            else
            {
                reg(instruction.result);
                append(".initialize(\n            ");
            }
            append("[&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>\n");
            append("            {\n                static_cast<void>(elements);\n");
            for (std::uint32_t index = 0; index < instruction.argumentCount && !failed_; ++index)
            {
                append("                {\n                    const auto status = cpp_runtime::appendArrayElement(\n");
                append("                        elements, ");
                const auto argument = program_.callArgument(instruction.argumentOffset + index);
                const auto constant = fixedArrayLiterals_.load(argument);
                if (constant != kInvalidIrInstructionId)
                {
                    emitIntegerConstant(program_.instruction(constant));
                }
                else
                {
                    reg(argument);
                }
                append(");\n                    if (!status)\n                    {\n");
                append("                        return status;\n                    }\n                }\n");
            }
            append("                return {};\n            })");
            if (array.dynamic)
            {
                finishValue(instruction.result);
            }
            else
            {
                finishStatus();
            }
            if (literal)
            {
                indentOutput(fallback);
                append("    }\n");
            }
            return;
        }
        const auto path = pathReference(instruction.first);
        if (path && options_.publishManagedReferences && instruction.opcode == IrOpcode::StoreArrayElement)
        {
            // A leaf replacement does not require cloning or republishing its
            // entire containing array. The checked path retains COW semantics.
            append("    {\n        cpp_runtime::PathReference<");
            type(array.element.type, array.element.arrayType, array.element.structType, array.element.containerType);
            append(", kReferenceDepth, true, true> target;\n        const auto projected = target.element(");
            reg(instruction.first);
            append(", ");
            reg(instruction.second);
            append(");\n        if (!projected)\n        {\n            return ");
            failure("projected.error()");
            append(";\n        }\n        const auto value = target.store(state.memory, ");
            reg(instruction.result);
            append(")");
            finishStatus();
            return;
        }
        const auto pathBegin = [&]()
        {
            const bool read = instruction.opcode == IrOpcode::LoadArrayElement ||
                              instruction.opcode == IrOpcode::ArrayLength ||
                              instruction.opcode == IrOpcode::ArrayCapacity;
            std::string_view edit;
            if (options_.publishManagedReferences)
            {
                switch (instruction.opcode)
                {
                case IrOpcode::ArrayPush:
                    edit = "Push";
                    break;
                case IrOpcode::ArrayPop:
                    edit = "Pop";
                    break;
                case IrOpcode::ArrayRemove:
                    edit = "Remove";
                    break;
                case IrOpcode::ArrayResize:
                    edit = "Resize";
                    break;
                case IrOpcode::ArrayClear:
                    edit = "Clear";
                    break;
                default:
                    break;
                }
            }
            append(!edit.empty() ? "cpp_runtime::withReferenceArrayWrite(\n            state.memory, "
                   : read        ? "cpp_runtime::withReferenceRead("
                   : instruction.opcode == IrOpcode::ArrayReserve && options_.publishManagedReferences
                       ? "cpp_runtime::withReferenceWrite<false>(state.memory, "
                       : "cpp_runtime::withReferenceWrite(state.memory, ");
            reg(instruction.first);
            if (!edit.empty())
            {
                append(",\n            cpp_runtime::ReferenceArrayEditKind::");
                append(edit);
                append(", ");
                if (instruction.opcode == IrOpcode::ArrayRemove || instruction.opcode == IrOpcode::ArrayResize)
                {
                    reg(instruction.second);
                }
                else
                {
                    append("std::size_t{0}");
                }
                append(",\n            ");
                if (instruction.opcode == IrOpcode::ArrayPush || instruction.opcode == IrOpcode::ArrayResize)
                {
                    append("std::addressof(");
                    reg(instruction.opcode == IrOpcode::ArrayPush ? instruction.second : instruction.third);
                    append(")");
                }
                else
                {
                    append("static_cast<const ");
                    type(array.element.type,
                         array.element.arrayType,
                         array.element.structType,
                         array.element.containerType);
                    append("*>(nullptr)");
                }
            }
            append(read ? ",\n            [&](const auto& array) noexcept -> std::expected<"
                        : ",\n            [&](auto& array) noexcept -> std::expected<");
            const bool returns =
                read || instruction.opcode == IrOpcode::ArrayPop || instruction.opcode == IrOpcode::ArrayRemove;
            const auto resultType = returns ? program_.registerType(instruction.result) : ValueType::Void;
            if (inlineType(resultType))
            {
                append("void");
            }
            else if (returns)
            {
                registerType(instruction.result);
            }
            else
            {
                append("void");
            }
            append(", DiagnosticCode>\n            {\n                ");
        };
        const auto receiver = [&]()
        {
            if (path)
            {
                append("array.");
                return;
            }
            reg(instruction.first);
            append(program_.registerType(instruction.first) == ValueType::Reference ? "->" : ".");
        };
        switch (instruction.opcode)
        {
        case IrOpcode::ArrayLength:
        case IrOpcode::ArrayCapacity:
            if (path)
            {
                const auto selected = staticReferences_.path(program_, instruction.first);
                if (selected.root != kInvalidIrRegister && selected.size == 0)
                {
                    append("    {\n");
                    static_cast<void>(
                        cpp_detail::ReferenceEmitter<Emitter>(*this).emitPointer(instruction.first, false));
                    append("        ");
                    reg(instruction.result);
                    append(" = static_cast<std::uint64_t>(staticLeaf->");
                    append(instruction.opcode == IrOpcode::ArrayLength ? "size());\n    }\n" : "capacity());\n    }\n");
                    return;
                }
                append("    {\n        auto value = ");
                pathBegin();
                append("return static_cast<std::uint64_t>(array.");
                append(instruction.opcode == IrOpcode::ArrayLength ? "size());\n            })"
                                                                   : "capacity());\n            })");
                finishValue(instruction.result);
                return;
            }
            append("    ");
            reg(instruction.result);
            append(" = static_cast<std::uint64_t>(");
            receiver();
            append(instruction.opcode == IrOpcode::ArrayLength ? "size());\n" : "capacity());\n");
            return;
        case IrOpcode::ArrayClear:
            if (path)
            {
                append("    {\n        const auto value = ");
                pathBegin();
                append("array.clear();\n                return {};\n            })");
                finishStatus();
                return;
            }
            append("    ");
            receiver();
            append("clear();\n");
            return;
        default:
            break;
        }
        if (instruction.opcode == IrOpcode::StoreArrayElement && !path && instruction.first == cowScratchOwner_)
        {
            append("    {\n        const auto value = cpp_runtime::setWithCowScratch(\n            ");
            reg(instruction.first);
            append(", cowScratch, state.memory, ");
            reg(instruction.second);
            append(", ");
            reg(instruction.result);
            append(")");
            finishStatus();
            return;
        }
        if (instruction.opcode == IrOpcode::ArrayResize &&
            localUniqueArrays_.capacity(program_, instruction.first) != 0)
        {
            append("    {\n        const auto value = cpp_runtime::resizeLocalUniqueArray(\n            ");
            reg(instruction.first);
            append(", localUniqueBacking, state.memory, ");
            reg(instruction.second);
            append(", ");
            reg(instruction.third);
            append(")");
            finishStatus();
            return;
        }
        if (instruction.opcode == IrOpcode::ArrayReserve &&
            localAppendArrays_.capacity(program_, instruction.first) != 0)
        {
            const bool runtimeExtent = localAppendArrays_.runtimeBacking();
            if (runtimeExtent)
            {
                append("    if constexpr (kLocalOwners)\n");
            }
            append(runtimeExtent
                       ? "    {\n        const auto value = cpp_runtime::reserveBoundedLocalArray(\n            "
                       : "    {\n        const auto value = cpp_runtime::reserveLocalArray(\n            ");
            reg(instruction.first);
            append(", localArrayBacking, state.memory, ");
            reg(instruction.second);
            append(")");
            finishStatus();
            if (runtimeExtent)
            {
                append("    else\n    {\n        const auto value = ");
                reg(instruction.first);
                append(".template reservePrivateEmpty<Metered>(state.memory, ");
                reg(instruction.second);
                append(")");
                finishStatus();
            }
            return;
        }
        if (instruction.opcode == IrOpcode::ArrayReserve &&
            localInlineArrays_.capacity(program_, instruction.first) != 0)
        {
            append("    {\n        const auto value = cpp_runtime::reserveLocalInlineArray");
            append(exclusiveInlineBody_ ? "<Exclusive>(\n            " : "(\n            ");
            reg(instruction.first);
            append(", localInlineBacking, state.memory, ");
            reg(instruction.second);
            append(")");
            finishStatus();
            return;
        }
        append("    {\n        auto value = ");
        if (path)
        {
            pathBegin();
            append("return ");
        }
        receiver();
        switch (instruction.opcode)
        {
        case IrOpcode::LoadArrayElement:
            append(inlineType(array.element.type) ? "copyElementTo(" : "get(");
            reg(instruction.second);
            if (inlineType(array.element.type))
            {
                append(", ");
                reg(instruction.result);
            }
            break;
        case IrOpcode::StoreArrayElement:
            append("set(state.memory, ");
            reg(instruction.second);
            append(",\n            ");
            reg(instruction.result);
            break;
        case IrOpcode::ArrayPush:
            append("push(state.memory, ");
            reg(instruction.second);
            break;
        case IrOpcode::ArrayPop:
            append(inlineType(array.element.type) ? "popTo(state.memory, " : "pop(state.memory");
            if (inlineType(array.element.type))
            {
                reg(instruction.result);
            }
            break;
        case IrOpcode::ArrayRemove:
            append(inlineType(array.element.type) ? "removeTo(state.memory, " : "remove(state.memory, ");
            reg(instruction.second);
            if (inlineType(array.element.type))
            {
                append(", ");
                reg(instruction.result);
            }
            break;
        case IrOpcode::ArrayResize:
            append("resize(state.memory, ");
            reg(instruction.second);
            append(",\n            ");
            reg(instruction.third);
            break;
        case IrOpcode::ArrayReserve:
            append(localAppendArrays_.privateReserve(instruction_)
                       ? "template reservePrivateEmpty<Metered>(state.memory, "
                       : "reserve(state.memory, ");
            reg(instruction.second);
            break;
        default:
            fail(CppEmissionErrorKind::InternalFailure, "unexpected array opcode");
            return;
        }
        append(")");
        if (path)
        {
            append(";\n            })");
        }
        if (!inlineType(array.element.type) &&
            (instruction.opcode == IrOpcode::LoadArrayElement || instruction.opcode == IrOpcode::ArrayPop ||
             instruction.opcode == IrOpcode::ArrayRemove))
        {
            finishValue(instruction.result);
        }
        else
        {
            append(";\n        if (!value)\n        {\n            return ");
            failure("value.error()");
            append(";\n        }\n    }\n");
        }
    }

    void emitEnum(const IrInstruction& instruction)
    {
        const auto& enumeration = program_.enumType(instruction.enumType);
        if (enumeration.isFlags)
        {
            append("    if ((static_cast<std::uint64_t>(");
            reg(instruction.first);
            append(") & ~std::uint64_t{");
            number(enumeration.knownBits);
            append("ULL}) != 0)\n    {\n        return ");
            failure("DiagnosticCode::InvalidFlagsValue", "            ");
            append(";\n    }\n");
        }
        else
        {
            append("    switch (");
            reg(instruction.first);
            append(")\n    {\n");
            for (std::uint32_t index = 0; index < enumeration.valueCount && !failed_; ++index)
            {
                append("    case static_cast<");
                type(enumeration.underlyingType);
                append(">(");
                number(program_.enumValue(enumeration.valueOffset + index));
                append("ULL):\n");
            }
            if (enumeration.valueCount != 0)
            {
                append("        break;\n");
            }
            append("    default:\n        return ");
            failure("DiagnosticCode::InvalidEnumValue", "            ");
            append(";\n    }\n");
        }
        append("    ");
        reg(instruction.result);
        append(" = ");
        reg(instruction.first);
        append(";\n");
    }

    void emitCall(const IrInstruction& instruction)
    {
        if (scalarTailRecursion_ && instruction.callee == function_)
        {
            append("    {\n");
            if (exclusiveTailQuota_)
            {
                append("        if (tailQuota.remaining == 0)\n        {\n            return ");
                failure("tailQuota.exhausted");
                append(";\n        }\n        --tailQuota.remaining;\n");
            }
            else
            {
                append("        const auto status = state.invocation.enter(CompiledFrame");
                number(function_);
                append("::kFrameBytes);\n        if (status != DiagnosticCode::None)\n        {\n            return ");
                failure("status");
                append(";\n        }\n        tailCalls.entered();\n");
            }
            // Preserve the child-storage admission's domain check, including
            // its ordering after logical depth/byte admission and before work.
            if (!exclusiveScalarBody_)
            {
                append("        if (!tailExclusiveValid)\n        {\n");
                append("            const auto validity = state.memory.classifyValidity();\n");
                append("            if (validity == cpp_runtime::MemoryDomain::Validity::Invalid)\n");
                append("            {\n                return ");
                failure("DiagnosticCode::InternalFailure");
                append(";\n            }\n");
                append("            tailExclusiveValid =\n");
                append("                validity == cpp_runtime::MemoryDomain::Validity::ExclusiveValid;\n        }\n");
            }
            if (tailTraceReady_ && !tailTraceSite_)
            {
                append("        tailTrace.entered(");
                location(range_);
                append(");\n");
            }
            const auto& function = program_.function(function_);
            // Capture all old arguments before overwriting any parameter. This
            // also preserves permutations and repeated parameter operands.
            for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
            {
                append("        const auto tailArgument");
                number(index);
                append(" = ");
                reg(program_.callArgument(instruction.argumentOffset + index));
                append(";\n");
            }
            for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
            {
                append("        ");
                reg(program_.parameterRegister(function.parameterOffset + index));
                append(" = tailArgument");
                number(index);
                append(";\n");
            }
            append("        goto tailEntry;\n    }\n");
            return;
        }
        if (executionPlan_.framed(instruction.callee) && !exclusiveScalarBody_)
        {
            cpp_detail::ExecutionEmitter<Emitter>(*this).call(instruction);
            return;
        }
        if (exclusiveScalarBody_ && !scalarInvocations_.selected(instruction.callee))
        {
            fail(CppEmissionErrorKind::InvalidIr, "exclusive scalar call escaped its proved closure");
            return;
        }
        const auto resultType = program_.function(instruction.callee).returnType;
        const auto managed = managedType(resultType);
        const auto invoke = [&](bool preservesMemory)
        {
            append(exclusiveScalarBody_ && executionPlan_.framed(instruction.callee) ? "scalar" : "f");
            number(instruction.callee);
            append(preservesMemory ? "<Metered, true>(state,\n            " : "<Metered>(state,\n            ");
            location(range_);
            append(",\n            ");
            number(function_);
            append("U");
            if (inlineType(resultType))
            {
                append(",\n            ");
                reg(instruction.result);
            }
            // Arguments are evaluated IR registers, including on either arm of
            // the private validity choice. No source expression is re-evaluated.
            for (std::uint32_t index = 0; index < instruction.argumentCount && !failed_; ++index)
            {
                append(",\n            ");
                const auto argument = program_.callArgument(instruction.argumentOffset + index);
                reg(argument);
                if (pathReference(argument))
                {
                    append(".view()");
                }
            }
            append(")");
        };
        append(managed ? "    {\n        auto value = " : "    {\n        const auto value = ");
        const bool preserved = !exclusiveScalarBody_ && readOnlyCalls_.call(instruction_);
        if (preserved)
        {
            append("readonlyExclusiveValid\n            ? ");
            invoke(true);
            append("\n            : ");
        }
        invoke(false);
        append(";\n        if (!value)\n        {\n");
        if (options_.executable)
        {
            append("            cpp_runtime::FailureTrace::recordCall(value.error(),\n                ");
            location(range_);
            append(", ");
            number(function_);
            append("U);\n");
            if (tailTraceReady_)
            {
                append("            ");
                emitTailTrace();
                append(";\n");
            }
        }
        append("            return std::unexpected(value.error());\n        }\n");
        if (instruction.result != kInvalidIrRegister && !inlineType(resultType))
        {
            append("        ");
            reg(instruction.result);
            append(managed ? " = std::move(*value);\n" : " = *value;\n");
        }
        append("    }\n");
    }

    void emitInitializers()
    {
        for (IrFunctionId id = 0; id < program_.functionCount() && !failed_; ++id)
        {
            const auto& function = program_.function(id);
            if (!function.isInitializer)
            {
                continue;
            }
            append("    {\n        const auto initialized = f");
            number(id);
            append("<Metered>(state, ");
            location(function.range);
            append(", ");
            number(id);
            append("U);\n        if (!initialized)\n        {\n");
            append("            return std::unexpected(initialized.error());\n        }\n    }\n");
        }
    }

    void emitEntry()
    {
        if (entry_ == kInvalidIrFunctionId)
        {
            return;
        }
        append("template <bool Metered>\n[[nodiscard]] std::expected<std::int32_t, Failure> executeEntry(\n");
        append("    State& state, std::span<const std::string_view> arguments) noexcept\n{\n");
        if (hasEntryArguments_)
        {
            append("    auto entryArguments = cpp_runtime::copyEntryArguments(state.memory, arguments);\n");
            append("    if (!entryArguments)\n    {\n");
            append("        return std::unexpected(Failure{entryArguments.error(), {}, 0});\n    }\n");
        }
        else
        {
            append("    if (!arguments.empty())\n    {\n");
            append(
                "        return std::unexpected(Failure{DiagnosticCode::InvalidRuntimeInvocationArgument, {}, 0});\n");
            append("    }\n");
        }
        append("    return f");
        number(entry_);
        append("<Metered>(state, ");
        location(program_.function(entry_).range);
        append(", ");
        number(entry_);
        append(hasEntryArguments_ ? "U, std::move(*entryArguments));\n}\n\n" : "U);\n}\n\n");
    }

    void emitMain()
    {
        append("\n#include \"Cpp/ExecutableRuntime.h\"\n\nint main(int argc, char* argv[])\n{\n");
        append("    static constexpr std::array<std::string_view, ");
        number(program_.functionCount());
        append("> kFunctions{\n");
        for (IrFunctionId function = 0; function < program_.functionCount(); ++function)
        {
            append("        ");
            stringViewLiteral(program_.function(function).name);
            append(",\n");
        }
        append("    };\n");
        append("    return litrity::cpp_runtime::executeProgram<");
        append(hasEntryArguments_ ? "true" : "false");
        append(">(argc, argv,\n        [](std::span<const std::string_view> arguments) noexcept");
        if (hasHosts_)
        {
            append("\n            -> std::expected<std::int32_t, litrity::cpp_runtime::HostExecutionFailure>");
        }
        append("\n        {\n");
        if (hasHosts_)
        {
            append("            litrity::generated::unit");
            number(options_.unitId);
            append("::StaticInstance instance(litrity::runtime::CallLimits{");
            number(options_.callLimits.maximumCallDepth);
            append("U, ");
            number(options_.callLimits.maximumStackBytes);
            append("ULL});\n            const auto initialized = instance.initialize();\n");
            append("            if (!initialized)\n            {\n");
            append("                return std::unexpected(initialized.error());\n            }\n");
            append("            const auto result = instance.runEntry(arguments);\n");
            append("            const auto closed = instance.close();\n");
            append("            if (result && !closed)\n            {\n");
            append(
                "                return std::unexpected(litrity::cpp_runtime::HostExecutionFailure{closed.error(), 9});\n");
            append("            }\n            return result;\n        }, kFunctions);\n}\n");
            return;
        }
        append("            return litrity::generated::unit");
        number(options_.unitId);
        append("::run(\n                {");
        number(options_.callLimits.maximumCallDepth);
        append("U, ");
        number(options_.callLimits.maximumStackBytes);
        append("ULL}, ");
        if (hasManaged_)
        {
            append("std::pmr::get_default_resource(), std::numeric_limits<std::size_t>::max(),\n                ");
        }
        append("0, arguments);\n        }, kFunctions);\n}\n");
    }

    void emitRun()
    {
        if (failed_)
        {
            return;
        }
        const auto entry = entry_;
        if (entry == kInvalidIrFunctionId)
        {
            return;
        }
        if (hasForeign_)
        {
            cpp_detail::HostEmitter<Emitter>(*this).emitRun();
            return;
        }
        append("\ntemplate <bool Metered>\n[[nodiscard]] std::expected<std::int32_t, Failure> execute");
        if (hasManaged_)
        {
            append("(\n    runtime::CallLimits limits,\n");
            if (hasScheduled_)
            {
                append("    cpp_runtime::TaskMemory& taskMemory,\n");
            }
            append("    cpp_runtime::MemoryDomain& memory,\n");
            append("    std::uint64_t maximumWork = 0, std::span<const std::string_view> arguments = {}) noexcept\n");
            if (hasFixedGlobals_)
            {
                append("{\n    auto globals = cpp_runtime::FrameStorage<GlobalValues>::create(memory);\n");
                append(
                    "    if (!globals)\n    {\n        return std::unexpected(Failure{globals.error(),\n            ");
                location(program_.function(entry).range);
                append(", ");
                number(entry);
                append("U});\n    }\n");
                if (hasScheduled_)
                {
                    taskRuntime("tasks", "memory", "taskMemory");
                }
                if (hasMonotonicClock_)
                {
                    append("    runtime::stdlib::MonotonicClock clock;\n");
                }
                append("    State state{");
                if (hasMonotonicClock_)
                {
                    append("clock, ");
                }
                append("memory, globals->value(), ");
                if (hasScheduled_)
                {
                    append("tasks, ");
                }
                append("limits, maximumWork};\n");
            }
            else
            {
                append("{\n");
                if (hasScheduled_)
                {
                    taskRuntime("tasks", "memory", "taskMemory");
                }
                if (hasMonotonicClock_)
                {
                    append("    runtime::stdlib::MonotonicClock clock;\n");
                }
                append("    State state{");
                if (hasMonotonicClock_)
                {
                    append("clock, ");
                }
                append("memory, ");
                if (hasScheduled_)
                {
                    append("tasks, ");
                }
                append("limits, maximumWork};\n");
            }
        }
        else
        {
            append("(\n    runtime::CallLimits limits = {}, std::uint64_t maximumWork = 0,\n");
            append("    std::span<const std::string_view> arguments = {}) noexcept\n");
            append("{\n");
            if (hasMonotonicClock_)
            {
                append("    runtime::stdlib::MonotonicClock clock;\n");
            }
            append("    State state{");
            if (hasMonotonicClock_)
            {
                append("clock, ");
            }
            append("limits, maximumWork};\n");
        }
        append("    const auto initialized = initializeState<Metered>(state);\n");
        append("    if (!initialized)\n    {\n        return std::unexpected(initialized.error());\n    }\n");
        append("    if constexpr (Metered)\n    {\n        state.invocation.resetWork();\n    }\n");
        append("    return executeEntry<Metered>(state, arguments);\n}\n");
        if (hasManaged_)
        {
            append("\n[[nodiscard]] std::expected<std::int32_t, Failure> run(\n");
            append("    runtime::CallLimits limits = {},\n");
            append("    std::pmr::memory_resource* resource = std::pmr::get_default_resource(),\n");
            append("    std::size_t maximumBytes = std::numeric_limits<std::size_t>::max(),\n");
            append(
                "    std::uint64_t maximumWork = 0, std::span<const std::string_view> arguments = {}) noexcept\n{\n");
            append(hasScheduled_ ? "    return cpp_runtime::withTaskMemory(resource, maximumBytes,\n"
                                 : "    return cpp_runtime::withMemoryDomain(resource, maximumBytes,\n");
            append("        [limits, maximumWork, arguments](");
            if (hasScheduled_)
            {
                append("cpp_runtime::TaskMemory& taskMemory,\n            ");
            }
            append("cpp_runtime::MemoryDomain& memory) noexcept\n        {\n");
            append("            return maximumWork == 0 ? execute<false>(limits, ");
            append(hasScheduled_ ? "taskMemory, memory, 0, arguments)\n" : "memory, 0, arguments)\n");
            append("                                    : execute<true>(limits, ");
            append(hasScheduled_ ? "taskMemory, memory, maximumWork, arguments);\n"
                                 : "memory, maximumWork, arguments);\n");
            append("        });\n}\n");
        }
        else
        {
            append("\n[[nodiscard]] std::expected<std::int32_t, Failure> run(\n");
            append("    runtime::CallLimits limits = {}, std::uint64_t maximumWork = 0,\n");
            append("    std::span<const std::string_view> arguments = {}) noexcept\n");
            if (hasFloating_)
            {
                append(
                    "{\n    return cpp_runtime::withFloatingEnvironment([limits, maximumWork, arguments]() noexcept\n");
                append("    {\n        return maximumWork == 0 ? execute<false>(limits, 0, arguments)\n");
                append(
                    "                                : execute<true>(limits, maximumWork, arguments);\n    });\n}\n");
            }
            else
            {
                append("{\n    return maximumWork == 0 ? execute<false>(limits, 0, arguments)\n");
                append("                            : execute<true>(limits, maximumWork, arguments);\n}\n");
            }
        }
    }
};

} // namespace

std::expected<std::pmr::string, CppEmissionError> emitCpp(const TypedProgram& program,
                                                          CppEmissionOptions options,
                                                          std::pmr::memory_resource* resource,
                                                          std::stop_token stop) noexcept
{
    if (resource == nullptr)
    {
        return std::unexpected(CppEmissionError{CppEmissionErrorKind::InternalFailure, {}, "missing output resource"});
    }
    if (options.nativeAdapterOutput && (options.nativeAdapterOutput->primary.get_allocator().resource() != resource ||
                                        options.nativeAdapterOutput->additional.get_allocator().resource() != resource))
    {
        return std::unexpected(
            CppEmissionError{CppEmissionErrorKind::InternalFailure, {}, "Native adapter output resource mismatch"});
    }
    if (options.programOutput && (options.programOutput->shared.get_allocator().resource() != resource ||
                                  options.programOutput->units.get_allocator().resource() != resource ||
                                  options.programOutput->smallArrayResults.get_allocator().resource() != resource ||
                                  options.programOutput->totalExactLeaves.get_allocator().resource() != resource ||
                                  options.programOutput->affineLocalRoots.get_allocator().resource() != resource ||
                                  options.programOutput->projectedLocalRoots.get_allocator().resource() != resource ||
                                  options.programOutput->localMatrixRoots.get_allocator().resource() != resource ||
                                  options.programOutput->localScalarRoots.get_allocator().resource() != resource))
    {
        return std::unexpected(
            CppEmissionError{CppEmissionErrorKind::InternalFailure, {}, "program output resource mismatch"});
    }
    try
    {
        const auto verified = verifyTypedProgram(program, stop);
        if (!verified)
        {
            const auto& error = verified.error();
            const auto kind = error.kind == TypedIRVerificationErrorKind::Cancelled ? CppEmissionErrorKind::Cancelled
                                                                                    : CppEmissionErrorKind::InvalidIr;
            return std::unexpected(CppEmissionError{kind, error.range, "Typed IR verification rejected C++ input"});
        }
        return Emitter(program, options, resource, stop).generate();
    }
    catch (const runtime::OperationFailure& error)
    {
        const auto kind =
            error.kind == runtime::OperationFailureKind::ResourceLimit ? CppEmissionErrorKind::ResourceLimit
            : error.kind == runtime::OperationFailureKind::OutOfMemory ? CppEmissionErrorKind::OutOfMemory
                                                                       : CppEmissionErrorKind::InternalFailure;
        return std::unexpected(CppEmissionError{kind, {}, "C++ emission resource failure"});
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(
            CppEmissionError{CppEmissionErrorKind::OutOfMemory, {}, "C++ emission allocation failed"});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(
            CppEmissionError{CppEmissionErrorKind::ResourceLimit, {}, "C++ emission length exceeded"});
    }
    catch (...)
    {
        return std::unexpected(CppEmissionError{CppEmissionErrorKind::InternalFailure, {}, "C++ emission failed"});
    }
}

} // namespace litrity
