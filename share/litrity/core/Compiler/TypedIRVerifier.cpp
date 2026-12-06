#include "Compiler/LocalBorrowVerification.h"
#include "Compiler/ContainerVerification.h"
#include "Compiler/LibraryCallValidation.h"
#include "Compiler/LibraryTypeValidation.h"
#include "Compiler/TypeMetadataValidation.h"
#include "Compiler/ReferenceArgumentVerification.h"
#include "Compiler/NativeTypes.h"
#include "Interop/NativeBindingFailure.h"
#include "Compiler/TypedIRVerifier.h"
#include "Compiler/GlobalBorrowVerification.h"
#include "Compiler/HostDestinationVerification.h"
#include "Runtime/HostOwnership.h"
#include "Runtime/ReferenceOrigins.h"
#include "Runtime/UnicodeCore.h"
#include "Compiler/ConcurrencyAnalysis.h"
#include "Compiler/SuspensionAnalysis.h"
#include "Compiler/VerificationCancellation.h"
#include "Interop/HostSignatureMatching.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <unordered_set>

namespace litrity
{

namespace
{

using VerificationResult = std::expected<void, TypedIRVerificationError>;
using detail::VerificationCancellation;
using detail::verificationCancelled;

// Instruction/register bounds are verified before initialization analysis.
// Owned bits are a subset of readable bits; intersecting both preserves that
// invariant at control-flow joins. Programs without unique owners need one plane.
struct InitializationState
{
    IrRegister first;
    std::uint32_t count;
    std::span<std::uint64_t> readable;
    std::span<std::uint64_t> owned;
    // Unlike definite initialization, a borrow remains active if any path owns it.
    std::span<std::uint64_t> activeCursors;

    [[nodiscard]] bool hasActiveCursor(IrRegister reg) const noexcept
    {
        const std::uint32_t local = reg - first;
        return !activeCursors.empty() && (activeCursors[local / 64U] & (std::uint64_t{1} << (local % 64U))) != 0;
    }

    void setActiveCursor(IrRegister reg, bool active) const noexcept
    {
        if (activeCursors.empty())
        {
            return;
        }
        const std::uint32_t local = reg - first;
        const std::uint64_t mask = std::uint64_t{1} << (local % 64U);
        if (active)
        {
            activeCursors[local / 64U] |= mask;
        }
        else
        {
            activeCursors[local / 64U] &= ~mask;
        }
    }

    [[nodiscard]] bool contains(IrRegister reg) const noexcept
    {
        return reg >= first && reg - first < count;
    }

    [[nodiscard]] bool isReadable(IrRegister reg) const noexcept
    {
        const std::uint32_t local = reg - first;
        return (readable[local / 64U] & (std::uint64_t{1} << (local % 64U))) != 0;
    }

    [[nodiscard]] bool isOwned(IrRegister reg) const noexcept
    {
        const std::uint32_t local = reg - first;
        return owned.empty() || (owned[local / 64U] & (std::uint64_t{1} << (local % 64U))) != 0;
    }

    void define(IrRegister reg) const noexcept
    {
        const std::uint32_t local = reg - first;
        const std::uint64_t mask = std::uint64_t{1} << (local % 64U);
        readable[local / 64U] |= mask;
        if (!owned.empty())
        {
            owned[local / 64U] |= mask;
        }
    }

    void borrow(IrRegister reg) const noexcept
    {
        const std::uint32_t local = reg - first;
        const std::uint64_t mask = std::uint64_t{1} << (local % 64U);
        readable[local / 64U] |= mask;
        if (!owned.empty())
        {
            owned[local / 64U] &= ~mask;
        }
    }

