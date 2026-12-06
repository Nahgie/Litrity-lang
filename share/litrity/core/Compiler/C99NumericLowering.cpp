#include "Compiler/SemanticAnalyzer.h"
#include "Compiler/FixedMathTypes.h"
#include "Runtime/FixedMath.h"
#include "Runtime/C99Numeric.h"
#include "Runtime/LibraryOperation.h"

#include <array>
#include <span>
#include <utility>

namespace litrity
{
SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerC99NumericCall(const Expr& call, const Expr& member, runtime::LibraryOperation operation)
{
    using runtime::LibraryOperation;
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature || signature->arguments != runtime::LibraryArguments::C99Numeric)
    {
        error(DiagnosticCode::UnknownMethod, member.range, "unknown mixed numeric function");
        return {};
    }
    if (call.argumentCount != signature->argumentCount)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "library function has an incorrect argument count");
        return {};
    }
    if (runtime::fixedMathOperation(operation))
    {
        return lowerFixedMathCall(call, operation);
    }
    const bool scale = operation == LibraryOperation::MathLdexp || operation == LibraryOperation::MathScalbn ||
                       operation == LibraryOperation::MathScalbln;
    const bool quotient = operation == LibraryOperation::MathRemquo;
    const bool integerResult = operation == LibraryOperation::MathIlogb;
    const bool tryResult = operation == LibraryOperation::MathTryIlogb;
    const auto integerType = operation == LibraryOperation::MathScalbln ? ValueType::I64 : ValueType::I32;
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
    auto floatingType = ValueType::Invalid;
    for (std::uint32_t index = 0; index < call.argumentCount; ++index)
    {
        const auto& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for library functions");
            release();
            return {};
        }
        const bool reference = !scale && index == call.argumentCount - 1 && index != 0;
        auto value = lowerExpr(argument.expression, scale && index == 1 ? integerType : ValueType::Invalid);
        if (reference)
        {
            const auto expected = operation == LibraryOperation::MathModf ? floatingType : ValueType::I32;
            bool valid = value.type == ValueType::Reference && value.referenceType < program_.referenceTypeCount();
            if (valid)
            {
                const auto& metadata = program_.referenceType(value.referenceType);
                valid = !metadata.readOnly && metadata.target.type == expected &&
                        metadata.target.enumType == kInvalidIrEnumId;
            }
            if (!valid)
            {
                if (value.type != ValueType::Invalid)
                {
                    error(DiagnosticCode::TypeMismatch,
                          argument.range,
                          "numeric output requires an explicit mutable reference with the exact target type");
                }
                releaseBorrow(value);
                release();
                return {};
            }
        }
        else
        {
            dereferenceInPlace(value, argument.range);
            if (scale && index == 1)
            {
                convertImplicitInPlace(value, integerType, argument.range);
            }
            else if (!isFloatingType(value.type))
            {
                if (value.type != ValueType::Invalid)
                {
                    error(DiagnosticCode::TypeMismatch, argument.range, "numeric input requires f32 or f64");
                }
                releaseBorrow(value);
                release();
                return {};
            }
            if (value.type == ValueType::Invalid || value.enumType != kInvalidIrEnumId)
            {
                if (value.type != ValueType::Invalid)
                {
                    error(DiagnosticCode::TypeMismatch, argument.range, "numeric input requires a plain scalar");
                }
                releaseBorrow(value);
                release();
                return {};
            }
            if (index == 0)
            {
                floatingType = value.type;
            }
            else if (quotient && value.type != floatingType)
            {
                floatingType = ValueType::F64;
            }
            captureValue(value, argument.range);
            releaseBorrow(value);
            value.temporaryBorrow = false;
        }
        values[index] = std::move(value);
        argumentId = argument.next;
    }
    for (std::uint32_t index = 0; index < call.argumentCount; ++index)
    {
        if (index == 0 || (quotient && index == 1))
        {
            values[index] = convertImplicit(values[index], floatingType, call.range);
        }
        registers[index] = values[index].reg;
    }
    if (quotient && values[0].constantFloat && values[1].constantFloat)
    {
        std::int32_t ignoredQuotient = 0;
        const bool valid =
            floatingType == ValueType::F32
                ? runtime::quotientRemainder(static_cast<float>(*values[0].constantFloat),
                                             static_cast<float>(*values[1].constantFloat),
                                             ignoredQuotient)
                      .has_value()
                : runtime::quotientRemainder(*values[0].constantFloat, *values[1].constantFloat, ignoredQuotient)
                      .has_value();
        if (!valid)
        {
            error(DiagnosticCode::CompileTimeInvalidLibraryArgument,
                  call.range,
                  "remquo requires a finite dividend and nonzero divisor");
            release();
            return {};
        }
    }
    if ((scale || integerResult) && values[0].constantFloat && (!scale || values[1].constantSigned))
    {
        const auto first = *values[0].constantFloat;
        if (scale)
        {
            const auto shift = *values[1].constantSigned;
            const auto result = floatingType == ValueType::F32
                                    ? static_cast<double>(runtime::scaleBinary(static_cast<float>(first), shift))
                                    : runtime::scaleBinary(first, shift);
            return emitFloat(result, floatingType, call.range);
        }
        const auto result = floatingType == ValueType::F32 ? runtime::integerExponent(static_cast<float>(first))
                                                           : runtime::integerExponent(first);
        if (!result)
        {
            error(
                DiagnosticCode::CompileTimeInvalidLibraryArgument, call.range, "ilogb requires a finite nonzero input");
            return {};
        }
        return emitSignedInteger(*result, ValueType::I32, call.range);
    }
    const auto resultType = tryResult ? ValueType::Bool : integerResult ? ValueType::I32 : floatingType;
    const auto result = program_.addRegister(resultType);
    program_.append(currentBlock_,
                    {.opcode = IrOpcode::LibraryCall,
                     .range = call.range,
                     .result = result,
                     .fieldIndex = static_cast<std::uint32_t>(operation),
                     .argumentOffset = program_.appendCallArguments(std::span(registers).first(call.argumentCount)),
                     .argumentCount = call.argumentCount});
    release();
    return TypedValue{.reg = result, .type = resultType};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerFixedMathCall(const Expr& call, runtime::LibraryOperation operation)
{
    const auto& signature = *runtime::librarySignature(static_cast<std::uint32_t>(operation));
    std::array<TypedValue, 4> values{};
    std::array<IrRegister, 4> registers{};
    std::array<std::uint64_t, 3> words{};
    auto width = ValueType::Invalid;
    auto id = call.firstArgument;
    bool constant = true;
    const auto release = [&]
    {
        for (auto& value : values)
        {
            releaseBorrow(value);
        }
    };
    for (std::uint32_t i = 0; i < call.argumentCount; ++i)
    {
        const auto& arg = ast_.argument(id);
        if (!arg.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden, arg.bindingNameRange, "named math arguments are not allowed");
            release();
            return {};
        }
        const auto kind = runtime::fixedMathArgument(operation, i);
        const auto type = detail::fixedMathType(kind, width);
        auto& value = values[i];
        const bool output = runtime::fixedMathOutput(kind);
        value =
            lowerExpr(arg.expression, output || kind == runtime::FixedMathType::Floating ? ValueType::Invalid : type);
        if (output)
        {
            if (value.type != ValueType::Reference || value.referenceType >= program_.referenceTypeCount() ||
                program_.referenceType(value.referenceType).readOnly ||
                program_.referenceType(value.referenceType).target.type != type ||
                program_.referenceType(value.referenceType).target.enumType != kInvalidIrEnumId)
            {
                error(DiagnosticCode::TypeMismatch, arg.range, "expected an exact-width mutable math output reference");
                release();
                return {};
            }
            constant = false;
        }
        else
        {
            dereferenceInPlace(value, arg.range);
            if (kind == runtime::FixedMathType::Floating)
            {
                if (!isFloatingType(value.type))
                {
                    error(DiagnosticCode::TypeMismatch, arg.range, "expected a floating math operand");
                    release();
                    return {};
                }
                if (width != ValueType::F64)
                {
                    width = value.type;
                }
            }
            else
            {
                convertImplicitInPlace(value, type, arg.range);
            }
            if (value.type == ValueType::Invalid || value.enumType != kInvalidIrEnumId)
            {
                if (value.type != ValueType::Invalid)
                {
                    error(DiagnosticCode::TypeMismatch, arg.range, "expected a plain math operand");
                }
                release();
                return {};
            }
            captureValue(value, arg.range);
            releaseBorrow(value);
            value.temporaryBorrow = false;
        }
        id = arg.next;
    }
    if (width == ValueType::Invalid)
    {
        width = ValueType::F64;
    }
    for (std::uint32_t i = 0; i < call.argumentCount; ++i)
    {
        auto& value = values[i];
        const auto kind = runtime::fixedMathArgument(operation, i);
        if (kind == runtime::FixedMathType::Floating)
        {
            convertImplicitInPlace(value, width, call.range);
        }
        registers[i] = value.reg;
        if (runtime::fixedMathOutput(kind))
        {
            continue;
        }
        if (value.constantFloat)
        {
            words[i] = runtime::fixedMathWord(*value.constantFloat);
        }
        else if (value.constantUnsigned)
        {
            words[i] = *value.constantUnsigned;
        }
        else
        {
            constant = false;
        }
    }
    const auto type = detail::fixedMathResultType(signature.result, width);
    if (constant)
    {
        const auto result = width == ValueType::F32 ? runtime::evaluateFixedMath<float>(operation, words)
                                                    : runtime::evaluateFixedMath<double>(operation, words);
        release();
        if (!result)
        {
            error(DiagnosticCode::CompileTimeInvalidLibraryArgument, call.range, "invalid constant math argument");
            return {};
        }
        if (isFloatingType(type))
        {
            return emitFloat(std::bit_cast<double>(result->value), type, call.range);
        }
        return emitUnsignedInteger(result->value, type, call.range);
    }
    const auto result = program_.addRegister(type);
    program_.append(currentBlock_,
                    {.opcode = IrOpcode::LibraryCall,
                     .range = call.range,
                     .result = result,
                     .fieldIndex = static_cast<std::uint32_t>(operation),
                     .argumentOffset = program_.appendCallArguments(std::span(registers).first(call.argumentCount)),
                     .argumentCount = call.argumentCount});
    release();
    return TypedValue{.reg = result, .type = type};
}
} // namespace litrity
