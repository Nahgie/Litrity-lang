#pragma once

#include "Cpp/FixedRowTraversalPlan.h"

#include <algorithm>
#include <array>
#include <limits>
#include <optional>

namespace litrity::cpp_detail
{

// The fixed traversal proof has already established a total, acyclic row update
// with block-local temporaries. Only narrow its private representation if every
// reachable intermediate in every pass fits, including both sides of branches.
class FixedRowIntegerRange
{
    using Op = IrOpcode;

    struct Range
    {
        std::int64_t lo = std::numeric_limits<std::int32_t>::min();
        std::int64_t hi = std::numeric_limits<std::int32_t>::max();

        [[nodiscard]] bool narrow() const noexcept
        {
            return lo >= std::numeric_limits<std::int16_t>::min() && hi <= std::numeric_limits<std::int16_t>::max();
        }

        bool operator==(const Range&) const = default;
    };

    using Fields = std::array<Range, BranchedFieldTilePlan::kFields>;
    const TypedProgram& program_;
    const IrFunction& function_;
    const std::stop_token& stop_;
    std::array<Range, BranchedFieldTilePlan::kRegisters> values_;
    std::size_t budget_ = 131072;
    IrBlockId exit_;
    std::optional<Fields> output_;

public:
    FixedRowIntegerRange(const TypedProgram& program,
                         const IrFunction& function,
                         IrBlockId exit,
                         const std::stop_token& stop)
        : program_(program)
        , function_(function)
        , stop_(stop)
        , exit_(exit)
    {
    }

    [[nodiscard]] bool fitsI16(const FixedRowTraversalPlan& plan, IrBlockId first, std::uint32_t passes)
    {
        value(plan.index) = {0, plan.extent - 1};
        for (auto id = plan.mapBegin; id != plan.make; id = program_.instruction(id).next)
        {
            const auto& op = program_.instruction(id);
            value(op.result) = evaluate(op);
        }
        Fields state;
        const auto& make = program_.instruction(plan.make);
        for (std::uint32_t i = 0; i < make.argumentCount; ++i)
        {
            state[i] = value(program_.callArgument(make.argumentOffset + i));
            if (!state[i].narrow())
            {
                return false;
            }
        }
        for (std::uint32_t pass = 0; pass < passes; ++pass)
        {
            output_.reset();
            if (!visit(first, state) || !output_)
            {
                return false;
            }
            if (*output_ == state)
            {
                break;
            }
            state = *output_;
        }
        return true;
    }

private:
    [[nodiscard]] Range& value(IrRegister reg)
    {
        return values_[reg - function_.firstRegister];
    }

    [[nodiscard]] Range evaluate(const IrInstruction& op)
    {
        // i32 endpoints have an exact sum, difference and product in i64.
        const Range a = op.first == kInvalidIrRegister ? Range{} : value(op.first);
        const Range b = op.second == kInvalidIrRegister ? Range{} : value(op.second);
        Range r;
        switch (op.opcode)
        {
        case Op::LoadI32:
            r = {op.immediate, op.immediate};
            break;
        case Op::Move:
            return a;
        case Op::NegateI32Checked:
            r = {-a.hi, -a.lo};
            break;
        case Op::AddI32Checked:
            r = {a.lo + b.lo, a.hi + b.hi};
            break;
        case Op::SubtractI32Checked:
            r = {a.lo - b.hi, a.hi - b.lo};
            break;
        case Op::MultiplyI32Checked:
        {
            const auto bounds = std::ranges::minmax(std::array{a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi});
            r = {bounds.min, bounds.max};
            break;
        }
        case Op::RemainderI32Checked:
            if (b.lo == b.hi && b.lo > 0)
            {
                return {std::max(std::min(a.lo, std::int64_t{0}), 1 - b.lo),
                        std::min(std::max(a.hi, std::int64_t{0}), b.lo - 1)};
            }
            return {};
        default:
            return {};
        }
        // A wrapping initialization may still feed a later bounded remainder.
        return r.lo < Range{}.lo || r.hi > Range{}.hi ? Range{} : r;
    }

