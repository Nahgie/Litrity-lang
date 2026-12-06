#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"

namespace litrity::cpp_detail
{
template <class Writer> class ComplexEmitter
{
public:
    explicit ComplexEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emit(const IrInstruction& instruction)
    {
        using runtime::LibraryOperation;
        std::string_view function;
        switch (static_cast<LibraryOperation>(instruction.fieldIndex))
        {
        case LibraryOperation::ComplexAdd:
            function = "Add";
            break;
        case LibraryOperation::ComplexSubtract:
            function = "Subtract";
            break;
        case LibraryOperation::ComplexMultiply:
            function = "Multiply";
            break;
        case LibraryOperation::ComplexDivide:
            function = "Divide";
            break;
        case LibraryOperation::ComplexAbs:
            function = "Abs";
            break;
        case LibraryOperation::ComplexArg:
            function = "Arg";
            break;
        case LibraryOperation::ComplexReal:
            function = "Real";
            break;
        case LibraryOperation::ComplexImaginary:
            function = "Imaginary";
            break;
        case LibraryOperation::ComplexConjugate:
            function = "Conjugate";
            break;
        case LibraryOperation::ComplexProject:
            function = "Project";
            break;
        case LibraryOperation::ComplexSqrt:
            function = "Sqrt";
            break;
        case LibraryOperation::ComplexExp:
        case LibraryOperation::ComplexTryExp:
            function = "Exp";
            break;
        case LibraryOperation::ComplexLog:
        case LibraryOperation::ComplexTryLog:
            function = "Log";
            break;
        case LibraryOperation::ComplexPow:
        case LibraryOperation::ComplexTryPow:
            function = "Pow";
            break;
        case LibraryOperation::ComplexSin:
        case LibraryOperation::ComplexTrySin:
            function = "Sin";
            break;
        case LibraryOperation::ComplexCos:
        case LibraryOperation::ComplexTryCos:
            function = "Cos";
            break;
        case LibraryOperation::ComplexTan:
        case LibraryOperation::ComplexTryTan:
            function = "Tan";
            break;
        case LibraryOperation::ComplexSinh:
        case LibraryOperation::ComplexTrySinh:
            function = "Sinh";
            break;
        case LibraryOperation::ComplexCosh:
        case LibraryOperation::ComplexTryCosh:
            function = "Cosh";
            break;
        case LibraryOperation::ComplexTanh:
        case LibraryOperation::ComplexTryTanh:
            function = "Tanh";
            break;
        case LibraryOperation::ComplexAsin:
            function = "Asin";
            break;
        case LibraryOperation::ComplexAcos:
            function = "Acos";
            break;
        case LibraryOperation::ComplexAtan:
        case LibraryOperation::ComplexTryAtan:
            function = "Atan";
            break;
        case LibraryOperation::ComplexAsinh:
            function = "Asinh";
            break;
        case LibraryOperation::ComplexAcosh:
            function = "Acosh";
            break;
        case LibraryOperation::ComplexAtanh:
        case LibraryOperation::ComplexTryAtanh:
            function = "Atanh";
            break;
        default:
            writer_.unsupported("unsupported complex operation");
            return;
        }
        const bool trying = runtime::librarySignature(instruction.fieldIndex)->result == runtime::LibraryResult::Bool;
        if (writer_.complexLocalBody_)
        {
            writer_.append("    ");
            writer_.reg(instruction.result);
            if (writer_.reusePhase_ &&
                static_cast<LibraryOperation>(instruction.fieldIndex) == LibraryOperation::ComplexArg)
            {
                const auto input = writer_.program_.callArgument(instruction.argumentOffset);
                writer_.append(" = phase(");
                writer_.reg(input);
                writer_.append(".imaginary, ");
                writer_.reg(input);
                writer_.append(".real);\n");
                return;
            }
            writer_.append(" = runtime::complexFunction<runtime::ComplexFunction::");
            writer_.append(function);
            if (static_cast<LibraryOperation>(instruction.fieldIndex) == LibraryOperation::ComplexDivide &&
                writer_.finiteScalarBody_ && !writer_.integerInvocations_.environmentIndependent(writer_.function_))
            {
                const auto kind =
                    writer_.program_.structType(writer_.program_.registerStructType(instruction.result)).libraryKind;
                writer_.append(kind == runtime::LibraryStructKind::Complex32 ? ", float, true" : ", double, true");
                writer_.emittedNearestDivision_ = true;
            }
            writer_.append(">(");
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset));
            if (instruction.argumentCount == 2)
            {
                writer_.append(", ");
                writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + 1));
            }
            writer_.append(");\n");
            return;
        }
        writer_.append(trying ? "    {\n        auto value = cpp_runtime::complexTryEvaluate<runtime::ComplexFunction::"
                              : "    {\n        auto value = cpp_runtime::complexEvaluate<runtime::ComplexFunction::");
        writer_.append(function);
        writer_.append(">(\n            ");
        if (trying)
        {
            writer_.append(writer_.hasManaged_ ? "state.memory" : "nullptr");
        }
        else
        {
            writer_.reg(instruction.result);
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            writer_.append(",\n            ");
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
        }
        writer_.append(")");
        if (trying)
        {
            writer_.finishValue(instruction.result);
        }
        else
        {
            writer_.finishStatus();
        }
    }

private:
    Writer& writer_;
};
} // namespace litrity::cpp_detail
