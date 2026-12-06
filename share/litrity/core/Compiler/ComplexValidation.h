#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"

namespace litrity::detail
{
template <typename Argument, typename StructKind, typename Reference>
[[nodiscard]] bool complexSignatureMatches(runtime::LibraryOperation operation,
                                           std::uint32_t argumentCount,
                                           const IrTypeMetadata& result,
                                           Argument argument,
                                           StructKind structKind,
                                           Reference reference)
{
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature || signature->arguments != runtime::LibraryArguments::Complex ||
        signature->argumentCount != argumentCount || argumentCount == 0 || argumentCount > 3)
    {
        return false;
    }
    using runtime::LibraryOperation;
    bool scalarResult = false;
    const bool trying = signature->result == runtime::LibraryResult::Bool;
    const auto inputCount = argumentCount - (trying ? 1U : 0U);
    if (inputCount == 0 || inputCount > 2)
    {
        return false;
    }
    switch (operation)
    {
    case LibraryOperation::ComplexAdd:
    case LibraryOperation::ComplexSubtract:
    case LibraryOperation::ComplexMultiply:
    case LibraryOperation::ComplexDivide:
    case LibraryOperation::ComplexConjugate:
    case LibraryOperation::ComplexProject:
    case LibraryOperation::ComplexSqrt:
    case LibraryOperation::ComplexTryExp:
    case LibraryOperation::ComplexTryLog:
    case LibraryOperation::ComplexTryPow:
    case LibraryOperation::ComplexTrySin:
    case LibraryOperation::ComplexTryCos:
    case LibraryOperation::ComplexTryTan:
    case LibraryOperation::ComplexTrySinh:
    case LibraryOperation::ComplexTryCosh:
    case LibraryOperation::ComplexTryTanh:
    case LibraryOperation::ComplexTryAtan:
    case LibraryOperation::ComplexTryAtanh:
    case LibraryOperation::ComplexExp:
    case LibraryOperation::ComplexLog:
    case LibraryOperation::ComplexPow:
    case LibraryOperation::ComplexSin:
    case LibraryOperation::ComplexCos:
    case LibraryOperation::ComplexTan:
    case LibraryOperation::ComplexSinh:
    case LibraryOperation::ComplexCosh:
    case LibraryOperation::ComplexTanh:
    case LibraryOperation::ComplexAsin:
    case LibraryOperation::ComplexAcos:
    case LibraryOperation::ComplexAtan:
    case LibraryOperation::ComplexAsinh:
    case LibraryOperation::ComplexAcosh:
    case LibraryOperation::ComplexAtanh:
        break;
    case LibraryOperation::ComplexAbs:
    case LibraryOperation::ComplexArg:
    case LibraryOperation::ComplexReal:
    case LibraryOperation::ComplexImaginary:
        scalarResult = true;
        break;
    default:
        return false;
    }
    const auto first = argument(0);
    if (first.type != ValueType::Struct || first.structType == kInvalidIrStructId ||
        first != IrTypeMetadata{.type = ValueType::Struct, .structType = first.structType})
    {
        return false;
    }
    const auto kind = structKind(first.structType);
    if (kind != runtime::LibraryStructKind::Complex32 && kind != runtime::LibraryStructKind::Complex64)
    {
        return false;
    }
    for (std::uint32_t index = 1; index < inputCount; ++index)
    {
        if (argument(index) != first)
        {
            return false;
        }
    }
    if (trying)
    {
        const auto output = argument(inputCount);
        if (output != IrTypeMetadata{.type = ValueType::Reference, .referenceType = output.referenceType})
        {
            return false;
        }
        const auto* target = reference(output.referenceType);
        return target && !target->readOnly && target->target == first &&
               result == IrTypeMetadata{.type = ValueType::Bool};
    }
    const auto expected =
        scalarResult
            ? IrTypeMetadata{.type = kind == runtime::LibraryStructKind::Complex32 ? ValueType::F32 : ValueType::F64}
            : first;
    return result == expected;
}
}
