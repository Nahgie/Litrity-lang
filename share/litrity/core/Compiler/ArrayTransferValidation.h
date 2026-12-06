#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"

namespace litrity::detail
{
template <class Argument, class Reference, class Array>
[[nodiscard]] bool arrayTransferSignatureMatches(runtime::LibraryOperation operation,
                                                 const IrTypeMetadata& result,
                                                 Argument argument,
                                                 Reference reference,
                                                 Array array)
{
    using runtime::LibraryOperation;
    if (operation != LibraryOperation::ArrayInsert && operation != LibraryOperation::ArrayCopyWithin &&
        operation != LibraryOperation::ArrayCopyFrom)
    {
        return false;
    }
    if (result != IrTypeMetadata{} && result != IrTypeMetadata{.type = ValueType::Void})
    {
        return false;
    }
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
    const auto arrayType = [&](const IrTypeMetadata& value) -> const IrArrayType*
    {
        if ((value.type != ValueType::FixedArray && value.type != ValueType::DynamicArray) ||
            value.enumType != kInvalidIrEnumId || value.structType != kInvalidIrStructId ||
            value.containerType != kInvalidIrContainerId || value.referenceType != kInvalidIrReferenceId)
        {
            return nullptr;
        }
        const auto* descriptor = array(value.arrayType);
        return descriptor && descriptor->dynamic == (value.type == ValueType::DynamicArray) ? descriptor : nullptr;
    };
    const auto* receiver = target(0);
    const auto* destination = receiver ? arrayType(receiver->target) : nullptr;
    if (!receiver || receiver->readOnly || !destination)
    {
        return false;
    }
    if (operation == LibraryOperation::ArrayInsert)
    {
        return destination->dynamic && argument(1) == IrTypeMetadata{.type = ValueType::U64} &&
               argument(2) == destination->element;
    }
    const bool external = operation == LibraryOperation::ArrayCopyFrom;
    if (external)
    {
        const auto* source = target(1);
        const auto* sourceArray = source ? arrayType(source->target) : nullptr;
        if (!source || !source->readOnly || !sourceArray || sourceArray->element != destination->element)
        {
            return false;
        }
    }
    const std::uint32_t first = external ? 2 : 1;
    for (std::uint32_t index = first; index < first + 3; ++index)
    {
        if (argument(index) != IrTypeMetadata{.type = ValueType::U64})
        {
            return false;
        }
    }
    return true;
}
}