    void clear(IrRegister reg) const noexcept
    {
        const std::uint32_t local = reg - first;
        const std::uint64_t mask = std::uint64_t{1} << (local % 64U);
        readable[local / 64U] &= ~mask;
        if (!owned.empty())
        {
            owned[local / 64U] &= ~mask;
        }
    }
};

VerificationResult fail(SourceRange range,
                        std::string message,
                        TypedIRVerificationErrorKind kind = TypedIRVerificationErrorKind::InvalidIr,
                        DiagnosticCode code = DiagnosticCode::InternalFailure)
{
    return std::unexpected(TypedIRVerificationError{
        .range = range,
        .message = std::move(message),
        .kind = kind,
        .code = code,
    });
}

bool rangeFits(std::uint32_t offset, std::uint32_t count, std::size_t size) noexcept
{
    return static_cast<std::uint64_t>(offset) + count <= size;
}

using detail::validValueType;
using detail::ordinaryEnumValueFits;
using detail::flagsValueFits;

const char* typeMetadataError(const TypedProgram& program, const IrTypeMetadata& metadata, bool allowCursor = false)
{
    if (!allowCursor && metadata.type == ValueType::ContainerCursor)
    {
        return " may not store a private container cursor";
    }
    if (!validValueType(metadata.type) || metadata.type == ValueType::Invalid || metadata.type == ValueType::Void)
    {
        return " has an invalid value type";
    }
    if (metadata.enumType != kInvalidIrEnumId && metadata.enumType >= program.enumTypeCount())
    {
        return " references an invalid enum type";
    }
    if (metadata.enumType != kInvalidIrEnumId &&
        (!isIntegerType(metadata.type) || program.enumType(metadata.enumType).underlyingType != metadata.type))
    {
        return " has enum metadata with a mismatched underlying type";
    }
    if (metadata.structType != kInvalidIrStructId && metadata.structType >= program.structTypeCount())
    {
        return " references an invalid struct type";
    }
    if (metadata.arrayType != kInvalidIrArrayId && metadata.arrayType >= program.arrayTypeCount())
    {
        return " references an invalid array type";
    }
    if (metadata.containerType != kInvalidIrContainerId && metadata.containerType >= program.containerTypeCount())
    {
        return " references an invalid map type";
    }
    if (metadata.referenceType != kInvalidIrReferenceId && metadata.referenceType >= program.referenceTypeCount())
    {
        return " references an invalid reference type";
    }

    if (const auto* message = detail::typeMetadataShapeError(metadata))
    {
        return message;
    }
    if ((metadata.type == ValueType::FixedArray || metadata.type == ValueType::DynamicArray) &&
        program.arrayType(metadata.arrayType).dynamic != (metadata.type == ValueType::DynamicArray))
    {
        return " has array metadata with mismatched storage kind";
    }
    return nullptr;
}

VerificationResult
verifyTypeMetadata(const TypedProgram& program, const IrTypeMetadata& metadata, std::string_view context)
{
    if (const auto* message = typeMetadataError(program, metadata))
    {
        return fail({}, std::string(context) + message);
    }
    return {};
}

template <class Context>
VerificationResult verifyTypeMetadataWithContext(const TypedProgram& program,
                                                 const IrTypeMetadata& metadata,
                                                 const Context& makeContext,
                                                 bool allowCursor = false)
{
    if (const auto* message = typeMetadataError(program, metadata, allowCursor))
    {
        return fail({}, makeContext() + message);
    }
    return {};
}

template <class Context>
VerificationResult verifyStoredType(const TypedProgram& program,
                                    ValueType type,
                                    IrEnumId enumType,
                                    IrStructId structType,
                                    IrArrayId arrayType,
                                    IrContainerId containerType,
                                    IrReferenceId referenceType,
                                    const Context& makeContext,
                                    bool allowCursor = false)
{
    return verifyTypeMetadataWithContext(program,
                                         IrTypeMetadata{
                                             .type = type,
                                             .enumType = enumType,
                                             .structType = structType,
                                             .arrayType = arrayType,
                                             .containerType = containerType,
                                             .referenceType = referenceType,
                                         },
                                         makeContext,
                                         allowCursor);
}

bool isTerminator(IrOpcode opcode) noexcept
{
    return opcode == IrOpcode::Jump || opcode == IrOpcode::Return;
}

bool registerMatches(const TypedProgram& program, IrRegister reg, const IrTypeMetadata& metadata) noexcept
{
    return reg < program.registerCount() && program.registerMetadata(reg) == metadata;
}

bool metadataMatches(const IrTypeMetadata& left, const IrTypeMetadata& right) noexcept
{
    return left.type == right.type && left.enumType == right.enumType && left.structType == right.structType &&
           left.arrayType == right.arrayType && left.containerType == right.containerType &&
           left.referenceType == right.referenceType;
}

IrTypeMetadata arrayValueMetadata(IrArrayId id, const IrArrayType& type) noexcept
{
    return IrTypeMetadata{
        .type = type.dynamic ? ValueType::DynamicArray : ValueType::FixedArray,
        .arrayType = id,
    };
}

bool storedTypeMatches(const IrTypeMetadata& metadata,
                       ValueType type,
                       IrEnumId enumType,
                       IrStructId structType,
                       IrArrayId arrayType,
                       IrContainerId containerType,
                       IrReferenceId referenceType) noexcept
{
    return metadata.type == type && metadata.enumType == enumType && metadata.structType == structType &&
           metadata.arrayType == arrayType && metadata.containerType == containerType &&
           metadata.referenceType == referenceType;
}

bool moveTypesMatch(const TypedProgram& program, IrRegister destination, IrRegister source) noexcept
{
    if (program.registerTypesMatch(destination, source))
    {
        return true;
    }
    if (destination >= program.registerCount() || source >= program.registerCount())
    {
        return false;
    }

    const IrEnumId sourceEnum = program.registerEnumType(source);
    if (program.registerEnumType(destination) != kInvalidIrEnumId || sourceEnum >= program.enumTypeCount() ||
        program.registerType(destination) != program.registerType(source) ||
        program.enumType(sourceEnum).underlyingType != program.registerType(source))
    {
        return false;
    }

    return program.registerStructType(destination) == program.registerStructType(source) &&
           program.registerArrayType(destination) == program.registerArrayType(source) &&
           program.registerContainerType(destination) == program.registerContainerType(source) &&
           program.registerReferenceType(destination) == program.registerReferenceType(source);
}

bool enumAcceptsValue(const TypedProgram& program,
                      IrEnumId enumId,
                      std::uint64_t value,
                      VerificationCancellation& cancellation) noexcept
{
    if (enumId >= program.enumTypeCount())
    {
        return false;
    }
    const IrEnumType& enumeration = program.enumType(enumId);
    if (!rangeFits(enumeration.valueOffset, enumeration.valueCount, program.enumValueCount()))
    {
        return false;
    }
    if (enumeration.isFlags)
    {
        return (value & ~enumeration.knownBits) == 0;
    }
    for (std::uint32_t index = 0; index < enumeration.valueCount; ++index)
    {
        if (cancellation.poll())
        {
            return false;
        }
        if (program.enumValue(enumeration.valueOffset + index) == value)
        {
            return true;
        }
    }
    return false;
}

VerificationResult
verifyEnumDefinition(const TypedProgram& program, IrEnumId id, VerificationCancellation& cancellation)
{
    const IrEnumType& type = program.enumType(id);
    const std::string context = "enum type " + std::to_string(id);
    if (!isIntegerType(type.underlyingType))
    {
        return fail({}, context + " does not have an integer underlying type");
    }
    if (!rangeFits(type.valueOffset, type.valueCount, program.enumValueCount()))
    {
        return fail({}, context + " has an out-of-range value slice");
    }
    if (type.valueCount == 0)
    {
        return fail({}, context + " has no members");
    }

    if (!detail::libraryEnumSchemaMatches(type.libraryKind,
                                          type.underlyingType,
                                          type.isFlags,
                                          type.knownBits,
                                          type.valueCount,
                                          [&](std::size_t index)
                                          {
                                              return program.enumValue(type.valueOffset +
                                                                       static_cast<std::uint32_t>(index));
                                          }))
    {
        return fail({}, context + " has invalid library enum metadata");
    }

    if (!type.isFlags)
    {
        if (type.knownBits != 0)
        {
            return fail({}, context + " has flags metadata on an ordinary enum");
        }
        std::vector<std::uint64_t> orderedValues;
        orderedValues.reserve(type.valueCount);
        for (std::uint32_t index = 0; index < type.valueCount; ++index)
        {
            if (cancellation.poll())
            {
                return verificationCancelled();
            }
            orderedValues.push_back(program.enumValue(type.valueOffset + index));
        }
        std::sort(orderedValues.begin(), orderedValues.end());
        if (cancellation.requested())
        {
            return verificationCancelled();
        }
        if (std::adjacent_find(orderedValues.begin(), orderedValues.end()) != orderedValues.end())
        {
            return fail({}, context + " contains duplicate member values");
        }
        for (const std::uint64_t value : orderedValues)
        {
            if (cancellation.poll())
            {
                return verificationCancelled();
            }
            if (!ordinaryEnumValueFits(type.underlyingType, value))
            {
                return fail({}, context + " contains a member outside its underlying type");
            }
        }
        return {};
    }

    if (!flagsValueFits(type.underlyingType, type.knownBits))
    {
        return fail({}, context + " has known bits outside its underlying type");
    }

    std::uint64_t reconstructedKnownBits = 0;
    for (std::uint32_t index = 0; index < type.valueCount; ++index)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const std::uint64_t value = program.enumValue(type.valueOffset + index);
        if (!flagsValueFits(type.underlyingType, value))
        {
            return fail({}, context + " contains a member outside its underlying type");
        }
        if (value == 0)
        {
            continue;
        }
        if ((value & (value - 1U)) == 0)
        {
            reconstructedKnownBits |= value;
            continue;
        }
        if ((value & ~reconstructedKnownBits) != 0)
        {
            return fail({}, context + " contains a composite member with an unknown bit");
        }
    }
    if (reconstructedKnownBits != type.knownBits)
    {
        return fail({}, context + " has inconsistent known-bits metadata");
    }
    return {};
}

struct LayoutVisit
{
    std::uint8_t kind = 0;
    std::size_t id = 0;
    std::size_t nextEdge = 0;
};

VerificationResult verifyFiniteValueLayouts(const TypedProgram& program, VerificationCancellation& cancellation)
{
    std::vector<std::uint8_t> structStates(program.structTypeCount(), 0);
    std::vector<std::uint8_t> arrayStates(program.arrayTypeCount(), 0);
    std::vector<std::uint8_t> containerStates(program.containerTypeCount(), 0);
    std::vector<LayoutVisit> stack;

    const auto state = [&](std::uint8_t kind, std::size_t id) -> std::uint8_t&
    {
        return kind == 2 ? containerStates[id] : kind == 1 ? arrayStates[id] : structStates[id];
    };
    const auto push = [&](std::uint8_t kind, std::size_t id)
    {
        state(kind, id) = 1;
        stack.push_back(LayoutVisit{.kind = kind, .id = id});
    };
    const auto visitFrom = [&](std::uint8_t rootKind, std::size_t rootId) -> VerificationResult
    {
        if (state(rootKind, rootId) != 0)
        {
            return {};
        }
        push(rootKind, rootId);
        while (!stack.empty())
        {
            if (cancellation.poll())
            {
                return verificationCancelled();
            }
            LayoutVisit& current = stack.back();
            const IrTypeMetadata* edge = nullptr;
            if (current.kind == 1)
            {
                const IrArrayType& array = program.arrayType(static_cast<IrArrayId>(current.id));
                if (current.nextEdge++ == 0)
                {
                    edge = &array.element;
                }
            }
            else if (current.kind == 2)
            {
                const auto& container = program.containerType(static_cast<IrContainerId>(current.id));
                if (isMapContainerKind(container.kind) && current.nextEdge == 0)
                {
                    edge = &container.key;
                }
                else if (current.nextEdge < 2)
                {
                    edge = &container.value;
                    current.nextEdge = 1;
                }
                ++current.nextEdge;
            }
            else
            {
                const IrStructType& structure = program.structType(static_cast<IrStructId>(current.id));
                if (current.nextEdge < structure.fieldCount)
                {
                    edge = &program.structFieldType(
                        static_cast<std::uint32_t>(structure.fieldOffset + current.nextEdge++));
                }
            }

            if (edge == nullptr)
            {
                state(current.kind, current.id) = 2;
                stack.pop_back();
                continue;
            }

            std::uint8_t edgeKind = 0;
            std::size_t edgeId = 0;
            switch (edge->type)
            {
            case ValueType::Struct:
                edgeId = edge->structType;
                break;
            case ValueType::FixedArray:
            case ValueType::DynamicArray:
                edgeKind = 1;
                edgeId = edge->arrayType;
                break;
            case ValueType::Container:
                edgeKind = 2;
                edgeId = edge->containerType;
                break;
            default:
                continue;
            }

            const std::uint8_t edgeState = state(edgeKind, edgeId);
            if (edgeState == 1)
            {
                return fail({}, "recursive by-value aggregate layout cycle is not allowed");
            }
            if (edgeState == 0)
            {
                push(edgeKind, edgeId);
            }
        }
        return {};
    };

    for (std::size_t id = 0; id < program.structTypeCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        auto result = visitFrom(0, id);
        if (!result)
        {
            return result;
        }
    }
    for (std::size_t id = 0; id < program.arrayTypeCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        auto result = visitFrom(1, id);
        if (!result)
        {
            return result;
        }
    }
    for (std::size_t id = 0; id < program.containerTypeCount(); ++id)
    {
        auto result = visitFrom(2, id);
        if (!result)
        {
            return result;
        }
    }
    return {};
}

VerificationResult verifyLinkMetadata(const TypedProgram& program, VerificationCancellation& cancellation)
{
    const bool hasMetadata = program.linkModuleCount() != 0 || program.linkProjectDependencyCount() != 0 ||
                             program.linkFunctionCount() != 0 || program.linkGlobalCount() != 0 ||
                             program.linkEnumCount() != 0 || program.linkStructCount() != 0;
    if (!hasMetadata)
    {
        return {};
    }
    if (program.linkModuleCount() == 0)
    {
        return fail({}, "link metadata has no module identity table");
    }

    std::uint32_t largestProject = 0;
    for (std::size_t index = 0; index < program.linkModuleCount(); ++index)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const IrLinkModule& module = program.linkModule(index);
        if (module.name.empty() || module.provider.empty())
        {
            return fail({}, "link module identity contains an empty name");
        }
        largestProject = std::max(largestProject, module.project);
    }
    for (std::size_t index = 0; index < program.linkProjectDependencyCount(); ++index)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const IrLinkProjectDependency& dependency = program.linkProjectDependency(index);
        if (dependency.consumerProject > largestProject || dependency.providerProject > largestProject ||
            dependency.consumerProject == dependency.providerProject)
        {
            return fail({}, "link project dependency references an invalid project");
        }
    }

    std::vector<std::uint8_t> globalEnums(program.enumTypeCount(), 0);
    for (std::size_t index = 0; index < program.linkEnumCount(); ++index)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const IrLinkEnum& link = program.linkEnum(index);
        if (link.isGlobal && link.type < globalEnums.size())
        {
            globalEnums[link.type] = 1;
        }
    }
    std::vector<std::uint8_t> globalStructs(program.structTypeCount(), 0);
    for (std::size_t index = 0; index < program.linkStructCount(); ++index)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const IrLinkStruct& link = program.linkStruct(index);
        if (link.isGlobal && link.type < globalStructs.size())
        {
            globalStructs[link.type] = 1;
        }
    }
    const auto exposesPrivateNominal = [&](const IrTypeMetadata& metadata)
    {
        return (metadata.enumType < globalEnums.size() && globalEnums[metadata.enumType] == 0 &&
                program.enumType(metadata.enumType).libraryKind == runtime::LibraryEnumKind::None) ||
               (metadata.structType < globalStructs.size() && globalStructs[metadata.structType] == 0 &&
                program.structType(metadata.structType).libraryKind == runtime::LibraryStructKind::None);
    };
    const auto isPublicType = [&](const IrTypeMetadata& metadata) -> std::expected<bool, TypedIRVerificationError>
    {
        if (cancellation.requested())
        {
            return verificationCancelled();
        }
        if (exposesPrivateNominal(metadata))
        {
            return false;
        }
        if (metadata.arrayType >= program.arrayTypeCount() && metadata.containerType >= program.containerTypeCount() &&
            metadata.referenceType >= program.referenceTypeCount())
        {
            return true;
        }
        std::vector<std::uint8_t> visitedArrays(program.arrayTypeCount(), 0);
        std::vector<std::uint8_t> visitedMaps(program.containerTypeCount(), 0);
        std::vector<std::uint8_t> visitedReferences(program.referenceTypeCount(), 0);
        std::vector<IrTypeMetadata> pending{metadata};
        while (!pending.empty())
        {
            if (cancellation.poll())
            {
                return verificationCancelled();
            }
            const auto current = pending.back();
            pending.pop_back();
            if (exposesPrivateNominal(current))
            {
                return false;
            }
            // Reverse insertion preserves array, map key/value, reference order.
            // Mark each graph node before descending so cycles remain finite.
            if (current.referenceType < visitedReferences.size() && visitedReferences[current.referenceType] == 0)
            {
                visitedReferences[current.referenceType] = 1;
                pending.push_back(program.referenceType(current.referenceType).target);
            }
            if (current.containerType < visitedMaps.size() && visitedMaps[current.containerType] == 0)
            {
                visitedMaps[current.containerType] = 1;
                const auto& map = program.containerType(current.containerType);
                pending.push_back(map.value);
                pending.push_back(map.key);
            }
            if (current.arrayType < visitedArrays.size() && visitedArrays[current.arrayType] == 0)
            {
                visitedArrays[current.arrayType] = 1;
                pending.push_back(program.arrayType(current.arrayType).element);
            }
        }
        return true;
    };

    for (IrFunctionId functionId = 0; functionId < program.functionCount(); ++functionId)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const IrFunction& function = program.function(functionId);
        const std::string context = "function " + std::to_string(functionId);
        if (function.module >= program.linkModuleCount())
        {
            return fail(function.range, context + " has invalid link module ownership");
        }
        if (function.isInitializer &&
            (function.returnType != ValueType::Void || function.parameterCount != 0 || function.isEntry))
        {
            return fail(function.range, context + " has an invalid initializer signature");
        }
    }

    std::vector<std::uint8_t> functionRecords(program.functionCount(), 0);
    for (std::size_t index = 0; index < program.linkFunctionCount(); ++index)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const IrLinkFunction& link = program.linkFunction(index);
        const std::string context = "link function " + std::to_string(index);
        if (link.module >= program.linkModuleCount())
        {
            return fail({}, context + " references an invalid module");
        }
        if (link.function >= program.functionCount())
        {
            return fail({}, context + " references an invalid function");
        }
        if (functionRecords[link.function] != 0)
        {
            return fail({}, "multiple link records reference one function");
        }
        functionRecords[link.function] = 1;
        if (!rangeFits(link.parameterOffset, link.parameterCount, program.linkFunctionParameterCount()))
        {
            return fail({}, context + " has an out-of-range parameter slice");
        }

        const IrFunction& function = program.function(link.function);
        if (link.module != function.module)
        {
            return fail(function.range, context + " module does not match its function owner");
        }
        if (link.returnType.type != function.returnType || !storedTypeMatches(link.returnType,
                                                                              function.returnType,
                                                                              function.returnEnumType,
                                                                              function.returnStructType,
                                                                              function.returnArrayType,
                                                                              function.returnContainerType,
                                                                              kInvalidIrReferenceId))
        {
            return fail(function.range, context + " return type does not match its function");
        }
        if (link.returnType.type != ValueType::Void)
        {
            auto result = verifyTypeMetadataWithContext(program,
                                                        link.returnType,
                                                        [&]
                                                        {
                                                            return context + " return type";
                                                        });
            if (!result)
            {
                return result;
            }
        }
        if (link.isGlobal)
        {
            auto visible = isPublicType(link.returnType);
            if (!visible)
            {
                return std::unexpected(std::move(visible.error()));
            }
            if (!*visible)
            {
                return fail(function.range, context + " exposes a module-private nominal return type");
            }
        }
        if (link.ownerStruct != kInvalidIrStructId && link.ownerStruct >= program.structTypeCount())
        {
            return fail(function.range, context + " has an invalid method owner");
        }
        if (link.isGlobal && link.ownerStruct < globalStructs.size() && globalStructs[link.ownerStruct] == 0)
        {
            return fail(function.range, context + " exposes a module-private method owner type");
        }

        const bool hasOwner = link.ownerStruct != kInvalidIrStructId;
        if (!hasOwner && (link.isStaticMethod || link.isConstMethod))
        {
            return fail(function.range, context + " has method flags without an owner");
        }
        if (link.isStaticMethod && link.isConstMethod)
        {
            return fail(function.range, context + " declares a const static method");
        }

        const bool hasSelf = hasOwner && !link.isStaticMethod;
        const std::uint64_t expectedParameterCount =
            static_cast<std::uint64_t>(link.parameterCount) + (hasSelf ? 1U : 0U);
        if (function.parameterCount != expectedParameterCount)
        {
            return fail(function.range, context + " parameter count does not match its function");
        }
        if (!rangeFits(function.parameterOffset, function.parameterCount, program.parameterRegisterCount()))
        {
            return fail(function.range, context + " has an out-of-range function parameter slice");
        }
        if (hasSelf)
        {
            const IrRegister self = program.parameterRegister(function.parameterOffset);
            if (self >= program.registerCount() || program.registerType(self) != ValueType::Reference)
            {
                return fail(function.range, context + " instance receiver is not a reference");
            }
            const IrReferenceId referenceId = program.registerReferenceType(self);
            if (referenceId >= program.referenceTypeCount())
            {
                return fail(function.range, context + " instance receiver has an invalid reference type");
            }
            const IrReferenceType& receiver = program.referenceType(referenceId);
            if (receiver.target.type != ValueType::Struct || receiver.target.structType != link.ownerStruct ||
                receiver.readOnly != link.isConstMethod)
            {
                return fail(function.range, context + " instance receiver does not match its method owner");
            }
        }
        for (std::uint32_t parameterIndex = 0; parameterIndex < link.parameterCount; ++parameterIndex)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(function.range);
            }
            const IrLinkNamedType& parameter = program.linkFunctionParameter(link.parameterOffset + parameterIndex);
            if (parameter.name.empty())
            {
                return fail(function.range, context + " has an empty parameter name");
            }
            auto result =
                verifyTypeMetadataWithContext(program,
                                              parameter.type,
                                              [&]
                                              {
                                                  return context + " parameter " + std::to_string(parameterIndex);
                                              });
            if (!result)
            {
                return result;
            }
            if (link.isGlobal)
            {
                auto visible = isPublicType(parameter.type);
                if (!visible)
                {
                    return std::unexpected(std::move(visible.error()));
                }
                if (!*visible)
                {
                    return fail(function.range, context + " exposes a module-private nominal parameter type");
                }
            }
            const IrRegister reg =
                program.parameterRegister(function.parameterOffset + parameterIndex + (hasSelf ? 1U : 0U));
            if (!registerMatches(program, reg, parameter.type))
            {
                return fail(function.range, context + " parameter type does not match its register");
            }
        }
    }

    std::vector<std::uint8_t> globalRecords(program.globalCount(), 0);
    for (std::size_t index = 0; index < program.linkGlobalCount(); ++index)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const IrLinkGlobal& link = program.linkGlobal(index);
        const std::string context = "link global " + std::to_string(index);
        if (link.module >= program.linkModuleCount() || link.name.empty())
        {
            return fail({}, context + " has an invalid source identity");
        }
        auto typeResult = verifyTypeMetadataWithContext(program,
                                                        link.type,
                                                        [&]
                                                        {
                                                            return context + " type";
                                                        });
        if (!typeResult)
        {
            return typeResult;
        }
        if (link.isGlobal)
        {
            auto visible = isPublicType(link.type);
            if (!visible)
            {
                return std::unexpected(std::move(visible.error()));
            }
            if (!*visible)
            {
                return fail({}, context + " exposes a module-private nominal type");
            }
        }
        if (link.isConstant)
        {
            if (link.global != kInvalidIrGlobalId)
            {
                return fail({}, context + " constant unexpectedly has runtime storage");
            }
            continue;
        }
        if (link.global >= program.globalCount())
        {
            return fail({}, context + " references invalid runtime storage");
        }
        if (globalRecords[link.global] != 0)
        {
            return fail({}, "multiple link records reference one global");
        }
        globalRecords[link.global] = 1;
        if (!storedTypeMatches(link.type,
                               program.globalType(link.global),
                               program.globalEnumType(link.global),
                               program.globalStructType(link.global),
                               program.globalArrayType(link.global),
                               program.globalContainerType(link.global),
                               program.globalReferenceType(link.global)))
        {
            return fail({}, context + " type does not match runtime storage");
        }
    }

    std::vector<std::uint8_t> enumRecords(program.enumTypeCount(), 0);
    for (std::size_t index = 0; index < program.linkEnumCount(); ++index)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const IrLinkEnum& link = program.linkEnum(index);
        const std::string context = "link enum " + std::to_string(index);
        if (link.module >= program.linkModuleCount() || link.name.empty() || link.type >= program.enumTypeCount())
        {
            return fail({}, context + " has an invalid source identity");
        }
        if (enumRecords[link.type] != 0)
        {
            return fail({}, "multiple link records reference one enum type");
        }
        enumRecords[link.type] = 1;
        if (!rangeFits(link.memberOffset, link.memberCount, program.linkEnumMemberCount()))
        {
            return fail({}, context + " has an out-of-range member slice");
        }
        const IrEnumType& type = program.enumType(link.type);
        if (type.libraryKind != runtime::LibraryEnumKind::None)
        {
            return fail({}, context + " cannot republish a compiler-owned library type");
        }
        if (link.name != type.name)
        {
            return fail({}, context + " name does not match its type");
        }
        if (link.memberCount != type.valueCount)
        {
            return fail({}, context + " member count does not match its type");
        }
        for (std::uint32_t memberIndex = 0; memberIndex < link.memberCount; ++memberIndex)
        {
            if (cancellation.poll())
            {
                return verificationCancelled();
            }
            const IrLinkEnumMember& member = program.linkEnumMember(link.memberOffset + memberIndex);
            if (member.name.empty() || member.value != program.enumValue(type.valueOffset + memberIndex))
            {
                return fail({}, context + " member does not match its type");
            }
        }
    }

    std::vector<std::uint8_t> structRecords(program.structTypeCount(), 0);
    for (std::size_t index = 0; index < program.linkStructCount(); ++index)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const IrLinkStruct& link = program.linkStruct(index);
        const std::string context = "link struct " + std::to_string(index);
        if (link.module >= program.linkModuleCount() || link.name.empty() || link.type >= program.structTypeCount())
        {
            return fail({}, context + " has an invalid source identity");
        }
        if (structRecords[link.type] != 0)
        {
            return fail({}, "multiple link records reference one struct type");
        }
        structRecords[link.type] = 1;
        if (!rangeFits(link.fieldOffset, link.fieldCount, program.linkStructFieldCount()))
        {
            return fail({}, context + " has an out-of-range field slice");
        }
        const IrStructType& type = program.structType(link.type);
        if (type.libraryKind != runtime::LibraryStructKind::None)
        {
            return fail({}, context + " cannot republish a compiler-owned library type");
        }
        const bool opaque = type.hostObject.kind != interop::HostObjectKind::None;
        if (opaque ? (!link.isGlobal || !interop::isCanonicalHostProvider(link.provider)) : !link.provider.empty())
        {
            return fail({}, context + " has an invalid host object provider contract");
        }
        if (link.name != type.name)
        {
            return fail({}, context + " name does not match its type");
        }
        if (link.fieldCount != type.fieldCount)
        {
            return fail({}, context + " field count does not match its type");
        }
        for (std::uint32_t fieldIndex = 0; fieldIndex < link.fieldCount; ++fieldIndex)
        {
            if (cancellation.poll())
            {
                return verificationCancelled();
            }
            const IrLinkNamedType& field = program.linkStructField(link.fieldOffset + fieldIndex);
            if (field.name.empty())
            {
                return fail({}, context + " has an empty field name");
            }
            auto result = verifyTypeMetadataWithContext(program,
                                                        field.type,
                                                        [&]
                                                        {
                                                            return context + " field " + std::to_string(fieldIndex);
                                                        });
            if (!result)
            {
                return result;
            }
            if (link.isGlobal)
            {
                auto visible = isPublicType(field.type);
                if (!visible)
                {
                    return std::unexpected(std::move(visible.error()));
                }
                if (!*visible)
                {
                    return fail({}, context + " exposes a module-private nominal field type");
                }
            }
            if (!metadataMatches(field.type, program.structFieldType(type.fieldOffset + fieldIndex)))
            {
                return fail({}, context + " field type does not match its type");
            }
        }
    }
    return {};
}

