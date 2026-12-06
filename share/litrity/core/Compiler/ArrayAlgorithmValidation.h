#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/ArrayAlgorithmOperation.h"

namespace litrity::detail
{
template <typename Argument, typename Reference, typename Array, typename EnumFlags>
[[nodiscard]] bool arrayAlgorithmSignatureMatches(runtime::LibraryOperation operation,
                                                  const IrTypeMetadata& result,
                                                  Argument argument,
                                                  Reference reference,
                                                  Array array,
                                                  EnumFlags enumFlags)
{
    const auto plain = [](IrTypeMetadata value)
    {
        return value.structType == kInvalidIrStructId && value.arrayType == kInvalidIrArrayId &&
               value.containerType == kInvalidIrContainerId && value.referenceType == kInvalidIrReferenceId;
    };
    const auto target = [&](std::uint32_t index) -> const IrReferenceType*
    {
        const auto value = argument(index);
        if (value.type != ValueType::Reference || value.enumType != kInvalidIrEnumId ||
            value.structType != kInvalidIrStructId || value.arrayType != kInvalidIrArrayId ||
            value.containerType != kInvalidIrContainerId)
        {
            return nullptr;
        }
        return reference(value.referenceType);
    };
    const auto arrayType = [&](const IrTypeMetadata& type) -> const IrArrayType*
    {
        if ((type.type != ValueType::FixedArray && type.type != ValueType::DynamicArray) ||
            type.enumType != kInvalidIrEnumId || type.structType != kInvalidIrStructId ||
            type.containerType != kInvalidIrContainerId || type.referenceType != kInvalidIrReferenceId)
        {
            return nullptr;
        }
        const auto* descriptor = array(type.arrayType);
        return descriptor && descriptor->dynamic == (type.type == ValueType::DynamicArray) ? descriptor : nullptr;
    };
    const auto* receiver = target(0);
    if (!receiver || (runtime::arrayAlgorithmMutates(operation) && receiver->readOnly))
    {
        return false;
    }
    const auto* descriptor = arrayType(receiver->target);
    if (!descriptor)
    {
        return false;
    }
    const auto element = descriptor->element;
    const bool reordersOnly =
        operation == runtime::LibraryOperation::ArrayReverse || operation == runtime::LibraryOperation::ArrayFill;
    if (!reordersOnly && (!plain(element) || (!isIntegerType(element.type) && !isFloatingType(element.type) &&
                                              element.type != ValueType::Bool && element.type != ValueType::Char &&
                                              element.type != ValueType::String)))
    {
        return false;
    }
    if (runtime::arrayAlgorithmNumeric(operation) &&
        (element.enumType != kInvalidIrEnumId || (!isIntegerType(element.type) && !isFloatingType(element.type))))
    {
        return false;
    }
    if (runtime::arrayAlgorithmOrdered(operation) &&
        (element.type == ValueType::Bool || (element.enumType != kInvalidIrEnumId && enumFlags(element.enumType))))
    {
        return false;
    }
    using runtime::LibraryOperation;
    if ((operation == LibraryOperation::ArrayIota && !isIntegerType(element.type)) ||
        (operation == LibraryOperation::ArrayTryBinarySearch && isFloatingType(element.type)) ||
        (operation == LibraryOperation::ArrayUniqueAdjacent && !descriptor->dynamic))
    {
        return false;
    }
    const auto& signature = *runtime::librarySignature(static_cast<std::uint32_t>(operation));
    for (std::uint32_t index = 1; index < signature.argumentCount; ++index)
    {
        if (runtime::arrayAlgorithmOutput(operation) == index)
        {
            const auto* output = target(index);
            const auto expected =
                operation == LibraryOperation::ArrayTryIndexOf || operation == LibraryOperation::ArrayTryBinarySearch
                    ? IrTypeMetadata{.type = ValueType::U64}
                    : element;
            if (!output || output->readOnly || output->target != expected)
            {
                return false;
            }
        }
        else if (operation == LibraryOperation::ArrayDot && index == 1)
        {
            const auto* other = target(index);
            const auto* otherArray = other ? arrayType(other->target) : nullptr;
            if (!other || !other->readOnly || !otherArray || !otherArray->dynamic || otherArray->element != element)
            {
                return false;
            }
        }
        else if (argument(index) != element)
        {
            return false;
        }
    }
    switch (signature.result)
    {
    case runtime::LibraryResult::Bool:
        return result == IrTypeMetadata{.type = ValueType::Bool};
    case runtime::LibraryResult::U64:
        return result == IrTypeMetadata{.type = ValueType::U64};
    case runtime::LibraryResult::Void:
        return result == IrTypeMetadata{} || result == IrTypeMetadata{.type = ValueType::Void};
    case runtime::LibraryResult::Element:
        return result == element;
    case runtime::LibraryResult::Array:
    {
        const auto* output = arrayType(result);
        return output && output->dynamic && output->element == element;
    }
    default:
        return false;
    }
}
}
