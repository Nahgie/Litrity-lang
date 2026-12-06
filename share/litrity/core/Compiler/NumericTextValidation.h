#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"

namespace litrity::detail
{
template <class Argument, class Reference>
[[nodiscard]] bool numericTextSignatureMatches(runtime::LibraryOperation operation,
                                               std::uint32_t argumentCount,
                                               const IrTypeMetadata& result,
                                               Argument argument,
                                               Reference reference)
{
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature || signature->arguments != runtime::LibraryArguments::NumericText ||
        signature->argumentCount != argumentCount)
    {
        return false;
    }
    const auto plain = [](const IrTypeMetadata& type, ValueType expected)
    {
        return type.type == expected && type.enumType == kInvalidIrEnumId && type.structType == kInvalidIrStructId &&
               type.arrayType == kInvalidIrArrayId && type.containerType == kInvalidIrContainerId &&
               type.referenceType == kInvalidIrReferenceId;
    };
    const auto output = [&](std::uint32_t index) -> ValueType
    {
        const auto type = argument(index);
        if (type.type != ValueType::Reference || type.enumType != kInvalidIrEnumId ||
            type.structType != kInvalidIrStructId || type.arrayType != kInvalidIrArrayId ||
            type.containerType != kInvalidIrContainerId)
        {
            return ValueType::Invalid;
        }
        const auto* metadata = reference(type.referenceType);
        return metadata && !metadata->readOnly && plain(metadata->target, metadata->target.type) ? metadata->target.type
                                                                                                 : ValueType::Invalid;
    };
    using runtime::LibraryOperation;
    switch (operation)
    {
    case LibraryOperation::TextFormatInteger:
        return plain(result, ValueType::String) && isIntegerType(argument(0).type) &&
               plain(argument(0), argument(0).type) && plain(argument(1), ValueType::U32);
    case LibraryOperation::TextFormatFixed:
    case LibraryOperation::TextFormatScientific:
    case LibraryOperation::TextFormatGeneral:
        return plain(result, ValueType::String) && isFloatingType(argument(0).type) &&
               plain(argument(0), argument(0).type) && plain(argument(1), ValueType::U32);
    case LibraryOperation::TextFormatHex:
        return plain(result, ValueType::String) && isFloatingType(argument(0).type) &&
               plain(argument(0), argument(0).type);
    case LibraryOperation::FloatTryParseHex:
        return plain(result, ValueType::Bool) && plain(argument(0), ValueType::String) && isFloatingType(output(1));
    case LibraryOperation::IntegerTryParsePrefix:
        return plain(result, ValueType::Bool) && plain(argument(0), ValueType::String) &&
               plain(argument(1), ValueType::U32) && isIntegerType(output(2)) && output(3) == ValueType::U64;
    case LibraryOperation::IntegerTryParseNumberPrefix:
        return plain(result, ValueType::Bool) && plain(argument(0), ValueType::String) && isIntegerType(output(1)) &&
               output(2) == ValueType::U64;
    case LibraryOperation::FloatTryParsePrefix:
    case LibraryOperation::FloatTryParseNumberPrefix:
        return plain(result, ValueType::Bool) && plain(argument(0), ValueType::String) && isFloatingType(output(1)) &&
               output(2) == ValueType::U64;
    default:
        return false;
    }
}
} // namespace litrity::detail
