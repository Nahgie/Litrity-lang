#pragma once

#include "Cpp/ReadOnlyCallPlan.h"
#include "Cpp/ScalarAggregatePlan.h"

#include <bitset>

namespace litrity::cpp_detail
{

// Only fully initialized, block-local complex values can lose their field-state
// bookkeeping. Every outgoing edge must leave the same empty set of live pairs.
class ComplexLocalPlan
{
public:
    static constexpr std::size_t kRegisters = 64;

    [[nodiscard]] static bool select(const TypedProgram& program,
                                     const IrFunction& function,
                                     const ScalarAggregatePlan& aggregates,
                                     bool& reusePhase,
                                     const std::stop_token& stop) noexcept
    {
        if (function.kind != FunctionKind::Ordinary || function.registerCount > kRegisters ||
            !ScalarAggregatePlan::scalar(function.returnType))
        {
            return false;
        }
        std::bitset<kRegisters> pairs;
        for (std::uint32_t i = 0; i < function.registerCount; ++i)
        {
            const auto reg = function.firstRegister + i;
            if (ScalarAggregatePlan::scalar(program.registerType(reg)))
            {
                continue;
            }
            if (program.registerType(reg) != ValueType::Struct || !aggregates.local(reg))
            {
                return false;
            }
            const auto& model = program.structType(program.registerStructType(reg));
            const auto kind = model.libraryKind;
            if (model.fieldCount != 2 ||
                (kind != runtime::LibraryStructKind::Complex32 && kind != runtime::LibraryStructKind::Complex64))
            {
                return false;
            }
            pairs.set(i);
        }
        // Cap additional scalar scratch while retaining the original frame layout for admission.
        if (pairs.none() || pairs.count() > 16)
        {
            return false;
        }
        const auto index = [&](IrRegister reg)
        {
            return reg - function.firstRegister;
        };
        for (std::uint32_t i = 0; i < function.parameterCount; ++i)
        {
            if (pairs[index(program.parameterRegister(function.parameterOffset + i))])
            {
                return false;
            }
        }
        bool arithmetic = false;
        bool hasPhase = false;
        bool backEdge = false;
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            const auto& source = program.block(function.firstBlock + block);
            if (!source.reachable)
            {
                continue;
            }
            std::bitset<kRegisters> live;
            for (auto id = source.firstInstruction; id != kInvalidIrInstructionId; id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& op = program.instruction(id);
                switch (op.opcode)
                {
                case IrOpcode::LibraryCall:
                    switch (static_cast<runtime::LibraryOperation>(op.fieldIndex))
                    {
                    case runtime::LibraryOperation::ComplexArg:
                        // A phase consumes a live pair and produces a scalar. The
                        // source remains live until its explicit EndValueLifetime.
                        if (op.argumentCount != 1 || !live[index(program.callArgument(op.argumentOffset))])
                        {
                            return false;
                        }
                        hasPhase = true;
                        arithmetic = true;
                        continue;
                    case runtime::LibraryOperation::ComplexAdd:
                    case runtime::LibraryOperation::ComplexSubtract:
                    case runtime::LibraryOperation::ComplexMultiply:
                    case runtime::LibraryOperation::ComplexDivide:
                        break;
                    default:
                        return false;
                    }
                    if (op.argumentCount != 2 || !live[index(program.callArgument(op.argumentOffset))] ||
                        !live[index(program.callArgument(op.argumentOffset + 1))])
                    {
                        return false;
                    }
                    arithmetic = true;
                    [[fallthrough]];
                case IrOpcode::MakeStruct:
                    if (op.argumentCount != 2 || live[index(op.result)])
                    {
                        return false;
                    }
                    live.set(index(op.result));
                    break;
                case IrOpcode::Move:
                    if (pairs[index(op.first)])
                    {
                        if (!live[index(op.first)] || live[index(op.result)])
                        {
                            return false;
                        }
                        live.set(index(op.result));
                    }
                    break;
                case IrOpcode::LoadStructField:
                case IrOpcode::EndValueLifetime:
                    if (pairs[index(op.first)])
                    {
                        if (!live[index(op.first)])
                        {
                            return false;
                        }
                        if (op.opcode == IrOpcode::EndValueLifetime)
                        {
                            live.reset(index(op.first));
                        }
                    }
                    break;
                case IrOpcode::Jump:
                case IrOpcode::JumpIfFalse:
                    backEdge |= op.target <= function.firstBlock + block;
                    [[fallthrough]];
                case IrOpcode::Return:
                    if (live.any())
                    {
                        return false;
                    }
                    break;
                default:
                    if (!ReadOnlyCallPlan::pureScalarInstruction(program, op))
                    {
                        return false;
                    }
                }
            }
            if (live.any())
            {
                return false;
            }
        }
        reusePhase = hasPhase && backEdge;
        return arithmetic;
    }
};

}