    // A consecutive field load, literal, comparison and branch has no intervening
    // write. Refine that field separately on each edge. Other conditions stay unknown.
    struct Guard
    {
        IrInstructionId branch = kInvalidIrInstructionId;
        std::uint32_t field = 0;
        std::int64_t bound = 0;
        bool less = false;
    };

    [[nodiscard]] Guard guard(const IrInstruction& load, std::uint32_t field) const
    {
        if (load.next == kInvalidIrInstructionId)
        {
            return {};
        }
        const auto& literal = program_.instruction(load.next);
        if (literal.opcode != Op::LoadI32 || literal.next == kInvalidIrInstructionId)
        {
            return {};
        }
        const auto& cmp = program_.instruction(literal.next);
        if ((cmp.opcode != Op::LessI32 && cmp.opcode != Op::GreaterI32) || cmp.first != load.result ||
            cmp.second != literal.result || cmp.next == kInvalidIrInstructionId)
        {
            return {};
        }
        const auto& jump = program_.instruction(cmp.next);
        if (jump.opcode != Op::JumpIfFalse || jump.first != cmp.result)
        {
            return {};
        }
        return {cmp.next, field, literal.immediate, cmp.opcode == Op::LessI32};
    }

    [[nodiscard]] bool visit(IrBlockId block, Fields state)
    {
        if (block == exit_)
        {
            if (!output_)
            {
                output_ = state;
            }
            else
            {
                for (std::size_t i = 0; i < state.size(); ++i)
                {
                    (*output_)[i].lo = std::min((*output_)[i].lo, state[i].lo);
                    (*output_)[i].hi = std::max((*output_)[i].hi, state[i].hi);
                }
            }
            return true;
        }
        std::uint32_t field = 0;
        Guard condition;
        for (auto id = program_.block(block).firstInstruction; id != kInvalidIrInstructionId;
             id = program_.instruction(id).next)
        {
            if (budget_ == 0 || stop_.stop_requested())
            {
                return false;
            }
            --budget_;
            const auto& op = program_.instruction(id);
            switch (op.opcode)
            {
            case Op::ReferenceArrayElement:
            case Op::EndValueLifetime:
                continue;
            case Op::ReferenceStructField:
                field = op.fieldIndex;
                continue;
            case Op::LoadReference:
            case Op::LoadReferenceFieldPath:
            {
                const auto source =
                    op.opcode == Op::LoadReference ? field : program_.fieldPathStep(op.argumentOffset).fieldIndex;
                condition = guard(op, source);
                value(op.result) = state[source];
                break;
            }
            case Op::StoreReference:
                state[field] = value(op.second);
                continue;
            case Op::Jump:
                return visit(op.target, state);
            case Op::JumpIfFalse:
            {
                if (op.next == kInvalidIrInstructionId || program_.instruction(op.next).opcode != Op::Jump)
                {
                    return false;
                }
                const auto yes = program_.instruction(op.next).target;
                if (condition.branch != id)
                {
                    return visit(yes, state) && visit(op.target, state);
                }
                auto other = state;
                auto& t = state[condition.field];
                auto& f = other[condition.field];
                if (condition.less)
                {
                    t.hi = std::min(t.hi, condition.bound - 1);
                    f.lo = std::max(f.lo, condition.bound);
                }
                else
                {
                    t.lo = std::max(t.lo, condition.bound + 1);
                    f.hi = std::min(f.hi, condition.bound);
                }
                return (t.lo > t.hi || visit(yes, state)) && (f.lo > f.hi || visit(op.target, other));
            }
            case Op::EqualI32:
            case Op::NotEqualI32:
            case Op::LessI32:
            case Op::LessEqualI32:
            case Op::GreaterI32:
            case Op::GreaterEqualI32:
                continue;
            default:
                value(op.result) = evaluate(op);
                break;
            }
            if (program_.registerType(op.result) != ValueType::I32 || !value(op.result).narrow())
            {
                return false;
            }
        }
        return false;
    }
};

}
