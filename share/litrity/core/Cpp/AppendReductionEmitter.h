#pragma once

#include "Cpp/AffineI32.h"
#include "Cpp/LocalAppendArrayPlan.h"
#include "Cpp/ScalarAppendLoopEmitter.h"

#include <string_view>

namespace litrity::cpp_detail
{

// Join the two existing loop proofs only when their complete enclosing CFG
// has a single empty origin, reserve, snapshot and returned wrapping sum.
template <typename Writer> class AppendReductionEmitter
{
public:
    explicit AppendReductionEmitter(Writer& writer) noexcept
        : w_(writer)
        , function_(writer.program_.function(writer.function_))
    {
        if (function_.blockCount != 9 || function_.registerCount > LocalAppendArrayPlan::kMaximumRegisters ||
            function_.kind != FunctionKind::Ordinary)
        {
            return;
        }
        for (std::uint32_t offset = 0; offset < function_.blockCount; ++offset)
        {
            const auto block = function_.firstBlock + offset;
            if (const auto* append = w_.scalarAppendLoops_.body(block))
            {
                append_ = append;
            }
            else if (const auto* strings = w_.scalarAppendLoops_.integerStringBody(block))
            {
                append_ = strings;
            }
            if (const auto* read = w_.readOnlyScalarLoops_.body(block))
            {
                read_ = read;
            }
        }
        if (append_ == nullptr || read_ == nullptr || read_->reduction == kInvalidIrInstructionId)
        {
            return;
        }
        const bool decimal = append_->integerString != kInvalidIrInstructionId;
        if (decimal != (read_->stringLength != kInvalidIrInstructionId) ||
            (decimal ? !closedDecimalMap() : (!append_->independentValues || w_.localAppendArrays_.capacity() == 0)))
        {
            return;
        }
        const std::array blocks{function_.entryBlock,
                                append_->header,
                                append_->body,
                                append_->latch,
                                append_->exit,
                                read_->header,
                                read_->body,
                                read_->latch,
                                read_->exit};
        std::bitset<LocalAppendArrayPlan::kMaximumBlocks> distinct;
        for (auto block : blocks)
        {
            distinct.set(block - function_.firstBlock);
        }
        if (distinct.count() != blocks.size() || !matchEntry() ||
            !match(append_->exit,
                   std::array{IrOpcode::LoadI32,
                              IrOpcode::Move,
                              IrOpcode::Move,
                              IrOpcode::LoadI32,
                              IrOpcode::LoadI32,
                              IrOpcode::Move,
                              IrOpcode::ArrayLength,
                              IrOpcode::Jump},
                   setup_) ||
            !match(read_->exit,
                   std::array{IrOpcode::EndValueLifetime, IrOpcode::EndValueLifetime, IrOpcode::Return},
                   finish_))
        {
            return;
        }
        const auto owner = inst(entry_[1]).result;
        const auto origin = inst(entry_[0]).result;
        const auto snapshot = inst(setup_[2]).result;
        const auto sum = inst(inst(read_->reduction).next).result;
        selected_ =
            origin != owner && snapshot != owner && inst(entry_[0]).argumentCount == 0 &&
            inst(entry_[1]).first == origin && inst(entry_[2]).first == origin && inst(entry_[3]).first == owner &&
            inst(append_->push).first == owner && literal(entry_[4], 0) &&
            inst(entry_[5]).first == inst(entry_[4]).result && inst(entry_[5]).result == append_->counter &&
            inst(entry_[6]).target == append_->header && inst(setup_[1]).first == inst(setup_[0]).result &&
            inst(setup_[1]).result == sum && inst(setup_[2]).first == owner && snapshot == inst(read_->load).first &&
            literal(setup_[3], 0) && literal(setup_[4], 1) && inst(setup_[3]).result != inst(setup_[4]).result &&
            inst(setup_[4]).result == read_->step && inst(setup_[5]).first == inst(setup_[3]).result &&
            inst(setup_[5]).result == read_->index && inst(setup_[6]).first == snapshot &&
            inst(setup_[6]).result == read_->limit && inst(setup_[7]).target == read_->header &&
            inst(setup_[3]).result != sum && inst(finish_[0]).first == snapshot && inst(finish_[1]).first == owner &&
            inst(finish_[2]).first == sum && w_.program_.registerType(sum) == function_.returnType && mapInputs();
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return selected_;
    }

    struct DecimalInterval
    {
        std::uint32_t count;
        std::uint32_t initial;
    };

    [[nodiscard]] std::optional<DecimalInterval> decimalInterval() const noexcept
    {
        if (!valid() || decimalCount_ == 0 || function_.parameterCount != 1 || !consecutiveDecimals())
        {
            return {};
        }
        return DecimalInterval{static_cast<std::uint32_t>(decimalCount_),
                               static_cast<std::uint32_t>(inst(setup_[0]).immediate)};
    }

    // A fixed build of input+i followed by its complete wrapping sum has a closed form.
    [[nodiscard]] std::optional<AffineI32> affineSum(IrRegister input) const noexcept
    {
        if (!valid() || decimalCount_ != 0 || w_.localAppendArrays_.runtimeBacking() ||
            w_.program_.arrayType(w_.localAppendArrays_.arrayType()).element.type != ValueType::I32)
        {
            return {};
        }
        const auto& add = inst(w_.program_.block(append_->body).firstInstruction);
        if (add.opcode != IrOpcode::AddI32Checked || add.next != append_->push ||
            inst(append_->push).second != add.result || w_.program_.registerType(append_->counter) != ValueType::I32 ||
            !((add.first == input && add.second == append_->counter) ||
              (add.second == input && add.first == append_->counter)))
        {
            return {};
        }
        // In particular the latch may store its previous index in a register used as a parameter.
        for (IrBlockId block = function_.firstBlock; block < function_.firstBlock + function_.blockCount; ++block)
        {
            for (auto id = w_.program_.block(block).firstInstruction; id != kInvalidIrInstructionId; id = inst(id).next)
            {
                if (inst(id).result == input)
                {
                    return {};
                }
            }
        }
        const auto n = static_cast<std::uint32_t>(w_.localAppendArrays_.capacity());
        return AffineI32{n, n * (n - 1U) / 2U + static_cast<std::uint32_t>(inst(setup_[0]).immediate)};
    }

    void helpers()
    {
        w_.append("// Closed private array: retain separate element construction and reduction.\n");
        w_.append("[[maybe_unused]] inline auto appendMapF");
        w_.number(w_.function_);
        parameters();
        w_.append(" noexcept\n{\n    return [=]([[maybe_unused]] ");
        w_.registerType(append_->counter);
        w_.append(" ");
        w_.reg(append_->counter);
        w_.append(") noexcept\n    {\n");
        ScalarAppendLoopEmitter<Writer>(w_).mapValue(*append_, 1);
        w_.append("        return appendValue;\n    };\n}\n\n");
        if (decimalCount_ != 0)
        {
            return;
        }
        w_.append("[[maybe_unused]] inline ");
        w_.type(function_.returnType);
        w_.append(" compactLocalF");
        w_.number(w_.function_);
        parameters();
        const bool fixed = !w_.localAppendArrays_.runtimeBacking();
        w_.append(fixed ? " noexcept\n{\n    return cpp_runtime::fixedMappedArraySum<"
                        : " noexcept\n{\n    return cpp_runtime::localMappedArraySum<");
        w_.type(function_.returnType);
        w_.append(", ");
        w_.number(w_.localAppendArrays_.capacity());
        if (fixed)
        {
            w_.append("U, ");
            w_.registerType(append_->counter);
            w_.append(">(\n        ");
        }
        else
        {
            w_.append("U>(\n        ");
            w_.reg(append_->bound);
            w_.append(", ");
        }
        w_.emitIntegerConstant(inst(setup_[0]));
        w_.append(",\n        appendMapF");
        w_.number(w_.function_);
        arguments("            ", true);
        w_.append(");\n}\n\n");
        if (fixed)
        {
            return;
        }
        w_.append("[[maybe_unused]] inline std::expected<");
        w_.type(function_.returnType);
        w_.append(", Failure> compactHeapF");
        w_.number(w_.function_);
        parameters(true);
        w_.append(" noexcept\n{\n    return cpp_runtime::heapMappedArraySum(\n        state.memory, ");
        w_.reg(append_->bound);
        w_.append(", ");
        w_.emitIntegerConstant(inst(setup_[0]));
        w_.append(",\n        appendMapF");
        w_.number(w_.function_);
        arguments("            ", true);
        for (auto id : {entry_[3], finish_[0], finish_[1]})
        {
            w_.append(",\n        ");
            w_.location(inst(id).range);
        }
        w_.append(", ");
        w_.number(w_.function_);
        w_.append("U);\n}\n\n");
    }

    void dispatch()
    {
        if (decimalCount_ != 0)
        {
            w_.append("    if constexpr (!Metered && sizeof(cpp_runtime::String) <= 1024U / ");
            w_.number(decimalCount_);
            w_.append("U)\n    {\n        if (state.memory.permitsBoundedLocalReserve())\n        {\n"
                      "            return cpp_runtime::String::localDecimalByteSum<");
            w_.number(decimalCount_);
            w_.append("U, ");
            w_.registerType(append_->counter);
            w_.append(", ");
            w_.type(function_.returnType);
            if (consecutiveDecimals())
            {
                w_.append(", true");
            }
            w_.append(">(\n                ");
            w_.emitIntegerConstant(inst(setup_[0]));
            w_.append(", appendMapF");
            w_.number(w_.function_);
            arguments("                    ");
            w_.append(");\n        }\n    }\n");
            return;
        }
        w_.append("    if constexpr (!Metered)\n    {\n        if (state.memory.permitsBoundedLocalReserve())\n");
        w_.append("        {\n            if constexpr (cpp_runtime::LocalAppendArray<");
        w_.type(function_.returnType);
        w_.append(", ");
        w_.number(w_.localAppendArrays_.capacity());
        if (!w_.localAppendArrays_.runtimeBacking())
        {
            w_.append("U>::kEligible)\n            {\n                return compactLocalF");
            w_.number(w_.function_);
            arguments("                    ");
            w_.append(";\n            }\n        }\n    }\n");
            return;
        }
        w_.append("U>::kEligible)\n            {\n                if (static_cast<std::uint64_t>(p");
        w_.number(*w_.localAppendArrays_.extentParameter());
        w_.append(") <= ");
        w_.number(w_.localAppendArrays_.capacity());
        w_.append("U)\n                {\n                    return compactLocalF");
        w_.number(w_.function_);
        arguments("                        ");
        w_.append(";\n                }\n            }\n            return compactHeapF");
        w_.number(w_.function_);
        arguments("                ", false, true);
        w_.append(";\n        }\n    }\n");
    }

private:
    [[nodiscard]] bool consecutiveDecimals() const noexcept
    {
        const auto& add = inst(w_.program_.block(append_->body).firstInstruction);
        if (add.opcode != IrOpcode::AddI32Checked || add.next != append_->integerString ||
            inst(append_->integerString).first != add.result)
        {
            return false;
        }
        for (std::uint32_t index = 0; index < function_.parameterCount; ++index)
        {
            const auto base = w_.program_.parameterRegister(function_.parameterOffset + index);
            if ((add.first == base && add.second == append_->counter) ||
                (add.second == base && add.first == append_->counter))
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool closedDecimalMap() const noexcept
    {
        const auto& program = w_.program_;
        if (!isIntegerType(function_.returnType) || function_.returnEnumType != kInvalidIrEnumId ||
            inst(inst(append_->push).next).next != program.block(append_->body).lastInstruction)
        {
            return false;
        }
        // Only unchanged integer parameters and this iteration's definitions
        // may feed the map. No earlier latch or temporary may change an input.
        std::bitset<LocalAppendArrayPlan::kMaximumRegisters> parameters;
        for (std::uint32_t index = 0; index < function_.parameterCount; ++index)
        {
            const auto reg = program.parameterRegister(function_.parameterOffset + index);
            if (!isIntegerType(program.registerType(reg)) || program.registerEnumType(reg) != kInvalidIrEnumId)
            {
                return false;
            }
            parameters.set(reg - function_.firstRegister);
        }
        for (std::uint32_t block = 0; block < function_.blockCount; ++block)
        {
            for (auto id = program.block(function_.firstBlock + block).firstInstruction; id != kInvalidIrInstructionId;
                 id = inst(id).next)
            {
                const auto reg = inst(id).result;
                if (reg != kInvalidIrRegister && parameters.test(reg - function_.firstRegister))
                {
                    return false;
                }
            }
        }
        return true;
    }

    [[nodiscard]] bool matchEntry() noexcept
    {
        constexpr std::array shape{IrOpcode::MakeArray,
                                   IrOpcode::Move,
                                   IrOpcode::EndValueLifetime,
                                   IrOpcode::ArrayReserve,
                                   IrOpcode::LoadI32,
                                   IrOpcode::Move,
                                   IrOpcode::Jump};
        const bool fixed = !w_.localAppendArrays_.runtimeBacking();
        auto id = w_.program_.block(function_.entryBlock).firstInstruction;
        IrInstructionId extent = kInvalidIrInstructionId;
        for (std::size_t index = 0; index < shape.size(); ++index)
        {
            if (fixed && shape[index] == IrOpcode::ArrayReserve)
            {
                if (id == kInvalidIrInstructionId || inst(id).opcode != IrOpcode::LoadI32)
                {
                    return false;
                }
                if (append_->integerString != kInvalidIrInstructionId)
                {
                    const auto n = isSignedIntegerType(w_.program_.registerType(inst(id).result))
                                       ? static_cast<std::uint64_t>(inst(id).immediate)
                                       : inst(id).unsignedImmediate;
                    if (n == 0 || n > 32)
                    {
                        return false;
                    }
                    decimalCount_ = n;
                }
                else if (!literal(id, w_.localAppendArrays_.capacity()))
                {
                    return false;
                }
                extent = id;
                id = inst(id).next;
            }
            if (id == kInvalidIrInstructionId || inst(id).opcode != shape[index])
            {
                return false;
            }
            entry_[index] = id;
            id = inst(id).next;
        }
        if (id != kInvalidIrInstructionId)
        {
            return false;
        }
        const auto requested = inst(entry_[3]).second;
        if (!fixed)
        {
            return requested == append_->bound;
        }
        // Preserve the full shape of both loops. A shorter append, a modified
        // bound or an overwritten input must execute the original instructions.
        const auto limit = w_.program_.block(append_->header).firstInstruction;
        return requested == inst(extent).result && inst(limit).opcode == IrOpcode::LoadI32 &&
               inst(limit).result == append_->bound &&
               literal(limit, decimalCount_ != 0 ? decimalCount_ : w_.localAppendArrays_.capacity());
    }

    [[nodiscard]] const IrInstruction& inst(IrInstructionId id) const noexcept
    {
        return w_.program_.instruction(id);
    }

    template <std::size_t N>
    [[nodiscard]] bool match(IrBlockId block,
                             const std::array<IrOpcode, N>& expected,
                             std::array<IrInstructionId, N>& instructions) const noexcept
    {
        auto id = w_.program_.block(block).firstInstruction;
        for (std::size_t index = 0; index < N; ++index)
        {
            if (id == kInvalidIrInstructionId || inst(id).opcode != expected[index])
            {
                return false;
            }
            instructions[index] = id;
            id = inst(id).next;
        }
        return id == kInvalidIrInstructionId;
    }

    [[nodiscard]] bool literal(IrInstructionId id, std::uint64_t value) const noexcept
    {
        const auto& op = inst(id);
        return isSignedIntegerType(w_.program_.registerType(op.result))
                   ? op.immediate == static_cast<std::int64_t>(value)
                   : op.unsignedImmediate == value;
    }

    [[nodiscard]] bool mapInputs() const noexcept
    {
        // The map captures only unchanged scalar parameters. Its other inputs
        // must be the current counter or a definition in this iteration.
        std::bitset<LocalAppendArrayPlan::kMaximumRegisters> available;
        for (std::uint32_t index = 0; index < function_.parameterCount; ++index)
        {
            const auto parameter = w_.program_.parameterRegister(function_.parameterOffset + index);
            if (parameter == inst(entry_[4]).result || parameter == append_->counter ||
                (!w_.localAppendArrays_.runtimeBacking() &&
                 (parameter == inst(entry_[3]).second || parameter == append_->bound)))
            {
                return false;
            }
            available.set(parameter - function_.firstRegister);
        }
        available.set(append_->counter - function_.firstRegister);
        const auto ready = [&](IrRegister reg)
        {
            return reg == kInvalidIrRegister || available.test(reg - function_.firstRegister);
        };
        const auto& block = w_.program_.block(append_->body);
        for (auto id = block.firstInstruction; id != block.lastInstruction; id = inst(id).next)
        {
            const auto& op = inst(id);
            if (id == append_->integerString)
            {
                return ready(op.first);
            }
            if ((id != append_->push && !ready(op.first)) || !ready(op.second))
            {
                return false;
            }
            if (id != append_->push)
            {
                available.set(op.result - function_.firstRegister);
            }
        }
        return true;
    }

    void parameters(bool state = false)
    {
        w_.append(state ? "(State& state" : "(");
        for (std::uint32_t index = 0; index < function_.parameterCount; ++index)
        {
            const auto parameter = w_.program_.parameterRegister(function_.parameterOffset + index);
            w_.append(index == 0 && !state ? "\n    " : ",\n    ");
            w_.append("[[maybe_unused]] ");
            w_.registerType(parameter);
            w_.append(" ");
            w_.reg(parameter);
        }
        w_.append(")");
    }

    void arguments(std::string_view indent, bool registerNames = false, bool state = false)
    {
        w_.append("(");
        if (state)
        {
            w_.append("\n");
            w_.append(indent);
            w_.append("state");
        }
        for (std::uint32_t index = 0; index < function_.parameterCount; ++index)
        {
            w_.append(index == 0 && !state ? "\n" : ",\n");
            w_.append(indent);
            if (registerNames)
            {
                w_.reg(w_.program_.parameterRegister(function_.parameterOffset + index));
            }
            else
            {
                w_.append("p");
                w_.number(index);
            }
        }
        w_.append(")");
    }

    Writer& w_;
    const IrFunction& function_;
    const ScalarAppendLoopPlan::Loop* append_ = nullptr;
    const ReadOnlyScalarLoopPlan::Loop* read_ = nullptr;
    std::array<IrInstructionId, 7> entry_{};
    std::array<IrInstructionId, 8> setup_{};
    std::array<IrInstructionId, 3> finish_{};
    bool selected_ = false;
    std::uint64_t decimalCount_ = 0;
};

}