VerificationResult applyInitializationTransfer(const TypedProgram& program,
                                               const IrInstruction& instruction,
                                               const InitializationState& initialized,
                                               const runtime::HostOwnershipTypes& ownership,
                                               runtime::ReferenceOrigins& origins,
                                               VerificationCancellation& cancellation)
{
    const auto uniqueOwner = [&](IrRegister reg)
    {
        return ownership.hasUnique() && initialized.contains(reg) &&
               ownership.containsUnique({.type = program.registerType(reg),
                                         .structType = program.registerStructType(reg),
                                         .arrayType = program.registerArrayType(reg),
                                         .containerType = program.registerContainerType(reg)});
    };
    const auto require = [&](IrRegister reg, bool transfer = false) -> VerificationResult
    {
        if (!initialized.contains(reg) || !initialized.isReadable(reg))
        {
            return (uniqueOwner(reg) || (ownership.hasUnique() && reg < program.registerCount() &&
                                         program.registerType(reg) == ValueType::Reference))
                       ? fail(
                             instruction.range,
                             "unique host object or its reference was already transferred or is not live on every path",
                             TypedIRVerificationErrorKind::HostOwnership,
                             DiagnosticCode::UniqueHostObjectNotLive)
                       : fail(instruction.range, "instruction reads a register that is not definitely initialized");
        }
        if (transfer && uniqueOwner(reg) && !initialized.isOwned(reg))
        {
            return fail(instruction.range,
                        "borrowed host object cannot be transferred as an owning value",
                        TypedIRVerificationErrorKind::HostOwnership,
                        DiagnosticCode::BorrowedHostTransferForbidden);
        }
        return {};
    };
    const auto invalidate = [&](IrRegister reg)
    {
        const auto clear = [&](IrRegister view)
        {
            initialized.clear(view);
        };
        if (!cancellation.possible())
        {
            origins.invalidate(reg, clear);
            return true;
        }
        return origins.invalidate(reg, clear, cancellation);
    };
    const auto mutate = [&](IrRegister reg, std::span<const runtime::StorageProjection> suffix = {})
    {
        if (initialized.owned.empty())
        {
            return true;
        }
        const auto clear = [&](IrRegister view, bool ancestor)
        {
            if ((!ancestor && (program.registerType(view) == ValueType::Reference ||
                               program.registerType(view) == ValueType::ContainerCursor)) ||
                (uniqueOwner(view) && initialized.isReadable(view) && !initialized.isOwned(view)))
            {
                initialized.clear(view);
            }
        };
        if (!cancellation.possible())
        {
            origins.invalidateStorage(reg, clear, suffix);
            return true;
        }
        return origins.invalidateStorage(reg, clear, cancellation, suffix);
    };
    const auto define = [&](IrRegister reg)
    {
        if (!initialized.contains(reg))
        {
            return true;
        }
        if (!initialized.owned.empty() && (uniqueOwner(reg) || program.registerType(reg) == ValueType::Reference ||
                                           program.registerType(reg) == ValueType::Container))
        {
            if ((instruction.opcode != IrOpcode::Move || instruction.first != reg) && !invalidate(reg))
            {
                return false;
            }
        }
        initialized.define(reg);
        return true;
    };
    const auto consume = [&](IrRegister reg)
    {
        if (uniqueOwner(reg))
        {
            if ((instruction.opcode != IrOpcode::Move || instruction.result != reg) && !invalidate(reg))
            {
                return false;
            }
            initialized.clear(reg);
        }
        return true;
    };
    const auto requireArguments = [&]() -> VerificationResult
    {
        const auto arguments = program.callArguments().subspan(instruction.argumentOffset, instruction.argumentCount);
        // Without an ownership plane, transfers cannot consume or invalidate any argument.
        if (initialized.owned.empty())
        {
            for (const IrRegister reg : arguments)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(instruction.range);
                }
                if (!initialized.contains(reg) || !initialized.isReadable(reg))
                {
                    return require(reg, true);
                }
            }
            return {};
        }
        for (const IrRegister reg : arguments)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(instruction.range);
            }
            auto result = require(reg, true);
            if (!result)
            {
                return result;
            }
            if (!consume(reg))
            {
                return verificationCancelled(instruction.range);
            }
            if (program.registerType(reg) == ValueType::Reference &&
                !program.referenceType(program.registerReferenceType(reg)).readOnly && !mutate(reg))
            {
                return verificationCancelled(instruction.range);
            }
        }
        for (const IrRegister reg : arguments)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(instruction.range);
            }
            if (program.registerType(reg) != ValueType::Reference)
            {
                continue;
            }
            auto checked = require(reg);
            if (!checked)
            {
                return checked;
            }
        }
        return {};
    };
    const auto requireOne = [&](IrRegister first, IrRegister result) -> VerificationResult
    {
        auto checked = require(first);
        if (!checked)
        {
            return checked;
        }
        const bool borrowed = uniqueOwner(result);
        if (!define(result))
        {
            return verificationCancelled(instruction.range);
        }
        if (borrowed)
        {
            initialized.borrow(result);
        }
        return {};
    };
    const auto requireTwo = [&](IrRegister first, IrRegister second, IrRegister result) -> VerificationResult
    {
        auto checked = require(first);
        if (!checked)
        {
            return checked;
        }
        checked = require(second);
        if (!checked)
        {
            return checked;
        }
        const bool borrowed = uniqueOwner(result);
        if (!define(result))
        {
            return verificationCancelled(instruction.range);
        }
        if (borrowed)
        {
            initialized.borrow(result);
        }
        return {};
    };

    switch (instruction.opcode)
    {
    case IrOpcode::ContainerCursorBegin:
    {
        if (initialized.hasActiveCursor(instruction.result))
        {
            return fail(instruction.range, "borrowed cursor is restarted before its explicit end");
        }
        auto checked = require(instruction.first);
        if (!checked)
        {
            return checked;
        }
        if (instruction.immediate == static_cast<std::int64_t>(ContainerIterationMode::Snapshot) &&
            ownership.containsUnique(program.containerType(instruction.containerType).value))
        {
            return fail(instruction.range, "snapshot iteration requires copyable container elements");
        }
        if (!invalidate(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        initialized.borrow(instruction.result);
        initialized.setActiveCursor(
            instruction.result, instruction.immediate != static_cast<std::int64_t>(ContainerIterationMode::Snapshot));
        return {};
    }
    case IrOpcode::ContainerCursorNext:
    case IrOpcode::ContainerCursorEnd:
    {
        auto checked = require(instruction.first);
        if (!checked)
        {
            return checked;
        }
        if (!invalidate(instruction.first))
        {
            return verificationCancelled(instruction.range);
        }
        if (instruction.opcode == IrOpcode::ContainerCursorEnd)
        {
            initialized.clear(instruction.first);
            initialized.setActiveCursor(instruction.first, false);
        }
        else
        {
            initialized.borrow(instruction.first);
            if (!define(instruction.result))
            {
                return verificationCancelled(instruction.range);
            }
        }
        return {};
    }
    case IrOpcode::EndValueLifetime:
    {
        bool activeBorrow = false;
        const auto clear = [&](IrRegister view)
        {
            activeBorrow |= initialized.hasActiveCursor(view);
            initialized.clear(view);
        };
        if (!origins.invalidate(instruction.first, clear, cancellation))
        {
            return verificationCancelled(instruction.range);
        }
        if (activeBorrow)
        {
            return fail(instruction.range, "value lifetime ends while a borrowed cursor may still be active");
        }
        // A conditional or already transferred local need not contain a value.
        initialized.clear(instruction.first);
        return {};
    }
    case IrOpcode::ContainerCursorRead:
    case IrOpcode::ContainerCursorReference:
    {
        auto checked = require(instruction.first);
        if (!checked)
        {
            return checked;
        }
        if (!initialized.isOwned(instruction.first))
        {
            return fail(instruction.range, "container cursor has no current element on every incoming path");
        }
        if (instruction.opcode == IrOpcode::ContainerCursorRead && uniqueOwner(instruction.result))
        {
            return fail(instruction.range, "cursor value binding requires a copyable element");
        }
        return requireOne(instruction.first, instruction.result);
    }
    case IrOpcode::ReferenceContainerElement:
    {
        auto checked = require(instruction.first);
        if (!checked)
        {
            return checked;
        }
        for (IrRegister coordinate : {instruction.second, instruction.third})
        {
            if (coordinate != kInvalidIrRegister)
            {
                checked = require(coordinate);
                if (!checked)
                {
                    return checked;
                }
            }
        }
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::ContainerCall:
    {
        const auto shape = detail::containerCallShape(program.containerType(instruction.containerType).kind,
                                                      static_cast<ContainerOperation>(instruction.unsignedImmediate));
        auto checked = require(instruction.first, shape.mutates);
        if (!checked)
        {
            return checked;
        }
        if (shape.copiesElement && ownership.containsUnique(program.containerType(instruction.containerType).value))
        {
            return fail(instruction.range, "container operation requires copyable elements");
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            const auto reg = program.callArgument(instruction.argumentOffset + index);
            const bool transfer = shape.arguments[index] == detail::ContainerArgument::Element;
            checked = require(reg, transfer);
            if (!checked)
            {
                return checked;
            }
            if (transfer && !shape.copiesElement)
            {
                if (!consume(reg))
                {
                    return verificationCancelled(instruction.range);
                }
            }
        }
        if (shape.mutates)
        {
            if (!mutate(instruction.first))
            {
                return verificationCancelled(instruction.range);
            }
        }
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        if (!shape.mutates && shape.result == detail::ContainerResult::Element && uniqueOwner(instruction.result))
        {
            initialized.borrow(instruction.result);
        }
        return {};
    }
    case IrOpcode::LoadI32:
    case IrOpcode::LoadBool:
    case IrOpcode::LoadFloat:
    case IrOpcode::LoadChar:
    case IrOpcode::LoadString:
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    case IrOpcode::LoadGlobal:
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        if (uniqueOwner(instruction.result))
        {
            initialized.borrow(instruction.result);
        }
        return {};

    case IrOpcode::Move:
    case IrOpcode::ConvertArray:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        if (!consume(instruction.first))
        {
            return verificationCancelled(instruction.range);
        }
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::ConvertIntegerChecked:
    case IrOpcode::ConvertNumericChecked:
    case IrOpcode::ConvertCharChecked:
    case IrOpcode::ScalarToString:
    case IrOpcode::ValidateEnum:
    case IrOpcode::NegateI32Checked:
    case IrOpcode::BitwiseNotI32:
    case IrOpcode::ArrayLength:
    case IrOpcode::ArrayCapacity:
    case IrOpcode::MapLength:
    case IrOpcode::LoadReference:
    case IrOpcode::LoadReferenceFieldPath:
    case IrOpcode::ReferenceStructField:
    case IrOpcode::NegateFloat:
    case IrOpcode::FloatFloor:
    case IrOpcode::FloatCeil:
    case IrOpcode::FloatTruncate:
    case IrOpcode::FloatRoundTiesToEven:
    case IrOpcode::FloatRoundTiesAwayFromZero:
    case IrOpcode::FloatIsNaN:
    case IrOpcode::FloatIsFinite:
    case IrOpcode::FloatIsInfinity:
    case IrOpcode::StringTrim:
    case IrOpcode::StringTrimStart:
    case IrOpcode::StringTrimEnd:
    case IrOpcode::StringToUpper:
    case IrOpcode::StringToLower:
    case IrOpcode::UnicodeNormalizeNfc:
    case IrOpcode::UnicodeNormalizeNfd:
    case IrOpcode::UnicodeIsNormalizedNfc:
    case IrOpcode::UnicodeIsNormalizedNfd:
    case IrOpcode::MakeStringBytesView:
    case IrOpcode::MakeStringCodepointsView:
    case IrOpcode::MakeStringGraphemesView:
    case IrOpcode::StringViewLength:
    case IrOpcode::NotBool:
        return requireOne(instruction.first, instruction.result);

    case IrOpcode::AddI32Checked:
    case IrOpcode::SubtractI32Checked:
    case IrOpcode::MultiplyI32Checked:
    case IrOpcode::DivideI32Checked:
    case IrOpcode::RemainderI32Checked:
    case IrOpcode::BitwiseAndI32:
    case IrOpcode::BitwiseOrI32:
    case IrOpcode::BitwiseXorI32:
    case IrOpcode::ShiftLeftChecked:
    case IrOpcode::ShiftRightChecked:
    case IrOpcode::LoadArrayElement:
    case IrOpcode::LoadMapValue:
    case IrOpcode::MapContains:
    case IrOpcode::LoadMapKeyAt:
    case IrOpcode::LoadMapValueAt:
    case IrOpcode::ReferenceArrayElement:
    case IrOpcode::AddFloat:
    case IrOpcode::SubtractFloat:
    case IrOpcode::MultiplyFloat:
    case IrOpcode::DivideFloat:
    case IrOpcode::EqualFloat:
    case IrOpcode::StringFormat:
    case IrOpcode::ConcatString:
    case IrOpcode::StringContains:
    case IrOpcode::StringStartsWith:
    case IrOpcode::StringEndsWith:
    case IrOpcode::StringViewIndex:
    case IrOpcode::EqualI32:
    case IrOpcode::NotEqualI32:
    case IrOpcode::LessI32:
    case IrOpcode::LessEqualI32:
    case IrOpcode::GreaterI32:
    case IrOpcode::GreaterEqualI32:
    case IrOpcode::LessFloat:
    case IrOpcode::LessEqualFloat:
    case IrOpcode::GreaterFloat:
    case IrOpcode::GreaterEqualFloat:
    case IrOpcode::EqualChar:
    case IrOpcode::NotEqualChar:
    case IrOpcode::LessChar:
    case IrOpcode::LessEqualChar:
    case IrOpcode::GreaterChar:
    case IrOpcode::GreaterEqualChar:
    case IrOpcode::EqualString:
    case IrOpcode::NotEqualString:
    case IrOpcode::LessString:
    case IrOpcode::LessEqualString:
    case IrOpcode::GreaterString:
    case IrOpcode::GreaterEqualString:
    case IrOpcode::EqualBool:
    case IrOpcode::NotEqualBool:
    case IrOpcode::StringSplit:
        return requireTwo(instruction.first, instruction.second, instruction.result);

    case IrOpcode::StoreGlobal:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        if (!consume(instruction.first))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::JumpIfFalse:
    case IrOpcode::Assert:
        return require(instruction.first);

    case IrOpcode::MakeStruct:
    case IrOpcode::MakeArray:
    case IrOpcode::MakeMap:
    case IrOpcode::MakeContainer:
    {
        auto checked = requireArguments();
        if (!checked)
        {
            return checked;
        }
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::LoadStructField:
        return requireOne(instruction.first, instruction.result);
    case IrOpcode::StoreStructField:
    case IrOpcode::StoreReference:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        checked = require(instruction.second, true);
        if (!checked)
        {
            return checked;
        }
        if (!consume(instruction.second))
        {
            return verificationCancelled(instruction.range);
        }
        const runtime::StorageProjection field{runtime::StorageProjectionKind::Field, instruction.fieldIndex};
        const auto suffix = instruction.opcode == IrOpcode::StoreStructField
                                ? std::span<const runtime::StorageProjection>(&field, 1)
                                : std::span<const runtime::StorageProjection>{};
        if (!mutate(instruction.first, suffix))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::StoreArrayElement:
    case IrOpcode::StoreMapValue:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        checked = require(instruction.second);
        if (!checked)
        {
            return checked;
        }
        checked = require(instruction.result, true);
        if (!checked)
        {
            return checked;
        }
        if (!consume(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        if (!mutate(instruction.first))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::ArrayPush:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        checked = require(instruction.second, true);
        if (!checked)
        {
            return checked;
        }
        if (!consume(instruction.second))
        {
            return verificationCancelled(instruction.range);
        }
        if (!mutate(instruction.first))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::ArrayReserve:
    case IrOpcode::MapRemove:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        checked = require(instruction.second);
        if (!checked)
        {
            return checked;
        }
        if (!mutate(instruction.first))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::ArrayPop:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        if (!mutate(instruction.first))
        {
            return verificationCancelled(instruction.range);
        }
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::ArrayRemove:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        checked = require(instruction.second);
        if (!checked)
        {
            return checked;
        }
        if (!mutate(instruction.first))
        {
            return verificationCancelled(instruction.range);
        }
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::ArrayResize:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        checked = require(instruction.second);
        if (!checked)
        {
            return checked;
        }
        checked = require(instruction.third);
        if (!checked)
        {
            return checked;
        }
        if (uniqueOwner(instruction.third))
        {
            return fail(
                instruction.range,
                "array.resize requires a copyable fill value; unique host object ownership cannot be duplicated",
                TypedIRVerificationErrorKind::HostOwnership,
                DiagnosticCode::UniqueHostCopyForbidden);
        }
        if (!mutate(instruction.first))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::ArrayClear:
    case IrOpcode::MapClear:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        if (!mutate(instruction.first))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::StringCodepointNext:
    case IrOpcode::StringGraphemeNext:
    {
        auto checked = require(instruction.first);
        if (!checked)
        {
            return checked;
        }
        checked = require(instruction.second);
        if (!checked)
        {
            return checked;
        }
        if (!define(instruction.third))
        {
            return verificationCancelled(instruction.range);
        }
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::StringViewSubstring:
    case IrOpcode::StringViewFind:
    case IrOpcode::StringViewFindLast:
    case IrOpcode::StringReplace:
    case IrOpcode::StringReplaceFirst:
    case IrOpcode::MapTryGet:
    {
        if (instruction.opcode == IrOpcode::MapTryGet && ownership.hasUnique() &&
            ownership.containsUnique(program.containerType(instruction.containerType).value))
        {
            return fail(instruction.range,
                        "map.tryGet requires a copyable value; unique host object ownership cannot be duplicated",
                        TypedIRVerificationErrorKind::HostOwnership,
                        DiagnosticCode::UniqueHostCopyForbidden);
        }
        auto checked = require(instruction.first);
        if (!checked)
        {
            return checked;
        }
        checked = require(instruction.second);
        if (!checked)
        {
            return checked;
        }
        checked = require(instruction.third);
        if (!checked)
        {
            return checked;
        }
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::MakeReference:
        if (instruction.first != kInvalidIrRegister)
        {
            auto checked = require(instruction.first, true);
            if (!checked)
            {
                return checked;
            }
        }
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    case IrOpcode::FloatTryFromIntegerExact:
    {
        auto checked = require(instruction.first);
        if (!checked)
        {
            return checked;
        }
        checked = require(instruction.second);
        if (!checked)
        {
            return checked;
        }
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::LibraryCall:
    case IrOpcode::FloatApproxEqual:
    case IrOpcode::ConcatStrings:
    case IrOpcode::HostCall:
    case IrOpcode::NativeCall:
    case IrOpcode::Call:
    case IrOpcode::CreateOperation:
    case IrOpcode::SpawnOperation:
    case IrOpcode::GeneratorCreate:
    {
        auto checked = requireArguments();
        if (!checked)
        {
            return checked;
        }
        if (instruction.result != kInvalidIrRegister && !define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::Return:
    case IrOpcode::GeneratorYield:
    {
        if (instruction.first == kInvalidIrRegister)
        {
            return {};
        }
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        if (!consume(instruction.first))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    case IrOpcode::Jump:
    case IrOpcode::YieldTask:
    case IrOpcode::GeneratorClose:
    case IrOpcode::OperationScopeEnd:
        return {};
    case IrOpcode::GeneratorNext:
        // Exhaustion does not produce an element, including after an earlier
        // successful iteration. Only the availability branch defines it.
        initialized.clear(instruction.first);
        if (!define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    case IrOpcode::AwaitOperation:
    case IrOpcode::AwaitAll:
        if (instruction.result != kInvalidIrRegister && !define(instruction.result))
        {
            return verificationCancelled(instruction.range);
        }
        return {};
    }
    return fail(instruction.range, "instruction has no initialization contract");
}

VerificationResult verifyFunctionInitialization(const TypedProgram& program,
                                                const IrFunction& function,
                                                const runtime::HostOwnershipTypes& ownership,
                                                VerificationCancellation& cancellation)
{
    bool hasCursors = false;
    bool hasLifetimeEnds = false;
    for (std::uint32_t local = 0; local < function.registerCount; ++local)
    {
        hasCursors |= program.registerType(function.firstRegister + local) == ValueType::ContainerCursor;
    }
    for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
    {
        for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
             id = program.instruction(id).next)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(function.range);
            }
            hasLifetimeEnds |= program.instruction(id).opcode == IrOpcode::EndValueLifetime;
        }
    }

    if (hasCursors)
    {
        if (function.registerCount > 64ULL * 1024 * 1024)
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                            "cursor declaration scratch-memory limit exceeded"};
        }
        std::vector<std::uint8_t> modes(function.registerCount, (+std::numeric_limits<std::uint8_t>::max()));
        const auto visit = [&](auto&& each)
        {
            for (IrBlockId block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
            {
                for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                     id = program.instruction(id).next)
                {
                    if (cancellation.poll() || !each(program.instruction(id)))
                    {
                        return false;
                    }
                }
            }
            return true;
        };
        const auto* error = detail::containerCursorDeclarationError(
            modes,
            function.firstRegister,
            visit,
            [&](IrRegister reg)
            {
                return IrTypeMetadata{.type = ValueType::Reference,
                                      .referenceType = program.registerReferenceType(reg)};
            },
            [&](IrReferenceId id) -> const IrReferenceType&
            {
                return program.referenceType(id);
            });
        if (cancellation.requested())
        {
            return verificationCancelled(function.range);
        }
        if (error != nullptr)
        {
            return fail(function.range, error);
        }
    }
    const bool tracksOwnedValues = ownership.hasUnique() || hasCursors;
    runtime::ReferenceOrigins origins(std::pmr::get_default_resource());
    const auto buildOrigins = [&](auto& progress)
    {
        const auto enumerateOrigins = [&](auto&& visit)
        {
            for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
            {
                if (progress.poll())
                {
                    return false;
                }
                for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                     id = program.instruction(id).next)
                {
                    if (progress.poll())
                    {
                        return false;
                    }
                    const auto& instruction = program.instruction(id);
                    if (instruction.result == kInvalidIrRegister || instruction.first < function.firstRegister ||
                        instruction.first >=
                            static_cast<std::uint64_t>(function.firstRegister) + function.registerCount)
                    {
                        continue;
                    }
                    const bool reference = program.registerType(instruction.result) == ValueType::Reference;
                    const bool borrowedValue =
                        ownership.containsUnique({.type = program.registerType(instruction.result),
                                                  .structType = program.registerStructType(instruction.result),
                                                  .arrayType = program.registerArrayType(instruction.result),
                                                  .containerType = program.registerContainerType(instruction.result)});
                    if (!reference && !borrowedValue &&
                        program.registerType(instruction.result) != ValueType::ContainerCursor)
                    {
                        continue;
                    }
                    switch (instruction.opcode)
                    {
                    case IrOpcode::ContainerCursorBegin:
                        if (instruction.immediate == static_cast<std::int64_t>(ContainerIterationMode::Snapshot))
                        {
                            break;
                        }
                        [[fallthrough]];
                    case IrOpcode::ContainerCursorReference:
                    case IrOpcode::ReferenceContainerElement:
                    case IrOpcode::MakeReference:
                    case IrOpcode::ReferenceArrayElement:
                    case IrOpcode::ReferenceStructField:
                        if (instruction.first != instruction.result && !visit(instruction.first, instruction.result))
                        {
                            return false;
                        }
                        break;
                    case IrOpcode::Move:
                        if (reference && instruction.first != instruction.result &&
                            !visit(instruction.first, instruction.result))
                        {
                            return false;
                        }
                        break;
                    case IrOpcode::LoadReference:
                    case IrOpcode::LoadStructField:
                    case IrOpcode::LoadArrayElement:
                    case IrOpcode::LoadMapValue:
                    case IrOpcode::LoadMapKeyAt:
                    case IrOpcode::LoadMapValueAt:
                        if (instruction.first != instruction.result && !visit(instruction.first, instruction.result))
                        {
                            return false;
                        }
                        break;
                    default:
                        break;
                    }
                }
            }
            return !progress.requested();
        };
        std::uint32_t originEdges = 0;
        if ((tracksOwnedValues || hasLifetimeEnds) && !enumerateOrigins(
                                                          [&](IrRegister, IrRegister)
                                                          {
                                                              ++originEdges;
                                                              return true;
                                                          }))
        {
            return false;
        }
        if (runtime::ReferenceOrigins::requiredBytes(
                function.registerCount, originEdges, tracksOwnedValues, tracksOwnedValues) > 64ULL * 1024 * 1024)
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                            "reference-origin scratch-memory limit exceeded"};
        }
        if (!origins.build(function.firstRegister,
                           function.registerCount,
                           originEdges,
                           enumerateOrigins,
                           progress,
                           tracksOwnedValues))
        {
            return false;
        }
        // Only mutate() consumes storage paths and reverse origins, and it is
        // disabled without ownership state. Lifetime invalidation keeps the
        // complete forward origin graph.
        if (!tracksOwnedValues)
        {
            return !progress.requested();
        }
        const auto visitInstructions = [&](auto&& each)
        {
            for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
            {
                for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                     id = program.instruction(id).next)
                {
                    if (progress.poll() || !each(program.instruction(id)))
                    {
                        return false;
                    }
                }
            }
            return true;
        };
        return origins.buildStoragePaths(
            visitInstructions,
            [&](const auto& instruction)
            {
                const auto type = program.registerType(instruction.result);
                return isUnsignedIntegerType(type) ? instruction.unsignedImmediate
                       : isSignedIntegerType(type) && instruction.immediate >= 0
                           ? static_cast<std::uint64_t>(instruction.immediate)
                           : std::numeric_limits<std::uint64_t>::max();
            },
            function.parameterCount,
            [&](std::uint32_t index)
            {
                return program.parameterRegister(function.parameterOffset + index);
            },
            progress);
    };
    if (cancellation.possible())
    {
        if (!buildOrigins(cancellation))
        {
            return verificationCancelled(function.range);
        }
    }
    else
    {
        detail::UncancelledVerification progress;
        if (!buildOrigins(progress))
        {
            return verificationCancelled(function.range);
        }
    }
    const std::size_t blockCount = function.blockCount;
    const auto valueWords = static_cast<std::size_t>((static_cast<std::uint64_t>(function.registerCount) + 63U) / 64U);
    const auto ownedWords = tracksOwnedValues ? valueWords : 0;
    const auto activeOffset = valueWords + ownedWords;
    const auto wordCount = activeOffset + ((hasCursors && hasLifetimeEnds) ? valueWords : 0);
    std::vector<std::uint64_t> incoming;
    if (wordCount != 0 && blockCount > incoming.max_size() / wordCount)
    {
        throw std::length_error("Typed IR initialization state exceeds container size");
    }
    incoming.resize(blockCount * wordCount, 0);
    std::vector<std::uint64_t> scratch(wordCount, 0);
    std::vector<std::uint8_t> seen(blockCount, 0), queued(blockCount, 0);
    std::vector<IrBlockId> worklist(blockCount);
    std::size_t workHead = 0;
    std::size_t workTail = 0;
    std::size_t workSize = 0;

    const auto stateView = [&](std::span<std::uint64_t> words)
    {
        return InitializationState{function.firstRegister,
                                   function.registerCount,
                                   words.first(valueWords),
                                   words.subspan(valueWords, ownedWords),
                                   words.subspan(activeOffset)};
    };
    const auto incomingState = [&](std::size_t block)
    {
        return std::span(incoming).subspan(block * wordCount, wordCount);
    };
    const auto enqueue = [&](IrBlockId block)
    {
        const std::uint32_t local = block - function.firstBlock;
        if (queued[local] != 0)
        {
            return;
        }
        // At most one queued entry per block fits the preallocated ring.
        worklist[workTail] = block;
        if (++workTail == blockCount)
        {
            workTail = 0;
        }
        ++workSize;
        queued[local] = 1;
    };

    const std::uint32_t entryIndex = function.entryBlock - function.firstBlock;
    seen[entryIndex] = 1;
    const auto entryState = stateView(incomingState(entryIndex));
    for (std::uint32_t index = 0; index < function.parameterCount; ++index)
    {
        if (cancellation.poll())
        {
            return verificationCancelled(function.range);
        }
        entryState.define(program.parameterRegister(function.parameterOffset + index));
    }
    enqueue(function.entryBlock);

    const auto mergeInto = [&](IrBlockId target)
    {
        const std::uint32_t local = target - function.firstBlock;
        auto incomingWords = incomingState(local);
        if (seen[local] == 0)
        {
            std::copy(scratch.begin(), scratch.end(), incomingWords.begin());
            seen[local] = 1;
            enqueue(target);
            return true;
        }
        bool changed = false;
        const auto mergeWords = [&](std::size_t begin, std::size_t end)
        {
            for (auto word = begin; word < end; ++word)
            {
                const std::uint64_t joined =
                    word < activeOffset ? incomingWords[word] & scratch[word] : incomingWords[word] | scratch[word];
                changed |= joined != incomingWords[word];
                incomingWords[word] = joined;
            }
        };
        if (!cancellation.possible())
        {
            mergeWords(0, wordCount);
        }
        else
        {
            for (std::size_t begin = 0; begin < wordCount;)
            {
                const auto end = begin + std::min<std::size_t>(std::size_t{1024}, wordCount - begin);
                if (cancellation.pollBatch(static_cast<std::uint32_t>(end - begin)))
                {
                    return false;
                }
                mergeWords(begin, end);
                begin = end;
            }
        }
        if (changed)
        {
            enqueue(target);
        }
        return true;
    };

    const auto state = stateView(scratch);
    while (workSize != 0)
    {
        if (cancellation.poll())
        {
            return verificationCancelled(function.range);
        }
        const auto blockId = worklist[workHead];
        if (++workHead == blockCount)
        {
            workHead = 0;
        }
        --workSize;
        const std::uint32_t local = blockId - function.firstBlock;
        queued[local] = 0;
        const IrBlock& block = program.block(blockId);
        if (!block.reachable)
        {
            return fail(function.range, "control flow reaches a block not marked reachable");
        }

        const auto incomingWords = incomingState(local);
        std::copy(incomingWords.begin(), incomingWords.end(), scratch.begin());
        bool ended = false;
        IrRegister generatorElement = kInvalidIrRegister;
        IrRegister cursorElement = kInvalidIrRegister;
        for (IrInstructionId instructionId = block.firstInstruction; instructionId != kInvalidIrInstructionId;
             instructionId = program.instruction(instructionId).next)
        {
            const IrInstruction& instruction = program.instruction(instructionId);
            if (cancellation.poll())
            {
                return verificationCancelled(instruction.range);
            }
            auto checked = applyInitializationTransfer(program, instruction, state, ownership, origins, cancellation);
            if (!checked)
            {
                return checked;
            }

            switch (instruction.opcode)
            {
            case IrOpcode::JumpIfFalse:
                if (!mergeInto(instruction.target))
                {
                    return verificationCancelled(instruction.range);
                }
                if (generatorElement != kInvalidIrRegister)
                {
                    state.define(generatorElement);
                }
                if (cursorElement != kInvalidIrRegister)
                {
                    state.define(cursorElement);
                }
                break;
            case IrOpcode::Jump:
                if (!mergeInto(instruction.target))
                {
                    return verificationCancelled(instruction.range);
                }
                ended = true;
                break;
            case IrOpcode::Return:
                ended = true;
                break;
            default:
                break;
            }
            generatorElement = instruction.opcode == IrOpcode::GeneratorNext ? instruction.first : kInvalidIrRegister;
            cursorElement =
                instruction.opcode == IrOpcode::ContainerCursorNext ? instruction.first : kInvalidIrRegister;
        }
        if (!ended)
        {
            return fail(function.range, "reachable block can fall through without an explicit terminator");
        }
    }
    return {};
}

VerificationResult verifyScalarInstructionTypes(const TypedProgram& program,
                                                const IrFunction& function,
                                                const IrInstruction& instruction,
                                                VerificationCancellation& cancellation)
{
    if (!validReferenceRole(instruction.opcode, instruction.referenceRole))
    {
        return fail(instruction.range, "invalid reference role for instruction");
    }
    const auto type = [&](IrRegister reg)
    {
        return reg < program.registerCount() ? program.registerType(reg) : ValueType::Invalid;
    };
    const auto mismatch = [&]()
    {
        return fail(instruction.range, "instruction operands do not match the opcode type contract");
    };
    const auto matchingIntegerBinary = [&]()
    {
        return isIntegerType(type(instruction.result)) &&
               program.registerTypesMatch(instruction.result, instruction.first) &&
               program.registerTypesMatch(instruction.first, instruction.second);
    };
    const auto matchingFloatBinary = [&]()
    {
        return isFloatingType(type(instruction.result)) &&
               program.registerTypesMatch(instruction.result, instruction.first) &&
               program.registerTypesMatch(instruction.first, instruction.second);
    };

    const auto metadata = [&](IrRegister reg)
    {
        if (reg >= program.registerCount())
        {
            return IrTypeMetadata{};
        }
        return program.registerMetadata(reg);
    };
    if (instruction.opcode < IrOpcode::MakeContainer || instruction.opcode > IrOpcode::ContainerCursorEnd)
    {
        for (IrRegister reg : {instruction.result, instruction.first, instruction.second, instruction.third})
        {
            if (metadata(reg).type == ValueType::ContainerCursor)
            {
                return fail(instruction.range,
                            "private container cursor cannot be copied or used by an ordinary instruction");
            }
        }
    }
    switch (instruction.opcode)
    {
    case IrOpcode::EndValueLifetime:
        if (type(instruction.first) == ValueType::Invalid || type(instruction.first) == ValueType::Void ||
            instruction.result != kInvalidIrRegister || instruction.second != kInvalidIrRegister ||
            instruction.third != kInvalidIrRegister || instruction.immediate != 0 ||
            instruction.unsignedImmediate != 0 || std::bit_cast<std::uint64_t>(instruction.floatImmediate) != 0 ||
            instruction.stringConstant != kInvalidIrStringId || instruction.enumType != kInvalidIrEnumId ||
            instruction.structType != kInvalidIrStructId || instruction.arrayType != kInvalidIrArrayId ||
            instruction.containerType != kInvalidIrContainerId || instruction.referenceType != kInvalidIrReferenceId ||
            instruction.fieldIndex != 0 || instruction.target != kInvalidIrBlockId ||
            instruction.callee != kInvalidIrFunctionId || instruction.global != kInvalidIrGlobalId ||
            instruction.argumentOffset != 0 || instruction.argumentCount != 0 ||
            instruction.operation != kInvalidIrOperationId)
        {
            return mismatch();
        }
        return {};
    case IrOpcode::MakeContainer:
    case IrOpcode::ContainerCall:
    case IrOpcode::ReferenceContainerElement:
    case IrOpcode::ContainerCursorBegin:
    case IrOpcode::ContainerCursorNext:
    case IrOpcode::ContainerCursorRead:
    case IrOpcode::ContainerCursorReference:
    case IrOpcode::ContainerCursorEnd:
    {
        if (instruction.containerType >= program.containerTypeCount())
        {
            return mismatch();
        }
        const auto* error = detail::containerInstructionError(
            instruction,
            program.containerType(instruction.containerType),
            metadata,
            [&](IrReferenceId id) -> const IrReferenceType&
            {
                return program.referenceType(id);
            },
            [&](IrArrayId id) -> const IrArrayType&
            {
                return program.arrayType(id);
            },
            [&](std::uint32_t id)
            {
                return program.callArgument(id);
            },
            [&]
            {
                return cancellation.poll();
            });
        if (cancellation.requested())
        {
            return verificationCancelled(instruction.range);
        }
        if (error != nullptr)
        {
            return fail(instruction.range, error);
        }
        if (instruction.opcode == IrOpcode::ContainerCursorNext)
        {
            if (instruction.next == kInvalidIrInstructionId ||
                program.instruction(instruction.next).opcode != IrOpcode::JumpIfFalse ||
                program.instruction(instruction.next).first != instruction.result)
            {
                return fail(instruction.range, "container next must be followed by its availability branch");
            }
        }
        return {};
    }
    case IrOpcode::LoadI32:
    {
        const ValueType destination = type(instruction.result);
        if (!isIntegerType(destination))
        {
            return mismatch();
        }
        if (isSignedIntegerType(destination) && (instruction.immediate < signedIntegerMinimum(destination) ||
                                                 instruction.immediate > signedIntegerMaximum(destination)))
        {
            return fail(instruction.range, "signed integer immediate is outside its destination type");
        }
        if (isUnsignedIntegerType(destination) && instruction.unsignedImmediate > unsignedIntegerMaximum(destination))
        {
            return fail(instruction.range, "unsigned integer immediate is outside its destination type");
        }
        const IrEnumId enumId = program.registerEnumType(instruction.result);
        if (enumId != kInvalidIrEnumId)
        {
            const std::uint64_t value = isSignedIntegerType(destination)
                                            ? static_cast<std::uint64_t>(instruction.immediate)
                                            : instruction.unsignedImmediate;
            const bool accepted = enumAcceptsValue(program, enumId, value, cancellation);
            if (cancellation.requested())
            {
                return verificationCancelled(instruction.range);
            }
            if (!accepted)
            {
                return fail(instruction.range, "integer immediate is outside its enum domain");
            }
        }
        break;
    }
    case IrOpcode::LoadBool:
        if (type(instruction.result) != ValueType::Bool)
        {
            return mismatch();
        }
        break;
    case IrOpcode::LoadFloat:
        if (!isFloatingType(type(instruction.result)))
        {
            return mismatch();
        }
        break;
    case IrOpcode::LoadChar:
        if (type(instruction.result) != ValueType::Char)
        {
            return mismatch();
        }
        break;
    case IrOpcode::LoadString:
        if (type(instruction.result) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case IrOpcode::Move:
        if (!moveTypesMatch(program, instruction.result, instruction.first))
        {
            return mismatch();
        }
        break;
    case IrOpcode::LoadGlobal:
        if (instruction.global >= program.globalCount() ||
            !registerMatches(program,
                             instruction.result,
                             IrTypeMetadata{
                                 .type = program.globalType(instruction.global),
                                 .enumType = program.globalEnumType(instruction.global),
                                 .structType = program.globalStructType(instruction.global),
                                 .arrayType = program.globalArrayType(instruction.global),
                                 .containerType = program.globalContainerType(instruction.global),
                                 .referenceType = program.globalReferenceType(instruction.global),
                             }))
        {
            return mismatch();
        }
        break;
    case IrOpcode::StoreGlobal:
        if (instruction.global >= program.globalCount() ||
            !registerMatches(program,
                             instruction.first,
                             IrTypeMetadata{
                                 .type = program.globalType(instruction.global),
                                 .enumType = program.globalEnumType(instruction.global),
                                 .structType = program.globalStructType(instruction.global),
                                 .arrayType = program.globalArrayType(instruction.global),
                                 .containerType = program.globalContainerType(instruction.global),
                                 .referenceType = program.globalReferenceType(instruction.global),
                             }))
        {
            return mismatch();
        }
        break;
    case IrOpcode::AddI32Checked:
    case IrOpcode::SubtractI32Checked:
    case IrOpcode::MultiplyI32Checked:
    case IrOpcode::DivideI32Checked:
    case IrOpcode::RemainderI32Checked:
        if (!matchingIntegerBinary() || program.registerEnumType(instruction.result) != kInvalidIrEnumId ||
            program.registerEnumType(instruction.first) != kInvalidIrEnumId ||
            program.registerEnumType(instruction.second) != kInvalidIrEnumId)
        {
            return mismatch();
        }
        break;
    case IrOpcode::BitwiseAndI32:
    case IrOpcode::BitwiseOrI32:
    case IrOpcode::BitwiseXorI32:
        if (!matchingIntegerBinary())
        {
            return mismatch();
        }
        if (const IrEnumId operationEnum = program.registerEnumType(instruction.result);
            operationEnum != kInvalidIrEnumId &&
            (operationEnum >= program.enumTypeCount() || !program.enumType(operationEnum).isFlags))
        {
            return mismatch();
        }
        break;
    case IrOpcode::ShiftLeftChecked:
    case IrOpcode::ShiftRightChecked:
        if (!isIntegerType(program.registerType(instruction.result)) ||
            !isIntegerType(program.registerType(instruction.second)) ||
            program.registerEnumType(instruction.result) != kInvalidIrEnumId ||
            program.registerEnumType(instruction.first) != kInvalidIrEnumId ||
            program.registerEnumType(instruction.second) != kInvalidIrEnumId ||
            !program.registerTypesMatch(instruction.result, instruction.first))
        {
            return mismatch();
        }
        break;
    case IrOpcode::NegateI32Checked:
        if (!isSignedIntegerType(type(instruction.result)) ||
            program.registerEnumType(instruction.result) != kInvalidIrEnumId ||
            program.registerEnumType(instruction.first) != kInvalidIrEnumId ||
            !program.registerTypesMatch(instruction.result, instruction.first))
        {
            return mismatch();
        }
        break;
    case IrOpcode::BitwiseNotI32:
        if (!isIntegerType(type(instruction.result)) ||
            program.registerEnumType(instruction.result) != kInvalidIrEnumId ||
            program.registerEnumType(instruction.first) != kInvalidIrEnumId ||
            !program.registerTypesMatch(instruction.result, instruction.first))
        {
            return mismatch();
        }
        break;
    case IrOpcode::ConvertIntegerChecked:
        if (!isIntegerType(type(instruction.first)) || !isIntegerType(type(instruction.result)) ||
            program.registerEnumType(instruction.first) != kInvalidIrEnumId ||
            program.registerEnumType(instruction.result) != kInvalidIrEnumId)
        {
            return mismatch();
        }
        break;
    case IrOpcode::ConvertNumericChecked:
        if ((!isIntegerType(type(instruction.first)) && !isFloatingType(type(instruction.first))) ||
            (!isIntegerType(type(instruction.result)) && !isFloatingType(type(instruction.result))) ||
            program.registerEnumType(instruction.first) != kInvalidIrEnumId ||
            program.registerEnumType(instruction.result) != kInvalidIrEnumId)
        {
            return mismatch();
        }
        break;
    case IrOpcode::StringFormat:
    {
        if (type(instruction.first) != ValueType::String || type(instruction.second) != ValueType::Container ||
            type(instruction.result) != ValueType::String)
        {
            return mismatch();
        }
        const auto mapId = program.registerContainerType(instruction.second);
        if (mapId >= program.containerTypeCount())
        {
            return mismatch();
        }
        const auto& map = program.containerType(mapId);
        if (map.kind != ContainerKind::FlatMap)
        {
            return fail(instruction.range, "named string formatting requires FlatMap");
        }
        if (map.key.type != ValueType::String || map.value.type != ValueType::String)
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::ScalarToString:
        if (!(type(instruction.first) == ValueType::Bool || isIntegerType(type(instruction.first)) ||
              isFloatingType(type(instruction.first)) || type(instruction.first) == ValueType::Char) ||
            type(instruction.result) != ValueType::String)
        {
            return mismatch();
        }
        if (program.registerEnumType(instruction.first) != kInvalidIrEnumId)
        {
            return mismatch();
        }
        break;
    case IrOpcode::LibraryCall:
        if (!detail::libraryCallSignatureMatches(
                instruction.fieldIndex,
                instruction.argumentCount,
                metadata(instruction.result),
                [&](std::uint32_t index)
                {
                    return metadata(program.callArgument(instruction.argumentOffset + index));
                },
                [&](IrReferenceId id) -> const IrReferenceType*
                {
                    return id < program.referenceTypeCount() ? &program.referenceType(id) : nullptr;
                },
                [&](IrArrayId id) -> const IrArrayType*
                {
                    return id < program.arrayTypeCount() ? &program.arrayType(id) : nullptr;
                },
                [&](IrEnumId id)
                {
                    return id >= program.enumTypeCount() || program.enumType(id).isFlags;
                },
                [&](IrStructId id)
                {
                    return id < program.structTypeCount() ? program.structType(id).libraryKind
                                                          : runtime::LibraryStructKind::None;
                },
                [&](IrEnumId id)
                {
                    return id < program.enumTypeCount() ? program.enumType(id).libraryKind
                                                        : runtime::LibraryEnumKind::None;
                }))
        {
            return mismatch();
        }
        break;
    case IrOpcode::FloatApproxEqual:
        if (type(instruction.result) != ValueType::Bool || instruction.argumentCount != 4)
        {
            return mismatch();
        }
        for (std::uint32_t index = 0; index < 4; ++index)
        {
            if (!isFloatingType(type(program.callArgument(instruction.argumentOffset + index))) ||
                type(program.callArgument(instruction.argumentOffset + index)) !=
                    type(program.callArgument(instruction.argumentOffset)))
            {
                return mismatch();
            }
        }
        break;
    case IrOpcode::StringSplit:
    {
        if (instruction.result >= program.registerCount())
        {
            return mismatch();
        }
        const auto array = program.registerArrayType(instruction.result);
        if (type(instruction.result) != ValueType::DynamicArray || array >= program.arrayTypeCount() ||
            !program.arrayType(array).dynamic || program.arrayType(array).element.type != ValueType::String ||
            type(instruction.first) != ValueType::String || type(instruction.second) != ValueType::String)
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::StringViewFind:
    case IrOpcode::StringViewFindLast:
    {
        if (instruction.third >= program.registerCount())
        {
            return mismatch();
        }
        const auto reference = program.registerReferenceType(instruction.third);
        if ((!isStringViewType(type(instruction.first))) || type(instruction.second) != ValueType::String ||
            type(instruction.third) != ValueType::Reference || type(instruction.result) != ValueType::Bool ||
            reference >= program.referenceTypeCount() || program.referenceType(reference).readOnly ||
            program.referenceType(reference).target.type != ValueType::U64 ||
            program.referenceType(reference).target.enumType != kInvalidIrEnumId)
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::StringViewSubstring:
        if ((!isStringViewType(type(instruction.first))) || type(instruction.second) != ValueType::U64 ||
            type(instruction.third) != ValueType::U64 ||
            program.registerEnumType(instruction.second) != kInvalidIrEnumId ||
            program.registerEnumType(instruction.third) != kInvalidIrEnumId ||
            type(instruction.result) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case IrOpcode::StringCodepointNext:
    case IrOpcode::StringGraphemeNext:
        if (type(instruction.first) != (instruction.opcode == IrOpcode::StringGraphemeNext
                                            ? ValueType::StringGraphemesView
                                            : ValueType::StringCodepointsView) ||
            type(instruction.second) != ValueType::U64 ||
            type(instruction.third) !=
                (instruction.opcode == IrOpcode::StringGraphemeNext ? ValueType::String : ValueType::Char) ||
            program.registerEnumType(instruction.second) != kInvalidIrEnumId ||
            type(instruction.result) != ValueType::Bool)
        {
            return mismatch();
        }
        break;
    case IrOpcode::StringReplace:
    case IrOpcode::StringReplaceFirst:
        if (type(instruction.result) != ValueType::String || type(instruction.first) != ValueType::String ||
            type(instruction.second) != ValueType::String || type(instruction.third) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case IrOpcode::ConcatStrings:
        if (type(instruction.result) != ValueType::String || instruction.argumentCount == 0 ||
            instruction.argumentCount > kMaxStringConcatParts)
        {
            return mismatch();
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (type(program.callArgument(instruction.argumentOffset + index)) != ValueType::String)
            {
                return mismatch();
            }
        }
        break;
    case IrOpcode::ConvertCharChecked:
        if (!((type(instruction.first) == ValueType::Char && isIntegerType(type(instruction.result))) ||
              (isIntegerType(type(instruction.first)) && type(instruction.result) == ValueType::Char)) ||
            program.registerEnumType(instruction.first) != kInvalidIrEnumId ||
            program.registerEnumType(instruction.result) != kInvalidIrEnumId)
        {
            return mismatch();
        }
        break;
    case IrOpcode::ValidateEnum:
    {
        if (instruction.enumType >= program.enumTypeCount())
        {
            return mismatch();
        }
        const ValueType underlying = program.enumType(instruction.enumType).underlyingType;
        if (!registerMatches(program,
                             instruction.first,
                             IrTypeMetadata{
                                 .type = underlying,
                             }) ||
            !registerMatches(program,
                             instruction.result,
                             IrTypeMetadata{
                                 .type = underlying,
                                 .enumType = instruction.enumType,
                             }))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::MakeStruct:
    {
        if (instruction.structType >= program.structTypeCount())
        {
            return mismatch();
        }
        const IrStructType& structure = program.structType(instruction.structType);
        if (structure.hostObject.kind != interop::HostObjectKind::None ||
            runtime::opaqueLibraryStruct(structure.libraryKind))
        {
            return mismatch();
        }
        if (!registerMatches(program,
                             instruction.result,
                             IrTypeMetadata{
                                 .type = ValueType::Struct,
                                 .structType = instruction.structType,
                             }) ||
            instruction.argumentCount != structure.fieldCount)
        {
            return mismatch();
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(instruction.range);
            }
            if (!registerMatches(program,
                                 program.callArgument(instruction.argumentOffset + index),
                                 program.structFieldType(structure.fieldOffset + index)))
            {
                return mismatch();
            }
        }
        break;
    }
    case IrOpcode::LoadStructField:
    case IrOpcode::StoreStructField:
    {
        if (instruction.structType >= program.structTypeCount())
        {
            return mismatch();
        }
        const IrStructType& structure = program.structType(instruction.structType);
        if (instruction.fieldIndex >= structure.fieldCount || !registerMatches(program,
                                                                               instruction.first,
                                                                               IrTypeMetadata{
                                                                                   .type = ValueType::Struct,
                                                                                   .structType = instruction.structType,
                                                                               }))
        {
            return mismatch();
        }
        const IrTypeMetadata& field = program.structFieldType(structure.fieldOffset + instruction.fieldIndex);
        const IrRegister value =
            instruction.opcode == IrOpcode::LoadStructField ? instruction.result : instruction.second;
        if (!registerMatches(program, value, field))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::MakeArray:
    {
        if (instruction.arrayType >= program.arrayTypeCount())
        {
            return mismatch();
        }
        const IrArrayType& array = program.arrayType(instruction.arrayType);
        if (!registerMatches(program, instruction.result, arrayValueMetadata(instruction.arrayType, array)) ||
            (!array.dynamic && instruction.argumentCount != array.length))
        {
            return mismatch();
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(instruction.range);
            }
            if (!registerMatches(program, program.callArgument(instruction.argumentOffset + index), array.element))
            {
                return mismatch();
            }
        }
        break;
    }
    case IrOpcode::LoadArrayElement:
    case IrOpcode::StoreArrayElement:
    {
        if (instruction.arrayType >= program.arrayTypeCount())
        {
            return mismatch();
        }
        const IrArrayType& array = program.arrayType(instruction.arrayType);
        if (!registerMatches(program, instruction.first, arrayValueMetadata(instruction.arrayType, array)) ||
            !isIntegerType(type(instruction.second)) ||
            program.registerEnumType(instruction.second) != kInvalidIrEnumId ||
            !registerMatches(program, instruction.result, array.element))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::ConvertArray:
    {
        if (instruction.arrayType >= program.arrayTypeCount() || instruction.first >= program.registerCount())
        {
            return mismatch();
        }
        const IrArrayType& destination = program.arrayType(instruction.arrayType);
        const IrArrayId sourceId = program.registerArrayType(instruction.first);
        if (sourceId >= program.arrayTypeCount() ||
            !registerMatches(program, instruction.result, arrayValueMetadata(instruction.arrayType, destination)))
        {
            return mismatch();
        }
        const IrArrayType& source = program.arrayType(sourceId);
        if (source.dynamic == destination.dynamic || !metadataMatches(source.element, destination.element) ||
            !registerMatches(program, instruction.first, arrayValueMetadata(sourceId, source)))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::ArrayLength:
    case IrOpcode::ArrayCapacity:
    {
        if (instruction.arrayType >= program.arrayTypeCount())
        {
            return mismatch();
        }
        const IrArrayType& array = program.arrayType(instruction.arrayType);
        const auto expected = arrayValueMetadata(instruction.arrayType, array);
        bool matches = registerMatches(program, instruction.first, expected);
        if (type(instruction.first) == ValueType::Reference)
        {
            const auto reference = program.registerReferenceType(instruction.first);
            matches = reference < program.referenceTypeCount() && program.referenceType(reference).target == expected;
        }
        if (type(instruction.result) != ValueType::U64 || !matches ||
            (instruction.opcode == IrOpcode::ArrayCapacity && !array.dynamic))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::ArrayPush:
    case IrOpcode::ArrayPop:
    case IrOpcode::ArrayRemove:
    case IrOpcode::ArrayResize:
    case IrOpcode::ArrayReserve:
    case IrOpcode::ArrayClear:
    {
        if (instruction.arrayType >= program.arrayTypeCount())
        {
            return mismatch();
        }
        const IrArrayType& array = program.arrayType(instruction.arrayType);
        if (!array.dynamic)
        {
            return mismatch();
        }
        const auto expected = arrayValueMetadata(instruction.arrayType, array);
        if (type(instruction.first) == ValueType::Reference)
        {
            const auto id = program.registerReferenceType(instruction.first);
            if (id >= program.referenceTypeCount() || program.referenceType(id).readOnly ||
                program.referenceType(id).target != expected)
            {
                return mismatch();
            }
        }
        else if (!registerMatches(program, instruction.first, expected))
        {
            return mismatch();
        }
        if (instruction.opcode == IrOpcode::ArrayPush && !registerMatches(program, instruction.second, array.element))
        {
            return mismatch();
        }
        if ((instruction.opcode == IrOpcode::ArrayPop || instruction.opcode == IrOpcode::ArrayRemove) &&
            !registerMatches(program, instruction.result, array.element))
        {
            return mismatch();
        }
        if ((instruction.opcode == IrOpcode::ArrayRemove || instruction.opcode == IrOpcode::ArrayResize ||
             instruction.opcode == IrOpcode::ArrayReserve) &&
            (!isIntegerType(type(instruction.second)) ||
             program.registerEnumType(instruction.second) != kInvalidIrEnumId))
        {
            return mismatch();
        }
        if (instruction.opcode == IrOpcode::ArrayResize && !registerMatches(program, instruction.third, array.element))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::MakeMap:
    {
        if (instruction.containerType >= program.containerTypeCount() ||
            program.containerType(instruction.containerType).kind != ContainerKind::FlatMap ||
            instruction.argumentCount % 2U != 0 ||
            !registerMatches(program,
                             instruction.result,
                             IrTypeMetadata{
                                 .type = ValueType::Container,
                                 .containerType = instruction.containerType,
                             }))
        {
            return mismatch();
        }
        const IrContainerType& map = program.containerType(instruction.containerType);
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(instruction.range);
            }
            const IrTypeMetadata& expected = index % 2U == 0 ? map.key : map.value;
            if (!registerMatches(program, program.callArgument(instruction.argumentOffset + index), expected))
            {
                return mismatch();
            }
        }
        break;
    }
    case IrOpcode::LoadMapValue:
    case IrOpcode::StoreMapValue:
    {
        if (instruction.containerType >= program.containerTypeCount() ||
            program.containerType(instruction.containerType).kind != ContainerKind::FlatMap)
        {
            return mismatch();
        }
        const IrContainerType& map = program.containerType(instruction.containerType);
        const IrTypeMetadata expected{.type = ValueType::Container, .containerType = instruction.containerType};
        if (type(instruction.first) == ValueType::Reference)
        {
            const auto id = program.registerReferenceType(instruction.first);
            if (instruction.opcode != IrOpcode::StoreMapValue || id >= program.referenceTypeCount() ||
                program.referenceType(id).readOnly || program.referenceType(id).target != expected)
            {
                return mismatch();
            }
        }
        else if (!registerMatches(program, instruction.first, expected))
        {
            return mismatch();
        }
        if (!registerMatches(program, instruction.second, map.key) ||
            !registerMatches(program, instruction.result, map.value))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::MapLength:
        if (instruction.containerType >= program.containerTypeCount() ||
            program.containerType(instruction.containerType).kind != ContainerKind::FlatMap ||
            type(instruction.result) != ValueType::U64 ||
            !registerMatches(program,
                             instruction.first,
                             IrTypeMetadata{
                                 .type = ValueType::Container,
                                 .containerType = instruction.containerType,
                             }))
        {
            return mismatch();
        }
        break;
    case IrOpcode::MapContains:
    case IrOpcode::MapRemove:
    case IrOpcode::MapTryGet:
    case IrOpcode::MapClear:
    {
        if (instruction.containerType >= program.containerTypeCount() ||
            program.containerType(instruction.containerType).kind != ContainerKind::FlatMap)
        {
            return mismatch();
        }
        const IrContainerType& map = program.containerType(instruction.containerType);
        const IrTypeMetadata expected{.type = ValueType::Container, .containerType = instruction.containerType};
        if (type(instruction.first) == ValueType::Reference)
        {
            if (instruction.opcode != IrOpcode::MapRemove && instruction.opcode != IrOpcode::MapClear)
            {
                return mismatch();
            }
            const auto id = program.registerReferenceType(instruction.first);
            if (id >= program.referenceTypeCount() || program.referenceType(id).readOnly ||
                program.referenceType(id).target != expected)
            {
                return mismatch();
            }
        }
        else if (!registerMatches(program, instruction.first, expected))
        {
            return mismatch();
        }
        if (instruction.opcode != IrOpcode::MapClear && !registerMatches(program, instruction.second, map.key))
        {
            return mismatch();
        }
        if ((instruction.opcode == IrOpcode::MapContains || instruction.opcode == IrOpcode::MapTryGet) &&
            type(instruction.result) != ValueType::Bool)
        {
            return mismatch();
        }
        if (instruction.opcode == IrOpcode::MapTryGet)
        {
            if (instruction.third >= program.registerCount())
            {
                return mismatch();
            }
            const IrReferenceId outputId = program.registerReferenceType(instruction.third);
            if (outputId >= program.referenceTypeCount() || !registerMatches(program,
                                                                             instruction.third,
                                                                             IrTypeMetadata{
                                                                                 .type = ValueType::Reference,
                                                                                 .referenceType = outputId,
                                                                             }))
            {
                return mismatch();
            }
            const IrReferenceType& output = program.referenceType(outputId);
            if (output.readOnly || !metadataMatches(output.target, map.value))
            {
                return mismatch();
            }
        }
        break;
    }
    case IrOpcode::LoadMapKeyAt:
    case IrOpcode::LoadMapValueAt:
    {
        if (instruction.containerType >= program.containerTypeCount() ||
            program.containerType(instruction.containerType).kind != ContainerKind::FlatMap)
        {
            return mismatch();
        }
        const IrContainerType& map = program.containerType(instruction.containerType);
        const IrTypeMetadata& expected = instruction.opcode == IrOpcode::LoadMapKeyAt ? map.key : map.value;
        if (!registerMatches(program,
                             instruction.first,
                             IrTypeMetadata{
                                 .type = ValueType::Container,
                                 .containerType = instruction.containerType,
                             }) ||
            type(instruction.second) != ValueType::U64 || !registerMatches(program, instruction.result, expected))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::MakeReference:
    {
        if (instruction.referenceType >= program.referenceTypeCount() ||
            !registerMatches(program,
                             instruction.result,
                             IrTypeMetadata{
                                 .type = ValueType::Reference,
                                 .referenceType = instruction.referenceType,
                             }))
        {
            return mismatch();
        }
        const IrReferenceType& reference = program.referenceType(instruction.referenceType);
        const bool hasGlobal = instruction.global != kInvalidIrGlobalId;
        const bool hasLocal = instruction.first != kInvalidIrRegister;
        if (hasGlobal == hasLocal)
        {
            return mismatch();
        }
        if (hasGlobal)
        {
            if (instruction.global >= program.globalCount() ||
                reference.target.type != program.globalType(instruction.global) ||
                reference.target.enumType != program.globalEnumType(instruction.global) ||
                reference.target.structType != program.globalStructType(instruction.global) ||
                reference.target.arrayType != program.globalArrayType(instruction.global) ||
                reference.target.containerType != program.globalContainerType(instruction.global) ||
                reference.target.referenceType != program.globalReferenceType(instruction.global))
            {
                return mismatch();
            }
        }
        else if (!registerMatches(program, instruction.first, reference.target))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::LoadReference:
    case IrOpcode::StoreReference:
    {
        if (instruction.referenceType >= program.referenceTypeCount() ||
            !registerMatches(program,
                             instruction.first,
                             IrTypeMetadata{
                                 .type = ValueType::Reference,
                                 .referenceType = instruction.referenceType,
                             }))
        {
            return mismatch();
        }
        const IrReferenceType& reference = program.referenceType(instruction.referenceType);
        const IrRegister value =
            instruction.opcode == IrOpcode::LoadReference ? instruction.result : instruction.second;
        if ((instruction.opcode == IrOpcode::StoreReference && reference.readOnly) ||
            !registerMatches(program, value, reference.target))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::LoadReferenceFieldPath:
    {
        const auto root = metadata(instruction.first);
        if (root.type != ValueType::Reference || root.referenceType >= program.referenceTypeCount() ||
            instruction.argumentCount == 0 ||
            !rangeFits(instruction.argumentOffset, instruction.argumentCount, program.fieldPathStepCount()) ||
            instruction.second != kInvalidIrRegister || instruction.third != kInvalidIrRegister ||
            instruction.immediate != 0 || instruction.unsignedImmediate != 0 ||
            std::bit_cast<std::uint64_t>(instruction.floatImmediate) != 0 ||
            instruction.stringConstant != kInvalidIrStringId || instruction.enumType != kInvalidIrEnumId ||
            instruction.structType != kInvalidIrStructId || instruction.arrayType != kInvalidIrArrayId ||
            instruction.containerType != kInvalidIrContainerId || instruction.referenceType != kInvalidIrReferenceId ||
            instruction.fieldIndex != 0 || instruction.target != kInvalidIrBlockId ||
            instruction.callee != kInvalidIrFunctionId || instruction.global != kInvalidIrGlobalId ||
            instruction.operation != kInvalidIrOperationId)
        {
            return mismatch();
        }
        const auto& reference = program.referenceType(root.referenceType);
        // Reading a scalar grants no write permission and creates no alias.
        // Both mutable and read-only roots retain the same lifetime checks.
        auto selected = reference.target;
        // Validate every use independently: another root may reuse the same
        // table slice, and an earlier validation cannot establish its types.
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(instruction.range);
            }
            if (selected.type != ValueType::Struct || selected.structType >= program.structTypeCount())
            {
                return mismatch();
            }
            const auto& structure = program.structType(selected.structType);
            const auto& step = program.fieldPathStep(instruction.argumentOffset + index);
            if (step.fieldIndex >= structure.fieldCount)
            {
                return mismatch();
            }
            selected = program.structFieldType(structure.fieldOffset + step.fieldIndex);
        }
        if ((selected.type != ValueType::Bool && selected.type != ValueType::Char && !isIntegerType(selected.type) &&
             !isFloatingType(selected.type)) ||
            !registerMatches(program, instruction.result, selected))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::ReferenceStructField:
    {
        if (instruction.referenceType >= program.referenceTypeCount() ||
            instruction.structType >= program.structTypeCount() || instruction.first >= program.registerCount())
        {
            return mismatch();
        }
        const auto collectionId = program.registerReferenceType(instruction.first);
        if (collectionId >= program.referenceTypeCount() ||
            !registerMatches(program,
                             instruction.first,
                             IrTypeMetadata{.type = ValueType::Reference, .referenceType = collectionId}) ||
            !registerMatches(program,
                             instruction.result,
                             IrTypeMetadata{.type = ValueType::Reference, .referenceType = instruction.referenceType}))
        {
            return mismatch();
        }
        const auto& collection = program.referenceType(collectionId);
        const auto& result = program.referenceType(instruction.referenceType);
        const auto& structure = program.structType(instruction.structType);
        if (instruction.fieldIndex >= structure.fieldCount ||
            !metadataMatches(collection.target,
                             IrTypeMetadata{.type = ValueType::Struct, .structType = instruction.structType}) ||
            !metadataMatches(result.target, program.structFieldType(structure.fieldOffset + instruction.fieldIndex)) ||
            (collection.readOnly && !result.readOnly))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::ReferenceArrayElement:
    {
        if (instruction.referenceType >= program.referenceTypeCount() ||
            instruction.arrayType >= program.arrayTypeCount() || instruction.first >= program.registerCount())
        {
            return mismatch();
        }
        const IrReferenceId collectionId = program.registerReferenceType(instruction.first);
        if (collectionId >= program.referenceTypeCount() ||
            !registerMatches(program,
                             instruction.first,
                             IrTypeMetadata{
                                 .type = ValueType::Reference,
                                 .referenceType = collectionId,
                             }) ||
            !isIntegerType(type(instruction.second)) ||
            program.registerEnumType(instruction.second) != kInvalidIrEnumId ||
            !registerMatches(program,
                             instruction.result,
                             IrTypeMetadata{
                                 .type = ValueType::Reference,
                                 .referenceType = instruction.referenceType,
                             }))
        {
            return mismatch();
        }
        const IrReferenceType& collection = program.referenceType(collectionId);
        const IrArrayType& array = program.arrayType(instruction.arrayType);
        const IrReferenceType& result = program.referenceType(instruction.referenceType);
        if (!metadataMatches(collection.target, arrayValueMetadata(instruction.arrayType, array)) ||
            !metadataMatches(result.target, array.element) || (collection.readOnly && !result.readOnly))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::AddFloat:
    case IrOpcode::SubtractFloat:
    case IrOpcode::MultiplyFloat:
    case IrOpcode::DivideFloat:
        if (!matchingFloatBinary())
        {
            return mismatch();
        }
        break;
    case IrOpcode::NegateFloat:
    case IrOpcode::FloatFloor:
    case IrOpcode::FloatCeil:
    case IrOpcode::FloatTruncate:
    case IrOpcode::FloatRoundTiesToEven:
    case IrOpcode::FloatRoundTiesAwayFromZero:
        if (!isFloatingType(type(instruction.result)) ||
            !program.registerTypesMatch(instruction.result, instruction.first))
        {
            return mismatch();
        }
        break;
    case IrOpcode::EqualFloat:
        if (type(instruction.result) != ValueType::Bool || !isFloatingType(type(instruction.first)) ||
            !program.registerTypesMatch(instruction.first, instruction.second))
        {
            return mismatch();
        }
        break;
    case IrOpcode::FloatIsNaN:
    case IrOpcode::FloatIsFinite:
    case IrOpcode::FloatIsInfinity:
        if (type(instruction.result) != ValueType::Bool || !isFloatingType(type(instruction.first)))
        {
            return mismatch();
        }
        break;
    case IrOpcode::FloatTryFromIntegerExact:
        if (type(instruction.result) != ValueType::Bool || !isIntegerType(type(instruction.first)) ||
            program.registerEnumType(instruction.first) != kInvalidIrEnumId ||
            type(instruction.second) != ValueType::Reference ||
            instruction.referenceType >= program.referenceTypeCount() ||
            program.registerReferenceType(instruction.second) != instruction.referenceType ||
            program.referenceType(instruction.referenceType).readOnly ||
            !isFloatingType(program.referenceType(instruction.referenceType).target.type))
        {
            return mismatch();
        }
        break;
    case IrOpcode::ConcatString:
        if (type(instruction.result) != ValueType::String || type(instruction.first) != ValueType::String ||
            type(instruction.second) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case IrOpcode::StringContains:
    case IrOpcode::StringStartsWith:
    case IrOpcode::StringEndsWith:
        if (type(instruction.result) != ValueType::Bool || type(instruction.first) != ValueType::String ||
            type(instruction.second) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case IrOpcode::StringTrim:
    case IrOpcode::StringTrimStart:
    case IrOpcode::StringTrimEnd:
    case IrOpcode::StringToUpper:
    case IrOpcode::StringToLower:
    case IrOpcode::UnicodeNormalizeNfc:
    case IrOpcode::UnicodeNormalizeNfd:
        if (type(instruction.result) != ValueType::String || type(instruction.first) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case IrOpcode::UnicodeIsNormalizedNfc:
    case IrOpcode::UnicodeIsNormalizedNfd:
        if (type(instruction.result) != ValueType::Bool || type(instruction.first) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case IrOpcode::MakeStringBytesView:
        if (type(instruction.result) != ValueType::StringBytesView || type(instruction.first) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case IrOpcode::MakeStringCodepointsView:
    case IrOpcode::MakeStringGraphemesView:
        if (type(instruction.result) != (instruction.opcode == IrOpcode::MakeStringGraphemesView
                                             ? ValueType::StringGraphemesView
                                             : ValueType::StringCodepointsView) ||
            type(instruction.first) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case IrOpcode::StringViewLength:
        if (type(instruction.result) != ValueType::U64 || (!isStringViewType(type(instruction.first))))
        {
            return mismatch();
        }
        break;
    case IrOpcode::StringViewIndex:
        if ((!isStringViewType(type(instruction.first))) || !isIntegerType(type(instruction.second)) ||
            program.registerEnumType(instruction.second) != kInvalidIrEnumId ||
            type(instruction.result) != (type(instruction.first) == ValueType::StringBytesView       ? ValueType::U8
                                         : type(instruction.first) == ValueType::StringGraphemesView ? ValueType::String
                                                                                                     : ValueType::Char))
        {
            return mismatch();
        }
        break;
    case IrOpcode::EqualI32:
    case IrOpcode::NotEqualI32:
    case IrOpcode::LessI32:
    case IrOpcode::LessEqualI32:
    case IrOpcode::GreaterI32:
    case IrOpcode::GreaterEqualI32:
        if (type(instruction.result) != ValueType::Bool || !isIntegerType(type(instruction.first)) ||
            !program.registerTypesMatch(instruction.first, instruction.second))
        {
            return mismatch();
        }
        break;
    case IrOpcode::LessFloat:
    case IrOpcode::LessEqualFloat:
    case IrOpcode::GreaterFloat:
    case IrOpcode::GreaterEqualFloat:
        if (type(instruction.result) != ValueType::Bool || !isFloatingType(type(instruction.first)) ||
            !program.registerTypesMatch(instruction.first, instruction.second))
        {
            return mismatch();
        }
        break;
    case IrOpcode::EqualBool:
    case IrOpcode::NotEqualBool:
        if (type(instruction.result) != ValueType::Bool || type(instruction.first) != ValueType::Bool ||
            type(instruction.second) != ValueType::Bool)
        {
            return mismatch();
        }
        break;
    case IrOpcode::NotBool:
        if (type(instruction.result) != ValueType::Bool || type(instruction.first) != ValueType::Bool)
        {
            return mismatch();
        }
        break;
    case IrOpcode::JumpIfFalse:
    case IrOpcode::Assert:
        if (type(instruction.first) != ValueType::Bool)
        {
            return mismatch();
        }
        break;
    case IrOpcode::NativeCall:
    {
        const auto& binding = program.nativeBindings()[instruction.callee];
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(instruction.range);
            }
            const auto argument = program.callArgument(instruction.argumentOffset + index);
            if (interop::nativeBorrowedType(binding.parameters[index]))
            {
                const auto reference = program.registerReferenceType(argument);
                if (program.registerType(argument) != ValueType::Reference || reference >= program.referenceTypeCount())
                {
                    return mismatch();
                }
                const auto& target = program.referenceType(reference).target;
                const auto* array =
                    target.arrayType < program.arrayTypeCount() ? &program.arrayType(target.arrayType) : nullptr;
                if (!nativeReferenceMatches(binding.parameters[index], program.referenceType(reference), array))
                {
                    return mismatch();
                }
                continue;
            }
            if (!registerMatches(program, argument, IrTypeMetadata{.type = nativeValueType(binding.parameters[index])}))
            {
                return mismatch();
            }
        }
        if (binding.result == interop::NativeValueType::Void)
        {
            if (instruction.result != kInvalidIrRegister)
            {
                return mismatch();
            }
        }
        else if (!registerMatches(program, instruction.result, IrTypeMetadata{.type = nativeValueType(binding.result)}))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::HostCall:
    {
        const auto& binding = program.hostBindings()[instruction.callee];
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(instruction.range);
            }
            if (!registerMatches(
                    program, program.callArgument(instruction.argumentOffset + index), binding.parameters[index]))
            {
                return mismatch();
            }
        }
        if (binding.result.type == ValueType::Void)
        {
            if (instruction.result != kInvalidIrRegister)
            {
                return mismatch();
            }
        }
        else if (!registerMatches(program, instruction.result, binding.result))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::Call:
    {
        const IrFunction& callee = program.function(instruction.callee);
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(instruction.range);
            }
            if (!program.registerTypesMatch(program.callArgument(instruction.argumentOffset + index),
                                            program.parameterRegister(callee.parameterOffset + index)))
            {
                return mismatch();
            }
        }
        if (callee.returnType == ValueType::Void)
        {
            if (instruction.result != kInvalidIrRegister)
            {
                return mismatch();
            }
        }
        else if (!registerMatches(program,
                                  instruction.result,
                                  IrTypeMetadata{
                                      .type = callee.returnType,
                                      .enumType = callee.returnEnumType,
                                      .structType = callee.returnStructType,
                                      .arrayType = callee.returnArrayType,
                                      .containerType = callee.returnContainerType,
                                  }))
        {
            return mismatch();
        }
        break;
    }
    case IrOpcode::Return:
        if (function.returnType == ValueType::Void || function.kind == FunctionKind::Generator)
        {
            if (instruction.first != kInvalidIrRegister)
            {
                return mismatch();
            }
        }
        else if (!registerMatches(program,
                                  instruction.first,
                                  IrTypeMetadata{
                                      .type = function.returnType,
                                      .enumType = function.returnEnumType,
                                      .structType = function.returnStructType,
                                      .arrayType = function.returnArrayType,
                                      .containerType = function.returnContainerType,
                                  }))
        {
            return mismatch();
        }
        break;
    default:
        break;
    }
    return {};
}

VerificationResult
verifyProgram(const TypedProgram& program, VerificationCancellation& cancellation, const std::stop_token& stop)
{
    if (program.integerOverflowMode() != IntegerOverflowMode::Checked &&
        program.integerOverflowMode() != IntegerOverflowMode::Wrapping)
    {
        return fail({}, "invalid integer overflow mode");
    }
    for (IrStringId id = 0; id < program.stringConstantCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        auto text = program.stringConstant(id);
        while (!text.empty())
        {
            std::size_t count = text.size();
            constexpr std::size_t blockSize = 16384;
            if (cancellation.possible())
            {
                if (count > blockSize)
                {
                    // A scalar starting before the cut can have up to three more UTF-8 bytes.
                    const auto limit = std::min(count, blockSize + 3);
                    count = blockSize;
                    while (count < limit && (static_cast<std::uint8_t>(text[count]) & 0xC0U) == 0x80U)
                    {
                        ++count;
                    }
                }
                if (cancellation.pollBatch(static_cast<std::uint32_t>(count)))
                {
                    return verificationCancelled();
                }
            }
            if (!unicode::isValidUtf8(text.substr(0, count)))
            {
                return fail({}, "invalid UTF-8 string constant");
            }
            text.remove_prefix(count);
        }
    }
    if (program.fieldPathStepCount() > std::numeric_limits<std::uint32_t>::max())
    {
        return fail({}, "field path table exceeds its index range");
    }
    for (std::size_t index = 0; index < program.fieldPathStepCount(); ++index)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const auto& step = program.fieldPathStep(static_cast<std::uint32_t>(index));
        if (step.beginOffset > step.endOffset ||
            (step.sourceId == kInvalidSourceId && (step.beginOffset != 0 || step.endOffset != 0)))
        {
            return fail({}, "field path source range is not canonical");
        }
    }
    if (program.nativeBindings().size() > interop::kMaximumNativeDeclarations)
    {
        return fail({}, "too many native bindings");
    }
    for (const auto& binding : program.nativeBindings())
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        if (const auto valid = interop::validateNativeBinding(binding); !valid)
        {
            interop::detail::propagateNativeBindingFailure(valid.error().kind);
            return fail({}, "invalid native binding metadata");
        }
    }
    if (const auto valid = interop::validateNativeBindingConsistency(program.nativeBindings()); !valid)
    {
        interop::detail::propagateNativeBindingFailure(valid.error().kind);
        return fail({}, "conflicting native binding targets or declarations");
    }
    for (IrEnumId id = 0; id < program.enumTypeCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        auto result = verifyEnumDefinition(program, id, cancellation);
        if (!result)
        {
            return result;
        }
    }

    for (IrStructId id = 0; id < program.structTypeCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const IrStructType& type = program.structType(id);
        if (!interop::validHostObjectType(type.hostObject) ||
            (type.hostObject.kind != interop::HostObjectKind::None && type.fieldCount != 0))
        {
            return fail({}, "opaque host object type has invalid ownership, executor or fields");
        }
        if (!rangeFits(type.fieldOffset, type.fieldCount, program.structFieldTypeCount()))
        {
            return fail({}, "struct type " + std::to_string(id) + " has an out-of-range field slice");
        }
        if (!detail::libraryStructSchemaMatches(
                type.libraryKind,
                type.hostObject,
                type.fieldCount,
                [&](std::size_t index)
                {
                    return program.structFieldType(type.fieldOffset + static_cast<std::uint32_t>(index));
                },
                [&](IrArrayId array) -> const IrArrayType*
                {
                    return array < program.arrayTypeCount() ? &program.arrayType(array) : nullptr;
                },
                [&](IrEnumId enumeration)
                {
                    return enumeration < program.enumTypeCount() ? program.enumType(enumeration).libraryKind
                                                                 : runtime::LibraryEnumKind::None;
                },
                [&](IrStructId structure)
                {
                    return structure < program.structTypeCount() ? program.structType(structure).libraryKind
                                                                 : runtime::LibraryStructKind::None;
                }))
        {
            return fail({}, "struct type has invalid library metadata");
        }
        for (std::uint32_t index = 0; index < type.fieldCount; ++index)
        {
            if (cancellation.poll())
            {
                return verificationCancelled();
            }
            auto result = verifyTypeMetadataWithContext(program,
                                                        program.structFieldType(type.fieldOffset + index),
                                                        [&]
                                                        {
                                                            return "struct type " + std::to_string(id) + " field " +
                                                                   std::to_string(index);
                                                        });
            if (!result)
            {
                return result;
            }
            const ValueType fieldType = program.structFieldType(type.fieldOffset + index).type;
            if (fieldType == ValueType::Reference || isStringViewType(fieldType) ||
                fieldType == ValueType::ContainerCursor)
            {
                return fail({},
                            "struct type " + std::to_string(id) + " field " + std::to_string(index) +
                                " may not store a reference, string view, or private cursor");
            }
        }
    }

    for (IrArrayId id = 0; id < program.arrayTypeCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        auto result = verifyTypeMetadataWithContext(program,
                                                    program.arrayType(id).element,
                                                    [&]
                                                    {
                                                        return "array type " + std::to_string(id) + " element";
                                                    });
        if (!result)
        {
            return result;
        }
        if (program.arrayType(id).element.type == ValueType::Reference)
        {
            return fail({}, "array type " + std::to_string(id) + " may not store reference elements");
        }
        if (program.arrayType(id).dynamic && program.arrayType(id).length != 0)
        {
            return fail({}, "dynamic array type " + std::to_string(id) + " has a nonzero fixed length");
        }
    }
    for (IrContainerId id = 0; id < program.containerTypeCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const IrContainerType& type = program.containerType(id);
        if (!isValidContainerKind(type.kind))
        {
            return fail({}, "container type " + std::to_string(id) + " has an invalid kind");
        }
        if (isMapContainerKind(type.kind))
        {
            if (auto result = verifyTypeMetadataWithContext(program,
                                                            type.key,
                                                            [&]
                                                            {
                                                                return "container type " + std::to_string(id) + " key";
                                                            });
                !result)
            {
                return result;
            }
        }
        else if (type.key != IrTypeMetadata{})
        {
            return fail({}, "container type " + std::to_string(id) + " must have absent key metadata");
        }
        if (auto result = verifyTypeMetadataWithContext(program,
                                                        type.value,
                                                        [&]
                                                        {
                                                            return "container type " + std::to_string(id) + " value";
                                                        });
            !result)
        {
            return result;
        }
        if (isMapContainerKind(type.kind) || isSetContainerKind(type.kind))
        {
            const IrTypeMetadata& key = isMapContainerKind(type.kind) ? type.key : type.value;
            if (!isIntegerType(key.type) && key.type != ValueType::Char && key.type != ValueType::String)
            {
                return fail({}, "container type " + std::to_string(id) + " has a forbidden key type");
            }
        }
        if (type.value.type == ValueType::Reference || isStringViewType(type.value.type) ||
            type.value.type == ValueType::DynamicArray || type.value.type == ValueType::Container)
        {
            return fail({}, "container type " + std::to_string(id) + " has a forbidden direct value type");
        }
    }
    for (IrReferenceId id = 0; id < program.referenceTypeCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        auto result = verifyTypeMetadataWithContext(program,
                                                    program.referenceType(id).target,
                                                    [&]
                                                    {
                                                        return "reference type " + std::to_string(id) + " target";
                                                    });
        if (!result)
        {
            return result;
        }
        if (program.referenceType(id).target.type == ValueType::Reference)
        {
            return fail({}, "reference type " + std::to_string(id) + " may not target another reference");
        }
    }

    if (auto layouts = verifyFiniteValueLayouts(program, cancellation); !layouts)
    {
        return layouts;
    }

    for (IrRegister reg = 0; reg < program.registerCount(); ++reg)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        auto result = verifyTypeMetadataWithContext(
            program,
            program.registerMetadata(reg),
            [&]
            {
                return "register " + std::to_string(reg);
            },
            true);
        if (!result)
        {
            return result;
        }
    }
    for (IrGlobalId global = 0; global < program.globalCount(); ++global)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        auto result = verifyStoredType(program,
                                       program.globalType(global),
                                       program.globalEnumType(global),
                                       program.globalStructType(global),
                                       program.globalArrayType(global),
                                       program.globalContainerType(global),
                                       program.globalReferenceType(global),
                                       [&]
                                       {
                                           return "global " + std::to_string(global);
                                       });
        if (!result)
        {
            return result;
        }
        if (program.globalType(global) == ValueType::Reference)
        {
            return fail({}, "global " + std::to_string(global) + " may not store a reference");
        }
    }

    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    auto linkMetadataResult = verifyLinkMetadata(program, cancellation);
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (!linkMetadataResult)
    {
        return linkMetadataResult;
    }

    if (program.hostBindings().size() > 65536)
    {
        return fail({}, "too many host imports");
    }
    std::unordered_set<std::string_view> hostKeys;
    const auto nominal = [&](std::string_view token, const IrTypeMetadata& type)
    {
        const auto matches = [&](std::uint32_t module, std::string_view name, std::string_view provider = {})
        {
            if (module >= program.linkModuleCount())
            {
                return false;
            }
            const auto& identity = program.linkModule(module);
            return interop::hostNominalMatches(
                token, provider.empty() ? identity.provider : provider, identity.name, name);
        };
        if (type.enumType != kInvalidIrEnumId)
        {
            for (std::size_t index = 0; index < program.linkEnumCount(); ++index)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                const auto& link = program.linkEnum(index);
                if (link.type == type.enumType)
                {
                    return link.isGlobal && matches(link.module, link.name);
                }
            }
        }
        if (type.type == ValueType::Struct)
        {
            for (std::size_t index = 0; index < program.linkStructCount(); ++index)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                const auto& link = program.linkStruct(index);
                if (link.type == type.structType)
                {
                    return link.isGlobal && matches(link.module, link.name, link.provider);
                }
            }
        }
        return false;
    };
    for (const auto& binding : program.hostBindings())
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        if (!interop::isCanonicalHostProvider(binding.provider) ||
            !interop::supportsHostEffects(binding.executor, binding.effects))
        {
            return fail({}, "host import has invalid or unsupported provider/effect metadata");
        }
        auto signature = interop::parseHostSignature(binding.signature);
        if (!signature)
        {
            if (signature.error() == interop::HostSignatureError::OutOfMemory)
            {
                throw std::bad_alloc{};
            }
            return fail({}, "host import has invalid canonical signature");
        }
        const auto key = std::string_view(binding.signature).substr(0, binding.signature.find(")->") + 1);
        if (!hostKeys.insert(key).second)
        {
            return fail({}, "duplicate host import key");
        }
        for (const auto& parameter : binding.parameters)
        {
            if (cancellation.poll())
            {
                return verificationCancelled();
            }
            if (auto checked = verifyTypeMetadata(program, parameter, "host parameter"); !checked)
            {
                return checked;
            }
        }
        if (binding.result.type != ValueType::Void)
        {
            if (auto checked = verifyTypeMetadata(program, binding.result, "host result"); !checked)
            {
                return checked;
            }
        }
        const bool matching = interop::hostBindingMatches(*signature, binding, program, nominal);
        if (cancellation.requested())
        {
            return verificationCancelled();
        }
        if (!matching)
        {
            return fail({}, "host import signature does not match its exact resolved types");
        }
    }

    auto ownership = runtime::HostOwnershipTypes::build(program, std::pmr::new_delete_resource());
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (!ownership)
    {
        switch (ownership.error().kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            throw std::bad_alloc{};
        case runtime::OperationFailureKind::ResourceLimit:
            throw std::length_error(ownership.error().message);
        default:
            return fail({}, ownership.error().message);
        }
    }
    constexpr std::uint8_t kRegisterOwned = 1, kRegisterParameter = 2, kRegisterDebugVariable = 4;
    std::vector<std::uint8_t> blockSeen(program.blockCount(), 0);
    std::vector<std::uint8_t> registerFlags(program.registerCount(), 0);
    std::vector<std::uint8_t> instructionSeen(program.instructionCount(), 0);
    std::size_t claimedBlocks = 0, claimedRegisters = 0, claimedInstructions = 0;

    for (IrFunctionId functionId = 0; functionId < program.functionCount(); ++functionId)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const IrFunction& function = program.function(functionId);
        if (!validValueType(function.returnType) || function.returnType == ValueType::Invalid)
        {
            return fail(function.range, "function " + std::to_string(functionId) + " has an invalid return type");
        }
        if (function.blockCount == 0 || function.firstBlock == kInvalidIrBlockId ||
            !rangeFits(function.firstBlock, function.blockCount, program.blockCount()))
        {
            return fail(function.range, "function " + std::to_string(functionId) + " has an invalid block range");
        }
        if (function.entryBlock < function.firstBlock ||
            function.entryBlock >= function.firstBlock + function.blockCount)
        {
            return fail(function.range,
                        "function " + std::to_string(functionId) + " has an entry block outside its block range");
        }
        if (function.firstRegister == kInvalidIrRegister ||
            !rangeFits(function.firstRegister, function.registerCount, program.registerCount()))
        {
            return fail(function.range, "function " + std::to_string(functionId) + " has an invalid register range");
        }
        if (!rangeFits(function.parameterOffset, function.parameterCount, program.parameterRegisterCount()))
        {
            return fail(function.range,
                        "function " + std::to_string(functionId) + " has an out-of-range parameter slice");
        }

        if (function.returnType == ValueType::Void &&
            (function.returnEnumType != kInvalidIrEnumId || function.returnStructType != kInvalidIrStructId ||
             function.returnArrayType != kInvalidIrArrayId || function.returnContainerType != kInvalidIrContainerId))
        {
            return fail(function.range,
                        "function " + std::to_string(functionId) + " has nominal metadata on a void return type");
        }
        if (function.returnType != ValueType::Void)
        {
            auto result = verifyStoredType(program,
                                           function.returnType,
                                           function.returnEnumType,
                                           function.returnStructType,
                                           function.returnArrayType,
                                           function.returnContainerType,
                                           kInvalidIrReferenceId,
                                           [&]
                                           {
                                               return "function " + std::to_string(functionId) + " return type";
                                           });
            if (!result)
            {
                return result;
            }
        }

        claimedRegisters += function.registerCount;
        claimedBlocks += function.blockCount;
        const std::uint64_t registerEnd = static_cast<std::uint64_t>(function.firstRegister) + function.registerCount;
        for (IrRegister reg = function.firstRegister; reg < registerEnd; ++reg)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(function.range);
            }
            if (registerFlags[reg] != 0)
            {
                return fail(function.range, "function register ranges overlap");
            }
            registerFlags[reg] = kRegisterOwned;
        }
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(function.range);
            }
            const IrRegister reg = program.parameterRegister(function.parameterOffset + index);
            if (reg < function.firstRegister || reg >= registerEnd)
            {
                return fail(function.range,
                            "function " + std::to_string(functionId) + " has a parameter outside its register range");
            }
            if ((registerFlags[reg] & kRegisterParameter) != 0)
            {
                return fail(function.range, "a register is listed as a parameter more than once");
            }
            if (program.registerType(reg) == ValueType::ContainerCursor)
            {
                return fail(function.range, "private container cursor cannot be a function parameter");
            }
            registerFlags[reg] |= kRegisterParameter;
        }

        const std::uint64_t blockEnd = static_cast<std::uint64_t>(function.firstBlock) + function.blockCount;
        for (IrBlockId blockId = function.firstBlock; blockId < blockEnd; ++blockId)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(function.range);
            }
            if (blockSeen[blockId] != 0)
            {
                return fail(function.range, "function block ranges overlap");
            }
            blockSeen[blockId] = 1;

            const IrBlock& block = program.block(blockId);
            const bool empty = block.firstInstruction == kInvalidIrInstructionId;
            if (empty != (block.lastInstruction == kInvalidIrInstructionId))
            {
                return fail(function.range,
                            "block " + std::to_string(blockId) + " has inconsistent instruction endpoints");
            }

            IrInstructionId instructionId = block.firstInstruction;
            IrInstructionId lastSeen = kInvalidIrInstructionId;
            std::size_t visited = 0;
            while (instructionId != kInvalidIrInstructionId)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(function.range);
                }
                if (instructionId >= program.instructionCount())
                {
                    return fail(function.range,
                                "block " + std::to_string(blockId) + " references an invalid instruction");
                }
                if (++visited > program.instructionCount())
                {
                    return fail(function.range, "block " + std::to_string(blockId) + " contains an instruction cycle");
                }
                if (instructionSeen[instructionId] != 0)
                {
                    return fail(function.range, "an instruction belongs to multiple blocks");
                }
                instructionSeen[instructionId] = 1;

                const IrInstruction& instruction = program.instruction(instructionId);
                if (instruction.opcode >= IrOpcode::Count)
                {
                    return fail(instruction.range, "instruction has an invalid opcode");
                }

                const IrRegister operands[] = {
                    instruction.result,
                    instruction.first,
                    instruction.second,
                    instruction.third,
                };
                for (const IrRegister reg : operands)
                {
                    if (reg != kInvalidIrRegister && (reg < function.firstRegister || reg >= registerEnd))
                    {
                        return fail(instruction.range,
                                    "instruction references a register "
                                    "outside its function");
                    }
                }
                if (instruction.stringConstant != kInvalidIrStringId &&
                    instruction.stringConstant >= program.stringConstantCount())
                {
                    return fail(instruction.range,
                                "instruction references an invalid "
                                "string constant");
                }
                if (instruction.enumType != kInvalidIrEnumId && instruction.enumType >= program.enumTypeCount())
                {
                    return fail(instruction.range, "instruction references an invalid enum type");
                }
                if (instruction.structType != kInvalidIrStructId && instruction.structType >= program.structTypeCount())
                {
                    return fail(instruction.range, "instruction references an invalid struct type");
                }
                if (instruction.arrayType != kInvalidIrArrayId && instruction.arrayType >= program.arrayTypeCount())
                {
                    return fail(instruction.range, "instruction references an invalid array type");
                }
                if (instruction.containerType != kInvalidIrContainerId &&
                    instruction.containerType >= program.containerTypeCount())
                {
                    return fail(instruction.range, "instruction references an invalid map type");
                }
                if (instruction.referenceType != kInvalidIrReferenceId &&
                    instruction.referenceType >= program.referenceTypeCount())
                {
                    return fail(instruction.range,
                                "instruction references an invalid "
                                "reference type");
                }
                if (instruction.global != kInvalidIrGlobalId && instruction.global >= program.globalCount())
                {
                    return fail(instruction.range, "instruction references an invalid global");
                }

                if (instruction.opcode == IrOpcode::Jump || instruction.opcode == IrOpcode::JumpIfFalse)
                {
                    if (instruction.target < function.firstBlock || instruction.target >= blockEnd)
                    {
                        return fail(instruction.range, "branch target is outside its function");
                    }
                }
                if (instruction.opcode == IrOpcode::NativeCall)
                {
                    if (instruction.callee >= program.nativeBindings().size() ||
                        instruction.argumentCount != program.nativeBindings()[instruction.callee].parameters.size())
                    {
                        return fail(instruction.range, "native call binding index or arity is invalid");
                    }
                }
                if (instruction.opcode == IrOpcode::HostCall)
                {
                    if (instruction.callee >= program.hostBindings().size() ||
                        instruction.argumentCount != program.hostBindings()[instruction.callee].parameters.size())
                    {
                        return fail(instruction.range, "host call binding index or arity is invalid");
                    }
                }
                if (instruction.opcode == IrOpcode::Call)
                {
                    if (instruction.callee >= program.functionCount())
                    {
                        return fail(instruction.range, "call references an invalid function");
                    }
                    if (instruction.argumentCount != program.function(instruction.callee).parameterCount)
                    {
                        return fail(instruction.range, "call argument count does not match callee");
                    }
                }
                if (instruction.opcode == IrOpcode::FloatApproxEqual && instruction.argumentCount != 4)
                {
                    return fail(instruction.range, "approxEqual requires four floating operands");
                }
                if (instruction.opcode == IrOpcode::LibraryCall)
                {
                    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
                    if (!signature || instruction.argumentCount != signature->argumentCount)
                    {
                        return fail(instruction.range, "library operation or argument count is invalid");
                    }
                }
                if (instruction.opcode == IrOpcode::ConcatStrings &&
                    (instruction.argumentCount == 0 || instruction.argumentCount > kMaxStringConcatParts))
                {
                    return fail(instruction.range, "string batch has invalid operand count");
                }
                switch (instruction.opcode)
                {
                case IrOpcode::Call:
                case IrOpcode::NativeCall:
                case IrOpcode::HostCall:
                case IrOpcode::ConcatStrings:
                case IrOpcode::FloatApproxEqual:
                case IrOpcode::LibraryCall:
                case IrOpcode::MakeStruct:
                case IrOpcode::MakeArray:
                case IrOpcode::MakeMap:
                case IrOpcode::MakeContainer:
                case IrOpcode::ContainerCall:
                    if (!rangeFits(instruction.argumentOffset, instruction.argumentCount, program.callArgumentCount()))
                    {
                        return fail(instruction.range, "instruction has an out-of-range argument slice");
                    }
                    for (const IrRegister reg :
                         program.callArguments().subspan(instruction.argumentOffset, instruction.argumentCount))
                    {
                        if (cancellation.poll())
                        {
                            return verificationCancelled(instruction.range);
                        }
                        if (reg < function.firstRegister || reg >= registerEnd)
                        {
                            return fail(instruction.range,
                                        "instruction argument references a "
                                        "register outside its function");
                        }
                    }
                    break;
                default:
                    break;
                }
                if ((instruction.opcode == IrOpcode::LoadStructField ||
                     instruction.opcode == IrOpcode::StoreStructField) &&
                    (instruction.structType == kInvalidIrStructId ||
                     instruction.fieldIndex >= program.structType(instruction.structType).fieldCount))
                {
                    return fail(instruction.range, "struct field index is out of range");
                }

                auto typeResult = verifyScalarInstructionTypes(program, function, instruction, cancellation);
                if (!typeResult)
                {
                    return typeResult;
                }
                auto concurrencyResult =
                    detail::verifyConcurrencyInstruction(program, functionId, instruction, cancellation);
                if (!concurrencyResult)
                {
                    return concurrencyResult;
                }

                if (isTerminator(instruction.opcode) && instruction.next != kInvalidIrInstructionId)
                {
                    return fail(instruction.range, "instruction follows an unconditional terminator");
                }
                lastSeen = instructionId;
                instructionId = instruction.next;
            }
            claimedInstructions += visited;
            if (lastSeen != block.lastInstruction)
            {
                return fail(function.range,
                            "block " + std::to_string(blockId) + " has an inconsistent last instruction");
            }
            if (!empty)
            {
                const bool terminated = isTerminator(program.instruction(block.lastInstruction).opcode);
                if (block.terminated != terminated)
                {
                    return fail(function.range,
                                "block " + std::to_string(blockId) + " has an inconsistent termination flag");
                }
            }
        }

        if (program.block(function.entryBlock).firstInstruction == kInvalidIrInstructionId)
        {
            return fail(function.range, "function entry block contains no instruction");
        }

        auto initializationResult = verifyFunctionInitialization(program, function, *ownership, cancellation);
        if (!initializationResult)
        {
            return initializationResult;
        }
    }

    for (std::size_t index = 0; index < program.debugVariableCount(); ++index)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const IrDebugVariable& variable = program.debugVariable(index);
        const auto context = [&]
        {
            return "debug variable " + std::to_string(index);
        };
        if (variable.name.empty())
        {
            return fail(variable.range, context() + " has an empty name");
        }
        if (variable.reg >= program.registerCount())
        {
            return fail(variable.range, context() + " references an invalid register");
        }

        auto typeResult = verifyTypeMetadataWithContext(program, variable.type, context);
        if (!typeResult)
        {
            return typeResult;
        }
        if (!registerMatches(program, variable.reg, variable.type))
        {
            return fail(variable.range, context() + " type does not match its register");
        }
        if ((registerFlags[variable.reg] & kRegisterDebugVariable) != 0)
        {
            return fail(variable.range, "multiple debug variables reference the same register");
        }
        registerFlags[variable.reg] |= kRegisterDebugVariable;

        const bool isParameter = (registerFlags[variable.reg] & kRegisterParameter) != 0;
        if (variable.parameter != isParameter)
        {
            return fail(variable.range, context() + " has an inconsistent parameter flag");
        }
    }

    // Each claim above is in range and unique, so equal cardinality proves full coverage.
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (claimedBlocks != blockSeen.size())
    {
        return fail({}, "Typed IR contains an unowned block");
    }
    if (claimedRegisters != registerFlags.size())
    {
        return fail({}, "Typed IR contains an unowned register");
    }
    if (claimedInstructions != instructionSeen.size())
    {
        return fail({}, "Typed IR contains an unowned instruction");
    }
    if (auto result = detail::verifyConcurrencyProgram(program, stop); !result)
    {
        return result;
    }
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (auto result = detail::verifyReferenceArguments(program, stop); !result)
    {
        return result;
    }
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (auto result = detail::verifySuspensionMetadata(program, stop); !result)
    {
        return result;
    }
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (auto result = detail::verifyHostDestinations(program, *ownership, stop); !result)
    {
        return result;
    }
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (auto result = detail::verifyGlobalBorrowReferences(program, *ownership, stop); !result)
    {
        return result;
    }
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    return detail::verifyLocalBorrows(program, *ownership, stop);
}

} // namespace

bool detail::VerificationCancellation::checkpoint() noexcept
{
    remaining_ = kPollInterval;
    return requested();
}

std::expected<void, TypedIRVerificationError> verifyTypedProgram(const TypedProgram& program, std::stop_token stop)
{
    detail::VerificationCancellation cancellation(stop);
    if (cancellation.requested())
    {
        return detail::verificationCancelled();
    }
    auto result = verifyProgram(program, cancellation, stop);
    if (cancellation.requested())
    {
        return detail::verificationCancelled();
    }
    return result;
}

} // namespace litrity
