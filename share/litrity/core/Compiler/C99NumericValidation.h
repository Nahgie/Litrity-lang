#pragma once

#include "Compiler/FixedMathTypes.h"

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"

namespace litrity::detail
{
template <typename Argument, typename Reference>
[[nodiscard]] bool c99NumericSignatureMatches(runtime::LibraryOperation operation,
                                              std::uint32_t argumentCount,
                                              const IrTypeMetadata& result,
                                              Argument argument,
                                              Reference reference)
{
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature || signature->arguments != runtime::LibraryArguments::C99Numeric ||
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
    const auto output = [&](std::uint32_t index, ValueType expected)
    {
        const auto type = argument(index);
        if (type.type != ValueType::Reference || type.enumType != kInvalidIrEnumId ||
            type.structType != kInvalidIrStructId || type.arrayType != kInvalidIrArrayId ||
            type.containerType != kInvalidIrContainerId)
        {
            return false;
        }
        const auto* metadata = reference(type.referenceType);
        return metadata && !metadata->readOnly && plain(metadata->target, expected);
    };
    if (runtime::fixedMathOperation(operation))
    {
        ValueType width = ValueType::F64;
        for (std::uint32_t i = 0; i < argumentCount; ++i)
        {
            const auto kind = runtime::fixedMathArgument(operation, i);
            if (kind == runtime::FixedMathType::Floating)
            {
                width = argument(i).type;
                if (width != ValueType::F32 && width != ValueType::F64)
                {
                    return false;
                }
                break;
            }
        }
        for (std::uint32_t i = 0; i < argumentCount; ++i)
        {
            const auto kind = runtime::fixedMathArgument(operation, i);
            const auto type = fixedMathType(kind, width);
            if (runtime::fixedMathOutput(kind) ? !output(i, type) : !plain(argument(i), type))
            {
                return false;
            }
        }
        return plain(result, fixedMathResultType(signature->result, width));
    }
    const auto floating = argument(0).type;
    if ((floating != ValueType::F32 && floating != ValueType::F64) || !plain(argument(0), floating))
    {
        return false;
    }
    using runtime::LibraryOperation;
    switch (operation)
    {
    case LibraryOperation::MathLdexp:
    case LibraryOperation::MathScalbn:
        return plain(result, floating) && plain(argument(1), ValueType::I32);
    case LibraryOperation::MathScalbln:
        return plain(result, floating) && plain(argument(1), ValueType::I64);
    case LibraryOperation::MathFrexp:
        return plain(result, floating) && output(1, ValueType::I32);
    case LibraryOperation::MathModf:
        return plain(result, floating) && output(1, floating);
    case LibraryOperation::MathIlogb:
        return plain(result, ValueType::I32);
    case LibraryOperation::MathTryIlogb:
        return plain(result, ValueType::Bool) && output(1, ValueType::I32);
    case LibraryOperation::MathRemquo:
        return plain(result, floating) && plain(argument(1), floating) && output(2, ValueType::I32);
    default:
        return false;
    }
}
} // namespace litrity::detail
