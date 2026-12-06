#pragma once

#include "Compiler/TypedIR.h"

#include <array>
#include <bitset>
#include <cstdint>
#include <string_view>

namespace litrity::cpp_detail
{
template <std::size_t N>
auto matchMatrixBlock(const TypedProgram& program, IrBlockId block, const std::array<IrOpcode, N>& codes)
{
    using Match = std::array<const IrInstruction*, N>;
    Match result{};
    if (block >= program.blockCount())
    {
        return result;
    }
    auto id = program.block(block).firstInstruction;
    for (std::size_t i = 0; i < N; ++i)
    {
        if (id == kInvalidIrInstructionId || program.instruction(id).opcode != codes[i])
        {
            return Match{};
        }
        result[i] = &program.instruction(id);
        id = result[i]->next;
    }
    return id == kInvalidIrInstructionId ? result : Match{};
}

// Translate the read-only continuation of a completely initialized local matrix.
// Only forward scalar decisions, checked element reads and a complete snapshot sum
// are admitted. A register must have a definition on the current path.
template <typename Writer, std::size_t N> class MatrixResultEmitter
{
    using Op = IrOpcode;
    using Registers = std::bitset<N>;

public:
    MatrixResultEmitter(Writer& writer, const IrFunction& function, IrRegister matrix)
        : writer_(writer)
        , program_(writer.program_)
        , function_(function)
        , matrix_(matrix)
    {
    }

    template <typename FirstPeriod>
    bool walk(IrBlockId start, Registers defined, bool emit, FirstPeriod firstPeriod)
    {
        remaining_ = 256;
        emit_ = emit;
        if (!emit)
        {
            elementReads_ = 0;
        }
        return path(start, defined, firstPeriod);
    }

    // Multiple lookups may depend on earlier cells. Materialize once instead of
    // repeatedly evaluating a potentially wide row on those continuations.
    [[nodiscard]] bool needsMaterializedRows() const noexcept
    {
        return elementReads_ > 1;
    }

private:
    Writer& writer_;
    const TypedProgram& program_;
    const IrFunction& function_;
    IrRegister matrix_;
    unsigned remaining_ = 0;
    unsigned elementReads_ = 0;
    bool emit_ = false;

    void text(std::string_view s)
    {
        if (emit_)
        {
            writer_.append(s);
        }
    }

    void reg(IrRegister r)
    {
        if (emit_)
        {
            writer_.append("rowValue");
            writer_.number(r);
        }
    }

    bool has(const Registers& defined, IrRegister r) const
    {
        return r >= function_.firstRegister && r - function_.firstRegister < function_.registerCount &&
               defined[r - function_.firstRegister];
    }

    template <typename FirstPeriod> bool path(IrBlockId block, Registers defined, FirstPeriod& firstPeriod)
    {
        if (block < function_.firstBlock || block - function_.firstBlock >= function_.blockCount)
        {
            return false;
        }
        for (auto id = program_.block(block).firstInstruction; id != kInvalidIrInstructionId;)
        {
            if (remaining_ == 0 || writer_.stop_.stop_requested())
            {
                return false;
            }
            --remaining_;
            const auto& op = program_.instruction(id);
            id = op.next;
            if (op.opcode == Op::Jump)
            {
                return id == kInvalidIrInstructionId && op.target > block && path(op.target, defined, firstPeriod);
            }
            if (op.opcode == Op::JumpIfFalse)
            {
                if (!has(defined, op.first) || id == kInvalidIrInstructionId || op.target <= block)
                {
                    return false;
                }
                const auto& yes = program_.instruction(id);
                if (yes.opcode != Op::Jump || yes.next != kInvalidIrInstructionId || yes.target <= block)
                {
                    return false;
                }
                text("        if (");
                reg(op.first);
                text(")\n        {\n");
                if (!path(yes.target, defined, firstPeriod))
                {
                    return false;
                }
                text("        }\n        else\n        {\n");
                const bool valid = path(op.target, defined, firstPeriod);
                text("        }\n");
                return valid;
            }
            if (op.opcode == Op::EndValueLifetime)
            {
                if (op.first != matrix_ || id == kInvalidIrInstructionId)
                {
                    return false;
                }
                const auto& ret = program_.instruction(id);
                if (ret.opcode != Op::Return || ret.next != kInvalidIrInstructionId || !has(defined, ret.first))
                {
                    return false;
                }
                text("        return ");
                reg(ret.first);
                text(";\n");
                return true;
            }
            if (op.opcode == Op::ContainerCursorBegin)
            {
                return sum(op, defined, firstPeriod);
            }
            if (op.result == kInvalidIrRegister || has(defined, op.result) ||
                (program_.registerType(op.result) != ValueType::I32 &&
                 program_.registerType(op.result) != ValueType::Bool))
            {
                return false;
            }
            const auto both = has(defined, op.first) && has(defined, op.second);
            std::string_view symbol;
            switch (op.opcode)
            {
            case Op::LessI32:
                symbol = " < ";
                break;
            case Op::LessEqualI32:
                symbol = " <= ";
                break;
            case Op::GreaterI32:
                symbol = " > ";
                break;
            case Op::GreaterEqualI32:
                symbol = " >= ";
                break;
            case Op::DivideI32Checked:
                symbol = " / ";
                break;
            case Op::RemainderI32Checked:
                symbol = " % ";
                break;
            case Op::Move:
                if (!has(defined, op.first))
                {
                    return false;
                }
                break;
            case Op::LoadI32:
                break;
            case Op::ContainerCall:
            {
                if (op.first != matrix_ ||
                    op.unsignedImmediate != static_cast<std::uint64_t>(ContainerOperation::Read) ||
                    op.argumentCount != 2)
                {
                    return false;
                }
                const auto row = program_.callArgument(op.argumentOffset);
                const auto col = program_.callArgument(op.argumentOffset + 1);
                if (!has(defined, row) || !has(defined, col))
                {
                    return false;
                }
                if (!emit_)
                {
                    ++elementReads_;
                }
                text("        if (static_cast<std::uint32_t>(");
                reg(row);
                text(") >= rows || static_cast<std::uint32_t>(");
                reg(col);
                text(") >= width) return {};\n        const auto ");
                reg(op.result);
                text(needsMaterializedRows() ? " = cells[static_cast<std::size_t>(" : " = projectRow(");
                reg(row);
                text(needsMaterializedRows() ? ") * width + static_cast<std::size_t>(" : ")[static_cast<std::size_t>(");
                reg(col);
                text(")];\n");
                defined.set(op.result - function_.firstRegister);
                continue;
            }
            default:
                return false;
            }
            if (!symbol.empty() && !both)
            {
                return false;
            }
            if (op.opcode == Op::DivideI32Checked || op.opcode == Op::RemainderI32Checked)
            {
                text("        if (");
                reg(op.second);
                text(" == 0 || (");
                reg(op.second);
                text(" == -1 && ");
                reg(op.first);
                text(" == std::numeric_limits<std::int32_t>::min())) return {};\n");
            }
            text("        [[maybe_unused]] const auto ");
            reg(op.result);
            text(" = ");
            if (op.opcode == Op::LoadI32)
            {
                text("std::int32_t{");
                if (emit_)
                {
                    if (op.immediate < 0)
                    {
                        text("-");
                    }
                    writer_.number(op.immediate < 0 ? -op.immediate : op.immediate);
                }
                text("}");
            }
            else
            {
                reg(op.first);
                if (!symbol.empty())
                {
                    text(symbol);
                    reg(op.second);
                }
            }
            text(";\n");
            defined.set(op.result - function_.firstRegister);
        }
        return false;
    }

    void finishGroupedSum()
    {
        text("            total = complete(first, rows / period);\n            const auto base = rows - rows % period;\n"
             "            for (std::uint32_t i = 0; i < rows % period; ++i)\n            {\n"
             "                total += rowSum(base + i);\n            }\n"
             "            return static_cast<std::int32_t>(total);\n        } while (false);\n");
    }

    template <typename FirstPeriod>
    bool sum(const IrInstruction& begin, const Registers& defined, FirstPeriod& firstPeriod)
    {
        if (begin.immediate != static_cast<std::int64_t>(ContainerIterationMode::Snapshot) || begin.first != matrix_ ||
            begin.next == kInvalidIrInstructionId)
        {
            return false;
        }
        const auto& jump = program_.instruction(begin.next);
        if (jump.opcode != Op::Jump || jump.next != kInvalidIrInstructionId)
        {
            return false;
        }
        const auto h =
            matchMatrixBlock(program_, jump.target, std::array{Op::ContainerCursorNext, Op::JumpIfFalse, Op::Jump});
        if (!h[0] || h[0]->first != begin.result || h[1]->first != h[0]->result)
        {
            return false;
        }
        const auto body = matchMatrixBlock(
            program_, h[2]->target, std::array{Op::ContainerCursorRead, Op::AddI32Checked, Op::Move, Op::Jump});
        const auto end = matchMatrixBlock(
            program_, h[1]->target, std::array{Op::ContainerCursorEnd, Op::EndValueLifetime, Op::Return});
        if (!body[0] || !end[0])
        {
            return false;
        }
        const auto back = matchMatrixBlock(program_, body[3]->target, std::array{Op::Jump});
        const auto acc = body[1]->first;
        if (!back[0] || back[0]->target != jump.target || body[0]->first != begin.result || body[0]->immediate != 0 ||
            body[1]->second != body[0]->result || body[2]->first != body[1]->result || body[2]->result != acc ||
            !has(defined, acc) || acc == body[0]->result || end[0]->first != begin.result || end[1]->first != matrix_ ||
            end[2]->first != acc)
        {
            return false;
        }
        text("        auto total = static_cast<std::uint32_t>(");
        reg(acc);
        text(");\n");
        if (!needsMaterializedRows())
        {
            // The proved projection is total and unobservable for every admitted row.
            // Unsigned addition preserves the specified Release wrapping at each cell.
            text("        const auto rowSum = [&](std::uint32_t row) noexcept\n        {\n"
                 "            std::uint32_t value = 0;\n"
                 "            for (const auto cell : projectRow(static_cast<std::int32_t>(row)))\n"
                 "                value += static_cast<std::uint32_t>(cell);\n            return value;\n        };\n");
            if (firstPeriod())
            {
                finishGroupedSum();
                // The uncommon sign-crossing loop can use vector registers. Keep its
                // saves and restores out of the short public entry/return sequence.
                text("        static constinit auto* const volatile ordinarySum =\n"
                     "            +[](const decltype(rowSum)& sum, std::uint32_t count, std::uint32_t value) noexcept\n"
                     "        {\n            std::uint32_t row = 0;\n"
                     "            for (; row < (count & ~3U); ++row)\n            {\n"
                     "                value += sum(row);\n            }\n"
                     "            for (; row < count; ++row)\n            {\n"
                     "                value += sum(row);\n            }\n"
                     "            return static_cast<std::int32_t>(value);\n        };\n"
                     "        return ordinarySum(rowSum, rows, total);\n");
                return true;
            }
            text("        if constexpr (ShortProjectionOnly)\n        {\n            return {};\n        }\n"
                 "        std::uint32_t row = 0;\n"
                 "        for (; row < (rows & ~3U); ++row) total += rowSum(row);\n"
                 "        for (; row < rows; ++row) total += rowSum(row);\n"
                 "        return static_cast<std::int32_t>(total);\n");
            return true;
        }
        text("        const auto count = rows * width;\n        std::size_t i = 0;\n"
             "        for (; i < (count & ~std::size_t{3}); ++i) total += static_cast<std::uint32_t>(cells[i]);\n"
             "        for (; i < count; ++i) total += static_cast<std::uint32_t>(cells[i]);\n"
             "        return static_cast<std::int32_t>(total);\n");
        return true;
    }
};
}
