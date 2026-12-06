#pragma once

#include "Compiler/TypedIR.h"
#include "Cpp/ExecutionPlan.h"
#include "Cpp/FixedReadOnlyParameterPlan.h"
#include "Cpp/ReadOnlyScalarLoopPlan.h"
#include "Cpp/ScalarArrayLoopPlan.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <stop_token>

namespace litrity::cpp_detail
{

// A closed literal/map/reduce caller may stream mapped scalar values without a
// mutable array. The emitter retains original logical admission and the exact
// original local-storage layout gate. This closed, total region has no domain
// effect: only ExclusiveValid may suppress later domain observations; shared
// domains retain every original check and failure location. Checked, metered
// and nonlocal layouts keep the complete original body.
class FixedArrayReductionPlan
{
public:
    static constexpr std::size_t kMaximumRegisters = 1024;
    static constexpr std::size_t kMaximumElements = 256;
    static constexpr std::size_t kMaximumMapInstructions = 32;

    struct Selection
    {
        IrFunctionId caller = kInvalidIrFunctionId;
        IrFunctionId callee = kInvalidIrFunctionId;
        IrArrayId array = kInvalidIrArrayId;
        std::uint32_t extent = 0;
        IrRegister temporary = kInvalidIrRegister;
        IrRegister owner = kInvalidIrRegister;
        IrInstructionId make = kInvalidIrInstructionId;
        IrInstructionId copy = kInvalidIrInstructionId;
        IrInstructionId temporaryEnd = kInvalidIrInstructionId;
        IrInstructionId ownerEnd = kInvalidIrInstructionId;
        IrInstructionId call = kInvalidIrInstructionId;
        IrInstructionId callerReturn = kInvalidIrInstructionId;
        ScalarArrayLoopPlan::Loop map;
        ReadOnlyScalarLoopPlan::Loop reduction;
        IrRegister reducerParameter = kInvalidIrRegister;
        IrRegister reducerSnapshot = kInvalidIrRegister;
        IrRegister reducerSum = kInvalidIrRegister;
        IrInstructionId initialSum = kInvalidIrInstructionId;
        std::array<IrInstructionId, kMaximumElements> literalLoads{};
        // Includes the load/store, excludes the terminating Jump.
        std::array<IrInstructionId, kMaximumMapInstructions> mapInstructions{};
        std::uint32_t mapInstructionCount = 0;
        std::array<IrInstructionId, 2> reducerEnds{};
    };

    [[nodiscard]] bool prepare(const TypedProgram& program,
                               IrFunctionId caller,
                               const ExecutionPlan& execution,
                               const std::stop_token& stop,
                               bool enabled) noexcept
    {
        selected_ = false;
        selection_ = {};
        if (!enabled || stop.stop_requested() || program.integerOverflowMode() != IntegerOverflowMode::Wrapping ||
            caller >= program.functionCount() || execution.framed(caller))
        {
            return !stop.stop_requested();
        }
        Selection candidate;
        candidate.caller = caller;
        if (callerShape(program, candidate, stop) && candidate.callee != caller &&
            candidate.callee < program.functionCount() && !execution.framed(candidate.callee) &&
            reducerShape(program, candidate, stop) && !stop.stop_requested())
        {
            selection_ = candidate;
            selected_ = true;
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] bool selected() const noexcept
    {
        return selected_;
    }

    [[nodiscard]] const Selection& selection() const noexcept
    {
        return selection_;
    }

private:
    struct Registers
    {
        IrRegister first = kInvalidIrRegister;
        std::uint32_t count = 0;
        std::array<bool, kMaximumRegisters> defined{};
        std::array<bool, kMaximumRegisters> available{};

        [[nodiscard]] bool contains(IrRegister value) const noexcept
        {
            return value >= first && value - first < count;
        }

        [[nodiscard]] bool fresh(IrRegister value) noexcept
        {
            if (!contains(value) || defined[value - first])
            {
                return false;
            }
            defined[value - first] = true;
            return true;
        }

        [[nodiscard]] bool input(IrRegister value) const noexcept
        {
            return contains(value) && available[value - first];
        }

        void publish(IrRegister value) noexcept
        {
            available[value - first] = true;
        }
    };

    [[nodiscard]] static bool integer(const TypedProgram& program, IrRegister value) noexcept
    {
        return value != kInvalidIrRegister && isIntegerType(program.registerType(value)) &&
               program.registerEnumType(value) == kInvalidIrEnumId;
    }

    [[nodiscard]] static bool type(const TypedProgram& program, IrRegister value, ValueType expected) noexcept
    {
        return value != kInvalidIrRegister && program.registerType(value) == expected &&
               program.registerEnumType(value) == kInvalidIrEnumId;
    }

    [[nodiscard]] static bool
    literal(const TypedProgram& program, const IrInstruction& value, ValueType expected, std::uint64_t number) noexcept
    {
        return value.opcode == IrOpcode::LoadI32 && type(program, value.result, expected) &&
               (isSignedIntegerType(expected)
                    ? value.immediate >= 0 && static_cast<std::uint64_t>(value.immediate) == number
                    : value.unsignedImmediate == number);
    }

    [[nodiscard]] static bool representable(ValueType type, std::uint32_t extent) noexcept
    {
        const auto bits = integerBitWidth(type);
        return isSignedIntegerType(type) ? extent < (std::uint64_t{1} << (bits - 1))
                                         : bits == 64 || extent < (std::uint64_t{1} << bits);
    }

    template <std::size_t Size>
    [[nodiscard]] static std::size_t instructions(const TypedProgram& program,
                                                  const IrFunction& function,
                                                  IrBlockId block,
                                                  std::array<IrInstructionId, Size>& result,
                                                  const std::stop_token& stop) noexcept
    {
        if (block < function.firstBlock || block - function.firstBlock >= function.blockCount ||
            !program.block(block).reachable)
        {
            return 0;
        }
        std::size_t count = 0;
        for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
             id = program.instruction(id).next)
        {
            if (stop.stop_requested() || count == Size)
            {
                return 0;
            }
            result[count++] = id;
        }
        return count;
    }

