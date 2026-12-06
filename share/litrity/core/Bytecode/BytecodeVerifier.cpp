#include "Compiler/LocalBorrowVerification.h"
#include "Compiler/ContainerVerification.h"
#include "Compiler/LibraryCallValidation.h"
#include "Compiler/LibraryTypeValidation.h"
#include "Compiler/TypeMetadataValidation.h"
#include "Compiler/ReferenceArgumentVerification.h"
#include "Runtime/OperationFailure.h"
#include "Runtime/HostOwnership.h"
#include "Runtime/ReferenceOrigins.h"
#include "Compiler/NativeTypes.h"
#include "Interop/NativeBindingFailure.h"
#include "Compiler/GlobalBorrowVerification.h"
#include "Compiler/HostDestinationVerification.h"
#include "Bytecode/BytecodeVerifier.h"
#include "Bytecode/ConcurrencyVerification.h"
#include "Bytecode/SuspensionVerification.h"
#include "Bytecode/BytecodePublicMetadata.h"

#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace litrity
{

namespace
{

using detail::VerificationResult;
using detail::VerificationBudget;
using detail::fail;
using detail::resourceLimit;
using detail::consumeWork;
using detail::requireScratch;
using detail::checkedAdd;
using detail::checkedMultiply;
using detail::addStorage;
using detail::rangeFits;

using detail::validValueType;
using detail::ordinaryEnumValueFits;
using detail::flagsValueFits;

// Keep diagnostic-only text construction off successful untrusted table walks.
struct VerificationContext
{
    std::string_view kind;
    std::uint64_t index;
    std::string_view role;
    std::optional<std::uint64_t> roleIndex;

    [[nodiscard]] std::string text() const
    {
        std::string result(kind);
        result += ' ';
        result += std::to_string(index);
        if (!role.empty())
        {
            result += ' ';
            result += role;
        }
        if (roleIndex)
        {
            result += ' ';
            result += std::to_string(*roleIndex);
        }
        return result;
    }
};

VerificationResult verifyMetadata(const BytecodeProgram& program,
                                  const IrTypeMetadata& metadata,
                                  VerificationContext context,
                                  bool allowCursor = false)
{
    if (!allowCursor && metadata.type == ValueType::ContainerCursor)
    {
        return fail({}, context.text() + " may not store a private container cursor");
    }
    if (!validValueType(metadata.type) || metadata.type == ValueType::Invalid || metadata.type == ValueType::Void)
    {
        return fail({}, context.text() + " has an invalid value type");
    }
    if (metadata.enumType != kInvalidIrEnumId && metadata.enumType >= program.enumTypes.size())
    {
        return fail({}, context.text() + " references an invalid enum type");
    }
    if (metadata.enumType != kInvalidIrEnumId && program.enumTypes[metadata.enumType].underlyingType != metadata.type)
    {
        return fail({}, context.text() + " has enum metadata with a mismatched underlying type");
    }
    if (metadata.structType != kInvalidIrStructId && metadata.structType >= program.structTypes.size())
    {
        return fail({}, context.text() + " references an invalid struct type");
    }
    if (metadata.arrayType != kInvalidIrArrayId && metadata.arrayType >= program.arrayTypes.size())
    {
        return fail({}, context.text() + " references an invalid array type");
    }
    if (metadata.containerType != kInvalidIrContainerId && metadata.containerType >= program.containerTypes.size())
    {
        return fail({}, context.text() + " references an invalid map type");
    }
    if (metadata.referenceType != kInvalidIrReferenceId && metadata.referenceType >= program.referenceTypes.size())
    {
        return fail({}, context.text() + " references an invalid reference type");
    }

    if (const auto* message = detail::typeMetadataShapeError(metadata))
    {
        return fail({}, context.text() + message);
    }
    // Typed IR checks this before sidecar bounds; bytecode keeps its diagnostic
    // after the shape check. Do not duplicate the integer check in the shared rule.
    if (metadata.enumType != kInvalidIrEnumId && !isIntegerType(metadata.type))
    {
        return fail({}, context.text() + " has enum metadata on a non-integer type");
    }
    if ((metadata.type == ValueType::FixedArray || metadata.type == ValueType::DynamicArray) &&
        program.arrayTypes[metadata.arrayType].dynamic != (metadata.type == ValueType::DynamicArray))
    {
        return fail({}, context.text() + " has array metadata with mismatched storage kind");
    }
    return {};
}

VerificationResult verifyStoredType(const BytecodeProgram& program,
                                    ValueType type,
                                    IrEnumId enumType,
                                    IrStructId structType,
                                    IrArrayId arrayType,
                                    IrContainerId containerType,
                                    IrReferenceId referenceType,
                                    VerificationContext context,
                                    bool allowCursor = false)
{
    return verifyMetadata(program,
                          IrTypeMetadata{
                              .type = type,
                              .enumType = enumType,
                              .structType = structType,
                              .arrayType = arrayType,
                              .containerType = containerType,
                              .referenceType = referenceType,
                          },
                          context,
                          allowCursor);
}

bool registerMatches(const BytecodeProgram& program, IrRegister reg, const IrTypeMetadata& metadata) noexcept
{
    return reg < program.registerTypes.size() && program.registerTypes[reg] == metadata.type &&
           program.registerEnumTypes[reg] == metadata.enumType &&
           program.registerStructTypes[reg] == metadata.structType &&
           program.registerArrayTypes[reg] == metadata.arrayType &&
           program.registerContainerTypes[reg] == metadata.containerType &&
           program.registerReferenceTypes[reg] == metadata.referenceType;
}

bool registersMatch(const BytecodeProgram& program, IrRegister left, IrRegister right) noexcept
{
    return left < program.registerTypes.size() && right < program.registerTypes.size() &&
           program.registerTypes[left] == program.registerTypes[right] &&
           program.registerEnumTypes[left] == program.registerEnumTypes[right] &&
           program.registerStructTypes[left] == program.registerStructTypes[right] &&
           program.registerArrayTypes[left] == program.registerArrayTypes[right] &&
           program.registerContainerTypes[left] == program.registerContainerTypes[right] &&
           program.registerReferenceTypes[left] == program.registerReferenceTypes[right];
}

VerificationResult verifyEnumDefinition(const BytecodeEnumType& type, IrEnumId id, VerificationBudget& budget)
{
    const VerificationContext context{"enum type", id};
    if (auto work = consumeWork(budget, 1); !work)
    {
        return work;
    }
    if (!isIntegerType(type.underlyingType))
    {
        return fail({}, context.text() + " does not have an integer underlying type");
    }
    if (type.values.empty())
    {
        return fail({}, context.text() + " has no members");
    }

    if (!detail::libraryEnumSchemaMatches(type.libraryKind,
                                          type.underlyingType,
                                          type.isFlags,
                                          type.knownBits,
                                          type.values.size(),
                                          [&](std::size_t index)
                                          {
                                              return type.values[index];
                                          }))
    {
        return fail({}, context.text() + " has invalid library enum metadata");
    }

    if (!type.isFlags)
    {
        if (type.knownBits != 0)
        {
            return fail({}, context.text() + " has flags metadata on an ordinary enum");
        }
        std::uint64_t scratchBytes = 0;
        if (!addStorage<std::uint64_t>(type.values.size(), scratchBytes))
        {
            return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
        }
        if (auto scratch = requireScratch(budget, scratchBytes); !scratch)
        {
            return scratch;
        }
        std::pmr::vector<std::uint64_t> orderedValues(type.values.begin(), type.values.end(), budget.resource());
        for (std::size_t width = type.values.size(); width > 1; width = (width + 1) / 2)
        {
            if (auto work = consumeWork(budget, type.values.size()); !work)
            {
                return work;
            }
        }
        std::sort(orderedValues.begin(), orderedValues.end());
        if (std::adjacent_find(orderedValues.begin(), orderedValues.end()) != orderedValues.end())
        {
            return fail({}, context.text() + " contains duplicate member values");
        }
        if (auto work = consumeWork(budget, type.values.size()); !work)
        {
            return work;
        }
        for (const std::uint64_t value : type.values)
        {
            if (!ordinaryEnumValueFits(type.underlyingType, value))
            {
                return fail({}, context.text() + " contains a member outside its underlying type");
            }
        }
        return {};
    }

    if (!flagsValueFits(type.underlyingType, type.knownBits))
    {
        return fail({}, context.text() + " has known bits outside its underlying type");
    }

    std::uint64_t reconstructedKnownBits = 0;
    if (auto work = consumeWork(budget, type.values.size()); !work)
    {
        return work;
    }
    for (const std::uint64_t value : type.values)
    {
        if (!flagsValueFits(type.underlyingType, value))
        {
            return fail({}, context.text() + " contains a member outside its underlying type");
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
            return fail({}, context.text() + " contains a composite member with an unknown bit");
        }
    }
    if (reconstructedKnownBits != type.knownBits)
    {
        return fail({}, context.text() + " has inconsistent known-bits metadata");
    }
    return {};
}

struct LayoutVisit
{
    std::uint8_t kind = 0;
    std::size_t id = 0;
    std::size_t nextEdge = 0;
};

VerificationResult verifyFiniteValueLayouts(const BytecodeProgram& program, VerificationBudget& budget)
{
    std::uint64_t scratchBytes = 0;
    std::uint64_t aggregateCount = program.structTypes.size();
    if (!checkedAdd(aggregateCount, program.arrayTypes.size()) ||
        !checkedAdd(aggregateCount, program.containerTypes.size()) ||
        aggregateCount > std::numeric_limits<std::size_t>::max() ||
        !addStorage<std::uint8_t>(program.structTypes.size(), scratchBytes) ||
        !addStorage<std::uint8_t>(program.arrayTypes.size(), scratchBytes) ||
        !addStorage<std::uint8_t>(program.containerTypes.size(), scratchBytes) ||
        !addStorage<LayoutVisit>(aggregateCount, scratchBytes))
    {
        return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
    }
    if (auto scratch = requireScratch(budget, scratchBytes); !scratch)
    {
        return scratch;
    }

    std::pmr::vector<std::uint8_t> structStates(program.structTypes.size(), 0, budget.resource());
    std::pmr::vector<std::uint8_t> arrayStates(program.arrayTypes.size(), 0, budget.resource());
    std::pmr::vector<std::uint8_t> containerStates(program.containerTypes.size(), 0, budget.resource());
    // MSVC's checked-iterator vector default constructor is noexcept while it
    // allocates a debug proxy. Use the throwing size constructor so allocation
    // failure reaches the verifier's outer containment boundary.
    std::pmr::vector<LayoutVisit> stack(static_cast<std::size_t>(aggregateCount), budget.resource());
    stack.clear();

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
        if (auto work = consumeWork(budget, 1); !work)
        {
            return work;
        }
        push(rootKind, rootId);
        while (!stack.empty())
        {
            if (auto work = consumeWork(budget, 1); !work)
            {
                return work;
            }
            LayoutVisit& current = stack.back();
            const IrTypeMetadata* edge = nullptr;
            if (current.kind == 1)
            {
                const BytecodeArrayType& array = program.arrayTypes[current.id];
                if (current.nextEdge++ == 0)
                {
                    edge = &array.element;
                }
            }
            else if (current.kind == 2)
            {
                const auto& container = program.containerTypes[current.id];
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
                const auto& fields = program.structTypes[current.id].fields;
                if (current.nextEdge < fields.size())
                {
                    edge = &fields[current.nextEdge++];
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

    for (std::size_t id = 0; id < program.structTypes.size(); ++id)
    {
        auto result = visitFrom(0, id);
        if (!result)
        {
            return result;
        }
    }
    for (std::size_t id = 0; id < program.arrayTypes.size(); ++id)
    {
        auto result = visitFrom(1, id);
        if (!result)
        {
            return result;
        }
    }
    for (std::size_t id = 0; id < program.containerTypes.size(); ++id)
    {
        auto result = visitFrom(2, id);
        if (!result)
        {
            return result;
        }
    }
    return {};
}

std::uint64_t decimalDigits(std::uint64_t value) noexcept
{
    std::uint64_t digits = 1;
    while (value >= 10)
    {
        value /= 10;
        ++digits;
    }
    return digits;
}

bool signatureHeadComponentScratch(std::string_view signature, std::uint64_t& scratchBytes) noexcept
{
    scratchBytes = 0;
    const std::size_t separator = signature.find("::");
    const std::size_t open = signature.find('(', separator == std::string_view::npos ? 0 : separator + 2);
    if (separator == std::string_view::npos || open == std::string_view::npos || separator == 0 ||
        open <= separator + 2 || signature.find("::", separator + 2) != std::string_view::npos)
    {
        return true;
    }

    const std::string_view callable = signature.substr(separator + 2, open - separator - 2);
    const std::size_t dot = callable.find('.');
    if (dot != std::string_view::npos && callable.find('.', dot + 1) != std::string_view::npos)
    {
        return true;
    }

    std::uint64_t componentCount = 1;
    for (const char byte : signature.substr(0, separator))
    {
        if (byte == '.' && !checkedAdd(componentCount, 1U))
        {
            return false;
        }
    }
    return checkedMultiply(componentCount, sizeof(std::string_view), scratchBytes);
}

struct PublicMetadataEstimate
{
    std::uint64_t usedNominals = 0;
    std::uint64_t maximumTypeScratch = 0;
    std::uint64_t maximumRebuiltSignature = 0;
    std::uint64_t maximumComponentScratch = 0;
};

VerificationResult estimatePublicTypeResources(const BytecodeProgram& program,
                                               const IrTypeMetadata& type,
                                               VerificationBudget& budget,
                                               PublicMetadataEstimate& estimate,
                                               std::uint64_t& tokenBytes,
                                               std::uint64_t& peakBytes,
                                               std::uint32_t depth = 0)
{
    tokenBytes = 0;
    peakBytes = 0;
    if (auto work = consumeWork(budget, 1); !work)
    {
        return work;
    }
    if (depth > 128)
    {
        return {};
    }

    const auto nominalToken = [&](BytecodePublicNominalKind firstKind,
                                  BytecodePublicNominalKind secondKind,
                                  std::uint32_t id) -> VerificationResult
    {
        if (auto work = consumeWork(budget, program.publicNominalTypes.size()); !work)
        {
            return work;
        }
        const BytecodePublicNominalType* nominal = nullptr;
        for (const BytecodePublicNominalType& candidate : program.publicNominalTypes)
        {
            if (candidate.typeId == id && (candidate.kind == firstKind || candidate.kind == secondKind))
            {
                nominal = &candidate;
                break;
            }
        }
        if (nominal == nullptr)
        {
            return {};
        }

        std::uint64_t identityWork = nominal->provider.size();
        if (!checkedAdd(identityWork, nominal->module.size()) || !checkedAdd(identityWork, nominal->name.size()))
        {
            return resourceLimit({}, "bytecode verification work size overflows u64");
        }
        if (auto work = consumeWork(budget, identityWork); !work)
        {
            return work;
        }

        std::uint64_t componentCount = 1;
        for (const char byte : nominal->module)
        {
            componentCount += byte == '.' ? 1U : 0U;
        }
        std::uint64_t componentScratch = 0;
        if (!checkedMultiply(componentCount, sizeof(std::string_view), componentScratch))
        {
            return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
        }
        estimate.maximumComponentScratch = std::max(estimate.maximumComponentScratch, componentScratch);

        // Exact nominal tokens contain the identity bytes plus decimal length
        // fields and fixed separators. This upper bound is deliberately a few
        // bytes larger so malformed component spelling is still bounded before
        // the canonical metadata validator rejects it.
        tokenBytes = identityWork;
        std::uint64_t componentTokenBytes = 0;
        if (!checkedMultiply(componentCount, 4U + decimalDigits(nominal->module.size()), componentTokenBytes) ||
            !checkedAdd(tokenBytes, 32U) || !checkedAdd(tokenBytes, decimalDigits(nominal->provider.size())) ||
            !checkedAdd(tokenBytes, decimalDigits(componentCount)) || !checkedAdd(tokenBytes, componentTokenBytes) ||
            !checkedAdd(tokenBytes, decimalDigits(nominal->name.size())))
        {
            return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
        }
        peakBytes = tokenBytes;
        if (!checkedAdd(peakBytes, componentScratch) || !checkedAdd(estimate.usedNominals, 1U))
        {
            return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
        }
        return {};
    };

    if (type.enumType != kInvalidIrEnumId)
    {
        if (type.enumType >= program.enumTypes.size())
        {
            return {};
        }
        const auto kind = program.enumTypes[type.enumType].isFlags ? BytecodePublicNominalKind::FlagsEnum
                                                                   : BytecodePublicNominalKind::Enum;
        return nominalToken(kind, kind, type.enumType);
    }
    if (type.type == ValueType::Struct)
    {
        if (type.structType >= program.structTypes.size())
        {
            return {};
        }
        return nominalToken(BytecodePublicNominalKind::Struct, BytecodePublicNominalKind::Struct, type.structType);
    }
    if (type.type == ValueType::FixedArray || type.type == ValueType::DynamicArray)
    {
        if (type.arrayType >= program.arrayTypes.size())
        {
            return {};
        }
        std::uint64_t childBytes = 0;
        std::uint64_t childPeak = 0;
        auto child = estimatePublicTypeResources(
            program, program.arrayTypes[type.arrayType].element, budget, estimate, childBytes, childPeak, depth + 1);
        if (!child)
        {
            return child;
        }
        tokenBytes = childBytes;
        const std::uint64_t prefix =
            type.type == ValueType::DynamicArray ? 4U : 4U + decimalDigits(program.arrayTypes[type.arrayType].length);
        if (!checkedAdd(tokenBytes, prefix))
        {
            return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
        }
        peakBytes = childBytes;
        if (!checkedAdd(peakBytes, tokenBytes))
        {
            return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
        }
        peakBytes = std::max(peakBytes, childPeak);
        return {};
    }
    if (type.type == ValueType::Container)
    {
        if (type.containerType >= program.containerTypes.size())
        {
            return {};
        }
        std::uint64_t keyBytes = 0;
        std::uint64_t keyPeak = 0;
        const auto& container = program.containerTypes[type.containerType];
        const bool hasKey = isMapContainerKind(container.kind);
        if (hasKey)
        {
            auto key =
                estimatePublicTypeResources(program, container.key, budget, estimate, keyBytes, keyPeak, depth + 1);
            if (!key)
            {
                return key;
            }
        }
        std::uint64_t valueBytes = 0;
        std::uint64_t valuePeak = 0;
        auto value = estimatePublicTypeResources(program,
                                                 program.containerTypes[type.containerType].value,
                                                 budget,
                                                 estimate,
                                                 valueBytes,
                                                 valuePeak,
                                                 depth + 1);
        if (!value)
        {
            return value;
        }
        tokenBytes = container.kind == ContainerKind::FlatMap
                         ? 5U
                         : 4U + decimalDigits(static_cast<std::uint32_t>(container.kind)) + hasKey;
        if (!checkedAdd(tokenBytes, keyBytes) || !checkedAdd(tokenBytes, valueBytes))
        {
            return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
        }
        std::uint64_t valueLivePeak = keyBytes;
        if (!checkedAdd(valueLivePeak, valuePeak))
        {
            return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
        }
        std::uint64_t resultPeak = keyBytes;
        if (!checkedAdd(resultPeak, valueBytes) || !checkedAdd(resultPeak, tokenBytes))
        {
            return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
        }
        peakBytes = std::max({keyPeak, valueLivePeak, resultPeak});
        return {};
    }

    switch (type.type)
    {
    case ValueType::Bool:
    case ValueType::I8:
    case ValueType::U8:
        tokenBytes = 2;
        break;
    case ValueType::I16:
    case ValueType::I32:
    case ValueType::I64:
    case ValueType::U16:
    case ValueType::U32:
    case ValueType::U64:
    case ValueType::F32:
    case ValueType::F64:
    case ValueType::Char:
    case ValueType::String:
        tokenBytes = 3;
        break;
    default:
        tokenBytes = 0;
        break;
    }
    peakBytes = tokenBytes;
    return {};
}

VerificationResult preflightPublicMetadataResources(const BytecodeProgram& program,
                                                    VerificationBudget& budget,
                                                    std::uint64_t persistentScratchBytes)
{
    PublicMetadataEstimate estimate;
    std::uint64_t tableWork = program.publicNominalTypes.size();
    if (!checkedAdd(tableWork, program.publicFunctions.size()))
    {
        return resourceLimit({}, "bytecode verification work size overflows u64");
    }
    for (const BytecodePublicNominalType& nominal : program.publicNominalTypes)
    {
        if (!checkedAdd(tableWork, nominal.provider.size()) || !checkedAdd(tableWork, nominal.module.size()) ||
            !checkedAdd(tableWork, nominal.name.size()) || !checkedAdd(tableWork, nominal.memberNames.size()))
        {
            return resourceLimit({}, "bytecode verification work size overflows u64");
        }
        std::uint64_t components = 1;
        for (const char byte : nominal.module)
        {
            components += byte == '.' ? 1U : 0U;
        }
        std::uint64_t componentScratch = 0;
        if (!checkedMultiply(components, sizeof(std::string_view), componentScratch))
        {
            return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
        }
        estimate.maximumComponentScratch = std::max(estimate.maximumComponentScratch, componentScratch);
        const auto members = static_cast<std::uint64_t>(std::ranges::count(nominal.memberNames, '\0'));
        std::uint64_t memberScratch = 0;
        if (!checkedMultiply(members, sizeof(std::string_view), memberScratch))
        {
            return resourceLimit({}, "public member validation scratch size overflows");
        }
        // Names are compared by exact bytes; bound the worst-case common-prefix
        // sorting work as well as the temporary string-view directory.
        for (auto width = members; width > 1; width = (width + 1) / 2)
        {
            if (!checkedAdd(tableWork, nominal.memberNames.size()))
            {
                return resourceLimit({}, "public member validation work size overflows");
            }
        }
        estimate.maximumComponentScratch = std::max(estimate.maximumComponentScratch, memberScratch);
    }
    if (auto work = consumeWork(budget, tableWork); !work)
    {
        return work;
    }

    for (const BytecodePublicFunction& publicFunction : program.publicFunctions)
    {
        std::uint64_t functionWork = publicFunction.canonicalSignature.size();
        if (!checkedAdd(functionWork, publicFunction.arguments.size()) ||
            !checkedAdd(functionWork, program.publicNominalTypes.size()))
        {
            return resourceLimit({}, "bytecode verification work size overflows u64");
        }
        if (auto work = consumeWork(budget, functionWork); !work)
        {
            return work;
        }

        // Keep the conservative module-view allowance in the private preflight.
        // Head validation now borrows text directly; nominal token construction
        // still materializes component views. This slice preserves limit weights.
        std::uint64_t signatureComponentScratch = 0;
        if (!signatureHeadComponentScratch(publicFunction.canonicalSignature, signatureComponentScratch))
        {
            return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
        }
        estimate.maximumComponentScratch = std::max(estimate.maximumComponentScratch, signatureComponentScratch);

        std::uint64_t rebuiltBytes = static_cast<std::uint64_t>(publicFunction.canonicalSignature.size());
        if (!checkedAdd(rebuiltBytes, 64U))
        {
            return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
        }
        if (publicFunction.function < program.functions.size())
        {
            if (!checkedAdd(rebuiltBytes, program.functions[publicFunction.function].name.size()))
            {
                return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
            }
        }
        if (publicFunction.kind != BytecodePublicFunctionKind::Free &&
            publicFunction.ownerStruct < program.structTypes.size())
        {
            if (!checkedAdd(estimate.usedNominals, 1U))
            {
                return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
            }
        }

        std::uint64_t tokenBytes = 0;
        std::uint64_t tokenPeak = 0;
        auto returned =
            estimatePublicTypeResources(program, publicFunction.returnType, budget, estimate, tokenBytes, tokenPeak);
        if (!returned)
        {
            return returned;
        }
        estimate.maximumTypeScratch = std::max(estimate.maximumTypeScratch, tokenPeak);

        for (const BytecodePublicArgument& argument : publicFunction.arguments)
        {
            auto estimated =
                estimatePublicTypeResources(program, argument.type, budget, estimate, tokenBytes, tokenPeak);
            if (!estimated)
            {
                return estimated;
            }
            if (!checkedAdd(rebuiltBytes, tokenBytes))
            {
                return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
            }
            estimate.maximumTypeScratch = std::max(estimate.maximumTypeScratch, tokenPeak);
        }

        // The verifier visits a non-void return again after matching the arguments.
        // Keep the existing conservative admission weights for signature validation.
        if (publicFunction.returnType.type != ValueType::Void)
        {
            auto rebuiltReturn = estimatePublicTypeResources(
                program, publicFunction.returnType, budget, estimate, tokenBytes, tokenPeak);
            if (!rebuiltReturn)
            {
                return rebuiltReturn;
            }
            if (!checkedAdd(rebuiltBytes, tokenBytes))
            {
                return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
            }
            estimate.maximumTypeScratch = std::max(estimate.maximumTypeScratch, tokenPeak);
        }
        estimate.maximumRebuiltSignature = std::max(estimate.maximumRebuiltSignature, rebuiltBytes);
    }

    std::uint64_t maximumHostKeyBytes = 0;
    for (const auto& binding : program.hostBindings)
    {
        std::uint64_t componentScratch = 0;
        if (!signatureHeadComponentScratch(binding.signature, componentScratch))
        {
            return resourceLimit({}, "host signature scratch size overflows u64");
        }
        estimate.maximumComponentScratch = std::max(estimate.maximumComponentScratch, componentScratch);
        maximumHostKeyBytes = std::max<std::uint64_t>(maximumHostKeyBytes, binding.signature.size());
        std::uint64_t rebuiltBytes = binding.signature.size() + 64U;
        const auto estimateType = [&](IrTypeMetadata type) -> VerificationResult
        {
            if (type.type == ValueType::Reference && type.referenceType < program.referenceTypes.size())
            {
                type = program.referenceTypes[type.referenceType].target;
            }
            std::uint64_t tokenBytes = 0;
            std::uint64_t tokenPeak = 0;
            auto result = estimatePublicTypeResources(program, type, budget, estimate, tokenBytes, tokenPeak);
            if (!result)
            {
                return result;
            }
            if (!checkedAdd(rebuiltBytes, tokenBytes) || !checkedAdd(rebuiltBytes, 6U))
            {
                return resourceLimit({}, "host signature scratch size overflows u64");
            }
            estimate.maximumTypeScratch = std::max(estimate.maximumTypeScratch, tokenPeak);
            return {};
        };
        for (const auto& type : binding.parameters)
        {
            if (auto result = estimateType(type); !result)
            {
                return result;
            }
        }
        if (binding.result.type != ValueType::Void)
        {
            if (auto result = estimateType(binding.result); !result)
            {
                return result;
            }
        }
        estimate.maximumRebuiltSignature = std::max(estimate.maximumRebuiltSignature, rebuiltBytes);
    }
    // Key sorting must budget text comparisons, including common prefixes.
    std::uint64_t hostSortWork = program.hostBindings.size();
    for (std::uint64_t width = program.hostBindings.size(); width > 1; width = (width + 1) / 2)
    {
        if (!checkedAdd(hostSortWork, program.hostBindings.size()))
        {
            return resourceLimit({}, "host key sort work size overflows u64");
        }
    }
    if (!checkedMultiply(hostSortWork, maximumHostKeyBytes, hostSortWork))
    {
        return resourceLimit({}, "host key sort work size overflows u64");
    }
    if (auto work = consumeWork(budget, hostSortWork); !work)
    {
        return work;
    }

    std::uint64_t sortWork = estimate.usedNominals;
    for (std::uint64_t width = estimate.usedNominals; width > 1; width = (width + 1) / 2)
    {
        if (!checkedAdd(sortWork, estimate.usedNominals))
        {
            return resourceLimit({}, "bytecode verification work size overflows u64");
        }
    }
    if (auto work = consumeWork(budget, sortWork); !work)
    {
        return work;
    }

    std::uint64_t scratchBytes = persistentScratchBytes;
    if (!addStorage<std::string_view>(program.hostBindings.size(), scratchBytes) ||
        !addStorage<std::pair<BytecodePublicNominalKind, std::uint32_t>>(estimate.usedNominals, scratchBytes) ||
        !checkedAdd(scratchBytes, estimate.maximumTypeScratch) ||
        !checkedAdd(scratchBytes, estimate.maximumRebuiltSignature) ||
        !checkedAdd(scratchBytes, estimate.maximumComponentScratch))
    {
        return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
    }
    return requireScratch(budget, scratchBytes);
}

bool metadataMatches(const IrTypeMetadata& left, const IrTypeMetadata& right) noexcept
{
    return left.type == right.type && left.enumType == right.enumType && left.structType == right.structType &&
           left.arrayType == right.arrayType && left.containerType == right.containerType &&
           left.referenceType == right.referenceType;
}

IrTypeMetadata arrayValueMetadata(IrArrayId id, const BytecodeArrayType& type) noexcept
{
    return IrTypeMetadata{
        .type = type.dynamic ? ValueType::DynamicArray : ValueType::FixedArray,
        .arrayType = id,
    };
}

VerificationResult applyInitializationTransfer(const BytecodeProgram& program,
                                               const BytecodeInstruction& instruction,
                                               IrRegister firstRegister,
                                               std::uint32_t registerCount,
                                               std::span<std::uint64_t> initialized,
                                               std::span<std::uint64_t> owned,
                                               std::span<std::uint64_t> activeCursors,
                                               const runtime::HostOwnershipTypes& ownership,
                                               runtime::ReferenceOrigins& origins)
{
    const std::uint64_t registerEnd = static_cast<std::uint64_t>(firstRegister) + registerCount;
    const auto hasActiveCursor = [&](IrRegister reg)
    {
        const std::uint32_t local = reg - firstRegister;
        return !activeCursors.empty() && (activeCursors[local / 64U] & (std::uint64_t{1} << (local % 64U))) != 0;
    };
    const auto setActiveCursor = [&](IrRegister reg, bool active)
    {
        if (activeCursors.empty())
        {
            return;
        }
        const std::uint32_t local = reg - firstRegister;
        const std::uint64_t mask = std::uint64_t{1} << (local % 64U);
        if (active)
        {
            activeCursors[local / 64U] |= mask;
        }
        else
        {
            activeCursors[local / 64U] &= ~mask;
        }
    };
    const auto uniqueOwner = [&](IrRegister reg)
    {
        return ownership.hasUnique() && reg >= firstRegister && reg < registerEnd &&
               ownership.containsUnique({.type = program.registerTypes[reg],
                                         .structType = program.registerStructTypes[reg],
                                         .arrayType = program.registerArrayTypes[reg],
                                         .containerType = program.registerContainerTypes[reg]});
    };
    const auto borrowedOwner = [&](IrRegister reg)
    {
        if (!uniqueOwner(reg))
        {
            return false;
        }
        const std::uint32_t local = reg - firstRegister;
        return (owned[local / 64U] & (std::uint64_t{1} << (local % 64U))) == 0;
    };
    const auto require = [&](IrRegister reg, bool transfer = false) -> VerificationResult
    {
        if (reg < firstRegister || reg >= registerEnd)
        {
            return fail(instruction.range, "instruction reads a register outside its function");
        }
        const std::uint32_t local = reg - firstRegister;
        if ((initialized[local / 64U] & (std::uint64_t{1} << (local % 64U))) == 0)
        {
            return fail(instruction.range, "instruction reads a register that is not definitely initialized");
        }
        if (transfer && borrowedOwner(reg))
        {
            return fail(instruction.range, "borrowed host object cannot be transferred as an owning value");
        }
        return {};
    };
    const auto invalidate = [&](IrRegister reg)
    {
        origins.invalidate(reg,
                           [&](IrRegister view)
                           {
                               const std::uint32_t local = view - firstRegister;
                               initialized[local / 64U] &= ~(std::uint64_t{1} << (local % 64U));
                               if (!owned.empty())
                               {
                                   owned[local / 64U] &= ~(std::uint64_t{1} << (local % 64U));
                               }
                           });
    };
    const auto mutate = [&](IrRegister reg, std::span<const runtime::StorageProjection> suffix = {})
    {
        if (owned.empty())
        {
            return;
        }
        origins.invalidateStorage(
            reg,
            [&](IrRegister view, bool ancestor)
            {
                if ((ancestor || (program.registerTypes[view] != ValueType::Reference &&
                                  program.registerTypes[view] != ValueType::ContainerCursor)) &&
                    !borrowedOwner(view))
                {
                    return;
                }
                const std::uint32_t local = view - firstRegister;
                initialized[local / 64U] &= ~(std::uint64_t{1} << (local % 64U));
                if (!owned.empty())
                {
                    owned[local / 64U] &= ~(std::uint64_t{1} << (local % 64U));
                }
            },
            suffix);
    };
    const auto define = [&](IrRegister reg)
    {
        if (reg < firstRegister || reg >= registerEnd)
        {
            return;
        }
        if (!owned.empty() && (uniqueOwner(reg) || program.registerTypes[reg] == ValueType::Reference ||
                               program.registerTypes[reg] == ValueType::Container))
        {
            if (instruction.opcode != BytecodeOpcode::Move || instruction.first != reg)
            {
                invalidate(reg);
            }
        }
        const std::uint32_t local = reg - firstRegister;
        initialized[local / 64U] |= std::uint64_t{1} << (local % 64U);
        if (!owned.empty())
        {
            owned[local / 64U] |= std::uint64_t{1} << (local % 64U);
        }
    };
    const auto borrow = [&](IrRegister reg)
    {
        const std::uint32_t local = reg - firstRegister;
        owned[local / 64U] &= ~(std::uint64_t{1} << (local % 64U));
    };
    const auto consume = [&](IrRegister reg)
    {
        if (uniqueOwner(reg))
        {
            if (instruction.opcode != BytecodeOpcode::Move || instruction.result != reg)
            {
                invalidate(reg);
            }
            const std::uint32_t local = reg - firstRegister;
            initialized[local / 64U] &= ~(std::uint64_t{1} << (local % 64U));
            borrow(reg);
        }
    };
    const auto requireArguments = [&]() -> VerificationResult
    {
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            const auto reg = program.callArguments[instruction.argumentOffset + index];
            auto result = require(reg, true);
            if (!result)
            {
                return result;
            }
            consume(reg);
            if (!owned.empty() && program.registerTypes[reg] == ValueType::Reference &&
                !program.referenceTypes[program.registerReferenceTypes[reg]].readOnly)
            {
                mutate(reg);
            }
        }
        if (!owned.empty())
        {
            for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
            {
                const auto reg = program.callArguments[instruction.argumentOffset + index];
                if (program.registerTypes[reg] != ValueType::Reference)
                {
                    continue;
                }
                auto checked = require(reg);
                if (!checked)
                {
                    return checked;
                }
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
        define(result);
        if (borrowed)
        {
            borrow(result);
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
        define(result);
        if (borrowed)
        {
            borrow(result);
        }
        return {};
    };

    switch (instruction.opcode)
    {
    case BytecodeOpcode::ContainerCursorBegin:
    {
        if (hasActiveCursor(instruction.result))
        {
            return fail(instruction.range, "borrowed cursor is restarted before its explicit end");
        }
        auto checked = require(instruction.first);
        if (!checked)
        {
            return checked;
        }
        if (instruction.immediate == static_cast<std::int64_t>(ContainerIterationMode::Snapshot) &&
            ownership.containsUnique(program.containerTypes[instruction.containerType].value))
        {
            return fail(instruction.range, "snapshot iteration requires copyable container elements");
        }
        invalidate(instruction.result);
        define(instruction.result);
        borrow(instruction.result);
        setActiveCursor(instruction.result,
                        instruction.immediate != static_cast<std::int64_t>(ContainerIterationMode::Snapshot));
        return {};
    }
    case BytecodeOpcode::ContainerCursorNext:
    case BytecodeOpcode::ContainerCursorEnd:
    {
        auto checked = require(instruction.first);
        if (!checked)
        {
            return checked;
        }
        invalidate(instruction.first);
        if (instruction.opcode == BytecodeOpcode::ContainerCursorEnd)
        {
            const std::uint32_t local = instruction.first - firstRegister;
            initialized[local / 64U] &= ~(std::uint64_t{1} << (local % 64U));
            borrow(instruction.first);
            setActiveCursor(instruction.first, false);
        }
        else
        {
            borrow(instruction.first);
            define(instruction.result);
        }
        return {};
    }
    case BytecodeOpcode::EndValueLifetime:
    {
        bool activeBorrow = false;
        const auto clear = [&](IrRegister reg)
        {
            const std::uint32_t local = reg - firstRegister;
            initialized[local / 64U] &= ~(std::uint64_t{1} << (local % 64U));
            if (!owned.empty())
            {
                owned[local / 64U] &= ~(std::uint64_t{1} << (local % 64U));
            }
        };
        origins.invalidate(instruction.first,
                           [&](IrRegister view)
                           {
                               activeBorrow |= hasActiveCursor(view);
                               clear(view);
                           });
        if (activeBorrow)
        {
            return fail(instruction.range, "value lifetime ends while a borrowed cursor may still be active");
        }
        clear(instruction.first);
        return {};
    }
    case BytecodeOpcode::ContainerCursorRead:
    case BytecodeOpcode::ContainerCursorReference:
    {
        auto checked = require(instruction.first);
        if (!checked)
        {
            return checked;
        }
        if (!((owned[(instruction.first - firstRegister) / 64U] &
               (std::uint64_t{1} << ((instruction.first - firstRegister) % 64U))) != 0))
        {
            return fail(instruction.range, "container cursor has no current element on every incoming path");
        }
        if (instruction.opcode == BytecodeOpcode::ContainerCursorRead && uniqueOwner(instruction.result))
        {
            return fail(instruction.range, "cursor value binding requires a copyable element");
        }
        return requireOne(instruction.first, instruction.result);
    }
    case BytecodeOpcode::ReferenceContainerElement:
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
        define(instruction.result);
        return {};
    }
    case BytecodeOpcode::ContainerCall:
    {
        const auto shape = detail::containerCallShape(program.containerTypes[instruction.containerType].kind,
                                                      static_cast<ContainerOperation>(instruction.unsignedImmediate));
        auto checked = require(instruction.first, shape.mutates);
        if (!checked)
        {
            return checked;
        }
        if (shape.copiesElement && ownership.containsUnique(program.containerTypes[instruction.containerType].value))
        {
            return fail(instruction.range, "container operation requires copyable elements");
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            const auto reg = program.callArguments[instruction.argumentOffset + index];
            const bool transfer = shape.arguments[index] == detail::ContainerArgument::Element;
            checked = require(reg, transfer);
            if (!checked)
            {
                return checked;
            }
            if (transfer && !shape.copiesElement)
            {
                consume(reg);
            }
        }
        if (shape.mutates)
        {
            mutate(instruction.first);
        }
        define(instruction.result);
        if (!shape.mutates && shape.result == detail::ContainerResult::Element && uniqueOwner(instruction.result))
        {
            borrow(instruction.result);
        }
        return {};
    }
    case BytecodeOpcode::LoadI32:
    case BytecodeOpcode::LoadBool:
    case BytecodeOpcode::LoadFloat:
    case BytecodeOpcode::LoadChar:
    case BytecodeOpcode::LoadString:
        define(instruction.result);
        return {};
    case BytecodeOpcode::LoadGlobal:
        define(instruction.result);
        if (uniqueOwner(instruction.result))
        {
            borrow(instruction.result);
        }
        return {};

    case BytecodeOpcode::Move:
    case BytecodeOpcode::ConvertArray:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        consume(instruction.first);
        define(instruction.result);
        return {};
    }
    case BytecodeOpcode::ConvertIntegerChecked:
    case BytecodeOpcode::ConvertNumericChecked:
    case BytecodeOpcode::ConvertCharChecked:
    case BytecodeOpcode::ScalarToString:
    case BytecodeOpcode::ValidateEnum:
    case BytecodeOpcode::NegateI32Checked:
    case BytecodeOpcode::BitwiseNotI32:
    case BytecodeOpcode::ArrayLength:
    case BytecodeOpcode::ArrayCapacity:
    case BytecodeOpcode::MapLength:
    case BytecodeOpcode::LoadReference:
    case BytecodeOpcode::LoadReferenceFieldPath:
    case BytecodeOpcode::ReferenceStructField:
    case BytecodeOpcode::NegateFloat:
    case BytecodeOpcode::FloatFloor:
    case BytecodeOpcode::FloatCeil:
    case BytecodeOpcode::FloatTruncate:
    case BytecodeOpcode::FloatRoundTiesToEven:
    case BytecodeOpcode::FloatRoundTiesAwayFromZero:
    case BytecodeOpcode::FloatIsNaN:
    case BytecodeOpcode::FloatIsFinite:
    case BytecodeOpcode::FloatIsInfinity:
    case BytecodeOpcode::StringTrim:
    case BytecodeOpcode::StringTrimStart:
    case BytecodeOpcode::StringTrimEnd:
    case BytecodeOpcode::StringToUpper:
    case BytecodeOpcode::StringToLower:
    case BytecodeOpcode::UnicodeNormalizeNfc:
    case BytecodeOpcode::UnicodeNormalizeNfd:
    case BytecodeOpcode::UnicodeIsNormalizedNfc:
    case BytecodeOpcode::UnicodeIsNormalizedNfd:
    case BytecodeOpcode::MakeStringBytesView:
    case BytecodeOpcode::MakeStringCodepointsView:
    case BytecodeOpcode::MakeStringGraphemesView:
    case BytecodeOpcode::StringViewLength:
    case BytecodeOpcode::NotBool:
        return requireOne(instruction.first, instruction.result);

    case BytecodeOpcode::AddI32Checked:
    case BytecodeOpcode::SubtractI32Checked:
    case BytecodeOpcode::MultiplyI32Checked:
    case BytecodeOpcode::DivideI32Checked:
    case BytecodeOpcode::RemainderI32Checked:
    case BytecodeOpcode::BitwiseAndI32:
    case BytecodeOpcode::BitwiseOrI32:
    case BytecodeOpcode::BitwiseXorI32:
    case BytecodeOpcode::ShiftLeftChecked:
    case BytecodeOpcode::ShiftRightChecked:
    case BytecodeOpcode::LoadArrayElement:
    case BytecodeOpcode::LoadMapValue:
    case BytecodeOpcode::MapContains:
    case BytecodeOpcode::LoadMapKeyAt:
    case BytecodeOpcode::LoadMapValueAt:
    case BytecodeOpcode::ReferenceArrayElement:
    case BytecodeOpcode::AddFloat:
    case BytecodeOpcode::SubtractFloat:
    case BytecodeOpcode::MultiplyFloat:
    case BytecodeOpcode::DivideFloat:
    case BytecodeOpcode::EqualFloat:
    case BytecodeOpcode::StringFormat:
    case BytecodeOpcode::ConcatString:
    case BytecodeOpcode::StringContains:
    case BytecodeOpcode::StringStartsWith:
    case BytecodeOpcode::StringEndsWith:
    case BytecodeOpcode::StringViewIndex:
    case BytecodeOpcode::EqualI32:
    case BytecodeOpcode::NotEqualI32:
    case BytecodeOpcode::LessI32:
    case BytecodeOpcode::LessEqualI32:
    case BytecodeOpcode::GreaterI32:
    case BytecodeOpcode::GreaterEqualI32:
    case BytecodeOpcode::LessFloat:
    case BytecodeOpcode::LessEqualFloat:
    case BytecodeOpcode::GreaterFloat:
    case BytecodeOpcode::GreaterEqualFloat:
    case BytecodeOpcode::EqualChar:
    case BytecodeOpcode::NotEqualChar:
    case BytecodeOpcode::LessChar:
    case BytecodeOpcode::LessEqualChar:
    case BytecodeOpcode::GreaterChar:
    case BytecodeOpcode::GreaterEqualChar:
    case BytecodeOpcode::EqualString:
    case BytecodeOpcode::NotEqualString:
    case BytecodeOpcode::LessString:
    case BytecodeOpcode::LessEqualString:
    case BytecodeOpcode::GreaterString:
    case BytecodeOpcode::GreaterEqualString:
    case BytecodeOpcode::EqualBool:
    case BytecodeOpcode::NotEqualBool:
    case BytecodeOpcode::StringSplit:
        return requireTwo(instruction.first, instruction.second, instruction.result);

    case BytecodeOpcode::StoreGlobal:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        consume(instruction.first);
        return {};
    }
    case BytecodeOpcode::JumpIfFalse:
    case BytecodeOpcode::Assert:
        return require(instruction.first);

    case BytecodeOpcode::MakeStruct:
    case BytecodeOpcode::MakeArray:
    case BytecodeOpcode::MakeMap:
    case BytecodeOpcode::MakeContainer:
    {
        auto checked = requireArguments();
        if (!checked)
        {
            return checked;
        }
        define(instruction.result);
        return {};
    }
    case BytecodeOpcode::LoadStructField:
        return requireOne(instruction.first, instruction.result);
    case BytecodeOpcode::StoreStructField:
    case BytecodeOpcode::StoreReference:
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
        consume(instruction.second);
        const runtime::StorageProjection field{runtime::StorageProjectionKind::Field, instruction.fieldIndex};
        const auto suffix = instruction.opcode == BytecodeOpcode::StoreStructField
                                ? std::span<const runtime::StorageProjection>(&field, 1)
                                : std::span<const runtime::StorageProjection>{};
        mutate(instruction.first, suffix);
        return {};
    }
    case BytecodeOpcode::StoreArrayElement:
    case BytecodeOpcode::StoreMapValue:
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
        consume(instruction.result);
        mutate(instruction.first);
        return {};
    }
    case BytecodeOpcode::ArrayPush:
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
        consume(instruction.second);
        mutate(instruction.first);
        return {};
    }
    case BytecodeOpcode::ArrayReserve:
    case BytecodeOpcode::MapRemove:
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
        mutate(instruction.first);
        return {};
    }
    case BytecodeOpcode::ArrayPop:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        mutate(instruction.first);
        define(instruction.result);
        return {};
    }
    case BytecodeOpcode::ArrayRemove:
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
        mutate(instruction.first);
        define(instruction.result);
        return {};
    }
    case BytecodeOpcode::ArrayResize:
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
                "array.resize requires a copyable fill value; unique host object ownership cannot be duplicated");
        }
        mutate(instruction.first);
        return {};
    }
    case BytecodeOpcode::ArrayClear:
    case BytecodeOpcode::MapClear:
    {
        auto checked = require(instruction.first, true);
        if (!checked)
        {
            return checked;
        }
        mutate(instruction.first);
        return {};
    }
    case BytecodeOpcode::StringCodepointNext:
    case BytecodeOpcode::StringGraphemeNext:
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
        define(instruction.third);
        define(instruction.result);
        return {};
    }
    case BytecodeOpcode::StringReplace:
    case BytecodeOpcode::StringReplaceFirst:
    case BytecodeOpcode::StringViewSubstring:
    case BytecodeOpcode::StringViewFind:
    case BytecodeOpcode::StringViewFindLast:
    case BytecodeOpcode::MapTryGet:
    {
        if (instruction.opcode == BytecodeOpcode::MapTryGet && ownership.hasUnique() &&
            ownership.containsUnique(program.containerTypes[instruction.containerType].value))
        {
            return fail(instruction.range,
                        "map.tryGet requires a copyable value; unique host object ownership cannot be duplicated");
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
        define(instruction.result);
        return {};
    }
    case BytecodeOpcode::MakeReference:
        if (instruction.first != kInvalidIrRegister)
        {
            auto checked = require(instruction.first, true);
            if (!checked)
            {
                return checked;
            }
        }
        define(instruction.result);
        return {};
    case BytecodeOpcode::FloatTryFromIntegerExact:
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
        define(instruction.result);
        return {};
    }
    case BytecodeOpcode::LibraryCall:
    case BytecodeOpcode::FloatApproxEqual:
    case BytecodeOpcode::ConcatStrings:
    case BytecodeOpcode::NativeCall:
    case BytecodeOpcode::Call:
    case BytecodeOpcode::HostCall:
    case BytecodeOpcode::CreateOperation:
    case BytecodeOpcode::SpawnOperation:
    case BytecodeOpcode::GeneratorCreate:
    {
        auto checked = requireArguments();
        if (!checked)
        {
            return checked;
        }
        if (instruction.result != kInvalidIrRegister)
        {
            define(instruction.result);
        }
        return {};
    }
    case BytecodeOpcode::AwaitOperation:
    case BytecodeOpcode::AwaitAll:
        define(instruction.result);
        return {};
    case BytecodeOpcode::GeneratorNext:
    {
        const std::uint32_t local = instruction.first - firstRegister;
        initialized[local / 64U] &= ~(std::uint64_t{1} << (local % 64U));
        if (!owned.empty())
        {
            borrow(instruction.first);
        }
        define(instruction.result);
        return {};
    }
    case BytecodeOpcode::YieldTask:
    case BytecodeOpcode::GeneratorClose:
    case BytecodeOpcode::OperationScopeEnd:
        return {};
    case BytecodeOpcode::Return:
    case BytecodeOpcode::GeneratorYield:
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
        consume(instruction.first);
        return {};
    }
    case BytecodeOpcode::Jump:
        return {};
    }
    return fail(instruction.range, "instruction has no initialization contract");
}

