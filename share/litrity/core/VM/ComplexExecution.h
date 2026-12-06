#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/ComplexFunctions.h"
#include "Runtime/ComplexClassification.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/LibraryType.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>
#include <expected>
#include <type_traits>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap>
[[nodiscard]] std::expected<void, RuntimeTrap> executeComplex(const BytecodeProgram& program,
                                                              const BytecodeInstruction& instruction,
                                                              std::pmr::memory_resource* memory,
                                                              Read&& read,
                                                              Write&& write,
                                                              Resolve&& resolve,
                                                              Trap&& trap)
{
    using runtime::ComplexFunction;
    using runtime::LibraryOperation;
    const auto invalid = [&]
    {
        return std::unexpected(trap(
            RuntimeTrapKind::InvalidBytecode, instruction.range, "complex operation has invalid storage or metadata"));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::Complex ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount == 0 ||
        instruction.argumentCount > 3 || instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid();
    }
    std::array<const VmValue*, 2> inputs{};
    const bool trying = signature->result == runtime::LibraryResult::Bool;
    const auto inputCount = instruction.argumentCount - (trying ? 1U : 0U);
    if (inputCount == 0 || inputCount > 2)
    {
        return invalid();
    }
    const VmValue* outputReference = nullptr;
    ValueType scalarType = ValueType::Invalid;
    IrStructId structure = kInvalidIrStructId;
    for (std::uint32_t index = 0; index < inputCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size() || program.registerTypes[reg] != ValueType::Struct)
        {
            return invalid();
        }
        const auto value = read(reg, ValueType::Struct);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        if ((*value)->structType >= program.structTypes.size())
        {
            return invalid();
        }
        const auto kind = program.structTypes[(*value)->structType].libraryKind;
        const auto fieldType = kind == runtime::LibraryStructKind::Complex32   ? ValueType::F32
                               : kind == runtime::LibraryStructKind::Complex64 ? ValueType::F64
                                                                               : ValueType::Invalid;
        if (fieldType == ValueType::Invalid || (index != 0 && (*value)->structType != structure))
        {
            return invalid();
        }
        structure = (*value)->structType;
        scalarType = fieldType;
        const auto& fields = (*value)->fields();
        if (fields.size() != 2 || !fields[0].initialized || !fields[1].initialized || fields[0].type != scalarType ||
            fields[1].type != scalarType)
        {
            return invalid();
        }
        inputs[index] = *value;
    }
    if (trying)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + inputCount];
        if (reg >= program.registerTypes.size() || program.registerTypes[reg] != ValueType::Reference)
        {
            return invalid();
        }
        const auto output = read(reg, ValueType::Reference);
        if (!output)
        {
            return std::unexpected(output.error());
        }
        outputReference = *output;
        if (outputReference->referenceType >= program.referenceTypes.size())
        {
            return invalid();
        }
        const auto& reference = program.referenceTypes[outputReference->referenceType];
        if (reference.readOnly ||
            reference.target != IrTypeMetadata{.type = ValueType::Struct, .structType = structure})
        {
            return invalid();
        }
    }
    const auto boolean = [&](bool value) -> std::expected<void, RuntimeTrap>
    {
        const auto output = write(instruction.result, ValueType::Bool);
        if (!output)
        {
            return std::unexpected(output.error());
        }
        (*output)->scalar.setBoolean(value);
        return {};
    };
    const auto execute = [&]<class T, ComplexFunction Function>() -> std::expected<void, RuntimeTrap>
    {
        const auto readValue = [](const VmValue& value)
        {
            return runtime::ComplexValue<T>{static_cast<T>(value.fields()[0].scalar.floating()),
                                            static_cast<T>(value.fields()[1].scalar.floating())};
        };
        const auto first = readValue(*inputs[0]);
        const auto second = inputs[1] ? readValue(*inputs[1]) : runtime::ComplexValue<T>{};
        if (runtime::complexFailure<Function>(first, second) != runtime::ComplexFailure::None)
        {
            if (trying)
            {
                return boolean(false);
            }
            return std::unexpected(trap(
                RuntimeTrapKind::InvalidArgument, instruction.range, "complex function has a domain or pole error"));
        }
        const auto value = runtime::complexFunction<Function>(first, second);
        if constexpr (std::is_floating_point_v<decltype(value)>)
        {
            const auto output = write(instruction.result, scalarType);
            if (!output)
            {
                return std::unexpected(output.error());
            }
            (*output)->scalar.setFloating(value);
        }
        else
        {
            VmManagedPayload prepared(memory);
            auto& fields = prepared.fields();
            fields.resize(2);
            for (auto& field : fields)
            {
                field.type = scalarType;
                field.initialized = true;
            }
            fields[0].scalar.setFloating(value.real);
            fields[1].scalar.setFloating(value.imaginary);
            const auto output = trying ? resolve(*outputReference, true) : write(instruction.result, ValueType::Struct);
            if (!output)
            {
                return std::unexpected(output.error());
            }
            (*output)->managed = std::move(prepared);
            if (trying)
            {
                return boolean(true);
            }
        }
        return {};
    };
    const auto dispatch = [&]<ComplexFunction Function>()
    {
        return scalarType == ValueType::F32 ? execute.template operator()<float, Function>()
                                            : execute.template operator()<double, Function>();
    };
    switch (static_cast<LibraryOperation>(instruction.fieldIndex))
    {
    case LibraryOperation::ComplexAdd:
        return dispatch.template operator()<ComplexFunction::Add>();
    case LibraryOperation::ComplexSubtract:
        return dispatch.template operator()<ComplexFunction::Subtract>();
    case LibraryOperation::ComplexMultiply:
        return dispatch.template operator()<ComplexFunction::Multiply>();
    case LibraryOperation::ComplexDivide:
        return dispatch.template operator()<ComplexFunction::Divide>();
    case LibraryOperation::ComplexAbs:
        return dispatch.template operator()<ComplexFunction::Abs>();
    case LibraryOperation::ComplexArg:
        return dispatch.template operator()<ComplexFunction::Arg>();
    case LibraryOperation::ComplexReal:
        return dispatch.template operator()<ComplexFunction::Real>();
    case LibraryOperation::ComplexImaginary:
        return dispatch.template operator()<ComplexFunction::Imaginary>();
    case LibraryOperation::ComplexConjugate:
        return dispatch.template operator()<ComplexFunction::Conjugate>();
    case LibraryOperation::ComplexProject:
        return dispatch.template operator()<ComplexFunction::Project>();
    case LibraryOperation::ComplexSqrt:
        return dispatch.template operator()<ComplexFunction::Sqrt>();
    case LibraryOperation::ComplexExp:
    case LibraryOperation::ComplexTryExp:
        return dispatch.template operator()<ComplexFunction::Exp>();
    case LibraryOperation::ComplexLog:
    case LibraryOperation::ComplexTryLog:
        return dispatch.template operator()<ComplexFunction::Log>();
    case LibraryOperation::ComplexPow:
    case LibraryOperation::ComplexTryPow:
        return dispatch.template operator()<ComplexFunction::Pow>();
    case LibraryOperation::ComplexSin:
    case LibraryOperation::ComplexTrySin:
        return dispatch.template operator()<ComplexFunction::Sin>();
    case LibraryOperation::ComplexCos:
    case LibraryOperation::ComplexTryCos:
        return dispatch.template operator()<ComplexFunction::Cos>();
    case LibraryOperation::ComplexTan:
    case LibraryOperation::ComplexTryTan:
        return dispatch.template operator()<ComplexFunction::Tan>();
    case LibraryOperation::ComplexSinh:
    case LibraryOperation::ComplexTrySinh:
        return dispatch.template operator()<ComplexFunction::Sinh>();
    case LibraryOperation::ComplexCosh:
    case LibraryOperation::ComplexTryCosh:
        return dispatch.template operator()<ComplexFunction::Cosh>();
    case LibraryOperation::ComplexTanh:
    case LibraryOperation::ComplexTryTanh:
        return dispatch.template operator()<ComplexFunction::Tanh>();
    case LibraryOperation::ComplexAsin:
        return dispatch.template operator()<ComplexFunction::Asin>();
    case LibraryOperation::ComplexAcos:
        return dispatch.template operator()<ComplexFunction::Acos>();
    case LibraryOperation::ComplexAtan:
    case LibraryOperation::ComplexTryAtan:
        return dispatch.template operator()<ComplexFunction::Atan>();
    case LibraryOperation::ComplexAsinh:
        return dispatch.template operator()<ComplexFunction::Asinh>();
    case LibraryOperation::ComplexAcosh:
        return dispatch.template operator()<ComplexFunction::Acosh>();
    case LibraryOperation::ComplexAtanh:
    case LibraryOperation::ComplexTryAtanh:
        return dispatch.template operator()<ComplexFunction::Atanh>();
    default:
        return invalid();
    }
}
} // namespace litrity::detail