    [[nodiscard]] static bool functionShape(const TypedProgram& program,
                                            const IrFunction& function,
                                            Registers& registers,
                                            IrArrayId& array,
                                            const std::stop_token& stop) noexcept
    {
        if (function.kind != FunctionKind::Ordinary || function.isInitializer || function.blockCount != 5 ||
            function.registerCount > kMaximumRegisters || !isIntegerType(function.returnType) ||
            function.returnEnumType != kInvalidIrEnumId)
        {
            return false;
        }
        registers.first = function.firstRegister;
        registers.count = function.registerCount;
        std::uint32_t arrays = 0;
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto value = function.firstRegister + index;
            const auto kind = program.registerType(value);
            if (kind == ValueType::FixedArray)
            {
                const auto found = program.registerArrayType(value);
                const auto& shape = program.arrayType(found);
                if (++arrays > 2 || shape.dynamic || !isIntegerType(shape.element.type) ||
                    shape.element.enumType != kInvalidIrEnumId || (array != kInvalidIrArrayId && found != array))
                {
                    return false;
                }
                array = found;
            }
            else if ((!isIntegerType(kind) && kind != ValueType::Bool) ||
                     program.registerEnumType(value) != kInvalidIrEnumId)
            {
                return false;
            }
        }
        return arrays == 2 && program.arrayType(array).element.type == function.returnType;
    }

    [[nodiscard]] static bool
    blocks(IrBlockId entry, IrBlockId header, IrBlockId body, IrBlockId latch, IrBlockId exit) noexcept
    {
        const std::array values{entry, header, body, latch, exit};
        for (std::size_t left = 0; left < values.size(); ++left)
        {
            for (std::size_t right = left + 1; right < values.size(); ++right)
            {
                if (values[left] == values[right])
                {
                    return false;
                }
            }
        }
        return true;
    }

    [[nodiscard]] static bool
    expression(const TypedProgram& program, const IrInstruction& value, Registers& registers) noexcept
    {
        std::uint32_t operands = 0;
        switch (value.opcode)
        {
        case IrOpcode::LoadI32:
            break;
        case IrOpcode::Move:
        case IrOpcode::NegateI32Checked:
            operands = 1;
            break;
        case IrOpcode::AddI32Checked:
        case IrOpcode::SubtractI32Checked:
        case IrOpcode::MultiplyI32Checked:
        case IrOpcode::BitwiseXorI32:
            operands = 2;
            break;
        default:
            return false;
        }
        if (!integer(program, value.result) || value.argumentCount != 0 || value.third != kInvalidIrRegister ||
            (operands > 0 &&
             (!registers.input(value.first) || !type(program, value.first, program.registerType(value.result)))) ||
            (operands > 1 &&
             (!registers.input(value.second) || !type(program, value.second, program.registerType(value.result)))) ||
            !registers.fresh(value.result))
        {
            return false;
        }
        registers.publish(value.result);
        return true;
    }

