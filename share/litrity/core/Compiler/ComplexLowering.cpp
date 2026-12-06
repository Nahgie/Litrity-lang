#include "Compiler/SemanticAnalyzer.h"
#include "Runtime/LibraryOperation.h"

#include <array>
#include <span>
#include <utility>

namespace litrity
{
SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerComplexCall(const Expr& call, const Expr& member)
{
    const auto operation = runtime::findLibraryOperation("complex", member.text);
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature || signature->arguments != runtime::LibraryArguments::Complex || signature->argumentCount == 0 ||
        signature->argumentCount > 3)
    {
        error(DiagnosticCode::UnknownMethod, member.range, "unknown complex function");
        return {};
    }
    if (call.argumentCount != signature->argumentCount)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "complex function has an incorrect argument count");
        return {};
    }
    const bool trying = signature->result == runtime::LibraryResult::Bool;
    const auto inputCount = call.argumentCount - (trying ? 1U : 0U);
    std::array<TypedValue, 3> values;
    std::array<IrRegister, 3> registers{};
    const auto release = [&]
    {
        for (auto& value : values)
        {
            releaseBorrow(value);
        }
    };
    auto argumentId = call.firstArgument;
    auto structure = kInvalidIrStructId;
    for (std::uint32_t index = 0; index < call.argumentCount; ++index)
    {
        const auto& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for complex functions");
            release();
            return {};
        }
        auto value = lowerExpr(argument.expression);
        if (trying && index == inputCount)
        {
            bool valid = value.type == ValueType::Reference && value.referenceType < program_.referenceTypeCount();
            if (valid)
            {
                const auto& target = program_.referenceType(value.referenceType);
                valid = !target.readOnly &&
                        target.target == IrTypeMetadata{.type = ValueType::Struct, .structType = structure};
            }
            if (!valid)
            {
                if (value.type != ValueType::Invalid)
                {
                    error(DiagnosticCode::TypeMismatch,
                          argument.range,
                          "complex try output requires a mutable reference of the exact complex type");
                }
                releaseBorrow(value);
                release();
                return {};
            }
            registers[index] = value.reg;
            values[index] = std::move(value);
            argumentId = argument.next;
            continue;
        }
        if (value.type == ValueType::Reference && value.temporaryBorrow)
        {
            error(DiagnosticCode::TypeMismatch,
                  argument.range,
                  "complex arguments accept values, not explicit ref expressions");
            releaseBorrow(value);
            release();
            return {};
        }
        dereferenceInPlace(value, argument.range);
        const bool complex = value.type == ValueType::Struct && value.structType != kInvalidIrStructId &&
                             value.enumType == kInvalidIrEnumId && value.arrayType == kInvalidIrArrayId &&
                             value.containerType == kInvalidIrContainerId &&
                             value.referenceType == kInvalidIrReferenceId &&
                             (value.structType == libraryStruct(runtime::LibraryStructKind::Complex32) ||
                              value.structType == libraryStruct(runtime::LibraryStructKind::Complex64));
        if (!complex || (index != 0 && value.structType != structure))
        {
            if (value.type != ValueType::Invalid)
            {
                error(DiagnosticCode::TypeMismatch,
                      argument.range,
                      "complex arguments require same-width Complex32 or Complex64 values");
            }
            releaseBorrow(value);
            release();
            return {};
        }
        structure = value.structType;
        // The closed kernel reads every component before publishing its fresh
        // result and cannot call user code. Preserve an earlier local only when
        // evaluating the following argument can mutate storage; the last value
        // has no intervening language operation that could change its contents.
        if (index + 1 < call.argumentCount && expressionMayModifyStorage(ast_.argument(argument.next).expression))
        {
            captureValue(value, argument.range);
        }
        releaseBorrow(value);
        value.temporaryBorrow = false;
        registers[index] = value.reg;
        values[index] = std::move(value);
        argumentId = argument.next;
    }
    using runtime::LibraryOperation;
    const bool scalar = operation == LibraryOperation::ComplexAbs || operation == LibraryOperation::ComplexArg ||
                        operation == LibraryOperation::ComplexReal || operation == LibraryOperation::ComplexImaginary;
    const auto type =
        trying   ? ValueType::Bool
        : scalar ? (structure == libraryStruct(runtime::LibraryStructKind::Complex32) ? ValueType::F32 : ValueType::F64)
                 : ValueType::Struct;
    const auto resultStructure = scalar || trying ? kInvalidIrStructId : structure;
    const auto result = program_.addRegister(type, resultStructure);
    program_.append(currentBlock_,
                    {.opcode = IrOpcode::LibraryCall,
                     .range = call.range,
                     .result = result,
                     .fieldIndex = static_cast<std::uint32_t>(operation),
                     .argumentOffset = program_.appendCallArguments(std::span(registers).first(call.argumentCount)),
                     .argumentCount = call.argumentCount});
    release();
    return TypedValue{.reg = result, .type = type, .structType = resultStructure};
}
}
