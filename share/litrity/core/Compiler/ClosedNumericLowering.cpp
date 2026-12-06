#include "Compiler/SemanticAnalyzer.h"
#include "Runtime/LibraryOperation.h"

#include <array>
#include <span>
#include <utility>

namespace litrity
{
SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerClosedNumericCall(const Expr& call, const Expr& member)
{
    using runtime::LibraryOperation;
    const auto operation = runtime::findLibraryOperation(ast_.expr(member.first).text, member.text);
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature || signature->arguments != runtime::LibraryArguments::ClosedNumeric ||
        operation == LibraryOperation::ArrayShuffle)
    {
        error(DiagnosticCode::UnknownMethod, member.range, "unknown time or random function");
        return {};
    }
    if (call.argumentCount != signature->argumentCount)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "library function has an incorrect argument count");
        return {};
    }
    std::array<ValueType, runtime::kMaxLibraryArity> expected{};
    std::array<runtime::LibraryStructKind, runtime::kMaxLibraryArity> structures{};
    std::array<bool, runtime::kMaxLibraryArity> references{};
    std::array<bool, runtime::kMaxLibraryArity> readOnly{};
    std::array<bool, runtime::kMaxLibraryArity> units{};
    ValueType resultType = ValueType::Bool;
    IrStructId resultStructure = kInvalidIrStructId;
    switch (operation)
    {
    case LibraryOperation::TimeMonotonicNanoseconds:
        resultType = ValueType::U64;
        break;
    case LibraryOperation::TimeTryUnixMilliseconds:
        expected[0] = ValueType::I64;
        references[0] = true;
        break;
    case LibraryOperation::TimeTryConvert:
        expected = {ValueType::I64, ValueType::U32, ValueType::U32, ValueType::I64};
        units[1] = units[2] = true;
        references[3] = true;
        break;
    case LibraryOperation::TimeTryFromUnixMilliseconds:
        expected = {ValueType::I64, ValueType::I32, ValueType::Struct, ValueType::Invalid};
        structures[2] = runtime::LibraryStructKind::DateTime;
        references[2] = true;
        break;
    case LibraryOperation::TimeTryNormalizeCalendar:
        expected.fill(ValueType::I32);
        expected[7] = ValueType::Struct;
        structures[7] = runtime::LibraryStructKind::DateTime;
        references[7] = true;
        break;
    case LibraryOperation::TimeTryToUnixMilliseconds:
        expected = {ValueType::Struct, ValueType::I32, ValueType::I64, ValueType::Invalid};
        structures[0] = runtime::LibraryStructKind::DateTime;
        references[0] = readOnly[0] = references[2] = true;
        break;
    case LibraryOperation::RandomSeed:
        expected[0] = ValueType::U64;
        resultType = ValueType::Struct;
        resultStructure = libraryStruct(runtime::LibraryStructKind::RandomState);
        break;
    case LibraryOperation::RandomNextU64:
    case LibraryOperation::RandomUniformU64:
    case LibraryOperation::RandomUniformI64:
    case LibraryOperation::RandomUniformF32:
    case LibraryOperation::RandomUniformF64:
        resultType = operation == LibraryOperation::RandomUniformI64   ? ValueType::I64
                     : operation == LibraryOperation::RandomUniformF32 ? ValueType::F32
                     : operation == LibraryOperation::RandomUniformF64 ? ValueType::F64
                                                                       : ValueType::U64;
        expected = {ValueType::Struct, resultType, resultType, ValueType::Invalid};
        structures[0] = runtime::LibraryStructKind::RandomState;
        references[0] = true;
        break;
    default:
        return {};
    }
    std::array<TypedValue, runtime::kMaxLibraryArity> values;
    std::array<IrRegister, runtime::kMaxLibraryArity> registers{};
    const auto release = [&]
    {
        for (auto& value : std::span(values).first(call.argumentCount))
        {
            releaseBorrow(value);
        }
    };
    auto argumentId = call.firstArgument;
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
        auto value =
            lowerExpr(argument.expression, references[index] || units[index] ? ValueType::Invalid : expected[index]);
        if (references[index])
        {
            bool valid = value.type == ValueType::Reference && value.referenceType < program_.referenceTypeCount();
            if (valid)
            {
                const auto& reference = program_.referenceType(value.referenceType);
                valid = reference.readOnly == readOnly[index] && reference.target.type == expected[index] &&
                        reference.target.enumType == kInvalidIrEnumId &&
                        (structures[index] == runtime::LibraryStructKind::None ||
                         reference.target.structType == libraryStruct(structures[index]));
            }
            if (!valid)
            {
                if (value.type != ValueType::Invalid)
                {
                    error(DiagnosticCode::TypeMismatch,
                          argument.range,
                          "library argument requires an explicit reference with the exact target type and mutability");
                }
                releaseBorrow(value);
                release();
                return {};
            }
        }
        else
        {
            dereferenceInPlace(value, argument.range);
            if (units[index])
            {
                if (value.type != ValueType::U32 || value.enumType != libraryEnum(runtime::LibraryEnumKind::TimeUnit))
                {
                    error(DiagnosticCode::TypeMismatch, argument.range, "time conversion requires time.Unit");
                    releaseBorrow(value);
                    release();
                    return {};
                }
            }
            else
            {
                convertImplicitInPlace(value, expected[index], argument.range);
                if (value.type == ValueType::Invalid || value.enumType != kInvalidIrEnumId)
                {
                    if (value.type != ValueType::Invalid)
                    {
                        error(
                            DiagnosticCode::TypeMismatch, argument.range, "library scalar input requires a plain type");
                    }
                    releaseBorrow(value);
                    release();
                    return {};
                }
            }
            captureValue(value, argument.range);
            releaseBorrow(value);
            value.temporaryBorrow = false;
        }
        registers[index] = value.reg;
        values[index] = std::move(value);
        argumentId = argument.next;
    }
    const auto result = program_.addRegister(resultType, resultStructure);
    program_.append(currentBlock_,
                    {.opcode = IrOpcode::LibraryCall,
                     .range = call.range,
                     .result = result,
                     .fieldIndex = static_cast<std::uint32_t>(operation),
                     .argumentOffset = program_.appendCallArguments(std::span(registers).first(call.argumentCount)),
                     .argumentCount = call.argumentCount});
    release();
    return TypedValue{.reg = result, .type = resultType, .structType = resultStructure};
}
} // namespace litrity
