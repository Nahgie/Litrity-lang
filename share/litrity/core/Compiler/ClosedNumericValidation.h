#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/LibraryType.h"

namespace litrity::detail
{
template <typename Argument, typename Reference, typename StructKind, typename EnumKind>
[[nodiscard]] bool closedNumericSignatureMatches(runtime::LibraryOperation operation,
                                                 std::uint32_t argumentCount,
                                                 const IrTypeMetadata& result,
                                                 Argument argument,
                                                 Reference reference,
                                                 StructKind structKind,
                                                 EnumKind enumKind)
{
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature || signature->argumentCount != argumentCount)
    {
        return false;
    }
    const auto plain = [](const IrTypeMetadata& type, ValueType expected)
    {
        return type.type == expected && type.enumType == kInvalidIrEnumId && type.structType == kInvalidIrStructId &&
               type.arrayType == kInvalidIrArrayId && type.containerType == kInvalidIrContainerId &&
               type.referenceType == kInvalidIrReferenceId;
    };
    const auto structure = [&](const IrTypeMetadata& type, runtime::LibraryStructKind expected)
    {
        return type.type == ValueType::Struct && type.enumType == kInvalidIrEnumId &&
               type.arrayType == kInvalidIrArrayId && type.containerType == kInvalidIrContainerId &&
               type.referenceType == kInvalidIrReferenceId && type.structType != kInvalidIrStructId &&
               structKind(type.structType) == expected;
    };
    const auto target = [&](std::uint32_t index, bool readOnly) -> const IrTypeMetadata*
    {
        const auto type = argument(index);
        if (type.type != ValueType::Reference || type.enumType != kInvalidIrEnumId ||
            type.structType != kInvalidIrStructId || type.arrayType != kInvalidIrArrayId ||
            type.containerType != kInvalidIrContainerId)
        {
            return nullptr;
        }
        const auto* metadata = reference(type.referenceType);
        return metadata && metadata->readOnly == readOnly ? &metadata->target : nullptr;
    };
    const auto integerOutput = [&](std::uint32_t index)
    {
        const auto* type = target(index, false);
        return type && plain(*type, ValueType::I64);
    };
    const auto unit = [&](std::uint32_t index)
    {
        const auto type = argument(index);
        return type.type == ValueType::U32 && type.enumType != kInvalidIrEnumId &&
               enumKind(type.enumType) == runtime::LibraryEnumKind::TimeUnit && type.structType == kInvalidIrStructId &&
               type.arrayType == kInvalidIrArrayId && type.containerType == kInvalidIrContainerId &&
               type.referenceType == kInvalidIrReferenceId;
    };
    using runtime::LibraryOperation;
    switch (operation)
    {
    case LibraryOperation::TimeMonotonicNanoseconds:
        return plain(result, ValueType::U64);
    case LibraryOperation::TimeTryUnixMilliseconds:
        return plain(result, ValueType::Bool) && integerOutput(0);
    case LibraryOperation::TimeTryConvert:
        return plain(result, ValueType::Bool) && plain(argument(0), ValueType::I64) && unit(1) && unit(2) &&
               integerOutput(3);
    case LibraryOperation::TimeTryFromUnixMilliseconds:
    {
        const auto* output = target(2, false);
        return plain(result, ValueType::Bool) && plain(argument(0), ValueType::I64) &&
               plain(argument(1), ValueType::I32) && output && structure(*output, runtime::LibraryStructKind::DateTime);
    }
    case LibraryOperation::TimeTryToUnixMilliseconds:
    {
        const auto* input = target(0, true);
        return plain(result, ValueType::Bool) && input && structure(*input, runtime::LibraryStructKind::DateTime) &&
               plain(argument(1), ValueType::I32) && integerOutput(2);
    }
    case LibraryOperation::TimeTryNormalizeCalendar:
    {
        for (std::uint32_t index = 0; index < 7; ++index)
        {
            if (!plain(argument(index), ValueType::I32))
            {
                return false;
            }
        }
        const auto* output = target(7, false);
        return plain(result, ValueType::Bool) && output && structure(*output, runtime::LibraryStructKind::DateTime);
    }
    case LibraryOperation::RandomSeed:
        return structure(result, runtime::LibraryStructKind::RandomState) && plain(argument(0), ValueType::U64);
    case LibraryOperation::RandomNextU64:
    case LibraryOperation::RandomUniformU64:
    case LibraryOperation::RandomUniformI64:
    case LibraryOperation::RandomUniformF32:
    case LibraryOperation::RandomUniformF64:
    {
        const auto* input = target(0, false);
        const auto expected = operation == LibraryOperation::RandomUniformI64   ? ValueType::I64
                              : operation == LibraryOperation::RandomUniformF32 ? ValueType::F32
                              : operation == LibraryOperation::RandomUniformF64 ? ValueType::F64
                                                                                : ValueType::U64;
        return input && structure(*input, runtime::LibraryStructKind::RandomState) && plain(result, expected) &&
               (argumentCount == 1 || (plain(argument(1), expected) && plain(argument(2), expected)));
    }
    default:
        return false;
    }
}
} // namespace litrity::detail
