#include "Compiler/SemanticAnalyzer.h"
#include "Runtime/LibraryOperation.h"

#include <array>
#include <span>
#include <string>

namespace litrity
{
SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerTryMathCall(const Expr& call, const Expr& member, runtime::LibraryOperation operation)
{
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature || signature->arguments != runtime::LibraryArguments::TryMath)
    {
        error(DiagnosticCode::UnknownMethod, member.range, "unknown try math function");
        return {};
    }
    if (call.argumentCount != signature->argumentCount)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "try math function has an incorrect argument count");
        return {};
    }
    const auto inputCount = call.argumentCount - 1;
    std::array<TypedValue, 2> values;
    auto argumentId = call.firstArgument;
    auto commonType = ValueType::Invalid;
    for (std::uint32_t index = 0; index < inputCount; ++index)
    {
        const auto& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for try math functions");
            return {};
        }
        auto value = dereference(lowerExpr(argument.expression), argument.range);
        const bool integerOnly =
            operation == runtime::LibraryOperation::MathTryGcd || operation == runtime::LibraryOperation::MathTryLcm;
        const bool accepted = operation == runtime::LibraryOperation::MathTryAbs
                                  ? isIntegerType(value.type) || isFloatingType(value.type)
                              : integerOnly ? isIntegerType(value.type)
                                            : isFloatingType(value.type);
        if (!accepted || value.enumType != kInvalidIrEnumId)
        {
            if (value.type != ValueType::Invalid)
            {
                error(DiagnosticCode::TypeMismatch, argument.range, "try math requires plain numeric input");
            }
            releaseBorrow(value);
            return {};
        }
        // Capture before evaluating later arguments, including an output reference
        // that may designate this same input variable or its owning array.
        captureValue(value, argument.range);
        releaseBorrow(value);
        value.temporaryBorrow = false;
        if (index == 0)
        {
            commonType = value.type;
        }
        else if (commonType != value.type)
        {
            if ((isSignedIntegerType(commonType) && isSignedIntegerType(value.type)) ||
                (isUnsignedIntegerType(commonType) && isUnsignedIntegerType(value.type)))
            {
                commonType = integerBitWidth(commonType) >= integerBitWidth(value.type) ? commonType : value.type;
            }
            else if (isFloatingType(commonType) && isFloatingType(value.type))
            {
                commonType = ValueType::F64;
            }
            else
            {
                error(DiagnosticCode::TypeMismatch, argument.range, "try math requires compatible numeric inputs");
                return {};
            }
        }
        values[index] = std::move(value);
        argumentId = argument.next;
    }
    std::array<IrRegister, 3> registers{};
    for (std::uint32_t index = 0; index < inputCount; ++index)
    {
        values[index] = convertImplicit(values[index], commonType, call.range);
        if (values[index].type == ValueType::Invalid)
        {
            return {};
        }
        registers[index] = values[index].reg;
    }
    const auto& outputArgument = ast_.argument(argumentId);
    if (!outputArgument.bindingName.empty())
    {
        error(DiagnosticCode::NamedArgumentForbidden,
              outputArgument.bindingNameRange,
              "named bindings are not allowed for try math functions");
        return {};
    }
    auto output = lowerExpr(outputArgument.expression);
    if (output.type != ValueType::Reference || output.referenceType >= program_.referenceTypeCount())
    {
        if (output.type != ValueType::Invalid)
        {
            error(DiagnosticCode::TypeMismatch, outputArgument.range, "try math output requires explicit mutable ref");
        }
        releaseBorrow(output);
        return {};
    }
    const auto& reference = program_.referenceType(output.referenceType);
    if (reference.readOnly || reference.target.type != commonType || reference.target.enumType != kInvalidIrEnumId)
    {
        error(DiagnosticCode::TypeMismatch,
              outputArgument.range,
              "try math output reference must have the exact result type " + std::string(valueTypeName(commonType)));
        releaseBorrow(output);
        return {};
    }
    registers[inputCount] = output.reg;
    const auto result = program_.addRegister(ValueType::Bool);
    program_.append(currentBlock_,
                    {.opcode = IrOpcode::LibraryCall,
                     .range = call.range,
                     .result = result,
                     .fieldIndex = static_cast<std::uint32_t>(operation),
                     .argumentOffset = program_.appendCallArguments(std::span(registers).first(call.argumentCount)),
                     .argumentCount = call.argumentCount});
    releaseBorrow(output);
    return TypedValue{.reg = result, .type = ValueType::Bool};
}
} // namespace litrity