struct InitializationBlock
{
    static constexpr std::size_t kUnseen = std::numeric_limits<std::size_t>::max();
    static constexpr std::size_t kProcessed = kUnseen - 1;
    BytecodeOffset begin = 0;
    BytecodeOffset end = 0;
    // A queued block points to the next block; the tail points to itself.
    std::size_t nextPending = kUnseen;
};

VerificationResult verifyFunctionInitialization(const BytecodeProgram& program,
                                                const BytecodeFunction& function,
                                                VerificationBudget& budget,
                                                std::uint64_t persistentScratchBytes,
                                                const runtime::HostOwnershipTypes& ownership)
{
    const bool hasCursors = std::any_of(program.registerTypes.begin() + function.firstRegister,
                                        program.registerTypes.begin() + function.firstRegister + function.registerCount,
                                        [](ValueType type)
                                        {
                                            return type == ValueType::ContainerCursor;
                                        });
    const bool tracksOwnedValues = ownership.hasUnique() || hasCursors;
    if (auto work = consumeWork(budget, function.instructions.size(), function.range); !work)
    {
        return work;
    }
    const bool hasLifetimeEnds = std::any_of(function.instructions.begin(),
                                             function.instructions.end(),
                                             [](const BytecodeInstruction& instruction)
                                             {
                                                 return instruction.opcode == BytecodeOpcode::EndValueLifetime;
                                             });

    if (hasCursors)
    {
        auto cursorScratch = persistentScratchBytes;
        if (!checkedAdd(cursorScratch, function.registerCount))
        {
            return resourceLimit(function.range, "private cursor scratch-memory size overflows u64");
        }
        if (auto checked = requireScratch(budget, cursorScratch, function.range); !checked)
        {
            return checked;
        }
        if (auto checked =
                consumeWork(budget, 2ULL * function.instructions.size() + function.registerCount, function.range);
            !checked)
        {
            return checked;
        }
        std::pmr::vector<std::uint8_t> modes(
            function.registerCount, (+std::numeric_limits<std::uint8_t>::max()), budget.resource());
        const auto visit = [&](auto&& each)
        {
            for (const auto& instruction : function.instructions)
            {
                if (!each(instruction))
                {
                    return false;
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
                                      .referenceType = program.registerReferenceTypes[reg]};
            },
            [&](IrReferenceId id) -> const IrReferenceType&
            {
                return program.referenceTypes[id];
            });

        if (error != nullptr)
        {
            return fail(function.range, error);
        }
    }
    const std::size_t instructionCount = function.instructions.size();
    const auto enumerateOrigins = [&](auto&& visit)
    {
        for (const auto& instruction : function.instructions)
        {
            if (instruction.result == kInvalidIrRegister || instruction.first < function.firstRegister ||
                instruction.first >= static_cast<std::uint64_t>(function.firstRegister) + function.registerCount)
            {
                continue;
            }
            const bool reference = program.registerTypes[instruction.result] == ValueType::Reference;
            const bool borrowedValue =
                ownership.containsUnique({.type = program.registerTypes[instruction.result],
                                          .structType = program.registerStructTypes[instruction.result],
                                          .arrayType = program.registerArrayTypes[instruction.result],
                                          .containerType = program.registerContainerTypes[instruction.result]});
            if (!reference && !borrowedValue && program.registerTypes[instruction.result] != ValueType::ContainerCursor)
            {
                continue;
            }
            switch (instruction.opcode)
            {
            case BytecodeOpcode::ContainerCursorBegin:
                if (instruction.immediate == static_cast<std::int64_t>(ContainerIterationMode::Snapshot))
                {
                    break;
                }
                [[fallthrough]];
            case BytecodeOpcode::ContainerCursorReference:
            case BytecodeOpcode::ReferenceContainerElement:
            case BytecodeOpcode::MakeReference:
            case BytecodeOpcode::ReferenceArrayElement:
            case BytecodeOpcode::ReferenceStructField:
                if (instruction.first != instruction.result)
                {
                    visit(instruction.first, instruction.result);
                }
                break;
            case BytecodeOpcode::Move:
                if (reference && instruction.first != instruction.result)
                {
                    visit(instruction.first, instruction.result);
                }
                break;
            case BytecodeOpcode::LoadReference:
            case BytecodeOpcode::LoadStructField:
            case BytecodeOpcode::LoadArrayElement:
            case BytecodeOpcode::LoadMapValue:
            case BytecodeOpcode::LoadMapKeyAt:
            case BytecodeOpcode::LoadMapValueAt:
                if (instruction.first != instruction.result)
                {
                    visit(instruction.first, instruction.result);
                }
                break;
            default:
                break;
            }
        }
    };
    std::uint32_t originEdges = 0;
    if (tracksOwnedValues || hasLifetimeEnds)
    {
        enumerateOrigins(
            [&](IrRegister, IrRegister)
            {
                ++originEdges;
            });
    }

    // First allocate only the leader and instruction-to-block tables. The
    // second preflight below uses the exact basic-block count before allocating
    // the data-flow matrix.
    std::uint64_t scratchBytes = persistentScratchBytes;
    if (!checkedAdd(scratchBytes,
                    runtime::ReferenceOrigins::requiredBytes(
                        function.registerCount, originEdges, tracksOwnedValues, tracksOwnedValues)))
    {
        return resourceLimit(function.range, "reference-origin scratch-memory size overflows u64");
    }
    if (tracksOwnedValues || hasLifetimeEnds)
    {
        if (auto work = consumeWork(budget,
                                    (tracksOwnedValues ? 4ULL : 3ULL) * instructionCount +
                                        (tracksOwnedValues ? 4ULL : 3ULL) * function.registerCount +
                                        (tracksOwnedValues ? 2ULL : 1ULL) * originEdges,
                                    function.range);
            !work)
        {
            return work;
        }
    }
    if (!addStorage<std::uint8_t>(instructionCount, scratchBytes) ||
        !addStorage<std::size_t>(instructionCount, scratchBytes))
    {
        return resourceLimit(function.range, "bytecode verification scratch-memory size overflows u64");
    }
    if (auto scratch = requireScratch(budget, scratchBytes, function.range); !scratch)
    {
        return scratch;
    }

    runtime::ReferenceOrigins origins(budget.resource());
    origins.setWorkLimit(budget.remainingWork());
    origins.build(function.firstRegister, function.registerCount, originEdges, enumerateOrigins, tracksOwnedValues);
    // Only mutate() consumes storage paths and reverse origins, and it is
    // disabled without ownership state. Lifetime invalidation keeps the
    // complete forward origin graph.
    if (tracksOwnedValues)
    {
        origins.buildStoragePaths(
            [&](auto&& each)
            {
                for (const auto& instruction : function.instructions)
                {
                    if (!each(instruction))
                    {
                        return false;
                    }
                }
                return true;
            },
            [&](const auto& instruction)
            {
                const auto type = program.registerTypes[instruction.result];
                return isUnsignedIntegerType(type) ? instruction.unsignedImmediate
                       : isSignedIntegerType(type) && instruction.immediate >= 0
                           ? static_cast<std::uint64_t>(instruction.immediate)
                           : std::numeric_limits<std::uint64_t>::max();
            },
            static_cast<std::uint32_t>(function.parameterRegisters.size()),
            [&](std::uint32_t index)
            {
                return function.parameterRegisters[index];
            });
    }
    if (auto work = consumeWork(budget, origins.workUnits(), function.range); !work)
    {
        return work;
    }
    std::pmr::vector<std::uint8_t> leaders(instructionCount, 0, budget.resource());
    std::pmr::vector<std::size_t> blockAtInstruction(instructionCount, 0, budget.resource());
    leaders[function.entryOffset] = 1;
    if (auto work = consumeWork(budget, instructionCount, function.range); !work)
    {
        return work;
    }
    for (BytecodeOffset offset = 0; offset < instructionCount; ++offset)
    {
        const BytecodeInstruction& instruction = function.instructions[offset];
        if (instruction.opcode == BytecodeOpcode::Jump || instruction.opcode == BytecodeOpcode::JumpIfFalse)
        {
            leaders[instruction.target] = 1;
        }
        if ((instruction.opcode == BytecodeOpcode::Jump || instruction.opcode == BytecodeOpcode::JumpIfFalse ||
             instruction.opcode == BytecodeOpcode::Return) &&
            offset + 1 < instructionCount)
        {
            leaders[offset + 1] = 1;
        }
    }

    std::size_t blockCount = 0;
    for (const std::uint8_t leader : leaders)
    {
        blockCount += leader != 0 ? 1U : 0U;
    }

    const std::uint64_t valueWords = (static_cast<std::uint64_t>(function.registerCount) + 63U) / 64U;
    const std::uint64_t ownedWords = tracksOwnedValues ? valueWords : 0;
    const std::uint64_t activeOffset = valueWords + ownedWords;
    const std::uint64_t wordsPerBlock = activeOffset + ((hasCursors && hasLifetimeEnds) ? valueWords : 0);
    std::uint64_t incomingWordCount = 0;
    if (!checkedMultiply(blockCount, wordsPerBlock, incomingWordCount) ||
        incomingWordCount > std::numeric_limits<std::size_t>::max() ||
        wordsPerBlock > std::numeric_limits<std::size_t>::max() ||
        !addStorage<InitializationBlock>(blockCount, scratchBytes) ||
        !addStorage<std::uint64_t>(incomingWordCount, scratchBytes) ||
        !addStorage<std::uint64_t>(wordsPerBlock, scratchBytes))
    {
        return resourceLimit(function.range, "bytecode verification scratch-memory size overflows u64");
    }
    if (auto scratch = requireScratch(budget, scratchBytes, function.range); !scratch)
    {
        return scratch;
    }

    // All host indices are bounded before narrowing, including on 32-bit VMs.
    const auto wordCount = static_cast<std::size_t>(wordsPerBlock);
    const auto valueWordCount = static_cast<std::size_t>(valueWords);

    std::pmr::vector<InitializationBlock> blocks(budget.resource());
    blocks.reserve(blockCount);
    for (BytecodeOffset offset = 0; offset < instructionCount; ++offset)
    {
        if (leaders[offset] == 0)
        {
            continue;
        }
        if (!blocks.empty())
        {
            blocks.back().end = offset;
        }
        blocks.push_back(InitializationBlock{.begin = offset, .end = instructionCount});
    }
    for (std::size_t block = 0; block < blocks.size(); ++block)
    {
        for (BytecodeOffset offset = blocks[block].begin; offset < blocks[block].end; ++offset)
        {
            blockAtInstruction[offset] = block;
        }
    }
    if (auto work = consumeWork(budget, instructionCount, function.range); !work)
    {
        return work;
    }

    std::pmr::vector<std::uint64_t> incoming(static_cast<std::size_t>(incomingWordCount), 0, budget.resource());
    std::pmr::vector<std::uint64_t> state(static_cast<std::size_t>(wordCount), 0, budget.resource());

    std::size_t workHead = InitializationBlock::kUnseen;
    std::size_t workTail = InitializationBlock::kUnseen;
    const auto enqueue = [&](std::size_t block)
    {
        if (blocks[block].nextPending < blockCount)
        {
            return;
        }
        if (workHead == InitializationBlock::kUnseen)
        {
            workHead = block;
        }
        else
        {
            blocks[workTail].nextPending = block;
        }
        blocks[block].nextPending = block;
        workTail = block;
    };

    const std::size_t entryBlock = blockAtInstruction[function.entryOffset];
    for (const IrRegister reg : function.parameterRegisters)
    {
        const std::uint32_t local = reg - function.firstRegister;
        incoming[entryBlock * wordCount + local / 64U] |= std::uint64_t{1} << (local % 64U);
        if ((ownership.hasUnique() || hasCursors))
        {
            incoming[entryBlock * wordCount + valueWordCount + local / 64U] |= std::uint64_t{1} << (local % 64U);
        }
    }
    enqueue(entryBlock);

    const auto mergeInto = [&](std::size_t targetBlock) -> VerificationResult
    {
        if (auto work = consumeWork(budget, wordCount, function.range); !work)
        {
            return work;
        }
        const std::size_t targetOffset = static_cast<std::size_t>(targetBlock * wordCount);
        if (blocks[targetBlock].nextPending == InitializationBlock::kUnseen)
        {
            std::copy(state.begin(), state.end(), incoming.begin() + targetOffset);
            enqueue(targetBlock);
            return {};
        }
        bool changed = false;
        for (std::size_t word = 0; word < wordCount; ++word)
        {
            const std::uint64_t joined = word < activeOffset ? incoming[targetOffset + word] & state[word]
                                                             : incoming[targetOffset + word] | state[word];
            changed |= joined != incoming[targetOffset + word];
            incoming[targetOffset + word] = joined;
        }
        if (changed)
        {
            enqueue(targetBlock);
        }
        return {};
    };

    while (workHead != InitializationBlock::kUnseen)
    {
        const std::size_t blockIndex = workHead;
        auto& block = blocks[blockIndex];
        workHead = blockIndex == workTail ? InitializationBlock::kUnseen : block.nextPending;
        block.nextPending = InitializationBlock::kProcessed;

        if (auto work = consumeWork(budget, wordCount + 1, function.range); !work)
        {
            return work;
        }
        const std::size_t incomingOffset = static_cast<std::size_t>(blockIndex * wordCount);
        std::copy(incoming.begin() + incomingOffset,
                  incoming.begin() + incomingOffset + static_cast<std::size_t>(wordCount),
                  state.begin());

        for (BytecodeOffset offset = block.begin; offset < block.end; ++offset)
        {
            const BytecodeInstruction& instruction = function.instructions[offset];
            if (auto work =
                    consumeWork(budget, static_cast<std::uint64_t>(instruction.argumentCount) + 1U, instruction.range);
                !work)
            {
                return work;
            }
            origins.setWorkLimit(budget.remainingWork());
            auto checked = applyInitializationTransfer(program,
                                                       instruction,
                                                       function.firstRegister,
                                                       function.registerCount,
                                                       std::span(state).first(valueWordCount),
                                                       std::span(state).subspan(valueWordCount, ownedWords),
                                                       std::span(state).subspan(activeOffset),
                                                       ownership,
                                                       origins);
            if (auto charged = consumeWork(budget, origins.workUnits(), instruction.range); !charged)
            {
                return charged;
            }
            if (!checked)
            {
                return checked;
            }
        }

        const BytecodeOffset lastOffset = block.end - 1;
        const BytecodeInstruction& last = function.instructions[lastOffset];
        if (last.opcode == BytecodeOpcode::Jump)
        {
            if (auto merged = mergeInto(blockAtInstruction[last.target]); !merged)
            {
                return merged;
            }
            continue;
        }
        if (last.opcode == BytecodeOpcode::JumpIfFalse)
        {
            if (auto merged = mergeInto(blockAtInstruction[last.target]); !merged)
            {
                return merged;
            }
            if (lastOffset + 1 >= instructionCount)
            {
                return fail(last.range, "conditional branch can fall through past the end of its function");
            }
            // Only the successful next edge produces an element. Branch
            // entry is protected separately against bypassing GeneratorNext.
            if (lastOffset > block.begin &&
                (function.instructions[lastOffset - 1].opcode == BytecodeOpcode::GeneratorNext ||
                 function.instructions[lastOffset - 1].opcode == BytecodeOpcode::ContainerCursorNext))
            {
                const std::uint32_t local = function.instructions[lastOffset - 1].first - function.firstRegister;
                state[local / 64U] |= std::uint64_t{1} << (local % 64U);
                if ((ownership.hasUnique() || hasCursors))
                {
                    state[valueWordCount + local / 64U] |= std::uint64_t{1} << (local % 64U);
                }
            }
            if (auto merged = mergeInto(blockAtInstruction[lastOffset + 1]); !merged)
            {
                return merged;
            }
            continue;
        }
        if (last.opcode == BytecodeOpcode::Return)
        {
            continue;
        }
        if (lastOffset + 1 >= instructionCount)
        {
            return fail(last.range, "execution can fall through past the end of its function");
        }
        if (auto merged = mergeInto(blockAtInstruction[lastOffset + 1]); !merged)
        {
            return merged;
        }
    }
    return {};
}

