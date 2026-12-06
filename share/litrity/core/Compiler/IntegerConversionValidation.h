#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"

namespace litrity::detail
{
template <class Argument, class Reference>
[[nodiscard]] bool integerConversionSignatureMatches(runtime::LibraryOperation operation,
                                                     std::uint32_t count,
                                                     const IrTypeMetadata& result,
                                                     Argument argument,
                                                     Reference reference)
{
    if (operation != runtime::LibraryOperation::IntegerTryFromExact || count != 2)
    {
        return false;
    }
    const auto plain = [](const IrTypeMetadata& metadata, ValueType type)
    {
        return metadata.type == type && metadata.enumType == kInvalidIrEnumId &&
               metadata.structType == kInvalidIrStructId && metadata.arrayType == kInvalidIrArrayId &&
               metadata.containerType == kInvalidIrContainerId && metadata.referenceType == kInvalidIrReferenceId;
    };
    const auto input = argument(0);
    const auto output = argument(1);
    if (!plain(result, ValueType::Bool) || (!isIntegerType(input.type) && !isFloatingType(input.type)) ||
        !plain(input, input.type) || output.type != ValueType::Reference || output.enumType != kInvalidIrEnumId ||
        output.structType != kInvalidIrStructId || output.arrayType != kInvalidIrArrayId ||
        output.containerType != kInvalidIrContainerId)
    {
        return false;
    }
    const auto* target = reference(output.referenceType);
    return target && !target->readOnly && isIntegerType(target->target.type) &&
           plain(target->target, target->target.type);
}
} // namespace litrity::detail
