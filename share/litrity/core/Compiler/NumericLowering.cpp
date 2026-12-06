#include "Compiler/SemanticAnalyzer.h"
#include "Compiler/BuiltinMethods.h"
#include "Compiler/ScalarLibraryEvaluation.h"
#include "Runtime/NumericApprox.h"
#include "Runtime/OperationFailure.h"

#include <cstdint>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <type_traits>
#include <utility>

namespace litrity
{
SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerIntegerConstant(const Expr& call, const Expr& member)
{
    if (call.argumentCount != 0)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "integer constants require 0 arguments");
        return {};
    }
    const bool minimum = member.text == "minValue";
    const auto constant = [&]<class Integer>(ValueType type)
    {
        const auto value = minimum ? std::numeric_limits<Integer>::min() : std::numeric_limits<Integer>::max();
        if constexpr (std::is_signed_v<Integer>)
        {
            return emitSignedInteger(value, type, call.range);
        }
        else
        {
            return emitUnsignedInteger(value, type, call.range);
        }
    };
    switch (ast_.expr(member.first).operation)
    {
    case TokenKind::KwI8:
        return constant.operator()<std::int8_t>(ValueType::I8);
    case TokenKind::KwI16:
        return constant.operator()<std::int16_t>(ValueType::I16);
    case TokenKind::KwI32:
        return constant.operator()<std::int32_t>(ValueType::I32);
    case TokenKind::KwI64:
        return constant.operator()<std::int64_t>(ValueType::I64);
    case TokenKind::KwU8:
        return constant.operator()<std::uint8_t>(ValueType::U8);
    case TokenKind::KwU16:
        return constant.operator()<std::uint16_t>(ValueType::U16);
    case TokenKind::KwU32:
        return constant.operator()<std::uint32_t>(ValueType::U32);
    case TokenKind::KwU64:
        return constant.operator()<std::uint64_t>(ValueType::U64);
    default:
        error(DiagnosticCode::InvalidMethodReceiver, member.range, "integer constants require an integer type");
        return {};
    }
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerMathConstant(const Expr& call, const Expr& member)
{
    const auto operation = ast_.expr(member.first).operation;
    if (operation != TokenKind::KwF32 && operation != TokenKind::KwF64)
    {
        error(DiagnosticCode::InvalidMethodReceiver, member.range, "math constants require f32 or f64");
        return {};
    }
    if (call.argumentCount != 0)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "math constants require 0 arguments");
        return {};
    }

    for (const auto& constant : kBuiltinFloatConstants)
    {
        if (member.text == constant.name)
        {
            const bool single = operation == TokenKind::KwF32;
            return emitFloat(single ? static_cast<double>(std::bit_cast<float>(constant.single))
                                    : std::bit_cast<double>(constant.dual),
                             single ? ValueType::F32 : ValueType::F64,
                             call.range);
        }
    }
    return {};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerScalarLibraryCall(const Expr& call,
                                                                      const Expr& member,
                                                                      runtime::LibraryOperation operation,
                                                                      IrRegister destination)
{
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (signature == nullptr)
    {
        error(
            DiagnosticCode::UnknownMethod, member.range, "unknown library function '" + std::string(member.text) + "'");
        return {};
    }
    if (call.argumentCount != signature->argumentCount)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "library function has an incorrect argument count");
        return {};
    }
    std::array<TypedValue, 3> values;
    auto argumentId = call.firstArgument;
    const bool rotate = signature->arguments == runtime::LibraryArguments::Rotate;
    for (std::uint32_t index = 0; index < call.argumentCount; ++index)
    {
        const auto& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for library functions");
            return {};
        }
        auto& value = values[index];
        value = lowerExpr(argument.expression, rotate && index == 1 ? ValueType::U32 : ValueType::Invalid);
        dereferenceInPlace(value, argument.range);
        if (value.type == ValueType::Invalid)
        {
            releaseBorrow(value);
            return {};
        }
        // The scalar operation reads its operands before writing its result.
        // A local needs a snapshot only across a later argument that can mutate it.
        if (value.refersToLocalStorage)
        {
            for (auto next = argument.next; next != kInvalidArgumentId;)
            {
                const auto& later = ast_.argument(next);
                if (expressionMayModifyStorage(later.expression))
                {
                    captureValue(value, argument.range);
                    break;
                }
                next = later.next;
            }
        }
        releaseBorrow(value);
        value.temporaryBorrow = false;
        argumentId = argument.next;
    }
    auto type = values[0].type;
    const bool accepted = [&]
    {
        switch (signature->arguments)
        {
        case runtime::LibraryArguments::Numeric:
            return isIntegerType(type) || isFloatingType(type);
        case runtime::LibraryArguments::Integer:
            return isIntegerType(type);
        case runtime::LibraryArguments::Floating:
            return isFloatingType(type);
        case runtime::LibraryArguments::Unsigned:
        case runtime::LibraryArguments::Rotate:
            return isUnsignedIntegerType(type);
        case runtime::LibraryArguments::System:
            return false;
        case runtime::LibraryArguments::Array:
            return false;
        case runtime::LibraryArguments::TryMath:
            return false;
        }
        return false;
    }();
    if (!accepted)
    {
        error(DiagnosticCode::TypeMismatch, call.range, "library function received an unsupported scalar type");
        return {};
    }
    for (std::uint32_t index = 0; index < call.argumentCount; ++index)
    {
        const auto other = values[index].type;
        if (values[index].enumType != kInvalidIrEnumId || (rotate && index == 1 && !isUnsignedIntegerType(other)))
        {
            error(DiagnosticCode::TypeMismatch, call.range, "library function requires plain numeric arguments");
            return {};
        }
        if (rotate && index == 1)
        {
            values[index] = convertImplicit(values[index], ValueType::U32, call.range);
        }
        else if (type != other)
        {
            if ((isSignedIntegerType(type) && isSignedIntegerType(other)) ||
                (isUnsignedIntegerType(type) && isUnsignedIntegerType(other)))
            {
                type = integerBitWidth(type) >= integerBitWidth(other) ? type : other;
            }
            else if (isFloatingType(type) && isFloatingType(other))
            {
                type = ValueType::F64;
            }
            else
            {
                error(
                    DiagnosticCode::TypeMismatch, call.range, "library function requires compatible numeric arguments");
                return {};
            }
        }
    }
    std::array<IrRegister, 3> registers;
    std::array<std::uint64_t, 3> constants{};
    bool allConstant = true;
    for (std::uint32_t index = 0; index < call.argumentCount; ++index)
    {
        auto& value = values[index];
        convertImplicitInPlace(value, rotate && index == 1 ? ValueType::U32 : type, call.range);
        if (value.type == ValueType::Invalid)
        {
            return {};
        }
        registers[index] = value.reg;
        if (value.constantSigned)
        {
            constants[index] = libraryScalarBits(*value.constantSigned);
        }
        else if (value.constantUnsigned)
        {
            constants[index] = *value.constantUnsigned;
        }
        else if (value.constantFloat)
        {
            constants[index] = libraryScalarBits(*value.constantFloat);
        }
        else
        {
            allConstant = false;
        }
    }
    const auto resultType = signature->result == runtime::LibraryResult::Bool  ? ValueType::Bool
                            : signature->result == runtime::LibraryResult::U32 ? ValueType::U32
                                                                               : type;
    if (allConstant)
    {
        const runtime::MathEvaluationContext evaluation{&stop_,
                                                        [](void*)
                                                        {
                                                            return std::pmr::get_default_resource();
                                                        },
                                                        [](void* state, std::uint64_t)
                                                        {
                                                            if (static_cast<std::stop_token*>(state)->stop_requested())
                                                            {
                                                                throw runtime::CooperativeCancellation{};
                                                            }
                                                        }};
        std::expected<std::uint64_t, runtime::MathError> value;
        try
        {
            value = evaluateScalarLibrary(operation,
                                          type,
                                          constants,
                                          program_.integerOverflowMode() == IntegerOverflowMode::Wrapping,
                                          evaluation);
        }
        catch (const runtime::CooperativeCancellation&)
        {
            return {};
        }
        if (!value)
        {
            error(value.error() == runtime::MathError::IntegerOverflow
                      ? DiagnosticCode::CompileTimeArithmeticOverflow
                      : DiagnosticCode::CompileTimeInvalidLibraryArgument,
                  call.range,
                  "compile-time library argument is outside the operation's domain or range");
            return {};
        }
        if (resultType == ValueType::Bool)
        {
            return emitBool(*value != 0, call.range);
        }
        if (isFloatingType(resultType))
        {
            return emitFloat(libraryScalarValue<double>(*value), resultType, call.range);
        }
        if (isSignedIntegerType(resultType))
        {
            return emitSignedInteger(libraryScalarValue<std::int64_t>(*value), resultType, call.range);
        }
        return emitUnsignedInteger(*value, resultType, call.range);
    }
    const auto result = destination != kInvalidIrRegister && program_.registerType(destination) == resultType
                            ? destination
                            : program_.addRegister(resultType);
    program_.append(currentBlock_,
                    {.opcode = IrOpcode::LibraryCall,
                     .range = call.range,
                     .result = result,
                     .fieldIndex = static_cast<std::uint32_t>(operation),
                     .argumentOffset = program_.appendCallArguments(std::span(registers).first(call.argumentCount)),
                     .argumentCount = call.argumentCount});
    return TypedValue{.reg = result, .type = resultType};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerMathCall(const Expr& call,
                                                             const Expr& member,
                                                             runtime::LibraryOperation libraryOperation,
                                                             IrRegister destination)
{
    if (const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(libraryOperation)))
    {
        switch (signature->arguments)
        {
        case runtime::LibraryArguments::C99Numeric:
            return lowerC99NumericCall(call, member, libraryOperation);
        case runtime::LibraryArguments::TryMath:
            return lowerTryMathCall(call, member, libraryOperation);
        default:
            return lowerScalarLibraryCall(call, member, libraryOperation, destination);
        }
    }
    const auto* method = findBuiltinMethod<BuiltinScope::Math>(member.text);
    if (method == nullptr)
    {
        error(DiagnosticCode::UnknownMethod, member.range, "unknown math function '" + std::string(member.text) + "'");
        return {};
    }
    const bool absolute = method->kind == BuiltinMethodKind::MathAbs;
    const bool minimum = method->kind == BuiltinMethodKind::MathMin;
    const std::uint32_t count = method->argumentCount;
    if (call.argumentCount != count)
    {
        error(DiagnosticCode::ArgumentCountMismatch,
              call.range,
              "math function '" + std::string(member.text) + "' requires " + std::to_string(count) + " arguments");
        return {};
    }
    std::array<TypedValue, 2> values;
    auto argumentId = call.firstArgument;
    for (std::uint32_t index = 0; index < count; ++index)
    {
        const auto& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for math functions");
            return {};
        }
        auto value = dereference(lowerExpr(argument.expression), argument.range);
        if (value.type == ValueType::Invalid)
        {
            releaseBorrow(value);
            return {};
        }
        // Freeze the argument before a later expression can mutate its source.
        captureValue(value, argument.range);
        releaseBorrow(value);
        value.temporaryBorrow = false;
        values[index] = std::move(value);
        argumentId = argument.next;
    }
    auto type = values[0].type;
    const auto nominal = values[0].enumType;
    const bool numeric = isIntegerType(type) || isFloatingType(type);
    if ((!numeric && (absolute || (type != ValueType::Char && type != ValueType::String))) ||
        (absolute && nominal != kInvalidIrEnumId))
    {
        error(DiagnosticCode::TypeMismatch, call.range, "math function received an unsupported argument type");
        return {};
    }
    if (!absolute)
    {
        const auto other = values[1].type;
        if (nominal != values[1].enumType ||
            (nominal != kInvalidIrEnumId && (type != other || program_.enumType(nominal).isFlags)))
        {
            error(DiagnosticCode::TypeMismatch, call.range, "min/max require the same ordered enum type");
            return {};
        }
        if (type != other)
        {
            if ((isSignedIntegerType(type) && isSignedIntegerType(other)) ||
                (isUnsignedIntegerType(type) && isUnsignedIntegerType(other)))
            {
                type = integerBitWidth(type) >= integerBitWidth(other) ? type : other;
            }
            else if (isFloatingType(type) && isFloatingType(other))
            {
                type = ValueType::F64;
            }
            else
            {
                error(DiagnosticCode::TypeMismatch, call.range, "min/max require compatible ordered argument types");
                return {};
            }
            for (auto& value : values)
            {
                convertImplicitInPlace(value, type, call.range);
            }
        }
    }
    auto& first = values[0];
    auto& second = values[1];
    if (absolute && first.constantSigned)
    {
        if (*first.constantSigned == signedIntegerMinimum(type))
        {
            if (program_.integerOverflowMode() == IntegerOverflowMode::Wrapping)
            {
                return emitSignedInteger(*first.constantSigned, type, call.range);
            }
            error(DiagnosticCode::CompileTimeArithmeticOverflow, call.range, "compile-time math.abs overflow");
            return {};
        }
        return emitSignedInteger(
            *first.constantSigned < 0 ? -*first.constantSigned : *first.constantSigned, type, call.range);
    }
    if (absolute && isUnsignedIntegerType(type))
    {
        return first;
    }
    if (absolute && first.constantFloat)
    {
        return emitFloat(std::abs(*first.constantFloat), type, call.range);
    }
    if (!absolute)
    {
        if (first.constantChar && second.constantChar)
        {
            const bool useSecond =
                minimum ? *second.constantChar < *first.constantChar : *second.constantChar > *first.constantChar;
            return emitChar(useSecond ? *second.constantChar : *first.constantChar, call.range);
        }
        if (first.constantString && second.constantString)
        {
            const bool useSecond = minimum ? *second.constantString < *first.constantString
                                           : *second.constantString > *first.constantString;
            return emitString(useSecond ? *second.constantString : *first.constantString, call.range);
        }
        if (first.constantSigned && second.constantSigned)
        {
            const bool useSecond = minimum ? *second.constantSigned < *first.constantSigned
                                           : *second.constantSigned > *first.constantSigned;
            return emitSignedInteger(
                useSecond ? *second.constantSigned : *first.constantSigned, type, call.range, nominal);
        }
        if (first.constantUnsigned && second.constantUnsigned)
        {
            const bool useSecond = minimum ? *second.constantUnsigned < *first.constantUnsigned
                                           : *second.constantUnsigned > *first.constantUnsigned;
            return emitUnsignedInteger(
                useSecond ? *second.constantUnsigned : *first.constantUnsigned, type, call.range, nominal);
        }
        if (first.constantFloat && second.constantFloat)
        {
            const double a = *first.constantFloat;
            const double b = *second.constantFloat;
            double value = a;
            if (!std::isnan(a))
            {
                if (std::isnan(b))
                {
                    value = b;
                }
                else if (a == 0.0 && b == 0.0)
                {
                    const bool negative =
                        minimum ? std::signbit(a) || std::signbit(b) : std::signbit(a) && std::signbit(b);
                    value = negative ? -0.0 : 0.0;
                }
                else if (minimum ? b < a : b > a)
                {
                    value = b;
                }
            }
            return emitFloat(value, type, call.range);
        }
    }
    const auto result = program_.addRegister(
        type, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, kInvalidIrReferenceId, nominal);
    const auto end = program_.addBlock();
    const auto operation = [&](IrOpcode opcode, IrRegister a, IrRegister b, ValueType destination)
    {
        const auto reg = program_.addRegister(destination);
        program_.append(currentBlock_, {.opcode = opcode, .range = call.range, .result = reg, .first = a, .second = b});
        return reg;
    };
    const auto finish = [&](IrRegister value)
    {
        program_.append(currentBlock_,
                        {.opcode = IrOpcode::Move, .range = call.range, .result = result, .first = value});
        emitJump(end, call.range);
    };
    const auto finishWhen = [&](IrRegister condition, IrRegister value)
    {
        const auto selected = program_.addBlock();
        const auto next = program_.addBlock();
        emitJumpIfFalse(condition, next, call.range);
        emitJump(selected, call.range);
        setCurrentBlock(selected);
        finish(value);
        setCurrentBlock(next);
    };
    if (absolute)
    {
        const bool floating = isFloatingType(type);
        const auto zero = floating ? emitFloat(0.0, type, call.range) : emitSignedInteger(0, type, call.range);
        if (floating)
        {
            finishWhen(operation(IrOpcode::EqualFloat, first.reg, zero.reg, ValueType::Bool), zero.reg);
        }
        const auto negative =
            operation(floating ? IrOpcode::LessFloat : IrOpcode::LessI32, first.reg, zero.reg, ValueType::Bool);
        const auto nonnegative = program_.addBlock();
        const auto negate = program_.addBlock();
        emitJumpIfFalse(negative, nonnegative, call.range);
        emitJump(negate, call.range);
        setCurrentBlock(negate);
        finish(operation(
            floating ? IrOpcode::NegateFloat : IrOpcode::NegateI32Checked, first.reg, kInvalidIrRegister, type));
        setCurrentBlock(nonnegative);
        finish(first.reg);
    }
    else
    {
        if (isFloatingType(type))
        {
            finishWhen(operation(IrOpcode::FloatIsNaN, first.reg, kInvalidIrRegister, ValueType::Bool), first.reg);
            finishWhen(operation(IrOpcode::FloatIsNaN, second.reg, kInvalidIrRegister, ValueType::Bool), second.reg);
            const auto zero = emitFloat(0.0, type, call.range);
            const auto compare = program_.addBlock();
            const auto checkSecond = program_.addBlock();
            const auto zeros = program_.addBlock();
            const auto firstZero = operation(IrOpcode::EqualFloat, first.reg, zero.reg, ValueType::Bool);
            emitJumpIfFalse(firstZero, compare, call.range);
            emitJump(checkSecond, call.range);
            setCurrentBlock(checkSecond);
            const auto secondZero = operation(IrOpcode::EqualFloat, second.reg, zero.reg, ValueType::Bool);
            emitJumpIfFalse(secondZero, compare, call.range);
            emitJump(zeros, call.range);
            setCurrentBlock(zeros);
            // For zeros only: a+b keeps -0 iff both are negative (max).
            // Negating the inputs and sum gives min. Never add nonzero operands.
            auto a = first.reg;
            auto b = second.reg;
            if (minimum)
            {
                a = operation(IrOpcode::NegateFloat, a, kInvalidIrRegister, type);
                b = operation(IrOpcode::NegateFloat, b, kInvalidIrRegister, type);
            }
            auto sum = operation(IrOpcode::AddFloat, a, b, type);
            if (minimum)
            {
                sum = operation(IrOpcode::NegateFloat, sum, kInvalidIrRegister, type);
            }
            finish(sum);
            setCurrentBlock(compare);
        }
        const auto less = isFloatingType(type)        ? IrOpcode::LessFloat
                          : type == ValueType::Char   ? IrOpcode::LessChar
                          : type == ValueType::String ? IrOpcode::LessString
                                                      : IrOpcode::LessI32;
        const auto selected =
            operation(less, minimum ? second.reg : first.reg, minimum ? first.reg : second.reg, ValueType::Bool);
        finishWhen(selected, second.reg);
        finish(first.reg);
    }
    setCurrentBlock(end);
    return TypedValue{.reg = result, .type = type, .enumType = nominal};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerFloatApproxEqualCall(const Expr& call, const TypedValue& receiver)
{
    if (call.argumentCount != 3)
    {
        error(
            DiagnosticCode::ArgumentCountMismatch, call.range, "floating operation 'approxEqual' requires 3 arguments");
        releaseBorrow(receiver);
        return {};
    }
    const ValueType type = receiver.type;
    const auto snapshot = [&](const TypedValue& value, SourceRange range)
    {
        const auto reg = program_.addRegister(type);
        program_.append(currentBlock_,
                        IrInstruction{.opcode = IrOpcode::Move, .range = range, .result = reg, .first = value.reg});
        const auto constant = value.constantFloat;
        releaseBorrow(value);
        return TypedValue{.reg = reg, .type = type, .constantFloat = constant};
    };
    // Every value is fixed before evaluating the next operand. Later argument
    // expressions may mutate the variable supplying the receiver or a tolerance.
    std::array<TypedValue, 4> values;
    values[0] = snapshot(receiver, call.range);
    ArgumentId id = call.firstArgument;
    for (std::size_t index = 1; index < values.size(); ++index)
    {
        const auto& argument = ast_.argument(id);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for floating operations");
            return {};
        }
        auto value = lowerExpr(argument.expression, type);
        dereferenceInPlace(value, argument.range);
        convertImplicitInPlace(value, type, argument.range);
        if (value.type == ValueType::Invalid)
        {
            releaseBorrow(value);
            return {};
        }
        if (index >= 2 && value.constantFloat && (!std::isfinite(*value.constantFloat) || *value.constantFloat < 0.0))
        {
            error(DiagnosticCode::InvalidApproximationTolerance,
                  argument.range,
                  "approxEqual tolerance must be finite and nonnegative");
            releaseBorrow(value);
            return {};
        }
        values[index] = snapshot(value, argument.range);
        id = argument.next;
    }
    const std::array arguments{values[0].reg, values[1].reg, values[2].reg, values[3].reg};
    const auto result = program_.addRegister(ValueType::Bool);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::FloatApproxEqual,
                                  .range = call.range,
                                  .result = result,
                                  .argumentOffset = program_.appendCallArguments(arguments),
                                  .argumentCount = 4});
    std::optional<bool> constant;
    if (values[0].constantFloat && values[1].constantFloat && values[2].constantFloat && values[3].constantFloat)
    {
        const auto compared = type == ValueType::F32
                                  ? runtime::approximateEquality(static_cast<float>(*values[0].constantFloat),
                                                                 static_cast<float>(*values[1].constantFloat),
                                                                 static_cast<float>(*values[2].constantFloat),
                                                                 static_cast<float>(*values[3].constantFloat))
                                  : runtime::approximateEquality(*values[0].constantFloat,
                                                                 *values[1].constantFloat,
                                                                 *values[2].constantFloat,
                                                                 *values[3].constantFloat);
        constant = compared == 1;
    }
    return TypedValue{.reg = result, .type = ValueType::Bool, .constantBool = constant};
}
}