VerificationResult verifyScalarInstructionTypes(const BytecodeProgram& program,
                                                const BytecodeFunction& function,
                                                const BytecodeInstruction& instruction)
{
    if (!validReferenceRole(instruction.opcode, instruction.referenceRole))
    {
        return fail(instruction.range, "invalid reference role for instruction");
    }
    const auto type = [&](IrRegister reg)
    {
        return reg < program.registerTypes.size() ? program.registerTypes[reg] : ValueType::Invalid;
    };
    const auto enumType = [&](IrRegister reg)
    {
        return reg < program.registerEnumTypes.size() ? program.registerEnumTypes[reg] : kInvalidIrEnumId;
    };
    const auto mismatch = [&]()
    {
        return fail(instruction.range, "instruction operands do not match the opcode type contract");
    };

    const auto metadata = [&](IrRegister reg)
    {
        if (reg >= program.registerTypes.size())
        {
            return IrTypeMetadata{};
        }
        return IrTypeMetadata{
            .type = program.registerTypes[reg],
            .enumType = program.registerEnumTypes[reg],
            .structType = program.registerStructTypes[reg],
            .arrayType = program.registerArrayTypes[reg],
            .containerType = program.registerContainerTypes[reg],
            .referenceType = program.registerReferenceTypes[reg],
        };
    };
    if (instruction.opcode < BytecodeOpcode::MakeContainer || instruction.opcode > BytecodeOpcode::ContainerCursorEnd)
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
    case BytecodeOpcode::EndValueLifetime:
        if (type(instruction.first) == ValueType::Invalid || type(instruction.first) == ValueType::Void ||
            instruction.result != kInvalidIrRegister || instruction.second != kInvalidIrRegister ||
            instruction.third != kInvalidIrRegister || instruction.immediate != 0 ||
            instruction.unsignedImmediate != 0 || std::bit_cast<std::uint64_t>(instruction.floatImmediate) != 0 ||
            instruction.stringConstant != kInvalidIrStringId || instruction.enumType != kInvalidIrEnumId ||
            instruction.structType != kInvalidIrStructId || instruction.arrayType != kInvalidIrArrayId ||
            instruction.containerType != kInvalidIrContainerId || instruction.referenceType != kInvalidIrReferenceId ||
            instruction.fieldIndex != 0 || instruction.target != kInvalidBytecodeOffset ||
            instruction.callee != kInvalidIrFunctionId || instruction.global != kInvalidIrGlobalId ||
            instruction.argumentOffset != 0 || instruction.argumentCount != 0 ||
            instruction.operation != kInvalidIrOperationId)
        {
            return mismatch();
        }
        return {};
    case BytecodeOpcode::MakeContainer:
    case BytecodeOpcode::ContainerCall:
    case BytecodeOpcode::ReferenceContainerElement:
    case BytecodeOpcode::ContainerCursorBegin:
    case BytecodeOpcode::ContainerCursorNext:
    case BytecodeOpcode::ContainerCursorRead:
    case BytecodeOpcode::ContainerCursorReference:
    case BytecodeOpcode::ContainerCursorEnd:
    {
        if (instruction.containerType >= program.containerTypes.size())
        {
            return mismatch();
        }
        const auto* error = detail::containerInstructionError(
            instruction,
            program.containerTypes[instruction.containerType],
            metadata,
            [&](IrReferenceId id) -> const IrReferenceType&
            {
                return program.referenceTypes[id];
            },
            [&](IrArrayId id) -> const IrArrayType&
            {
                return program.arrayTypes[id];
            },
            [&](std::uint32_t id)
            {
                return program.callArguments[id];
            },
            []
            {
                return false;
            });
        if (error != nullptr)
        {
            return fail(instruction.range, error);
        }
        if (instruction.opcode == BytecodeOpcode::ContainerCursorNext)
        {
            const auto offset = static_cast<std::size_t>(&instruction - function.instructions.data());
            if (offset + 1 >= function.instructions.size() ||
                function.instructions[offset + 1].opcode != BytecodeOpcode::JumpIfFalse ||
                function.instructions[offset + 1].first != instruction.result)
            {
                return fail(instruction.range, "container next must be followed by its availability branch");
            }
        }
        return {};
    }
    case BytecodeOpcode::LoadI32:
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
        const IrEnumId destinationEnum = enumType(instruction.result);
        if (destinationEnum != kInvalidIrEnumId)
        {
            if (destinationEnum >= program.enumTypes.size() ||
                program.enumTypes[destinationEnum].underlyingType != destination)
            {
                return mismatch();
            }
            const std::uint64_t value = isSignedIntegerType(destination)
                                            ? static_cast<std::uint64_t>(instruction.immediate)
                                            : instruction.unsignedImmediate;
            if (!program.enumTypes[destinationEnum].containsValue(value))
            {
                return fail(instruction.range, "integer immediate is outside its enum domain");
            }
        }
        break;
    }
    case BytecodeOpcode::LoadBool:
        if (type(instruction.result) != ValueType::Bool || (instruction.immediate != 0 && instruction.immediate != 1))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::LoadFloat:
        if (!isFloatingType(type(instruction.result)))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::LoadChar:
        if (type(instruction.result) != ValueType::Char || !unicode::isScalar(instruction.unsignedImmediate))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::LoadString:
        if (type(instruction.result) != ValueType::String ||
            instruction.stringConstant >= program.stringConstants.size())
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::Move:
    {
        const bool exact = registersMatch(program, instruction.result, instruction.first);
        const bool enumErasure =
            instruction.result < program.registerTypes.size() && instruction.first < program.registerTypes.size() &&
            program.registerTypes[instruction.result] == program.registerTypes[instruction.first] &&
            isIntegerType(program.registerTypes[instruction.result]) &&
            program.registerEnumTypes[instruction.result] == kInvalidIrEnumId &&
            program.registerEnumTypes[instruction.first] != kInvalidIrEnumId &&
            program.registerStructTypes[instruction.result] == kInvalidIrStructId &&
            program.registerStructTypes[instruction.first] == kInvalidIrStructId &&
            program.registerArrayTypes[instruction.result] == kInvalidIrArrayId &&
            program.registerArrayTypes[instruction.first] == kInvalidIrArrayId &&
            program.registerContainerTypes[instruction.result] == kInvalidIrContainerId &&
            program.registerContainerTypes[instruction.first] == kInvalidIrContainerId &&
            program.registerReferenceTypes[instruction.result] == kInvalidIrReferenceId &&
            program.registerReferenceTypes[instruction.first] == kInvalidIrReferenceId;
        if (!exact && !enumErasure)
        {
            return mismatch();
        }
        break;
    }
    case BytecodeOpcode::LoadGlobal:
        if (instruction.global >= program.globalTypes.size() ||
            !registerMatches(program,
                             instruction.result,
                             IrTypeMetadata{
                                 .type = program.globalTypes[instruction.global],
                                 .enumType = program.globalEnumTypes[instruction.global],
                                 .structType = program.globalStructTypes[instruction.global],
                                 .arrayType = program.globalArrayTypes[instruction.global],
                                 .containerType = program.globalContainerTypes[instruction.global],
                                 .referenceType = program.globalReferenceTypes[instruction.global],
                             }))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::StoreGlobal:
        if (instruction.global >= program.globalTypes.size() ||
            !registerMatches(program,
                             instruction.first,
                             IrTypeMetadata{
                                 .type = program.globalTypes[instruction.global],
                                 .enumType = program.globalEnumTypes[instruction.global],
                                 .structType = program.globalStructTypes[instruction.global],
                                 .arrayType = program.globalArrayTypes[instruction.global],
                                 .containerType = program.globalContainerTypes[instruction.global],
                                 .referenceType = program.globalReferenceTypes[instruction.global],
                             }))
        {
            return mismatch();
        }
        break;

    case BytecodeOpcode::AddI32Checked:
    case BytecodeOpcode::SubtractI32Checked:
    case BytecodeOpcode::MultiplyI32Checked:
    case BytecodeOpcode::DivideI32Checked:
    case BytecodeOpcode::RemainderI32Checked:
        if (!isIntegerType(type(instruction.result)) || enumType(instruction.result) != kInvalidIrEnumId ||
            enumType(instruction.first) != kInvalidIrEnumId || enumType(instruction.second) != kInvalidIrEnumId ||
            !registersMatch(program, instruction.result, instruction.first) ||
            !registersMatch(program, instruction.first, instruction.second))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::BitwiseAndI32:
    case BytecodeOpcode::BitwiseOrI32:
    case BytecodeOpcode::BitwiseXorI32:
        if (!isIntegerType(type(instruction.result)) ||
            !registersMatch(program, instruction.result, instruction.first) ||
            !registersMatch(program, instruction.first, instruction.second))
        {
            return mismatch();
        }
        if (const IrEnumId operationEnum = enumType(instruction.result);
            operationEnum != kInvalidIrEnumId &&
            (operationEnum >= program.enumTypes.size() || !program.enumTypes[operationEnum].isFlags))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::ShiftLeftChecked:
    case BytecodeOpcode::ShiftRightChecked:
        if (!isIntegerType(type(instruction.result)) || !isIntegerType(type(instruction.second)) ||
            enumType(instruction.result) != kInvalidIrEnumId || enumType(instruction.first) != kInvalidIrEnumId ||
            enumType(instruction.second) != kInvalidIrEnumId ||
            !registersMatch(program, instruction.result, instruction.first))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::NegateI32Checked:
        if (!isSignedIntegerType(type(instruction.result)) || enumType(instruction.result) != kInvalidIrEnumId ||
            enumType(instruction.first) != kInvalidIrEnumId ||
            !registersMatch(program, instruction.result, instruction.first))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::BitwiseNotI32:
        if (!isIntegerType(type(instruction.result)) || enumType(instruction.result) != kInvalidIrEnumId ||
            enumType(instruction.first) != kInvalidIrEnumId ||
            !registersMatch(program, instruction.result, instruction.first))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::ConvertIntegerChecked:
        if (!isIntegerType(type(instruction.first)) || !isIntegerType(type(instruction.result)) ||
            enumType(instruction.first) != kInvalidIrEnumId || enumType(instruction.result) != kInvalidIrEnumId)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::ConvertNumericChecked:
        if ((!isIntegerType(type(instruction.first)) && !isFloatingType(type(instruction.first))) ||
            (!isIntegerType(type(instruction.result)) && !isFloatingType(type(instruction.result))) ||
            enumType(instruction.first) != kInvalidIrEnumId || enumType(instruction.result) != kInvalidIrEnumId)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::StringFormat:
    {
        if (type(instruction.first) != ValueType::String || type(instruction.second) != ValueType::Container ||
            type(instruction.result) != ValueType::String)
        {
            return mismatch();
        }
        const auto mapId = program.registerContainerTypes[instruction.second];
        if (mapId >= program.containerTypes.size())
        {
            return mismatch();
        }
        const auto& map = program.containerTypes[mapId];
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
    case BytecodeOpcode::ScalarToString:
        if (!(type(instruction.first) == ValueType::Bool || isIntegerType(type(instruction.first)) ||
              isFloatingType(type(instruction.first)) || type(instruction.first) == ValueType::Char) ||
            type(instruction.result) != ValueType::String)
        {
            return mismatch();
        }
        if (enumType(instruction.first) != kInvalidIrEnumId)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::LibraryCall:
        if (!detail::libraryCallSignatureMatches(
                instruction.fieldIndex,
                instruction.argumentCount,
                metadata(instruction.result),
                [&](std::uint32_t index)
                {
                    return metadata(program.callArguments[instruction.argumentOffset + index]);
                },
                [&](IrReferenceId id) -> const IrReferenceType*
                {
                    return id < program.referenceTypes.size() ? &program.referenceTypes[id] : nullptr;
                },
                [&](IrArrayId id) -> const IrArrayType*
                {
                    return id < program.arrayTypes.size() ? &program.arrayTypes[id] : nullptr;
                },
                [&](IrEnumId id)
                {
                    return id >= program.enumTypes.size() || program.enumTypes[id].isFlags;
                },
                [&](IrStructId id)
                {
                    return id < program.structTypes.size() ? program.structTypes[id].libraryKind
                                                           : runtime::LibraryStructKind::None;
                },
                [&](IrEnumId id)
                {
                    return id < program.enumTypes.size() ? program.enumTypes[id].libraryKind
                                                         : runtime::LibraryEnumKind::None;
                }))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::FloatApproxEqual:
        if (type(instruction.result) != ValueType::Bool || instruction.argumentCount != 4)
        {
            return mismatch();
        }
        for (std::uint32_t index = 0; index < 4; ++index)
        {
            if (!isFloatingType(type(program.callArguments[instruction.argumentOffset + index])) ||
                type(program.callArguments[instruction.argumentOffset + index]) !=
                    type(program.callArguments[instruction.argumentOffset]))
            {
                return mismatch();
            }
        }
        break;
    case BytecodeOpcode::StringSplit:
    {
        if (instruction.result >= program.registerTypes.size())
        {
            return mismatch();
        }
        const auto array = program.registerArrayTypes[instruction.result];
        if (type(instruction.result) != ValueType::DynamicArray || array >= program.arrayTypes.size() ||
            !program.arrayTypes[array].dynamic || program.arrayTypes[array].element.type != ValueType::String ||
            type(instruction.first) != ValueType::String || type(instruction.second) != ValueType::String)
        {
            return mismatch();
        }
        break;
    }
    case BytecodeOpcode::StringViewFind:
    case BytecodeOpcode::StringViewFindLast:
    {
        if (instruction.third >= program.registerTypes.size())
        {
            return mismatch();
        }
        const auto reference = program.registerReferenceTypes[instruction.third];
        if ((!isStringViewType(type(instruction.first))) || type(instruction.second) != ValueType::String ||
            type(instruction.third) != ValueType::Reference || type(instruction.result) != ValueType::Bool ||
            reference >= program.referenceTypes.size() || program.referenceTypes[reference].readOnly ||
            program.referenceTypes[reference].target.type != ValueType::U64 ||
            program.referenceTypes[reference].target.enumType != kInvalidIrEnumId)
        {
            return mismatch();
        }
        break;
    }
    case BytecodeOpcode::StringViewSubstring:
        if ((!isStringViewType(type(instruction.first))) || type(instruction.second) != ValueType::U64 ||
            type(instruction.third) != ValueType::U64 || enumType(instruction.second) != kInvalidIrEnumId ||
            enumType(instruction.third) != kInvalidIrEnumId || type(instruction.result) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::StringCodepointNext:
    case BytecodeOpcode::StringGraphemeNext:
        if (type(instruction.first) != (instruction.opcode == BytecodeOpcode::StringGraphemeNext
                                            ? ValueType::StringGraphemesView
                                            : ValueType::StringCodepointsView) ||
            type(instruction.second) != ValueType::U64 ||
            type(instruction.third) !=
                (instruction.opcode == BytecodeOpcode::StringGraphemeNext ? ValueType::String : ValueType::Char) ||
            enumType(instruction.second) != kInvalidIrEnumId || type(instruction.result) != ValueType::Bool)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::StringReplace:
    case BytecodeOpcode::StringReplaceFirst:
        if (type(instruction.result) != ValueType::String || type(instruction.first) != ValueType::String ||
            type(instruction.second) != ValueType::String || type(instruction.third) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::ConcatStrings:
        if (type(instruction.result) != ValueType::String || instruction.argumentCount == 0 ||
            instruction.argumentCount > kMaxStringConcatParts)
        {
            return mismatch();
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (type(program.callArguments[instruction.argumentOffset + index]) != ValueType::String)
            {
                return mismatch();
            }
        }
        break;
    case BytecodeOpcode::ConvertCharChecked:
        if (!((type(instruction.first) == ValueType::Char && isIntegerType(type(instruction.result))) ||
              (isIntegerType(type(instruction.first)) && type(instruction.result) == ValueType::Char)) ||
            enumType(instruction.first) != kInvalidIrEnumId || enumType(instruction.result) != kInvalidIrEnumId)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::ValidateEnum:
        if (instruction.enumType >= program.enumTypes.size())
        {
            return mismatch();
        }
        if (!registerMatches(program,
                             instruction.first,
                             IrTypeMetadata{
                                 .type = program.enumTypes[instruction.enumType].underlyingType,
                             }) ||
            !registerMatches(program,
                             instruction.result,
                             IrTypeMetadata{
                                 .type = program.enumTypes[instruction.enumType].underlyingType,
                                 .enumType = instruction.enumType,
                             }))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::MakeStruct:
    {
        if (instruction.structType >= program.structTypes.size())
        {
            return mismatch();
        }
        const BytecodeStructType& structure = program.structTypes[instruction.structType];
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
            instruction.argumentCount != structure.fields.size())
        {
            return mismatch();
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (!registerMatches(
                    program, program.callArguments[instruction.argumentOffset + index], structure.fields[index]))
            {
                return mismatch();
            }
        }
        break;
    }
    case BytecodeOpcode::LoadStructField:
    case BytecodeOpcode::StoreStructField:
    {
        if (instruction.structType >= program.structTypes.size())
        {
            return mismatch();
        }
        const BytecodeStructType& structure = program.structTypes[instruction.structType];
        if (instruction.fieldIndex >= structure.fields.size() ||
            !registerMatches(program,
                             instruction.first,
                             IrTypeMetadata{
                                 .type = ValueType::Struct,
                                 .structType = instruction.structType,
                             }))
        {
            return mismatch();
        }
        const IrRegister value =
            instruction.opcode == BytecodeOpcode::LoadStructField ? instruction.result : instruction.second;
        if (!registerMatches(program, value, structure.fields[instruction.fieldIndex]))
        {
            return mismatch();
        }
        break;
    }
    case BytecodeOpcode::MakeArray:
    {
        if (instruction.arrayType >= program.arrayTypes.size())
        {
            return mismatch();
        }
        const BytecodeArrayType& array = program.arrayTypes[instruction.arrayType];
        if (!registerMatches(program, instruction.result, arrayValueMetadata(instruction.arrayType, array)) ||
            (!array.dynamic && instruction.argumentCount != array.length))
        {
            return mismatch();
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (!registerMatches(program, program.callArguments[instruction.argumentOffset + index], array.element))
            {
                return mismatch();
            }
        }
        break;
    }
    case BytecodeOpcode::LoadArrayElement:
    case BytecodeOpcode::StoreArrayElement:
    {
        if (instruction.arrayType >= program.arrayTypes.size())
        {
            return mismatch();
        }
        const BytecodeArrayType& array = program.arrayTypes[instruction.arrayType];
        if (!registerMatches(program, instruction.first, arrayValueMetadata(instruction.arrayType, array)) ||
            !isIntegerType(type(instruction.second)) || enumType(instruction.second) != kInvalidIrEnumId ||
            !registerMatches(program, instruction.result, array.element))
        {
            return mismatch();
        }
        break;
    }
    case BytecodeOpcode::ConvertArray:
    {
        if (instruction.arrayType >= program.arrayTypes.size() || instruction.first >= program.registerTypes.size())
        {
            return mismatch();
        }
        const BytecodeArrayType& destination = program.arrayTypes[instruction.arrayType];
        const IrArrayId sourceId = program.registerArrayTypes[instruction.first];
        if (sourceId >= program.arrayTypes.size() ||
            !registerMatches(program, instruction.result, arrayValueMetadata(instruction.arrayType, destination)))
        {
            return mismatch();
        }
        const BytecodeArrayType& source = program.arrayTypes[sourceId];
        if (source.dynamic == destination.dynamic || !metadataMatches(source.element, destination.element) ||
            !registerMatches(program, instruction.first, arrayValueMetadata(sourceId, source)))
        {
            return mismatch();
        }
        break;
    }
    case BytecodeOpcode::ArrayLength:
    case BytecodeOpcode::ArrayCapacity:
    {
        if (instruction.arrayType >= program.arrayTypes.size())
        {
            return mismatch();
        }
        const BytecodeArrayType& array = program.arrayTypes[instruction.arrayType];
        const auto expected = arrayValueMetadata(instruction.arrayType, array);
        bool matches = registerMatches(program, instruction.first, expected);
        if (type(instruction.first) == ValueType::Reference)
        {
            const auto reference = program.registerReferenceTypes[instruction.first];
            matches = reference < program.referenceTypes.size() && program.referenceTypes[reference].target == expected;
        }
        if (type(instruction.result) != ValueType::U64 || !matches ||
            (instruction.opcode == BytecodeOpcode::ArrayCapacity && !array.dynamic))
        {
            return mismatch();
        }
        break;
    }
    case BytecodeOpcode::ArrayPush:
    case BytecodeOpcode::ArrayPop:
    case BytecodeOpcode::ArrayRemove:
    case BytecodeOpcode::ArrayResize:
    case BytecodeOpcode::ArrayReserve:
    case BytecodeOpcode::ArrayClear:
    {
        if (instruction.arrayType >= program.arrayTypes.size())
        {
            return mismatch();
        }
        const BytecodeArrayType& array = program.arrayTypes[instruction.arrayType];
        if (!array.dynamic)
        {
            return mismatch();
        }
        const auto expected = arrayValueMetadata(instruction.arrayType, array);
        if (type(instruction.first) == ValueType::Reference)
        {
            const auto id = program.registerReferenceTypes[instruction.first];
            if (id >= program.referenceTypes.size() || program.referenceTypes[id].readOnly ||
                program.referenceTypes[id].target != expected)
            {
                return mismatch();
            }
        }
        else if (!registerMatches(program, instruction.first, expected))
        {
            return mismatch();
        }
        if (instruction.opcode == BytecodeOpcode::ArrayPush &&
            !registerMatches(program, instruction.second, array.element))
        {
            return mismatch();
        }
        if ((instruction.opcode == BytecodeOpcode::ArrayPop || instruction.opcode == BytecodeOpcode::ArrayRemove) &&
            !registerMatches(program, instruction.result, array.element))
        {
            return mismatch();
        }
        if ((instruction.opcode == BytecodeOpcode::ArrayRemove || instruction.opcode == BytecodeOpcode::ArrayResize ||
             instruction.opcode == BytecodeOpcode::ArrayReserve) &&
            (!isIntegerType(type(instruction.second)) || enumType(instruction.second) != kInvalidIrEnumId))
        {
            return mismatch();
        }
        if (instruction.opcode == BytecodeOpcode::ArrayResize &&
            !registerMatches(program, instruction.third, array.element))
        {
            return mismatch();
        }
        break;
    }
    case BytecodeOpcode::MakeMap:
    {
        if (instruction.containerType >= program.containerTypes.size() ||
            program.containerTypes[instruction.containerType].kind != ContainerKind::FlatMap ||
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
        const BytecodeContainerType& map = program.containerTypes[instruction.containerType];
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            const IrTypeMetadata& expected = index % 2U == 0 ? map.key : map.value;
            if (!registerMatches(program, program.callArguments[instruction.argumentOffset + index], expected))
            {
                return mismatch();
            }
        }
        break;
    }
    case BytecodeOpcode::LoadMapValue:
    case BytecodeOpcode::StoreMapValue:
    {
        if (instruction.containerType >= program.containerTypes.size() ||
            program.containerTypes[instruction.containerType].kind != ContainerKind::FlatMap)
        {
            return mismatch();
        }
        const BytecodeContainerType& map = program.containerTypes[instruction.containerType];
        const IrTypeMetadata expected{.type = ValueType::Container, .containerType = instruction.containerType};
        if (type(instruction.first) == ValueType::Reference)
        {
            const auto id = program.registerReferenceTypes[instruction.first];
            if (instruction.opcode != BytecodeOpcode::StoreMapValue || id >= program.referenceTypes.size() ||
                program.referenceTypes[id].readOnly || program.referenceTypes[id].target != expected)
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
    case BytecodeOpcode::MapLength:
        if (instruction.containerType >= program.containerTypes.size() ||
            program.containerTypes[instruction.containerType].kind != ContainerKind::FlatMap ||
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
    case BytecodeOpcode::MapContains:
    case BytecodeOpcode::MapRemove:
    case BytecodeOpcode::MapTryGet:
    case BytecodeOpcode::MapClear:
    {
        if (instruction.containerType >= program.containerTypes.size() ||
            program.containerTypes[instruction.containerType].kind != ContainerKind::FlatMap)
        {
            return mismatch();
        }
        const BytecodeContainerType& map = program.containerTypes[instruction.containerType];
        const IrTypeMetadata expected{.type = ValueType::Container, .containerType = instruction.containerType};
        if (type(instruction.first) == ValueType::Reference)
        {
            if (instruction.opcode != BytecodeOpcode::MapRemove && instruction.opcode != BytecodeOpcode::MapClear)
            {
                return mismatch();
            }
            const auto id = program.registerReferenceTypes[instruction.first];
            if (id >= program.referenceTypes.size() || program.referenceTypes[id].readOnly ||
                program.referenceTypes[id].target != expected)
            {
                return mismatch();
            }
        }
        else if (!registerMatches(program, instruction.first, expected))
        {
            return mismatch();
        }
        if (instruction.opcode != BytecodeOpcode::MapClear && !registerMatches(program, instruction.second, map.key))
        {
            return mismatch();
        }
        if ((instruction.opcode == BytecodeOpcode::MapContains || instruction.opcode == BytecodeOpcode::MapTryGet) &&
            type(instruction.result) != ValueType::Bool)
        {
            return mismatch();
        }
        if (instruction.opcode == BytecodeOpcode::MapTryGet)
        {
            if (instruction.third >= program.registerTypes.size())
            {
                return mismatch();
            }
            const IrReferenceId outputId = program.registerReferenceTypes[instruction.third];
            if (outputId >= program.referenceTypes.size() || !registerMatches(program,
                                                                              instruction.third,
                                                                              IrTypeMetadata{
                                                                                  .type = ValueType::Reference,
                                                                                  .referenceType = outputId,
                                                                              }))
            {
                return mismatch();
            }
            const BytecodeReferenceType& output = program.referenceTypes[outputId];
            if (output.readOnly || !metadataMatches(output.target, map.value))
            {
                return mismatch();
            }
        }
        break;
    }
    case BytecodeOpcode::LoadMapKeyAt:
    case BytecodeOpcode::LoadMapValueAt:
    {
        if (instruction.containerType >= program.containerTypes.size() ||
            program.containerTypes[instruction.containerType].kind != ContainerKind::FlatMap)
        {
            return mismatch();
        }
        const BytecodeContainerType& map = program.containerTypes[instruction.containerType];
        const IrTypeMetadata& expected = instruction.opcode == BytecodeOpcode::LoadMapKeyAt ? map.key : map.value;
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
    case BytecodeOpcode::MakeReference:
    {
        if (instruction.referenceType >= program.referenceTypes.size() ||
            !registerMatches(program,
                             instruction.result,
                             IrTypeMetadata{
                                 .type = ValueType::Reference,
                                 .referenceType = instruction.referenceType,
                             }))
        {
            return mismatch();
        }
        const BytecodeReferenceType& reference = program.referenceTypes[instruction.referenceType];
        const bool hasGlobal = instruction.global != kInvalidIrGlobalId;
        const bool hasLocal = instruction.first != kInvalidIrRegister;
        if (hasGlobal == hasLocal)
        {
            return mismatch();
        }
        if (hasGlobal)
        {
            if (instruction.global >= program.globalTypes.size() ||
                reference.target.type != program.globalTypes[instruction.global] ||
                reference.target.enumType != program.globalEnumTypes[instruction.global] ||
                reference.target.structType != program.globalStructTypes[instruction.global] ||
                reference.target.arrayType != program.globalArrayTypes[instruction.global] ||
                reference.target.containerType != program.globalContainerTypes[instruction.global] ||
                reference.target.referenceType != program.globalReferenceTypes[instruction.global])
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
    case BytecodeOpcode::LoadReference:
    case BytecodeOpcode::StoreReference:
    {
        if (instruction.referenceType >= program.referenceTypes.size() ||
            !registerMatches(program,
                             instruction.first,
                             IrTypeMetadata{
                                 .type = ValueType::Reference,
                                 .referenceType = instruction.referenceType,
                             }))
        {
            return mismatch();
        }
        const BytecodeReferenceType& reference = program.referenceTypes[instruction.referenceType];
        const IrRegister value =
            instruction.opcode == BytecodeOpcode::LoadReference ? instruction.result : instruction.second;
        if ((instruction.opcode == BytecodeOpcode::StoreReference && reference.readOnly) ||
            !registerMatches(program, value, reference.target))
        {
            return mismatch();
        }
        break;
    }
    case BytecodeOpcode::LoadReferenceFieldPath:
    {
        if (instruction.argumentCount == 0 ||
            !rangeFits(instruction.argumentOffset, instruction.argumentCount, program.fieldPathSteps.size()) ||
            type(instruction.first) != ValueType::Reference || instruction.second != kInvalidIrRegister ||
            instruction.third != kInvalidIrRegister || instruction.immediate != 0 ||
            instruction.unsignedImmediate != 0 || std::bit_cast<std::uint64_t>(instruction.floatImmediate) != 0 ||
            instruction.stringConstant != kInvalidIrStringId || instruction.enumType != kInvalidIrEnumId ||
            instruction.structType != kInvalidIrStructId || instruction.arrayType != kInvalidIrArrayId ||
            instruction.containerType != kInvalidIrContainerId || instruction.referenceType != kInvalidIrReferenceId ||
            instruction.fieldIndex != 0 || instruction.target != kInvalidBytecodeOffset ||
            instruction.callee != kInvalidIrFunctionId || instruction.global != kInvalidIrGlobalId ||
            instruction.operation != kInvalidIrOperationId)
        {
            return mismatch();
        }
        const auto referenceId = program.registerReferenceTypes[instruction.first];
        if (referenceId >= program.referenceTypes.size())
        {
            return mismatch();
        }
        auto selected = program.referenceTypes[referenceId].target;
        for (const auto& step :
             std::span(program.fieldPathSteps).subspan(instruction.argumentOffset, instruction.argumentCount))
        {
            if (selected.type != ValueType::Struct || selected.structType >= program.structTypes.size() ||
                step.fieldIndex >= program.structTypes[selected.structType].fields.size())
            {
                return mismatch();
            }
            selected = program.structTypes[selected.structType].fields[step.fieldIndex];
        }
        if ((selected.type != ValueType::Bool && selected.type != ValueType::Char && !isIntegerType(selected.type) &&
             !isFloatingType(selected.type)) ||
            !registerMatches(program, instruction.result, selected))
        {
            return mismatch();
        }
        break;
    }
    case BytecodeOpcode::ReferenceStructField:
    {
        if (instruction.referenceType >= program.referenceTypes.size() ||
            instruction.structType >= program.structTypes.size() || instruction.first >= program.registerTypes.size())
        {
            return mismatch();
        }
        const auto collectionId = program.registerReferenceTypes[instruction.first];
        if (collectionId >= program.referenceTypes.size() ||
            !registerMatches(program,
                             instruction.first,
                             IrTypeMetadata{.type = ValueType::Reference, .referenceType = collectionId}) ||
            !registerMatches(program,
                             instruction.result,
                             IrTypeMetadata{.type = ValueType::Reference, .referenceType = instruction.referenceType}))
        {
            return mismatch();
        }
        const auto& collection = program.referenceTypes[collectionId];
        const auto& result = program.referenceTypes[instruction.referenceType];
        const auto& structure = program.structTypes[instruction.structType];
        if (instruction.fieldIndex >= structure.fields.size() ||
            !metadataMatches(collection.target,
                             IrTypeMetadata{.type = ValueType::Struct, .structType = instruction.structType}) ||
            !metadataMatches(result.target, structure.fields[instruction.fieldIndex]) ||
            (collection.readOnly && !result.readOnly))
        {
            return mismatch();
        }
        break;
    }
    case BytecodeOpcode::ReferenceArrayElement:
    {
        if (instruction.referenceType >= program.referenceTypes.size() ||
            instruction.arrayType >= program.arrayTypes.size() || instruction.first >= program.registerTypes.size())
        {
            return mismatch();
        }
        const IrReferenceId collectionId = program.registerReferenceTypes[instruction.first];
        if (collectionId >= program.referenceTypes.size() ||
            !registerMatches(program,
                             instruction.first,
                             IrTypeMetadata{
                                 .type = ValueType::Reference,
                                 .referenceType = collectionId,
                             }) ||
            !isIntegerType(type(instruction.second)) || enumType(instruction.second) != kInvalidIrEnumId ||
            !registerMatches(program,
                             instruction.result,
                             IrTypeMetadata{
                                 .type = ValueType::Reference,
                                 .referenceType = instruction.referenceType,
                             }))
        {
            return mismatch();
        }
        const BytecodeReferenceType& collection = program.referenceTypes[collectionId];
        const BytecodeArrayType& array = program.arrayTypes[instruction.arrayType];
        const BytecodeReferenceType& result = program.referenceTypes[instruction.referenceType];
        if (!metadataMatches(collection.target, arrayValueMetadata(instruction.arrayType, array)) ||
            !metadataMatches(result.target, array.element) || (collection.readOnly && !result.readOnly))
        {
            return mismatch();
        }
        break;
    }

    case BytecodeOpcode::AddFloat:
    case BytecodeOpcode::SubtractFloat:
    case BytecodeOpcode::MultiplyFloat:
    case BytecodeOpcode::DivideFloat:
        if (!isFloatingType(type(instruction.result)) ||
            !registersMatch(program, instruction.result, instruction.first) ||
            !registersMatch(program, instruction.first, instruction.second))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::NegateFloat:
    case BytecodeOpcode::FloatFloor:
    case BytecodeOpcode::FloatCeil:
    case BytecodeOpcode::FloatTruncate:
    case BytecodeOpcode::FloatRoundTiesToEven:
    case BytecodeOpcode::FloatRoundTiesAwayFromZero:
        if (!isFloatingType(type(instruction.result)) ||
            !registersMatch(program, instruction.result, instruction.first))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::EqualFloat:
        if (type(instruction.result) != ValueType::Bool || !isFloatingType(type(instruction.first)) ||
            !registersMatch(program, instruction.first, instruction.second))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::FloatIsNaN:
    case BytecodeOpcode::FloatIsFinite:
    case BytecodeOpcode::FloatIsInfinity:
        if (type(instruction.result) != ValueType::Bool || !isFloatingType(type(instruction.first)))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::FloatTryFromIntegerExact:
        if (type(instruction.result) != ValueType::Bool || !isIntegerType(type(instruction.first)) ||
            enumType(instruction.first) != kInvalidIrEnumId || type(instruction.second) != ValueType::Reference ||
            instruction.referenceType >= program.referenceTypes.size() ||
            program.registerReferenceTypes[instruction.second] != instruction.referenceType ||
            program.referenceTypes[instruction.referenceType].readOnly ||
            !isFloatingType(program.referenceTypes[instruction.referenceType].target.type))
        {
            return mismatch();
        }
        break;

    case BytecodeOpcode::ConcatString:
        if (type(instruction.result) != ValueType::String || type(instruction.first) != ValueType::String ||
            type(instruction.second) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::StringContains:
    case BytecodeOpcode::StringStartsWith:
    case BytecodeOpcode::StringEndsWith:
        if (type(instruction.result) != ValueType::Bool || type(instruction.first) != ValueType::String ||
            type(instruction.second) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::StringTrim:
    case BytecodeOpcode::StringTrimStart:
    case BytecodeOpcode::StringTrimEnd:
    case BytecodeOpcode::StringToUpper:
    case BytecodeOpcode::StringToLower:
    case BytecodeOpcode::UnicodeNormalizeNfc:
    case BytecodeOpcode::UnicodeNormalizeNfd:
        if (type(instruction.result) != ValueType::String || type(instruction.first) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::UnicodeIsNormalizedNfc:
    case BytecodeOpcode::UnicodeIsNormalizedNfd:
        if (type(instruction.result) != ValueType::Bool || type(instruction.first) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::MakeStringBytesView:
        if (type(instruction.result) != ValueType::StringBytesView || type(instruction.first) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::MakeStringCodepointsView:
    case BytecodeOpcode::MakeStringGraphemesView:
        if (type(instruction.result) != (instruction.opcode == BytecodeOpcode::MakeStringGraphemesView
                                             ? ValueType::StringGraphemesView
                                             : ValueType::StringCodepointsView) ||
            type(instruction.first) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::StringViewLength:
        if (type(instruction.result) != ValueType::U64 || (!isStringViewType(type(instruction.first))))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::StringViewIndex:
        if ((!isStringViewType(type(instruction.first))) || !isIntegerType(type(instruction.second)) ||
            enumType(instruction.second) != kInvalidIrEnumId ||
            type(instruction.result) != (type(instruction.first) == ValueType::StringBytesView       ? ValueType::U8
                                         : type(instruction.first) == ValueType::StringGraphemesView ? ValueType::String
                                                                                                     : ValueType::Char))
        {
            return mismatch();
        }
        break;

    case BytecodeOpcode::EqualI32:
    case BytecodeOpcode::NotEqualI32:
    case BytecodeOpcode::LessI32:
    case BytecodeOpcode::LessEqualI32:
    case BytecodeOpcode::GreaterI32:
    case BytecodeOpcode::GreaterEqualI32:
        if (type(instruction.result) != ValueType::Bool || !isIntegerType(type(instruction.first)) ||
            !registersMatch(program, instruction.first, instruction.second))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::LessFloat:
    case BytecodeOpcode::LessEqualFloat:
    case BytecodeOpcode::GreaterFloat:
    case BytecodeOpcode::GreaterEqualFloat:
        if (type(instruction.result) != ValueType::Bool || !isFloatingType(type(instruction.first)) ||
            !registersMatch(program, instruction.first, instruction.second))
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::EqualChar:
    case BytecodeOpcode::NotEqualChar:
    case BytecodeOpcode::LessChar:
    case BytecodeOpcode::LessEqualChar:
    case BytecodeOpcode::GreaterChar:
    case BytecodeOpcode::GreaterEqualChar:
        if (type(instruction.result) != ValueType::Bool || type(instruction.first) != ValueType::Char ||
            type(instruction.second) != ValueType::Char)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::EqualString:
    case BytecodeOpcode::NotEqualString:
    case BytecodeOpcode::LessString:
    case BytecodeOpcode::LessEqualString:
    case BytecodeOpcode::GreaterString:
    case BytecodeOpcode::GreaterEqualString:
        if (type(instruction.result) != ValueType::Bool || type(instruction.first) != ValueType::String ||
            type(instruction.second) != ValueType::String)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::EqualBool:
    case BytecodeOpcode::NotEqualBool:
        if (type(instruction.result) != ValueType::Bool || type(instruction.first) != ValueType::Bool ||
            type(instruction.second) != ValueType::Bool)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::NotBool:
        if (type(instruction.result) != ValueType::Bool || type(instruction.first) != ValueType::Bool)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::JumpIfFalse:
    case BytecodeOpcode::Assert:
        if (type(instruction.first) != ValueType::Bool)
        {
            return mismatch();
        }
        break;
    case BytecodeOpcode::NativeCall:
    {
        const auto& binding = program.nativeBindings[instruction.callee];
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            const auto argument = program.callArguments[instruction.argumentOffset + index];
            if (interop::nativeBorrowedType(binding.parameters[index]))
            {
                const auto reference = program.registerReferenceTypes[argument];
                if (program.registerTypes[argument] != ValueType::Reference ||
                    reference >= program.referenceTypes.size())
                {
                    return mismatch();
                }
                const auto& target = program.referenceTypes[reference].target;
                const auto* array =
                    target.arrayType < program.arrayTypes.size() ? &program.arrayTypes[target.arrayType] : nullptr;
                if (!nativeReferenceMatches(binding.parameters[index], program.referenceTypes[reference], array))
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
    case BytecodeOpcode::HostCall:
    {
        const auto& binding = program.hostBindings[instruction.callee];
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (!registerMatches(
                    program, program.callArguments[instruction.argumentOffset + index], binding.parameters[index]))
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
    case BytecodeOpcode::Call:
    {
        const BytecodeFunction& callee = program.functions[instruction.callee];
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (!registersMatch(program,
                                program.callArguments[instruction.argumentOffset + index],
                                callee.parameterRegisters[index]))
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
    case BytecodeOpcode::Return:
        if (function.returnType == ValueType::Void || detail::functionKind(function) == FunctionKind::Generator)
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

} // namespace

std::expected<void, BytecodeVerificationError> verifyBytecodeProgram(const BytecodeProgram& program, bool requireEntry)
{
    return verifyBytecodeProgram(program, requireEntry, BytecodeVerifierLimits{});
}

std::expected<void, BytecodeVerificationError>
verifyBytecodeProgram(const BytecodeProgram& program, bool requireEntry, BytecodeVerifierLimits limits)
{
    try
    {
        if (!limits.memoryResource)
        {
            return fail({}, "null verifier allocation resource", BytecodeVerificationErrorKind::InternalFailure);
        }
        if (!program.callLimits.valid())
        {
            return fail({}, "unsupported project call limits");
        }
        VerificationBudget budget(limits);
        if (auto work = consumeWork(budget, 1); !work)
        {
            return work;
        }
        if (program.fieldPathSteps.size() > std::numeric_limits<std::uint32_t>::max())
        {
            return fail({}, "scalar field path table is not representable");
        }
        if (auto work = consumeWork(budget, program.fieldPathSteps.size()); !work)
        {
            return work;
        }
        for (const auto& step : program.fieldPathSteps)
        {
            if (step.beginOffset > step.endOffset ||
                (step.sourceId == kInvalidSourceId && (step.beginOffset != 0 || step.endOffset != 0)))
            {
                return fail({}, "scalar field path source range is invalid");
            }
        }
        if (program.hostBindings.size() > 65'536)
        {
            return fail({}, "too many host imports");
        }
        std::uint64_t hostBytes = 16;
        for (const auto& binding : program.hostBindings)
        {
            if (binding.parameters.size() > 1024 || binding.provider.size() > std::uint64_t{1024} * 1024U ||
                binding.signature.size() > std::uint64_t{1024} * 1024U)
            {
                return fail({}, "host import exceeds a count or text limit");
            }
            // Charge bounded input traversal before canonical parsing/type expansion.
            const std::uint64_t bytes =
                56U + 24U * binding.parameters.size() + binding.provider.size() + binding.signature.size();
            hostBytes += bytes;
            if (hostBytes > std::uint64_t{16} * 1024U * 1024U)
            {
                return fail({}, "host import section exceeds its size limit");
            }
            if (auto work = consumeWork(budget, bytes * 3U); !work)
            {
                return work;
            }
        }
        if (program.nativeBindings.size() > interop::kMaximumNativeDeclarations)
        {
            return fail({}, "too many native bindings");
        }
        for (const auto& binding : program.nativeBindings)
        {
            if (auto work = consumeWork(budget,
                                        binding.parameters.size() + binding.provider.size() +
                                            binding.declarationIdentity.size() + binding.qualifiedName.size() +
                                            binding.symbol.size() + binding.target.size() + binding.releaseName.size() +
                                            (interop::nativeReturnedTextType(binding.result) ? 8 : 2) +
                                            (interop::nativeTextCounted(binding.result) ? 4 : 0));
                !work)
            {
                return work;
            }
            if (auto work = consumeWork(budget, binding.lengths.size()); !work)
            {
                return work;
            }
            const auto valid = interop::validateNativeBinding(binding);
            if (!valid)
            {
                auto kind = BytecodeVerificationErrorKind::InvalidBytecode;
                if (valid.error().kind == interop::NativeBindingErrorKind::OutOfMemory)
                {
                    kind = BytecodeVerificationErrorKind::OutOfMemory;
                }
                else if (valid.error().kind == interop::NativeBindingErrorKind::ResourceLimit)
                {
                    kind = BytecodeVerificationErrorKind::ResourceLimitExceeded;
                }
                else if (valid.error().kind == interop::NativeBindingErrorKind::InternalFailure)
                {
                    kind = BytecodeVerificationErrorKind::InternalFailure;
                }
                if (kind == BytecodeVerificationErrorKind::InvalidBytecode)
                {
                    return fail({}, "invalid native binding metadata");
                }
                return std::unexpected(BytecodeVerificationError{.kind = kind});
            }
        }
        if (program.nativeBindings.size() > 1 ||
            (program.nativeBindings.size() == 1 && !program.nativeBindings.front().releaseName.empty()))
        {
            if (auto scratch = requireScratch(budget, program.nativeBindings.size() * 2 * sizeof(std::uint32_t));
                !scratch)
            {
                return scratch;
            }
        }
        if (auto work = consumeWork(budget, interop::nativeBindingConsistencyWork(program.nativeBindings)); !work)
        {
            return work;
        }
        if (const auto valid = interop::validateNativeBindingConsistency(program.nativeBindings, budget.resource());
            !valid)
        {
            interop::detail::propagateNativeBindingFailure(valid.error().kind);
            return std::unexpected(BytecodeVerificationError{
                .message = "conflicting native binding targets or declarations",
                .firstNativeBinding = static_cast<std::uint32_t>(valid.error().firstSource),
                .secondNativeBinding = static_cast<std::uint32_t>(valid.error().secondSource)});
        }
        const std::size_t registerCount = program.registerTypes.size();
        if (registerCount > std::numeric_limits<IrRegister>::max() ||
            program.functions.size() > std::numeric_limits<IrFunctionId>::max() ||
            program.globalTypes.size() > std::numeric_limits<IrGlobalId>::max() ||
            program.stringConstants.size() > std::numeric_limits<IrStringId>::max() ||
            program.enumTypes.size() > std::numeric_limits<IrEnumId>::max() ||
            program.structTypes.size() > std::numeric_limits<IrStructId>::max() ||
            program.arrayTypes.size() > std::numeric_limits<IrArrayId>::max() ||
            program.containerTypes.size() > std::numeric_limits<IrContainerId>::max() ||
            program.referenceTypes.size() > std::numeric_limits<IrReferenceId>::max())
        {
            return fail({}, "bytecode table exceeds its stable ID domain");
        }
        if (auto work = consumeWork(budget, program.stringConstants.size()); !work)
        {
            return work;
        }
        for (const auto& text : program.stringConstants)
        {
            if (!std::in_range<std::uint64_t>(text.size()) || !budget.consume(static_cast<std::uint64_t>(text.size())))
            {
                return resourceLimit({}, "bytecode verification work limit exceeded");
            }
            if (!unicode::isValidUtf8(text))
            {
                return fail({}, "invalid UTF-8 string constant");
            }
        }
        if (program.registerEnumTypes.size() != registerCount || program.registerStructTypes.size() != registerCount ||
            program.registerArrayTypes.size() != registerCount ||
            program.registerContainerTypes.size() != registerCount ||
            program.registerReferenceTypes.size() != registerCount)
        {
            return fail({}, "register metadata array lengths do not match");
        }

        const std::size_t globalCount = program.globalTypes.size();
        if (program.globalEnumTypes.size() != globalCount || program.globalStructTypes.size() != globalCount ||
            program.globalArrayTypes.size() != globalCount || program.globalContainerTypes.size() != globalCount ||
            program.globalReferenceTypes.size() != globalCount)
        {
            return fail({}, "global metadata array lengths do not match");
        }

        for (IrEnumId id = 0; id < program.enumTypes.size(); ++id)
        {
            auto result = verifyEnumDefinition(program.enumTypes[id], id, budget);
            if (!result)
            {
                return result;
            }
        }
        for (IrStructId id = 0; id < program.structTypes.size(); ++id)
        {
            const auto& fields = program.structTypes[id].fields;
            const auto hostObject = program.structTypes[id].hostObject;
            if (!interop::validHostObjectType(hostObject) ||
                (hostObject.kind != interop::HostObjectKind::None && !fields.empty()))
            {
                return fail({}, "opaque host object type has invalid ownership, executor or fields");
            }
            if (!detail::libraryStructSchemaMatches(
                    program.structTypes[id].libraryKind,
                    hostObject,
                    fields.size(),
                    [&](std::size_t index)
                    {
                        return fields[index];
                    },
                    [&](IrArrayId array) -> const BytecodeArrayType*
                    {
                        return array < program.arrayTypes.size() ? &program.arrayTypes[array] : nullptr;
                    },
                    [&](IrEnumId enumeration)
                    {
                        return enumeration < program.enumTypes.size() ? program.enumTypes[enumeration].libraryKind
                                                                      : runtime::LibraryEnumKind::None;
                    },
                    [&](IrStructId structure)
                    {
                        return structure < program.structTypes.size() ? program.structTypes[structure].libraryKind
                                                                      : runtime::LibraryStructKind::None;
                    }))
            {
                return fail({}, "struct type has invalid library metadata");
            }
            if (auto work = consumeWork(budget, static_cast<std::uint64_t>(fields.size()) + 1U); !work)
            {
                return work;
            }
            for (std::size_t index = 0; index < fields.size(); ++index)
            {
                auto result = verifyMetadata(program, fields[index], {"struct type", id, "field", index});
                if (!result)
                {
                    return result;
                }
                if (fields[index].type == ValueType::Reference || isStringViewType(fields[index].type) ||
                    fields[index].type == ValueType::ContainerCursor)
                {
                    return fail({},
                                "struct type " + std::to_string(id) + " field " + std::to_string(index) +
                                    " may not store a reference, string view, or private cursor");
                }
            }
        }
        for (IrArrayId id = 0; id < program.arrayTypes.size(); ++id)
        {
            if (auto work = consumeWork(budget, 1); !work)
            {
                return work;
            }
            auto result = verifyMetadata(program, program.arrayTypes[id].element, {"array type", id, "element"});
            if (!result)
            {
                return result;
            }
            if (program.arrayTypes[id].element.type == ValueType::Reference)
            {
                return fail({}, "array type " + std::to_string(id) + " may not store reference elements");
            }
            if (program.arrayTypes[id].dynamic && program.arrayTypes[id].length != 0)
            {
                return fail({}, "dynamic array type " + std::to_string(id) + " has a nonzero fixed length");
            }
        }
        for (IrContainerId id = 0; id < program.containerTypes.size(); ++id)
        {
            if (auto work = consumeWork(budget, 1); !work)
            {
                return work;
            }
            const BytecodeContainerType& type = program.containerTypes[id];
            if (!isValidContainerKind(type.kind))
            {
                return fail({}, "container type " + std::to_string(id) + " has an invalid kind");
            }
            if (isMapContainerKind(type.kind))
            {
                if (auto result = verifyMetadata(program, type.key, {"container type", id, "key"}); !result)
                {
                    return result;
                }
            }
            else if (type.key != IrTypeMetadata{})
            {
                return fail({}, "container type " + std::to_string(id) + " must have absent key metadata");
            }
            if (auto result = verifyMetadata(program, type.value, {"container type", id, "value"}); !result)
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
        for (IrReferenceId id = 0; id < program.referenceTypes.size(); ++id)
        {
            if (auto work = consumeWork(budget, 1); !work)
            {
                return work;
            }
            auto result = verifyMetadata(program, program.referenceTypes[id].target, {"reference type", id, "target"});
            if (!result)
            {
                return result;
            }
            if (program.referenceTypes[id].target.type == ValueType::Reference)
            {
                return fail({}, "reference type " + std::to_string(id) + " may not target another reference");
            }
        }

        for (std::uint32_t id = 0; id < program.hostBindings.size(); ++id)
        {
            const auto& binding = program.hostBindings[id];
            for (const auto& parameter : binding.parameters)
            {
                if (auto result = verifyMetadata(program, parameter, {"host import", id, "parameter"}); !result)
                {
                    return result;
                }
            }
            if (binding.result.type == ValueType::Reference)
            {
                return fail({}, "host import may not return a reference");
            }
            if (binding.result.type != ValueType::Void)
            {
                if (auto result = verifyMetadata(program, binding.result, {"host import", id, "result"}); !result)
                {
                    return result;
                }
            }
        }

        if (auto layouts = verifyFiniteValueLayouts(program, budget); !layouts)
        {
            return layouts;
        }

        if (auto work = consumeWork(budget, registerCount); !work)
        {
            return work;
        }
        for (IrRegister reg = 0; reg < registerCount; ++reg)
        {
            auto result = verifyStoredType(program,
                                           program.registerTypes[reg],
                                           program.registerEnumTypes[reg],
                                           program.registerStructTypes[reg],
                                           program.registerArrayTypes[reg],
                                           program.registerContainerTypes[reg],
                                           program.registerReferenceTypes[reg],
                                           {"register", reg},
                                           true);
            if (!result)
            {
                return result;
            }
        }
        if (auto work = consumeWork(budget, globalCount); !work)
        {
            return work;
        }
        for (IrGlobalId global = 0; global < globalCount; ++global)
        {
            auto result = verifyStoredType(program,
                                           program.globalTypes[global],
                                           program.globalEnumTypes[global],
                                           program.globalStructTypes[global],
                                           program.globalArrayTypes[global],
                                           program.globalContainerTypes[global],
                                           program.globalReferenceTypes[global],
                                           {"global", global});
            if (!result)
            {
                return result;
            }
            if (program.globalTypes[global] == ValueType::Reference)
            {
                return fail({}, "global " + std::to_string(global) + " may not store a reference");
            }
        }

        if (requireEntry && program.entryFunction >= program.functions.size())
        {
            return fail({}, "program entry function is invalid");
        }
        if (program.entryFunction != kInvalidIrFunctionId && program.entryFunction >= program.functions.size())
        {
            return fail({}, "program entry function is invalid");
        }
        if (program.initializerFunction != kInvalidIrFunctionId &&
            program.initializerFunction >= program.functions.size())
        {
            return fail({}, "program initializer function is invalid");
        }

        constexpr std::size_t kUnowned = std::numeric_limits<std::size_t>::max();
        std::uint64_t persistentScratchBytes = 0;
        if (!addStorage<std::size_t>(registerCount, persistentScratchBytes))
        {
            return resourceLimit({}, "bytecode verification scratch-memory size overflows u64");
        }
        if (auto scratch = requireScratch(budget, persistentScratchBytes); !scratch)
        {
            return scratch;
        }
        auto ownership = runtime::HostOwnershipTypes::build(
            typeSchemaView(program),
            budget.resource(),
            {.maximumWork = budget.remainingWork(),
             .maximumScratchBytes = budget.maximumScratchBytes() - persistentScratchBytes});
        if (!ownership)
        {
            throw ownership.error();
        }
        if (auto charged = consumeWork(budget, ownership->workUnits()); !charged)
        {
            return charged;
        }
        if (!checkedAdd(persistentScratchBytes, ownership->storageBytes()))
        {
            return resourceLimit({}, "host ownership scratch-memory size overflows u64");
        }
        std::pmr::vector<std::size_t> registerOwners(registerCount, kUnowned, budget.resource());

        for (IrFunctionId functionId = 0; functionId < program.functions.size(); ++functionId)
        {
            const BytecodeFunction& function = program.functions[functionId];
            std::uint64_t functionWork = function.registerCount;
            if (!checkedAdd(functionWork, function.parameterRegisters.size()) ||
                !checkedAdd(functionWork, function.instructions.size()) || !checkedAdd(functionWork, 1U))
            {
                return resourceLimit(function.range, "bytecode verification work size overflows u64");
            }
            if (auto work = consumeWork(budget, functionWork, function.range); !work)
            {
                return work;
            }
            if (function.entryOffset >= function.instructions.size())
            {
                return fail(function.range, "function entry instruction is out of range");
            }
            if (function.isInitializerDispatcher &&
                (functionId == program.entryFunction || function.entryOffset != 0 || function.registerCount != 0 ||
                 !function.parameterRegisters.empty() || function.returnType != ValueType::Void ||
                 function.concurrency || function.instructions.size() < 2))
            {
                return fail(function.range, "initializer dispatcher has an executable function body");
            }
            if (function.firstRegister == kInvalidIrRegister ||
                !rangeFits(function.firstRegister, function.registerCount, registerCount))
            {
                return fail(function.range, "function has an invalid register range");
            }
            const std::uint64_t registerEnd =
                static_cast<std::uint64_t>(function.firstRegister) + function.registerCount;
            for (IrRegister reg = function.firstRegister; reg < registerEnd; ++reg)
            {
                if (registerOwners[reg] != kUnowned)
                {
                    return fail(function.range, "function register ranges overlap");
                }
                registerOwners[reg] = functionId;
            }
            {
                std::pmr::vector<std::uint64_t> parameterRegistersSeen(0, budget.resource());
                if (!function.parameterRegisters.empty())
                {
                    const std::uint64_t parameterWordCount =
                        (static_cast<std::uint64_t>(function.registerCount) + 63U) / 64U;
                    std::uint64_t parameterScratchBytes = persistentScratchBytes;
                    if (!addStorage<std::uint64_t>(parameterWordCount, parameterScratchBytes))
                    {
                        return resourceLimit(function.range, "bytecode verification scratch-memory size overflows u64");
                    }
                    if (auto scratch = requireScratch(budget, parameterScratchBytes, function.range); !scratch)
                    {
                        return scratch;
                    }
                    parameterRegistersSeen.resize(static_cast<std::size_t>(parameterWordCount), 0);
                }
                if (!validValueType(function.returnType) || function.returnType == ValueType::Invalid)
                {
                    return fail(function.range, "function has an invalid return type");
                }
                if (function.returnType == ValueType::Void &&
                    (function.returnEnumType != kInvalidIrEnumId || function.returnStructType != kInvalidIrStructId ||
                     function.returnArrayType != kInvalidIrArrayId ||
                     function.returnContainerType != kInvalidIrContainerId))
                {
                    return fail(function.range, "void function return metadata unexpectedly contains a nominal type");
                }
                if (function.returnType == ValueType::Reference)
                {
                    return fail(function.range, "function may not return a reference");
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
                                                   {"function", functionId, "return type"});
                    if (!result)
                    {
                        return result;
                    }
                }
                for (const IrRegister reg : function.parameterRegisters)
                {
                    if (reg < function.firstRegister || reg >= registerEnd)
                    {
                        return fail(function.range, "function parameter register is outside its function");
                    }
                    const std::size_t localRegister = static_cast<std::size_t>(reg - function.firstRegister);
                    const std::uint64_t parameterMask = std::uint64_t{1} << (localRegister % 64U);
                    std::uint64_t& parameterWord = parameterRegistersSeen[localRegister / 64U];
                    if ((parameterWord & parameterMask) != 0)
                    {
                        return fail(function.range, "function parameter registers contain a duplicate");
                    }
                    if (program.registerTypes[reg] == ValueType::ContainerCursor)
                    {
                        return fail(function.range, "private container cursor cannot be a function parameter");
                    }
                    parameterWord |= parameterMask;
                }
            }
            for (const BytecodeInstruction& instruction : function.instructions)
            {
                if (function.isInitializerDispatcher)
                {
                    const bool last = &instruction == &function.instructions.back();
                    // Strictly decreasing callees prevent free recursion. Every
                    // finite call-only path reaches a charged, ordinary IR body.
                    if ((last && instruction.opcode != BytecodeOpcode::Return) ||
                        (!last && (instruction.opcode != BytecodeOpcode::Call || instruction.callee >= functionId)))
                    {
                        return fail(instruction.range,
                                    "initializer dispatcher must call earlier functions and then return");
                    }
                }
                // This also charges every consumed scalar field-path step,
                // including instructions that reuse the same table slice.
                std::uint64_t instructionWork = instruction.argumentCount;
                if (!checkedAdd(instructionWork, instruction.argumentCount) || !checkedAdd(instructionWork, 1U))
                {
                    return resourceLimit(instruction.range, "bytecode verification work size overflows u64");
                }
                if (auto work = consumeWork(budget, instructionWork, instruction.range); !work)
                {
                    return work;
                }
                if (instruction.opcode > BytecodeOpcode::LibraryCall)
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
                        return fail(instruction.range, "instruction register is outside its function");
                    }
                }
                if (instruction.stringConstant != kInvalidIrStringId &&
                    instruction.stringConstant >= program.stringConstants.size())
                {
                    return fail(instruction.range, "instruction string constant is out of range");
                }
                if (instruction.enumType != kInvalidIrEnumId && instruction.enumType >= program.enumTypes.size())
                {
                    return fail(instruction.range, "instruction enum type is out of range");
                }
                if (instruction.structType != kInvalidIrStructId &&
                    instruction.structType >= program.structTypes.size())
                {
                    return fail(instruction.range, "instruction struct type is out of range");
                }
                if (instruction.arrayType != kInvalidIrArrayId && instruction.arrayType >= program.arrayTypes.size())
                {
                    return fail(instruction.range, "instruction array type is out of range");
                }
                if (instruction.containerType != kInvalidIrContainerId &&
                    instruction.containerType >= program.containerTypes.size())
                {
                    return fail(instruction.range, "instruction map type is out of range");
                }
                if (instruction.referenceType != kInvalidIrReferenceId &&
                    instruction.referenceType >= program.referenceTypes.size())
                {
                    return fail(instruction.range, "instruction reference type is out of range");
                }
                if (instruction.global != kInvalidIrGlobalId && instruction.global >= globalCount)
                {
                    return fail(instruction.range, "instruction global is out of range");
                }

                if ((instruction.opcode == BytecodeOpcode::Jump || instruction.opcode == BytecodeOpcode::JumpIfFalse) &&
                    instruction.target >= function.instructions.size())
                {
                    return fail(instruction.range, "branch target is outside its function");
                }
                if (instruction.opcode == BytecodeOpcode::HostCall)
                {
                    if (instruction.callee >= program.hostBindings.size() ||
                        instruction.argumentCount != program.hostBindings[instruction.callee].parameters.size())
                    {
                        return fail(instruction.range, "host call binding index or arity is invalid");
                    }
                }
                if (instruction.opcode == BytecodeOpcode::NativeCall)
                {
                    if (instruction.callee >= program.nativeBindings.size() ||
                        instruction.argumentCount != program.nativeBindings[instruction.callee].parameters.size())
                    {
                        return fail(instruction.range, "native call binding index or arity is invalid");
                    }
                }
                if (instruction.opcode == BytecodeOpcode::Call)
                {
                    if (instruction.callee >= program.functions.size())
                    {
                        return fail(instruction.range, "call target is outside the program");
                    }
                    if (!function.isInitializerDispatcher &&
                        program.functions[instruction.callee].isInitializerDispatcher)
                    {
                        return fail(instruction.range, "ordinary execution cannot call an initializer dispatcher");
                    }
                    if (function.isInitializerDispatcher &&
                        (instruction.argumentCount != 0 ||
                         program.functions[instruction.callee].returnType != ValueType::Void))
                    {
                        return fail(instruction.range, "initializer dispatcher requires parameterless void callees");
                    }
                    if (instruction.argumentCount != program.functions[instruction.callee].parameterRegisters.size())
                    {
                        return fail(instruction.range, "call argument count does not match callee");
                    }
                }
                if (instruction.opcode == BytecodeOpcode::FloatApproxEqual && instruction.argumentCount != 4)
                {
                    return fail(instruction.range, "approxEqual requires four floating operands");
                }
                if (instruction.opcode == BytecodeOpcode::LibraryCall)
                {
                    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
                    if (!signature || instruction.argumentCount != signature->argumentCount)
                    {
                        return fail(instruction.range, "library operation or argument count is invalid");
                    }
                }
                if (instruction.opcode == BytecodeOpcode::ConcatStrings &&
                    (instruction.argumentCount == 0 || instruction.argumentCount > kMaxStringConcatParts))
                {
                    return fail(instruction.range, "string batch has invalid operand count");
                }
                if ((instruction.opcode == BytecodeOpcode::Call || instruction.opcode == BytecodeOpcode::NativeCall ||
                     instruction.opcode == BytecodeOpcode::HostCall ||
                     instruction.opcode == BytecodeOpcode::ConcatStrings ||
                     instruction.opcode == BytecodeOpcode::FloatApproxEqual ||
                     instruction.opcode == BytecodeOpcode::LibraryCall ||
                     instruction.opcode == BytecodeOpcode::MakeStruct ||
                     instruction.opcode == BytecodeOpcode::MakeArray || instruction.opcode == BytecodeOpcode::MakeMap ||
                     instruction.opcode == BytecodeOpcode::MakeContainer ||
                     instruction.opcode == BytecodeOpcode::ContainerCall) &&
                    !rangeFits(instruction.argumentOffset, instruction.argumentCount, program.callArguments.size()))
                {
                    return fail(instruction.range, "instruction argument slice is out of range");
                }
                if (instruction.opcode == BytecodeOpcode::Call || instruction.opcode == BytecodeOpcode::NativeCall ||
                    instruction.opcode == BytecodeOpcode::HostCall ||
                    instruction.opcode == BytecodeOpcode::ConcatStrings ||
                    instruction.opcode == BytecodeOpcode::FloatApproxEqual ||
                    instruction.opcode == BytecodeOpcode::LibraryCall ||
                    instruction.opcode == BytecodeOpcode::MakeStruct ||
                    instruction.opcode == BytecodeOpcode::MakeArray || instruction.opcode == BytecodeOpcode::MakeMap ||
                    instruction.opcode == BytecodeOpcode::MakeContainer ||
                    instruction.opcode == BytecodeOpcode::ContainerCall)
                {
                    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                    {
                        const IrRegister reg = program.callArguments[instruction.argumentOffset + index];
                        if (reg < function.firstRegister || reg >= registerEnd)
                        {
                            return fail(instruction.range, "instruction argument register is outside its function");
                        }
                    }
                }
                if ((instruction.opcode == BytecodeOpcode::LoadStructField ||
                     instruction.opcode == BytecodeOpcode::StoreStructField) &&
                    (instruction.structType == kInvalidIrStructId ||
                     instruction.fieldIndex >= program.structTypes[instruction.structType].fields.size()))
                {
                    return fail(instruction.range, "struct field index is out of range");
                }

                if ((instruction.opcode >= BytecodeOpcode::CreateOperation &&
                     instruction.opcode <= BytecodeOpcode::OperationScopeEnd) ||
                    instruction.operation != kInvalidIrOperationId ||
                    (instruction.opcode == BytecodeOpcode::Call &&
                     (detail::functionKind(program.functions[instruction.callee]) != FunctionKind::Ordinary ||
                      instruction.callee == program.entryFunction ||
                      instruction.callee == program.initializerFunction)))
                {
                    if (auto concurrency = detail::verifyConcurrencyInstruction(
                            program,
                            functionId,
                            static_cast<BytecodeOffset>(&instruction - function.instructions.data()),
                            budget);
                        !concurrency)
                    {
                        return concurrency;
                    }
                }
                auto typeResult = verifyScalarInstructionTypes(program, function, instruction);
                if (!typeResult)
                {
                    return typeResult;
                }
            }

            if (auto concurrency =
                    detail::verifyConcurrencyFunction(program, functionId, budget, persistentScratchBytes);
                !concurrency)
            {
                return concurrency;
            }
            auto initializationResult =
                verifyFunctionInitialization(program, function, budget, persistentScratchBytes, *ownership);
            if (!initializationResult)
            {
                return initializationResult;
            }
        }

        if (auto concurrency = detail::verifyConcurrencyEffects(program, budget, persistentScratchBytes); !concurrency)
        {
            return concurrency;
        }
        if (auto work = consumeWork(budget, registerCount); !work)
        {
            return work;
        }
        for (const std::size_t owner : registerOwners)
        {
            if (owner == kUnowned)
            {
                return fail({}, "bytecode contains an unowned register");
            }
        }

        if (program.initializerFunction != kInvalidIrFunctionId)
        {
            const BytecodeFunction& initializer = program.functions[program.initializerFunction];
            if (initializer.returnType != ValueType::Void || !initializer.parameterRegisters.empty())
            {
                return fail(initializer.range, "program initializer must be a parameterless void function");
            }
        }
        if (auto resources = preflightPublicMetadataResources(program, budget, persistentScratchBytes); !resources)
        {
            return resources;
        }
        if (auto publicMetadata = verifyBytecodePublicMetadata(program, false, budget.resource()); !publicMetadata)
        {
            return fail({}, "public function metadata is invalid: " + publicMetadata.error());
        }
        if (auto result = detail::verifyReferenceArguments(program, budget, persistentScratchBytes); !result)
        {
            return result;
        }
        for (IrFunctionId functionId = 0; functionId < program.functions.size(); ++functionId)
        {
            if (auto frames = detail::verifyConcurrencyFrames(program, functionId, budget, persistentScratchBytes);
                !frames)
            {
                return frames;
            }
        }
        if (auto result = detail::verifyHostDestinations(program, *ownership, budget, persistentScratchBytes); !result)
        {
            return result;
        }
        if (auto result = detail::verifyGlobalBorrowReferences(program, *ownership, budget, persistentScratchBytes);
            !result)
        {
            return result;
        }
        return detail::verifyLocalBorrows(program, *ownership, budget, persistentScratchBytes);
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeVerificationErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeVerificationErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeVerificationErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(BytecodeVerificationError{.kind = kind});
    }
    catch (const std::bad_alloc&)
    {
        // Keep the catch path allocation-free so persistent allocation failure
        // cannot escape while constructing the verifier error itself.
        return std::unexpected(BytecodeVerificationError{
            .kind = BytecodeVerificationErrorKind::OutOfMemory,
        });
    }
    catch (const std::length_error&)
    {
        return std::unexpected(BytecodeVerificationError{
            .kind = BytecodeVerificationErrorKind::ResourceLimitExceeded,
        });
    }
    catch (...)
    {
        return std::unexpected(BytecodeVerificationError{
            .kind = BytecodeVerificationErrorKind::InternalFailure,
        });
    }
}

} // namespace litrity
