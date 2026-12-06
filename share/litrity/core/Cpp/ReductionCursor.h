#pragma once

#include "Compiler/TypedIR.h"

#include <bitset>
#include <span>
#include <string_view>

namespace litrity::cpp_detail
{
// Match definitions and edges in a verified function with at most 64 registers and 16 blocks.
class ReductionCursor
{
public:
    using Op = IrOpcode;
    using Type = ValueType;
    static constexpr auto none = kInvalidIrRegister;

    ReductionCursor(const TypedProgram& program, const IrFunction& function, IrRegister parameter)
        : program_(program)
        , function_(function)
    {
        fresh(parameter);
        block(function.entryBlock);
    }

    void block(IrBlockId target)
    {
        if (!good || next_ != kInvalidIrInstructionId || target < function_.firstBlock ||
            target - function_.firstBlock >= function_.blockCount || visited_.test(target - function_.firstBlock))
        {
            good = false;
            return;
        }
        visited_.set(target - function_.firstBlock);
        next_ = program_.block(target).firstInstruction;
    }

    IrRegister define(Op opcode, Type type, IrRegister first = none, IrRegister second = none)
    {
        const auto result = take(opcode, first, second).result;
        fresh(result);
        if (good && (program_.registerType(result) != type || program_.registerEnumType(result) != kInvalidIrEnumId))
        {
            good = false;
        }
        return result;
    }

    IrRegister literal(Type type, std::int64_t& value)
    {
        const auto reg = define(Op::LoadI32, type);
        value = type == Type::I32 ? last_->immediate : static_cast<std::int64_t>(last_->unsignedImmediate);
        return reg;
    }

    IrRegister constant(Type type, std::int64_t expected)
    {
        std::int64_t actual;
        const auto reg = literal(type, actual);
        good &= actual == expected;
        return reg;
    }

    IrRegister text(std::string_view& bytes)
    {
        const auto reg = define(Op::LoadString, Type::String);
        if (good)
        {
            bytes = program_.stringConstant(last_->stringConstant);
        }
        return reg;
    }

    void assign(IrRegister target, IrRegister source)
    {
        good &= take(Op::Move, source).result == target;
    }

    void end(IrRegister reg)
    {
        take(Op::EndValueLifetime, reg);
    }

    IrRegister fixedLiteral(std::span<const IrRegister> elements)
    {
        const auto& op = take(Op::MakeArray, none, none, static_cast<unsigned>(elements.size()));
        fresh(op.result);
        if (good)
        {
            const auto& array = program_.arrayType(op.arrayType);
            good = program_.registerType(op.result) == Type::FixedArray &&
                   program_.registerArrayType(op.result) == op.arrayType && !array.dynamic &&
                   array.length == elements.size() && array.element.type == Type::I32 &&
                   array.element.enumType == kInvalidIrEnumId;
            for (unsigned i = 0; good && i < elements.size(); ++i)
            {
                good = program_.callArgument(op.argumentOffset + i) == elements[i];
            }
        }
        return op.result;
    }

    void storeElement(IrRegister owner, IrRegister index, IrRegister value)
    {
        good &= take(Op::StoreArrayElement, owner, index).result == value;
    }

    void resize(IrRegister owner, IrRegister size, IrRegister fill)
    {
        take(Op::ArrayResize, owner, size, 0, fill);
    }

    IrRegister unaryArgument(Op opcode, Type type, IrRegister argument, IrFunctionId& callee)
    {
        const auto& op = take(opcode, none, none, 1);
        fresh(op.result);
        if (good)
        {
            good = program_.callArgument(op.argumentOffset) == argument && program_.registerType(op.result) == type &&
                   program_.registerEnumType(op.result) == kInvalidIrEnumId;
            callee = op.callee;
        }
        return op.result;
    }

    IrBlockId jump()
    {
        return take(Op::Jump).target;
    }

    IrBlockId condition(IrRegister first, IrRegister second)
    {
        const auto comparison = define(Op::LessI32, Type::Bool, first, second);
        return take(Op::JumpIfFalse, comparison).target;
    }

    void advance(Type type, IrRegister index, IrRegister step, IrBlockId header)
    {
        assign(index, define(Op::AddI32Checked, type, index, step));
        good &= jump() == header;
    }

    struct Range
    {
        IrRegister index;
        IrRegister step;
        IrBlockId header;
        IrBlockId exit;
    };

    Range range(IrRegister owner, Op length)
    {
        const auto zero = constant(Type::U64, 0);
        const auto step = constant(Type::U64, 1);
        const auto index = define(Op::Move, Type::U64, zero);
        const auto size = define(length, Type::U64, owner);
        const auto header = jump();
        block(header);
        const auto exit = condition(index, size);
        block(jump());
        return {index, step, header, exit};
    }

    bool returns(IrRegister reg)
    {
        take(Op::Return, reg);
        return good && next_ == kInvalidIrInstructionId && visited_.count() == function_.blockCount;
    }

    bool good = true;

private:
    const IrInstruction& take(
        Op opcode, IrRegister first = none, IrRegister second = none, unsigned arguments = 0, IrRegister third = none)
    {
        if (good && next_ != kInvalidIrInstructionId)
        {
            last_ = &program_.instruction(next_);
            next_ = last_->next;
            good = last_->opcode == opcode && last_->first == first && last_->second == second &&
                   last_->third == third && last_->argumentCount == arguments;
        }
        else
        {
            good = false;
        }
        return *last_;
    }

    void fresh(IrRegister reg)
    {
        if (!good || reg < function_.firstRegister || reg - function_.firstRegister >= function_.registerCount ||
            defined_.test(reg - function_.firstRegister))
        {
            good = false;
            return;
        }
        defined_.set(reg - function_.firstRegister);
    }

    const TypedProgram& program_;
    const IrFunction& function_;
    std::bitset<64> defined_;
    std::bitset<16> visited_;
    IrInstructionId next_ = kInvalidIrInstructionId;
    static constexpr IrInstruction empty_{};
    const IrInstruction* last_ = &empty_;
};
}
