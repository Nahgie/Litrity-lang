#pragma once

#include "Compiler/ComplexValidation.h"

#include "Compiler/TypedIR.h"
#include "Compiler/ArrayAlgorithmValidation.h"
#include "Compiler/ArrayTransferValidation.h"
#include "Compiler/ClosedNumericValidation.h"
#include "Compiler/ClosedTextValidation.h"
#include "Compiler/C99NumericValidation.h"
#include "Compiler/FileStreamValidation.h"
#include "Compiler/TextUtilityValidation.h"
#include "Compiler/TextSetValidation.h"
#include "Compiler/TimeUtilityValidation.h"
#include "Compiler/NumericTextValidation.h"
#include "Compiler/IntegerConversionValidation.h"
#include "Compiler/BinaryValidation.h"
#include "Compiler/CharacterValidation.h"
#include "Compiler/ExtendedLibraryValidation.h"
#include "Runtime/LibraryOperation.h"

#include <cstdint>

namespace litrity::detail
{
[[nodiscard]] inline bool libraryScalarMetadata(const IrTypeMetadata& type) noexcept
{
    return type.enumType == kInvalidIrEnumId && type.structType == kInvalidIrStructId &&
           type.arrayType == kInvalidIrArrayId && type.containerType == kInvalidIrContainerId &&
           type.referenceType == kInvalidIrReferenceId;
}

struct NoLibraryStruct
{
    runtime::LibraryStructKind operator()(IrStructId) const noexcept
    {
        return runtime::LibraryStructKind::None;
    }
};

struct NoLibraryEnum
{
    runtime::LibraryEnumKind operator()(IrEnumId) const noexcept
    {
        return runtime::LibraryEnumKind::None;
    }
};

// Both independent verifiers supply their own bounded register-metadata lookup.
// The argument slice and every register are validated before this helper runs.
template <typename ArgumentMetadata,
          typename ReferenceMetadata,
          typename ArrayMetadata,
          typename EnumFlags,
          typename StructKind = NoLibraryStruct,
          typename EnumKind = NoLibraryEnum>
[[nodiscard]] bool libraryCallSignatureMatches(std::uint32_t operation,
                                               std::uint32_t argumentCount,
                                               const IrTypeMetadata& result,
                                               ArgumentMetadata argument,
                                               ReferenceMetadata reference,
                                               ArrayMetadata array,
                                               EnumFlags enumFlags,
                                               StructKind structKind = {},
                                               EnumKind enumKind = {})
{
    const auto* signature = runtime::librarySignature(operation);
    if (!signature || signature->argumentCount != argumentCount)
    {
        return false;
    }
    if (signature->arguments == runtime::LibraryArguments::Complex)
    {
        return complexSignatureMatches(
            static_cast<runtime::LibraryOperation>(operation), argumentCount, result, argument, structKind, reference);
    }
    if (runtime::extendedLibraryArguments(signature->arguments))
    {
        return extendedLibrarySignatureMatches(static_cast<runtime::LibraryOperation>(operation),
                                               argumentCount,
                                               result,
                                               argument,
                                               reference,
                                               array,
                                               structKind,
                                               enumKind);
    }
    switch (signature->arguments)
    {
    case runtime::LibraryArguments::ClosedNumeric:
    {
        if (static_cast<runtime::LibraryOperation>(operation) == runtime::LibraryOperation::ArrayShuffle)
        {
            if (result != IrTypeMetadata{} && result != IrTypeMetadata{.type = ValueType::Void})
            {
                return false;
            }
            const auto receiver = argument(0);
            const auto state = argument(1);
            if (receiver != IrTypeMetadata{.type = ValueType::Reference, .referenceType = receiver.referenceType} ||
                state != IrTypeMetadata{.type = ValueType::Reference, .referenceType = state.referenceType})
            {
                return false;
            }
            const auto* owner = reference(receiver.referenceType);
            const auto* rng = reference(state.referenceType);
            if (!owner || owner->readOnly || !rng || rng->readOnly ||
                rng->target != IrTypeMetadata{.type = ValueType::Struct, .structType = rng->target.structType} ||
                structKind(rng->target.structType) != runtime::LibraryStructKind::RandomState)
            {
                return false;
            }
            const auto target = owner->target;
            if ((target.type != ValueType::FixedArray && target.type != ValueType::DynamicArray) ||
                target != IrTypeMetadata{.type = target.type, .arrayType = target.arrayType})
            {
                return false;
            }
            const auto* descriptor = array(target.arrayType);
            return descriptor && descriptor->dynamic == (target.type == ValueType::DynamicArray);
        }
        return closedNumericSignatureMatches(static_cast<runtime::LibraryOperation>(operation),
                                             argumentCount,
                                             result,
                                             argument,
                                             reference,
                                             structKind,
                                             enumKind);
    }
    case runtime::LibraryArguments::ClosedText:
        return closedTextSignatureMatches(static_cast<runtime::LibraryOperation>(operation),
                                          argumentCount,
                                          result,
                                          argument,
                                          reference,
                                          array,
                                          structKind,
                                          enumKind);
    case runtime::LibraryArguments::C99Numeric:
        return c99NumericSignatureMatches(
            static_cast<runtime::LibraryOperation>(operation), argumentCount, result, argument, reference);
    case runtime::LibraryArguments::FileStream:
        return fileStreamSignatureMatches(static_cast<runtime::LibraryOperation>(operation),
                                          argumentCount,
                                          result,
                                          argument,
                                          reference,
                                          array,
                                          structKind,
                                          enumKind);
    case runtime::LibraryArguments::TextUtility:
        return textUtilitySignatureMatches(static_cast<runtime::LibraryOperation>(operation),
                                           argumentCount,
                                           result,
                                           argument,
                                           reference,
                                           array,
                                           structKind,
                                           enumKind);
    case runtime::LibraryArguments::TextSet:
        return textSetSignatureMatches(static_cast<runtime::LibraryOperation>(operation),
                                       argumentCount,
                                       result,
                                       argument,
                                       reference,
                                       array,
                                       structKind,
                                       enumKind);
    case runtime::LibraryArguments::Binary:
        return binarySignatureMatches(static_cast<runtime::LibraryOperation>(operation),
                                      argumentCount,
                                      result,
                                      argument,
                                      reference,
                                      array,
                                      structKind,
                                      enumKind);
    case runtime::LibraryArguments::Character:
        return characterSignatureMatches(static_cast<runtime::LibraryOperation>(operation),
                                         argumentCount,
                                         result,
                                         argument,
                                         reference,
                                         array,
                                         structKind,
                                         enumKind);
    case runtime::LibraryArguments::NumericText:
        return numericTextSignatureMatches(
            static_cast<runtime::LibraryOperation>(operation), argumentCount, result, argument, reference);
    case runtime::LibraryArguments::IntegerConversion:
        return integerConversionSignatureMatches(
            static_cast<runtime::LibraryOperation>(operation), argumentCount, result, argument, reference);
    case runtime::LibraryArguments::TimeUtility:
        return timeUtilitySignatureMatches(static_cast<runtime::LibraryOperation>(operation),
                                           argumentCount,
                                           result,
                                           argument,
                                           reference,
                                           array,
                                           structKind,
                                           enumKind);
    case runtime::LibraryArguments::ArrayTransfer:
        return arrayTransferSignatureMatches(
            static_cast<runtime::LibraryOperation>(operation), result, argument, reference, array);
    default:
        break;
    }
    if (argumentCount == 0)
    {
        return false;
    }
    if (signature->arguments == runtime::LibraryArguments::Array)
    {
        return arrayAlgorithmSignatureMatches(
            static_cast<runtime::LibraryOperation>(operation), result, argument, reference, array, enumFlags);
    }
    if (!libraryScalarMetadata(result))
    {
        return false;
    }
    if (signature->arguments == runtime::LibraryArguments::System)
    {
        if (result.type != ValueType::Bool)
        {
            return false;
        }
        const auto plain = [&](std::uint32_t index, ValueType type)
        {
            const auto current = argument(index);
            return current.type == type && libraryScalarMetadata(current);
        };
        const auto target = [&](std::uint32_t index, bool readOnly) -> const IrTypeMetadata*
        {
            const auto current = argument(index);
            if (current.type != ValueType::Reference || current.enumType != kInvalidIrEnumId ||
                current.structType != kInvalidIrStructId || current.arrayType != kInvalidIrArrayId ||
                current.containerType != kInvalidIrContainerId)
            {
                return nullptr;
            }
            const auto* descriptor = reference(current.referenceType);
            return descriptor && descriptor->readOnly == readOnly ? &descriptor->target : nullptr;
        };
        const auto stringOutput = [&](std::uint32_t index)
        {
            const auto* output = target(index, false);
            return output && output->type == ValueType::String && libraryScalarMetadata(*output);
        };
        const auto arrayArgument = [&](std::uint32_t index, ValueType element, bool readOnly)
        {
            const auto* output = target(index, readOnly);
            if (!output || output->type != ValueType::DynamicArray || output->enumType != kInvalidIrEnumId ||
                output->structType != kInvalidIrStructId || output->containerType != kInvalidIrContainerId ||
                output->referenceType != kInvalidIrReferenceId)
            {
                return false;
            }
            const auto* descriptor = array(output->arrayType);
            return descriptor && descriptor->dynamic && descriptor->element.type == element &&
                   libraryScalarMetadata(descriptor->element);
        };
        using runtime::LibraryOperation;
        switch (static_cast<LibraryOperation>(operation))
        {
        case LibraryOperation::IntegerTryParse:
        {
            const auto* output = target(2, false);
            return plain(0, ValueType::String) && plain(1, ValueType::U32) && output && isIntegerType(output->type) &&
                   libraryScalarMetadata(*output);
        }
        case LibraryOperation::FloatTryParse:
        {
            const auto* output = target(1, false);
            return plain(0, ValueType::String) && output && isFloatingType(output->type) &&
                   libraryScalarMetadata(*output);
        }
        case LibraryOperation::IoReadLine:
        case LibraryOperation::IoReadToken:
            return stringOutput(0);
        case LibraryOperation::IoReadByte:
        case LibraryOperation::IoReadChar:
        {
            const auto* output = target(0, false);
            const auto type = static_cast<LibraryOperation>(operation) == LibraryOperation::IoReadByte
                                  ? ValueType::U8
                                  : ValueType::Char;
            return output && output->type == type && libraryScalarMetadata(*output);
        }
        case LibraryOperation::IoReadChunk:
            return plain(0, ValueType::U64) && arrayArgument(1, ValueType::U8, false);
        case LibraryOperation::IoWriteByte:
            return plain(0, ValueType::U8);
        case LibraryOperation::IoWriteChunk:
        case LibraryOperation::IoTryWriteChunkBuffered:
            return arrayArgument(0, ValueType::U8, true);
        case LibraryOperation::IoWrite:
        case LibraryOperation::IoWriteLine:
        case LibraryOperation::IoWriteError:
        case LibraryOperation::IoPrint:
        case LibraryOperation::IoPrintln:
            return plain(0, ValueType::String);
        case LibraryOperation::FileReadText:
        case LibraryOperation::EnvironmentGet:
            return plain(0, ValueType::String) && stringOutput(1);
        case LibraryOperation::FileWriteText:
            return plain(0, ValueType::String) && plain(1, ValueType::String);
        case LibraryOperation::PathJoin:
            return plain(0, ValueType::String) && plain(1, ValueType::String) && stringOutput(2);
        case LibraryOperation::FileReadBytes:
            return plain(0, ValueType::String) && arrayArgument(1, ValueType::U8, false);
        case LibraryOperation::FileWriteBytes:
            return plain(0, ValueType::String) && arrayArgument(1, ValueType::U8, true);
        case LibraryOperation::DirectoryList:
            return plain(0, ValueType::String) && arrayArgument(1, ValueType::String, false);
        default:
            return false;
        }
    }
    const auto first = argument(0);
    if (!libraryScalarMetadata(first))
    {
        return false;
    }
    if (signature->arguments == runtime::LibraryArguments::TryMath)
    {
        using runtime::LibraryOperation;
        const auto selected = static_cast<LibraryOperation>(operation);
        const bool integer = selected == LibraryOperation::MathTryGcd || selected == LibraryOperation::MathTryLcm;
        if (result.type != ValueType::Bool ||
            (integer                                    ? !isIntegerType(first.type)
             : selected == LibraryOperation::MathTryAbs ? (!isIntegerType(first.type) && !isFloatingType(first.type))
                                                        : !isFloatingType(first.type)))
        {
            return false;
        }
        for (std::uint32_t index = 1; index + 1 < argumentCount; ++index)
        {
            if (argument(index) != first)
            {
                return false;
            }
        }
        const auto output = argument(argumentCount - 1);
        if (output.type != ValueType::Reference || output.enumType != kInvalidIrEnumId ||
            output.structType != kInvalidIrStructId || output.arrayType != kInvalidIrArrayId ||
            output.containerType != kInvalidIrContainerId)
        {
            return false;
        }
        const auto* target = reference(output.referenceType);
        return target && !target->readOnly && target->target == first;
    }
    switch (signature->arguments)
    {
    case runtime::LibraryArguments::Numeric:
        if (!isIntegerType(first.type) && !isFloatingType(first.type))
        {
            return false;
        }
        break;
    case runtime::LibraryArguments::Integer:
        if (!isIntegerType(first.type))
        {
            return false;
        }
        break;
    case runtime::LibraryArguments::Floating:
        if (!isFloatingType(first.type))
        {
            return false;
        }
        break;
    case runtime::LibraryArguments::Unsigned:
    case runtime::LibraryArguments::Rotate:
        if (!isUnsignedIntegerType(first.type))
        {
            return false;
        }
        break;
    case runtime::LibraryArguments::System:
    case runtime::LibraryArguments::IntegerConversion:
    case runtime::LibraryArguments::Array:
    case runtime::LibraryArguments::TryMath:
    case runtime::LibraryArguments::ClosedNumeric:
    case runtime::LibraryArguments::ClosedText:
    case runtime::LibraryArguments::C99Numeric:
    case runtime::LibraryArguments::FileStream:
    case runtime::LibraryArguments::TextUtility:
    case runtime::LibraryArguments::TextSet:
    case runtime::LibraryArguments::Binary:
    case runtime::LibraryArguments::Character:
    case runtime::LibraryArguments::NumericText:
    case runtime::LibraryArguments::TimeUtility:
    case runtime::LibraryArguments::ArrayTransfer:
    case runtime::LibraryArguments::Complex:
    case runtime::LibraryArguments::Utf8Prefix:
    case runtime::LibraryArguments::CharacterDescriptor:
    case runtime::LibraryArguments::TextFormat:
    case runtime::LibraryArguments::Scan:
    case runtime::LibraryArguments::StreamResult:
    case runtime::LibraryArguments::Input:
    case runtime::LibraryArguments::FileBuffer:
    case runtime::LibraryArguments::Collation:
    case runtime::LibraryArguments::TimeZone:
        return false;
    }
    for (std::uint32_t index = 1; index < argumentCount; ++index)
    {
        const auto current = argument(index);
        const auto expected =
            signature->arguments == runtime::LibraryArguments::Rotate && index == 1 ? ValueType::U32 : first.type;
        if (!libraryScalarMetadata(current) || current.type != expected)
        {
            return false;
        }
    }
    switch (signature->result)
    {
    case runtime::LibraryResult::Same:
        return result.type == first.type;
    case runtime::LibraryResult::Bool:
        return result.type == ValueType::Bool;
    case runtime::LibraryResult::U32:
        return result.type == ValueType::U32;
    default:
        return false;
    }
}

template <typename ArgumentMetadata>
[[nodiscard]] bool libraryCallSignatureMatches(std::uint32_t operation,
                                               std::uint32_t argumentCount,
                                               const IrTypeMetadata& result,
                                               ArgumentMetadata argument)
{
    return libraryCallSignatureMatches(
        operation,
        argumentCount,
        result,
        argument,
        [](IrReferenceId) -> const IrReferenceType*
        {
            return nullptr;
        },
        [](IrArrayId) -> const IrArrayType*
        {
            return nullptr;
        },
        [](IrEnumId)
        {
            return true;
        });
}
} // namespace litrity::detail