    [[nodiscard]] static bool
    callerShape(const TypedProgram& program, Selection& result, const std::stop_token& stop) noexcept
    {
        const auto& function = program.function(result.caller);
        Registers registers;
        if (!functionShape(program, function, registers, result.array, stop) || function.parameterCount > 64)
        {
            return false;
        }
        const auto& array = program.arrayType(result.array);
        if (array.length == 0 || array.length > kMaximumElements)
        {
            return false;
        }
        result.extent = static_cast<std::uint32_t>(array.length);
        const auto element = array.element.type;
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            const auto value = program.parameterRegister(function.parameterOffset + index);
            if (!integer(program, value) || !registers.fresh(value))
            {
                return false;
            }
            registers.publish(value);
        }
        std::array<IrInstructionId, kMaximumElements + 6> entry{};
        const auto entryCount = instructions(program, function, function.entryBlock, entry, stop);
        std::array<IrInstructionId, kMaximumRegisters> definitions;
        definitions.fill(kInvalidIrInstructionId);
        std::size_t prefix = 0;
        while (prefix < entryCount && program.instruction(entry[prefix]).opcode == IrOpcode::LoadI32)
        {
            const auto& value = program.instruction(entry[prefix]);
            if (!type(program, value.result, element) || value.argumentCount != 0 || !registers.fresh(value.result))
            {
                return false;
            }
            definitions[value.result - registers.first] = entry[prefix++];
        }
        if (prefix == 0 || entryCount != prefix + 6)
        {
            return false;
        }
        const auto& make = program.instruction(entry[prefix]);
        const auto& copy = program.instruction(entry[prefix + 1]);
        const auto& end = program.instruction(entry[prefix + 2]);
        const auto& zero = program.instruction(entry[prefix + 3]);
        const auto& initialize = program.instruction(entry[prefix + 4]);
        const auto& jump = program.instruction(entry[prefix + 5]);
        if (make.opcode != IrOpcode::MakeArray || !type(program, make.result, ValueType::FixedArray) ||
            make.argumentCount != result.extent || !registers.fresh(make.result) || copy.opcode != IrOpcode::Move ||
            copy.first != make.result || !type(program, copy.result, ValueType::FixedArray) ||
            !registers.fresh(copy.result) || end.opcode != IrOpcode::EndValueLifetime || end.first != make.result ||
            !integer(program, zero.result) || !literal(program, zero, program.registerType(zero.result), 0) ||
            !registers.fresh(zero.result) || initialize.opcode != IrOpcode::Move || initialize.first != zero.result ||
            !type(program, initialize.result, program.registerType(zero.result)) ||
            !registers.fresh(initialize.result) || jump.opcode != IrOpcode::Jump)
        {
            return false;
        }
        std::array<bool, kMaximumRegisters> used{};
        for (std::uint32_t index = 0; index < result.extent; ++index)
        {
            const auto argument = program.callArgument(make.argumentOffset + index);
            if (!registers.contains(argument) || definitions[argument - registers.first] == kInvalidIrInstructionId)
            {
                return false;
            }
            used[argument - registers.first] = true;
            result.literalLoads[index] = definitions[argument - registers.first];
        }
        for (std::size_t index = 0; index < prefix; ++index)
        {
            if (!used[program.instruction(entry[index]).result - registers.first])
            {
                return false;
            }
        }
        result.make = entry[prefix];
        result.copy = entry[prefix + 1];
        result.temporaryEnd = entry[prefix + 2];
        result.temporary = make.result;
        result.owner = copy.result;
        auto& map = result.map;
        map.header = jump.target;
        map.owner = copy.result;
        map.counter = initialize.result;
        map.index = initialize.result;
        const auto counterType = program.registerType(map.counter);
        if (!representable(counterType, result.extent))
        {
            return false;
        }
        registers.publish(map.counter);
        std::array<IrInstructionId, 4> header{};
        if (instructions(program, function, map.header, header, stop) != header.size())
        {
            return false;
        }
        const auto& bound = program.instruction(header[0]);
        const auto& compare = program.instruction(header[1]);
        const auto& branch = program.instruction(header[2]);
        const auto& bodyJump = program.instruction(header[3]);
        if (!literal(program, bound, counterType, result.extent) || !registers.fresh(bound.result) ||
            compare.opcode != IrOpcode::LessI32 || compare.first != map.counter || compare.second != bound.result ||
            !type(program, compare.result, ValueType::Bool) || !registers.fresh(compare.result) ||
            branch.opcode != IrOpcode::JumpIfFalse || branch.first != compare.result ||
            bodyJump.opcode != IrOpcode::Jump)
        {
            return false;
        }
        map.bound = bound.result;
        map.condition = compare.result;
        map.body = bodyJump.target;
        map.exit = branch.target;
        std::array<IrInstructionId, kMaximumMapInstructions + 1> body{};
        const auto bodyCount = instructions(program, function, map.body, body, stop);
        if (bodyCount < 3 || program.instruction(body[bodyCount - 1]).opcode != IrOpcode::Jump)
        {
            return false;
        }
        const auto& load = program.instruction(body[0]);
        const auto& store = program.instruction(body[bodyCount - 2]);
        if (load.opcode != IrOpcode::LoadArrayElement || load.first != map.owner || load.second != map.counter ||
            !type(program, load.result, element) || !registers.fresh(load.result))
        {
            return false;
        }
        registers.publish(load.result);
        for (std::size_t index = 1; index + 2 < bodyCount; ++index)
        {
            if (stop.stop_requested() || !expression(program, program.instruction(body[index]), registers))
            {
                return false;
            }
        }
        if (store.opcode != IrOpcode::StoreArrayElement || store.first != map.owner || store.second != map.counter ||
            !registers.input(store.result) || !type(program, store.result, element))
        {
            return false;
        }
        map.load = body[0];
        map.store = body[bodyCount - 2];
        map.latch = program.instruction(body[bodyCount - 1]).target;
        result.mapInstructionCount = static_cast<std::uint32_t>(bodyCount - 1);
        for (std::size_t index = 0; index + 1 < bodyCount; ++index)
        {
            result.mapInstructions[index] = body[index];
        }
        std::array<IrInstructionId, 5> latch{};
        const auto latchCount = instructions(program, function, map.latch, latch, stop);
        if (latchCount != 4 && latchCount != 5)
        {
            return false;
        }
        if (latchCount == 5)
        {
            const auto& old = program.instruction(latch[0]);
            if (old.opcode != IrOpcode::Move || old.first != map.counter || !type(program, old.result, counterType) ||
                !registers.fresh(old.result))
            {
                return false;
            }
        }
        const auto& one = program.instruction(latch[latchCount - 4]);
        const auto& advance = program.instruction(latch[latchCount - 3]);
        const auto& assign = program.instruction(latch[latchCount - 2]);
        const auto& back = program.instruction(latch[latchCount - 1]);
        if (!literal(program, one, counterType, 1) || !registers.fresh(one.result) ||
            advance.opcode != IrOpcode::AddI32Checked || advance.first != map.counter || advance.second != one.result ||
            !type(program, advance.result, counterType) || !registers.fresh(advance.result) ||
            assign.opcode != IrOpcode::Move || assign.first != advance.result || assign.result != map.counter ||
            back.opcode != IrOpcode::Jump || back.target != map.header ||
            !blocks(function.entryBlock, map.header, map.body, map.latch, map.exit))
        {
            return false;
        }
        std::array<IrInstructionId, 3> exit{};
        if (instructions(program, function, map.exit, exit, stop) != exit.size())
        {
            return false;
        }
        const auto& call = program.instruction(exit[0]);
        const auto& ownerEnd = program.instruction(exit[1]);
        const auto& returned = program.instruction(exit[2]);
        if (call.opcode != IrOpcode::Call || call.argumentCount != 1 ||
            program.callArgument(call.argumentOffset) != map.owner || !type(program, call.result, element) ||
            !registers.fresh(call.result) || ownerEnd.opcode != IrOpcode::EndValueLifetime ||
            ownerEnd.first != map.owner || returned.opcode != IrOpcode::Return || returned.first != call.result)
        {
            return false;
        }
        result.call = exit[0];
        result.ownerEnd = exit[1];
        result.callerReturn = exit[2];
        result.callee = call.callee;
        return true;
    }

    [[nodiscard]] static bool
    reducerShape(const TypedProgram& program, Selection& result, const std::stop_token& stop) noexcept
    {
        const auto& function = program.function(result.callee);
        Registers registers;
        auto array = result.array;
        if (!functionShape(program, function, registers, array, stop) || function.parameterCount != 1 ||
            function.registerCount > 64 || function.isEntry)
        {
            return false;
        }
        const auto parameter = program.parameterRegister(function.parameterOffset);
        if (!type(program, parameter, ValueType::FixedArray) || !registers.fresh(parameter))
        {
            return false;
        }
        const auto element = program.arrayType(array).element.type;
        std::array<IrInstructionId, 8> entry{};
        if (instructions(program, function, function.entryBlock, entry, stop) != entry.size())
        {
            return false;
        }
        const auto& initial = program.instruction(entry[0]);
        const auto& sum = program.instruction(entry[1]);
        const auto& snapshot = program.instruction(entry[2]);
        const auto& zero = program.instruction(entry[3]);
        const auto& one = program.instruction(entry[4]);
        const auto& index = program.instruction(entry[5]);
        const auto& limit = program.instruction(entry[6]);
        const auto& jump = program.instruction(entry[7]);
        if (initial.opcode != IrOpcode::LoadI32 || !type(program, initial.result, element) ||
            !registers.fresh(initial.result) || sum.opcode != IrOpcode::Move || sum.first != initial.result ||
            !type(program, sum.result, element) || !registers.fresh(sum.result) || snapshot.opcode != IrOpcode::Move ||
            snapshot.first != parameter || !type(program, snapshot.result, ValueType::FixedArray) ||
            !registers.fresh(snapshot.result) || !literal(program, zero, ValueType::U64, 0) ||
            !registers.fresh(zero.result) || !literal(program, one, ValueType::U64, 1) ||
            !registers.fresh(one.result) || index.opcode != IrOpcode::Move || index.first != zero.result ||
            !type(program, index.result, ValueType::U64) || !registers.fresh(index.result) ||
            limit.opcode != IrOpcode::ArrayLength || limit.first != snapshot.result ||
            !type(program, limit.result, ValueType::U64) || !registers.fresh(limit.result) ||
            jump.opcode != IrOpcode::Jump)
        {
            return false;
        }
        FixedReadOnlyParameterPlan parameters;
        if (!parameters.prepare(program, result.callee, stop, true) || !parameters.selected() ||
            parameters.parameter() != parameter || parameters.source(snapshot.result) != parameter)
        {
            return false;
        }
        ReadOnlyScalarLoopPlan plan;
        if (!plan.prepare(program, result.callee, stop, true))
        {
            return false;
        }
        const ReadOnlyScalarLoopPlan::Loop* loop = nullptr;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            if (const auto* found = plan.body(function.firstBlock + offset))
            {
                if (loop != nullptr)
                {
                    return false;
                }
                loop = found;
            }
        }
        if (loop == nullptr || loop->reduction == kInvalidIrInstructionId || loop->header != jump.target ||
            loop->index != index.result || loop->limit != limit.result || loop->step != one.result ||
            program.instruction(loop->load).first != snapshot.result ||
            program.instruction(program.instruction(loop->reduction).next).result != sum.result ||
            !blocks(function.entryBlock, loop->header, loop->body, loop->latch, loop->exit))
        {
            return false;
        }
        const auto& load = program.instruction(loop->load);
        const auto& add = program.instruction(loop->reduction);
        const auto& latch = program.instruction(program.block(loop->latch).firstInstruction);
        if (!registers.fresh(loop->condition) || !registers.fresh(load.result) || !registers.fresh(add.result) ||
            !registers.fresh(latch.result))
        {
            return false;
        }
        std::array<IrInstructionId, 3> exit{};
        if (instructions(program, function, loop->exit, exit, stop) != exit.size())
        {
            return false;
        }
        const auto& snapshotEnd = program.instruction(exit[0]);
        const auto& parameterEnd = program.instruction(exit[1]);
        const auto& returned = program.instruction(exit[2]);
        if (snapshotEnd.opcode != IrOpcode::EndValueLifetime || snapshotEnd.first != snapshot.result ||
            parameterEnd.opcode != IrOpcode::EndValueLifetime || parameterEnd.first != parameter ||
            returned.opcode != IrOpcode::Return || returned.first != sum.result)
        {
            return false;
        }
        result.reduction = *loop;
        result.reducerParameter = parameter;
        result.reducerSnapshot = snapshot.result;
        result.reducerSum = sum.result;
        result.initialSum = entry[0];
        result.reducerEnds = {exit[0], exit[1]};
        return true;
    }

    Selection selection_;
    bool selected_ = false;
};

}
