#pragma once

#include "Compiler/TypedIR.h"
#include "Cpp/MatrixResultEmitter.h"
#include "Runtime/FloatingArithmetic.h"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstdint>
#include <limits>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>

namespace litrity::cpp_detail
{

// A counted loop computing one complete scalar matrix row with exact dyadic arithmetic.
// Only private scalar and locator temporaries may be bypassed. The ordinary latch and exit still run.
template <typename Writer> class MatrixRowLoopEmitter
{
    using Op = IrOpcode;
    static constexpr std::size_t kRegisters = 192;
    static constexpr std::size_t kColumns = 16;
    static constexpr std::int64_t kMax = std::numeric_limits<std::int32_t>::max();

    struct Value
    {
        // The language value equals the emitted signed coefficient times 2^exponent.
        std::int64_t magnitude = -1;
        int exponent = 0;
        int firstShift = 0;
        int secondShift = 0;
        std::int32_t literal = 0;
    };

    struct Region
    {
        IrRegister index;
        IrRegister bound;
        IrRegister matrix = kInvalidIrRegister;
        std::array<const IrInstruction*, kRegisters> operations{};
        std::size_t count = 0;
        std::array<IrRegister, kColumns> stores{};
        std::size_t width = 0;
        std::bitset<kRegisters> modified{};
    };

    // Linear combinations of up to four induction variables or scalar parameters.
    // The first coefficient is the constant. A failed composition keeps the original SSA.
    using Linear = std::array<std::int32_t, 5>;

    struct LinearPlan
    {
        std::array<IrRegister, 4> inputs{};
        std::size_t count = 0;
        std::array<std::optional<Linear>, kRegisters> forms{};
    };

    struct SumColumn
    {
        Linear origin{};
        std::int32_t slope = 0;
        std::int32_t divisor = 1;
        std::int32_t gcd = 1;
        bool needsSign = false;
    };

public:
    static void emit(Writer& writer, IrBlockId body)
    {
        analyze(writer,
                body,
                [](auto& emitter, auto limit, auto latch, auto, auto)
                {
                    emitter.write(limit, latch);
                });
    }

    static void emitLocalRoot(Writer& writer, const IrFunction& function)
    {
        const auto& program = writer.program_;
        if (function.returnType != ValueType::I32 || function.returnEnumType != kInvalidIrEnumId ||
            function.registerCount > kRegisters)
        {
            return;
        }
        const auto init = block(program,
                                function.entryBlock,
                                std::array{Op::MakeContainer,
                                           Op::Move,
                                           Op::EndValueLifetime,
                                           Op::LoadI32,
                                           Op::LoadI32,
                                           Op::MakeReference,
                                           Op::ContainerCall,
                                           Op::EndValueLifetime,
                                           Op::LoadI32,
                                           Op::Move,
                                           Op::Jump});
        if (!init[0])
        {
            return;
        }
        const auto header = block(program, init.back()->target, std::array{Op::LessI32, Op::JumpIfFalse, Op::Jump});
        if (header[0])
        {
            analyze(writer,
                    header.back()->target,
                    [&](auto& emitter, auto limit, auto, auto loopHeader, auto exit)
                    {
                        if (loopHeader == init.back()->target)
                        {
                            emitter.localRoot(function, init, exit, limit);
                        }
                    });
        }
    }

private:
    template <typename Callback> static void analyze(Writer& writer, IrBlockId body, Callback callback)
    {
        const auto& program = writer.program_;
        const auto& function = program.function(writer.function_);
        const auto last = program.block(body).lastInstruction;
        if (last == kInvalidIrInstructionId || !writer.frameBody_ || writer.scalarTailRecursion_ ||
            writer.readOnlyCalls_.enabled() || !writer.scalarReferenceLoops_.caches().empty() ||
            writer.stringProjections_.cachesValidity() ||
            program.integerOverflowMode() != IntegerOverflowMode::Wrapping || function.registerCount > kRegisters)
        {
            return;
        }
        const auto& jump = program.instruction(last);
        if (jump.opcode != Op::Jump || jump.next != kInvalidIrInstructionId)
        {
            return;
        }
        const auto latch =
            block(program, jump.target, std::array{Op::Move, Op::LoadI32, Op::AddI32Checked, Op::Move, Op::Jump});
        if (!latch[0])
        {
            return;
        }
        const auto header = block(program, latch.back()->target, std::array{Op::LessI32, Op::JumpIfFalse, Op::Jump});
        const auto index = latch[0]->first;
        if (!header[0] || header[0]->first != index || header[1]->first != header[0]->result ||
            header[2]->target != body || latch[1]->immediate != 1 || latch[2]->first != index ||
            latch[2]->second != latch[1]->result || latch[3]->first != latch[2]->result || latch[3]->result != index)
        {
            return;
        }
        const auto bound = header[0]->second;
        if (index == bound || program.registerType(index) != ValueType::I32 ||
            program.registerType(bound) != ValueType::I32)
        {
            return;
        }
        MatrixRowLoopEmitter emitter(writer, function.firstRegister, index, bound);
        for (const auto* scratch : {header[0], latch[0], latch[1], latch[2]})
        {
            if (!emitter.define(scratch->result))
            {
                return;
            }
        }
        const auto control = emitter.region_.modified;
        if (!emitter.collect(body) || !emitter.privateTemporaries(function, body, emitter.region_.modified & ~control))
        {
            return;
        }
        // Coefficient bounds are monotone in the input limit. Find the widest admitted bit width.
        const auto limitFor = [](unsigned bits)
        {
            return static_cast<std::int32_t>((std::uint32_t{1} << bits) - 1U);
        };
        if (!emitter.certify(1))
        {
            return;
        }
        unsigned good = 1;
        unsigned high = 32;
        while (high - good > 1)
        {
            const auto bits = (good + high) / 2;
            if (emitter.certify(limitFor(bits)))
            {
                good = bits;
            }
            else
            {
                high = bits;
            }
        }
        const auto limit = limitFor(good);
        if (emitter.certify(limit))
        {
            callback(emitter, limit, jump.target, latch.back()->target, header[1]->target);
        }
    }

private:
    Writer& writer_;
    const TypedProgram& program_;
    const IrRegister first_;
    Region region_;
    std::array<Value, kRegisters> values_{};
    std::bitset<kRegisters> inputs_;
    bool hasShortProjection_ = false;

    MatrixRowLoopEmitter(Writer& writer, IrRegister first, IrRegister index, IrRegister bound)
        : writer_(writer)
        , program_(writer.program_)
        , first_(first)
        , region_{index, bound}
    {
    }

    template <std::size_t N>
    static auto block(const TypedProgram& program, IrBlockId blockId, const std::array<Op, N>& opcodes)
    {
        return matchMatrixBlock(program, blockId, opcodes);
    }

    void localRoot(const IrFunction& function,
                   const std::array<const IrInstruction*, 11>& init,
                   IrBlockId exit,
                   std::int32_t limit)
    {
        const auto& resize = *init[6];
        if (init[0]->argumentCount != 0 || init[1]->first != init[0]->result || init[1]->result != region_.matrix ||
            init[2]->first != init[0]->result || init[3]->immediate != static_cast<std::int64_t>(region_.width) ||
            init[5]->referenceRole != ReferenceRole::Locator || init[5]->global != kInvalidIrGlobalId ||
            init[5]->first != region_.matrix || resize.first != init[5]->result ||
            resize.unsignedImmediate != static_cast<std::uint64_t>(ContainerOperation::Resize) ||
            resize.argumentCount != 3 || resize.result != kInvalidIrRegister ||
            program_.callArgument(resize.argumentOffset) != region_.bound ||
            program_.callArgument(resize.argumentOffset + 1) != init[3]->result ||
            program_.callArgument(resize.argumentOffset + 2) != init[4]->result || init[7]->first != init[5]->result ||
            init[8]->immediate != 0 || init[9]->first != init[8]->result || init[9]->result != region_.index)
        {
            return;
        }
        std::bitset<kRegisters> parameters;
        const auto parameter = [&](std::uint32_t i)
        {
            return program_.parameterRegister(function.parameterOffset + i);
        };
        for (std::uint32_t i = 0; i < function.parameterCount; ++i)
        {
            const auto p = parameter(i);
            if (program_.registerType(p) != ValueType::I32 || program_.registerEnumType(p) != kInvalidIrEnumId ||
                p == region_.index || region_.modified[p - first_])
            {
                return;
            }
            parameters.set(p - first_);
        }
        auto initial = parameters;
        for (const auto* op : init)
        {
            if (op->result != kInvalidIrRegister)
            {
                const auto n = op->result - first_;
                if (initial[n])
                {
                    return;
                }
                initial.set(n);
            }
        }
        auto available = parameters;
        available.set(region_.index - first_);
        MatrixResultEmitter<Writer, kRegisters> consumer(writer_, function, region_.matrix);
        if (!parameters[region_.bound - first_] || (inputs_ & ~available).any() ||
            !consumer.walk(exit,
                           parameters,
                           false,
                           []
                           {
                               return false;
                           }))
        {
            return;
        }

        writer_.programSources_.localMatrixRoots.push_back(writer_.function_);
        writer_.append("struct MatrixCall");
        writer_.number(writer_.function_);
        writer_.append("\n{\n");
        for (std::uint32_t i = 0; i < function.parameterCount; ++i)
        {
            writer_.append("    std::int32_t ");
            name(parameter(i));
            writer_.append(";\n");
        }
        // Inlining the complete checked fallback can cause size optimization of the admitted row loop.
        writer_.append("    template <bool Metered>\n    auto operator()(State& state) const noexcept\n    {\n"
                       "        static constinit auto* const volatile ordinary = &f");
        writer_.number(writer_.function_);
        writer_.append("<Metered>;\n        return ordinary(state, {}, ");
        writer_.number(writer_.function_);
        writer_.append("U");
        for (std::uint32_t i = 0; i < function.parameterCount; ++i)
        {
            writer_.append(", ");
            name(parameter(i));
        }
        writer_.append(");\n    }\n\n"
                       "    template <unsigned Bits>\n"
                       "    static constexpr std::int32_t truncateBinary(std::int32_t numerator) noexcept\n    {\n"
                       "        static_assert(Bits > 0 && Bits < 31);\n"
                       "        const auto bias = static_cast<std::uint32_t>(numerator >> 31) >> (32U - Bits);\n"
                       "        return (numerator + static_cast<std::int32_t>(bias)) >> Bits;\n    }\n\n"
                       "    template <bool ShortProjectionOnly = false>\n"
                       "    cpp_runtime::BoundedI32 boundedLocal(std::uint64_t rootStackBytes) const noexcept\n    {\n"
                       "        using LeafFrame = CompiledFrame");
        writer_.number(writer_.function_);
        writer_.append(";\n        constexpr auto capacity = cpp_runtime::Matrix<std::int32_t>::kLocalCellCapacity;\n"
                       "        constexpr std::size_t width = ");
        writer_.number(region_.width);
        writer_.append("U;\n        const auto rows = static_cast<std::uint32_t>(");
        name(region_.bound);
        writer_.append(");\n        if (sizeof(LeafFrame) > 1024U || rows == 0 || rows > capacity / width || rows > ");
        writer_.number(limit);
        writer_.append("U");
        for (std::uint32_t i = 0; i < function.parameterCount; ++i)
        {
            const auto p = parameter(i);
            if (!inputs_[p - first_] || p == region_.bound)
            {
                continue;
            }
            writer_.append(" || ");
            name(p);
            writer_.append(" < -");
            writer_.number(limit);
            writer_.append(" || ");
            name(p);
            writer_.append(" > ");
            writer_.number(limit);
        }
        // This closed projection cannot call another frame, allocate, invoke a callback
        // or suspend. Only the admission result is observable while its public lease is active.
        writer_.append(") [[unlikely]]\n        {\n            return {};\n        }\n"
                       "        static_assert(LeafFrame::kFrameBytes > 0);\n"
                       "        if (LeafFrame::kFrameBytes > rootStackBytes)\n"
                       "        {\n            return {};\n        }\n");
        const bool materialize = consumer.needsMaterializedRows();
        if (materialize)
        {
            writer_.append("        std::array<std::int32_t, capacity> cells;\n"
                           "        auto* outputSlot = cells.data();\n"
                           "        const auto writeRow = [&](std::int32_t row) noexcept\n        {\n");
        }
        else
        {
            writer_.append(
                "        [[maybe_unused]] const auto projectRow = [&]([[maybe_unused]] std::int32_t row) noexcept\n"
                "        {\n");
        }
        const auto linear = linearPlan(limit);
        for (const auto* op : std::span(region_.operations).first(region_.count))
        {
            operation(*op, &linear);
        }
        const auto stores = std::span(region_.stores).first(region_.width);
        if (materialize)
        {
            for (const auto reg : stores)
            {
                writer_.append("            *outputSlot++ = ");
                name(reg);
                writer_.append(";\n");
            }
            // Give the vectorizer a trip count divisible by four while keeping a single
            // straight-line row expression and the same scalar tail.
            writer_.append(
                "        };\n        std::int32_t row = 0;\n"
                "        for (; row < static_cast<std::int32_t>(rows & ~3U); ++row) writeRow(row);\n"
                "        for (; row < static_cast<std::int32_t>(rows); ++row) writeRow(row);\n");
        }
        else
        {
            writer_.append("            return std::array{");
            name(stores.front());
            for (const auto reg : stores.subspan(1))
            {
                writer_.append(", ");
                name(reg);
            }
            writer_.append("};\n        };\n");
        }
        consumer.walk(exit,
                      parameters,
                      true,
                      [&]
                      {
                          return emitFirstPeriod(linear, limit);
                      });
        writer_.append("    }\n");
        if (hasShortProjection_)
        {
            writer_.append("\n    cpp_runtime::BoundedI32 shortProjection(std::uint64_t rootStackBytes) const noexcept\n"
                           "    {\n        return boundedLocal<true>(rootStackBytes);\n    }\n");
        }
        writer_.append("};\n\n");
    }

    bool define(IrRegister reg)
    {
        if (reg == region_.index || reg == region_.bound || region_.modified[reg - first_])
        {
            return false;
        }
        region_.modified.set(reg - first_);
        return true;
    }

    bool privateTemporaries(const IrFunction& function, IrBlockId body, const std::bitset<kRegisters>& temporaries)
    {
        const auto touches = [&](IrRegister reg)
        {
            return reg >= first_ && reg - first_ < kRegisters && temporaries[reg - first_];
        };
        for (std::uint32_t i = 0; i < function.parameterCount; ++i)
        {
            if (touches(program_.parameterRegister(function.parameterOffset + i)))
            {
                return false;
            }
        }
        // A temporary mentioned by another block may be live on entry, retained by a reference,
        // or read after the loop. Only skip trivially dead scalars and initially empty locators.
        constexpr std::size_t scanLimit = 2048;
        if (function.blockCount > scanLimit)
        {
            return false;
        }
        std::size_t visits = 0;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const auto blockId = function.firstBlock + offset;
            if (blockId == body)
            {
                continue;
            }
            for (auto id = program_.block(blockId).firstInstruction; id != kInvalidIrInstructionId;)
            {
                const auto& op = program_.instruction(id);
                if (writer_.stop_.stop_requested() || ++visits > scanLimit || touches(op.first) || touches(op.second) ||
                    touches(op.third) || touches(op.result) || op.argumentCount > scanLimit - visits ||
                    op.argumentOffset > program_.callArgumentCount() ||
                    op.argumentCount > program_.callArgumentCount() - op.argumentOffset)
                {
                    return false;
                }
                visits += op.argumentCount;
                for (std::uint32_t i = 0; i < op.argumentCount; ++i)
                {
                    if (touches(program_.callArgument(op.argumentOffset + i)))
                    {
                        return false;
                    }
                }
                id = op.next;
            }
        }
        return true;
    }

    bool collect(IrBlockId body)
    {
        auto id = program_.block(body).firstInstruction;
        const auto take = [&](Op op) -> const IrInstruction*
        {
            if (id == kInvalidIrInstructionId || program_.instruction(id).opcode != op)
            {
                return nullptr;
            }
            const auto& result = program_.instruction(id);
            id = result.next;
            return &result;
        };
        while (id != kInvalidIrInstructionId && program_.instruction(id).opcode != Op::MakeReference)
        {
            const auto& value = program_.instruction(id);
            if (value.result == kInvalidIrRegister || !define(value.result) || region_.count == kRegisters)
            {
                return false;
            }
            switch (value.opcode)
            {
            case Op::LoadI32:
            case Op::LoadFloat:
            case Op::Move:
            case Op::AddI32Checked:
            case Op::SubtractI32Checked:
            case Op::MultiplyI32Checked:
            case Op::AddFloat:
            case Op::SubtractFloat:
            case Op::MultiplyFloat:
            case Op::FloatTruncate:
            case Op::ConvertNumericChecked:
                break;
            default:
                return false;
            }
            const auto type = program_.registerType(value.result);
            if ((type != ValueType::I32 && !isFloatingType(type)) ||
                program_.registerEnumType(value.result) != kInvalidIrEnumId)
            {
                return false;
            }
            region_.operations[region_.count++] = &value;
            id = value.next;
        }
        while (const auto* root = take(Op::MakeReference))
        {
            const auto* column = take(Op::LoadI32);
            const auto* element = take(Op::ReferenceContainerElement);
            const auto* store = take(Op::StoreReference);
            const auto* end = take(Op::EndValueLifetime);
            const auto* release = take(Op::EndValueLifetime);
            if (!column || !element || !store || !end || !release || region_.width == kColumns ||
                root->referenceRole != ReferenceRole::Locator || element->referenceRole != ReferenceRole::Locator ||
                !define(root->result) || !define(element->result) || root->global != kInvalidIrGlobalId ||
                root->first == kInvalidIrRegister || (region_.width != 0 && root->first != region_.matrix) ||
                column->immediate != static_cast<std::int64_t>(region_.width) ||
                program_.registerType(column->result) != ValueType::I32 || !define(column->result) ||
                element->immediate != static_cast<std::int64_t>(ContainerProjection::Matrix) ||
                element->first != root->result || element->second != region_.index ||
                element->third != column->result || store->first != element->result || end->first != element->result ||
                release->first != root->result || program_.registerType(store->second) != ValueType::I32)
            {
                return false;
            }
            region_.matrix = root->first;
            region_.stores[region_.width++] = store->second;
        }
        if (region_.width == 0 || !take(Op::Jump) || id != kInvalidIrInstructionId ||
            program_.registerType(region_.matrix) != ValueType::Container)
        {
            return false;
        }
        const auto& type = program_.containerType(program_.registerContainerType(region_.matrix));
        return type.kind == ContainerKind::Matrix && type.value.type == ValueType::I32 &&
               type.value.enumType == kInvalidIrEnumId;
    }

    Value input(IrRegister reg, std::int32_t limit)
    {
        const auto offset = reg - first_;
        if (region_.modified[offset])
        {
            return values_[offset];
        }
        if (program_.registerType(reg) != ValueType::I32 || program_.registerEnumType(reg) != kInvalidIrEnumId)
        {
            return {};
        }
        inputs_.set(offset);
        return {.magnitude = limit};
    }

    static Value literal(double v, bool floating)
    {
        // Power-of-two scaling is exact. Restrict the coefficient before any floating-to-integer cast.
        for (int exponent = 0; exponent >= -30 && v >= -kMax && v <= kMax; --exponent, v *= 2.0)
        {
            auto integer = static_cast<std::int32_t>(v);
            if (static_cast<double>(integer) == v)
            {
                // Carry a floating literal's power of two in its exponent. Later truncations can
                // divide by the reduced denominator instead of scaling both operands first.
                while (floating && integer != 0 && integer % 2 == 0)
                {
                    integer /= 2;
                    ++exponent;
                }
                return {.magnitude = integer < 0 ? -std::int64_t{integer} : integer,
                        .exponent = exponent,
                        .literal = integer};
            }
        }
        return {};
    }

    static std::int64_t scale(std::int64_t magnitude, int shift)
    {
        return shift > 0 ? magnitude * (std::int64_t{1} << shift) : magnitude / (std::int64_t{1} << -shift);
    }

    Value evaluate(const IrInstruction& op, std::int32_t limit)
    {
        const auto type = program_.registerType(op.result);
        if (op.opcode == Op::LoadFloat || op.opcode == Op::LoadI32)
        {
            if (op.opcode == Op::LoadI32)
            {
                return literal(static_cast<double>(op.immediate), false);
            }
            return literal(type == ValueType::F32 ? runtime::narrowFloating(op.floatImmediate) : op.floatImmediate,
                           true);
        }
        const auto a = input(op.first, limit);
        if (a.magnitude < 0)
        {
            return {};
        }
        if (op.opcode == Op::Move)
        {
            return {.magnitude = a.magnitude, .exponent = a.exponent};
        }
        if (op.opcode == Op::ConvertNumericChecked || op.opcode == Op::FloatTruncate)
        {
            if (type == ValueType::I32 && a.exponent < 0)
            {
                return {}; // No proof that a checked conversion is integral.
            }
            const int shift = type == ValueType::I32           ? a.exponent
                              : op.opcode == Op::FloatTruncate ? std::min(0, a.exponent)
                                                               : 0;
            return {.magnitude = scale(a.magnitude, shift), .exponent = a.exponent - shift, .firstShift = shift};
        }
        const auto b = input(op.second, limit);
        if (b.magnitude < 0)
        {
            return {};
        }
        if (op.opcode == Op::MultiplyI32Checked || op.opcode == Op::MultiplyFloat)
        {
            return {.magnitude = a.magnitude * b.magnitude, .exponent = a.exponent + b.exponent};
        }
        const int exponent = std::min(a.exponent, b.exponent);
        const int x = a.exponent - exponent;
        const int y = b.exponent - exponent;
        if (x > 30 || y > 30)
        {
            return {};
        }
        return {.magnitude = scale(a.magnitude, x) + scale(b.magnitude, y),
                .exponent = exponent,
                .firstShift = x,
                .secondShift = y};
    }

    bool certify(std::int32_t limit)
    {
        values_.fill({});
        inputs_.reset();
        for (const auto* op : std::span(region_.operations).first(region_.count))
        {
            const auto value = evaluate(*op, limit);
            // For either float width every coefficient is exactly representable and normal or zero.
            // Every emitted integer operand, scaling product and result also fits signed i32.
            const auto maximum = program_.registerType(op->result) == ValueType::F32 ? (std::int64_t{1} << 24) : kMax;
            if (value.magnitude < 0 || value.magnitude > maximum || value.exponent < -30 || value.exponent > 30)
            {
                return false;
            }
            values_[op->result - first_] = value;
        }
        for (const auto reg : std::span(region_.stores).first(region_.width))
        {
            if (const auto value = input(reg, limit); value.magnitude < 0 || value.exponent != 0)
            {
                return false;
            }
        }
        return true;
    }

    void name(IrRegister reg)
    {
        if (reg == region_.index)
        {
            writer_.append("row");
        }
        else
        {
            writer_.append("rowValue");
            writer_.number(reg);
        }
    }

    void operand(IrRegister reg, int shift)
    {
        if (shift < 0)
        {
            // C++23 signed right shift rounds down. Bias negative coefficients by 2^k-1
            // before shifting to truncate toward zero, without a signed divide in a cold loop.
            writer_.append("((");
            name(reg);
            writer_.append(" + static_cast<std::int32_t>(\n                        static_cast<std::uint32_t>(");
            name(reg);
            writer_.append(" >> 31) >> ");
            writer_.number(32 + shift);
            writer_.append(")) >> ");
            writer_.number(-shift);
            writer_.append(")");
            return;
        }
        name(reg);
        if (shift > 0)
        {
            writer_.append(" * ");
            writer_.number(std::uint32_t{1} << shift);
        }
    }

    LinearPlan linearPlan(std::int32_t limit) const
    {
        LinearPlan plan;
        for (std::size_t i = 0; i < kRegisters; ++i)
        {
            if (inputs_[i])
            {
                if (plan.count == plan.inputs.size())
                {
                    return {};
                }
                plan.inputs[plan.count] = first_ + static_cast<IrRegister>(i);
                Linear basis{};
                basis[++plan.count] = 1;
                plan.forms[i] = basis;
            }
        }
        const auto constant = [](const Linear& a)
        {
            return std::ranges::all_of(std::span(a).subspan(1),
                                       [](auto c)
                                       {
                                           return c == 0;
                                       });
        };
        for (const auto* op : std::span(region_.operations).first(region_.count))
        {
            const auto dst = op->result - first_;
            const auto value = values_[dst];
            if (op->opcode == Op::LoadI32 || op->opcode == Op::LoadFloat)
            {
                plan.forms[dst] = Linear{value.literal};
                continue;
            }
            const auto& left = plan.forms[op->first - first_];
            if (!left || value.firstShift < 0)
            {
                continue;
            }
            std::int64_t x = std::int64_t{1} << value.firstShift;
            std::int64_t y = 0;
            const Linear* right = nullptr;
            if (op->second != kInvalidIrRegister)
            {
                const auto& b = plan.forms[op->second - first_];
                if (!b)
                {
                    continue;
                }
                right = &*b;
                if (op->opcode == Op::MultiplyFloat || op->opcode == Op::MultiplyI32Checked)
                {
                    if (constant(*b))
                    {
                        x = (*b)[0];
                    }
                    else if (constant(*left))
                    {
                        x = 0;
                        y = (*left)[0];
                    }
                    else
                    {
                        continue;
                    }
                }
                else
                {
                    y = std::int64_t{1} << value.secondShift;
                    if (op->opcode == Op::SubtractFloat || op->opcode == Op::SubtractI32Checked)
                    {
                        y = -y;
                    }
                }
            }
            Linear combined{};
            // Bound the *new* evaluation order independently. Each product and every
            // partial sum must fit i32 on the entire certified input interval.
            auto remaining = kMax;
            bool fits = true;
            for (std::size_t i = 0; i <= plan.count; ++i)
            {
                const auto coefficient = x * (*left)[i] + (right ? y * (*right)[i] : 0);
                const auto magnitude = coefficient < 0 ? -coefficient : coefficient;
                const auto bound = i == 0 ? 1 : limit;
                if (magnitude > remaining / bound)
                {
                    fits = false;
                    break;
                }
                remaining -= magnitude * bound;
                combined[i] = static_cast<std::int32_t>(coefficient);
            }
            if (fits)
            {
                plan.forms[dst] = combined;
            }
        }
        return plan;
    }

    bool emitFirstPeriod(const LinearPlan& plan, std::int32_t limit)
    {
        unsigned rows = 1;
        std::array<SumColumn, kColumns> storage{};
        const auto columns = std::span(storage).first(region_.width);
        const auto inputs = std::span(plan.inputs).first(plan.count);
        const auto index = std::ranges::find(inputs, region_.index);
        const auto operations = std::span(region_.operations).first(region_.count);
        for (std::size_t col = 0; col < region_.width; ++col)
        {
            auto reg = region_.stores[col];
            int shift = 0;
            // Strip only identity copies/conversions and one outer truncation.
            // All arithmetic inside its numerator must already have a range proof.
            for (const auto* op : operations | std::views::reverse)
            {
                if (plan.forms[reg - first_])
                {
                    break;
                }
                if (op->result != reg)
                {
                    continue;
                }
                const int next = values_[reg - first_].firstShift;
                if (op->opcode == Op::FloatTruncate && next < 0 && shift == 0)
                {
                    shift = next;
                }
                else if (next != 0 || (op->opcode != Op::Move && op->opcode != Op::ConvertNumericChecked &&
                                       op->opcode != Op::FloatTruncate))
                {
                    return false;
                }
                reg = op->first;
            }
            const auto& form = plan.forms[reg - first_];
            if (!form)
            {
                return false;
            }
            const auto slope = index == inputs.end() ? 0 : (*form)[1 + (index - inputs.begin())];
            const auto divisor = std::int32_t{1} << -shift;
            auto& column = columns[col];
            column = {*form, slope, divisor, std::gcd(divisor, slope)};
            if (index != inputs.end())
            {
                column.origin[1 + (index - inputs.begin())] = 0;
            }
            const auto period = static_cast<unsigned>(divisor / column.gcd);
            column.needsSign = std::ranges::any_of(*form,
                                                   [divisor](auto c)
                                                   {
                                                       return c % divisor != 0;
                                                   });
            if (period > 8)
            {
                return false;
            }
            rows = std::max(rows, period);
        }
        const auto externalCount = plan.count - static_cast<std::size_t>(index != inputs.end());
        writePeriodSum(plan, columns, rows, limit, externalCount);
        return true;
    }

    void addPeriodOrigin(const SumColumn& column, unsigned rows)
    {
        writer_.append("                sum += static_cast<std::uint32_t>(origin >> ");
        writer_.number(std::countr_zero(static_cast<std::uint32_t>(column.gcd)));
        writer_.append("U) * ");
        writer_.number(rows / static_cast<unsigned>(column.divisor / column.gcd));
        writer_.append("U;\n");
    }

    // For one external scalar the target compiler can fold the lower endpoint tests
    // into a single interval. Use the target's actual capacity when cross-compiling.
    void writeLocalPeriods(const LinearPlan& plan,
                           std::span<const SumColumn> columns,
                           unsigned rows,
                           std::int32_t limit,
                           std::uint32_t correction)
    {
        writer_.append("        [[maybe_unused]] constexpr auto lastLocalRow = static_cast<std::int32_t>(\n"
                       "            std::min<std::size_t>(capacity / width, ");
        writer_.number(limit);
        writer_.append("U) - 1U);\n        const bool nonnegative = ");
        bool first = true;
        for (const auto& column : columns)
        {
            if (column.needsSign)
            {
                if (!first)
                {
                    writer_.append(" &&\n            ");
                }
                first = false;
                truncatedLinear(plan, column.origin, 0);
                if (column.slope < 0)
                {
                    writer_.append(" - ");
                    writer_.number(-column.slope);
                    writer_.append(" * lastLocalRow");
                }
                writer_.append(" >= 0");
            }
        }
        writer_.append(";\n        {\n            std::uint32_t sum = ");
        writer_.number(correction);
        writer_.append("U;\n");
        for (const auto& column : columns)
        {
            writer_.append("            {\n                const auto origin = ");
            truncatedLinear(plan, column.origin, 0);
            writer_.append(";\n");
            addPeriodOrigin(column, rows);
            writer_.append("            }\n");
        }
        writer_.append("            if (nonnegative)\n            {\n");
        if (rows > 2)
        {
            // At the two upper endpoints both the block count and the missing row
            // index are target constants. Stage this before dynamic block arithmetic.
            writer_.append("                constexpr auto localRows = static_cast<std::uint32_t>(lastLocalRow + 1);\n"
                           "                if constexpr (localRows % period == 0U)\n                {\n"
                           "                    if (rows >= localRows - 1U)\n                    {\n"
                           "                        auto value = complete(sum, localRows / period);\n"
                           "                        if (rows == localRows)\n                        {\n"
                           "                            return static_cast<std::int32_t>(value);\n                        }\n");
            subtractMissingRow(plan, columns, "lastLocalRow", "                        ");
            writer_.append("                        return static_cast<std::int32_t>(value);\n"
                           "                    }\n                }\n");
        }
        writer_.append("                if (rows % period == 0U) [[likely]]\n                {\n"
                       "                    return static_cast<std::int32_t>(complete(sum, rows / period));\n"
                       "                }\n");
        if (rows > 2)
        {
            // Complete the last period and subtract its one missing row. The synthesized
            // row must be inside both the sign proof and the original affine range proof.
            writer_.append("                if (rows % period == period - 1U && rows < localRows)\n                {\n"
                           "                    auto value = complete(sum, (rows + 1U) / period);\n");
            subtractMissingRow(plan, columns, "static_cast<std::int32_t>(rows)", "                    ");
            writer_.append("                    return static_cast<std::int32_t>(value);\n                }\n");
        }
        if (rows > 1)
        {
            writeNonnegativeTail(plan, columns);
        }
        writer_.append("            }\n            if (rows % period == 0U)\n            {\n"
                       "                const auto value = complete(sum, rows / period);\n");
        writeSignedCorrection(plan, columns);
        writer_.append("            }\n        }\n");
    }

    void subtractMissingRow(const LinearPlan& plan,
                            std::span<const SumColumn> columns,
                            std::string_view row,
                            std::string_view indent)
    {
        for (const auto& column : columns)
        {
            writer_.append(indent);
            writer_.append("value -= static_cast<std::uint32_t>((");
            truncatedLinear(plan, column.origin, 0);
            if (column.slope != 0)
            {
                writer_.append(column.slope > 0 ? " + " : " - ");
                writer_.number(column.slope > 0 ? column.slope : -column.slope);
                writer_.append(" * ");
                writer_.append(row);
            }
            writer_.append(") >> ");
            writer_.number(std::countr_zero(static_cast<std::uint32_t>(column.divisor)));
            writer_.append("U);\n");
        }
    }

    void writeSignedCorrection(const LinearPlan& plan, std::span<const SumColumn> columns)
    {
        // Pass only the proved scalar origins. The full-period sum is already the
        // sum of floors, so only negative, nonintegral cells need an adjustment.
        writer_.append("                static constinit auto* const volatile adjust =\n"
                       "                    +[](std::uint32_t count, std::uint32_t result");
        for (std::size_t i = 0; i < columns.size(); ++i)
        {
            if (columns[i].needsSign)
            {
                writer_.append(", std::int32_t origin");
                writer_.number(i);
            }
        }
        writer_.append(") noexcept\n                {\n");
        for (std::size_t i = 0; i < columns.size(); ++i)
        {
            const auto& column = columns[i];
            if (column.needsSign)
            {
                writer_.append("                    result += cpp_runtime::negativeFractionRows<");
                if (column.slope < 0)
                {
                    writer_.append("-");
                }
                writer_.number(column.slope < 0 ? -column.slope : column.slope);
                writer_.append(", ");
                writer_.number(column.divisor);
                writer_.append("U>(origin");
                writer_.number(i);
                writer_.append(", count);\n");
            }
        }
        writer_.append("                    return static_cast<std::int32_t>(result);\n"
                       "                };\n                return adjust(rows, value");
        for (const auto& column : columns)
        {
            if (column.needsSign)
            {
                writer_.append(", ");
                truncatedLinear(plan, column.origin, 0);
            }
        }
        writer_.append(");\n");
    }

    void writeNonnegativeTail(const LinearPlan& plan, std::span<const SumColumn> columns)
    {
        // Carry only scalar origins across the tail call. The full-period entry needs
        // neither a row closure nor stack storage for the general checked projection.
        writer_.append("                static constinit auto* const volatile tail =\n"
                       "                    +[](std::uint32_t end, std::uint32_t value");
        for (std::size_t i = 0; i < columns.size(); ++i)
        {
            writer_.append(", std::int32_t origin");
            writer_.number(i);
        }
        writer_.append(") noexcept\n                {\n"
                       "                    for (auto row = end - end % period; row < end; ++row)\n"
                       "                    {\n");
        for (std::size_t i = 0; i < columns.size(); ++i)
        {
            const auto& column = columns[i];
            writer_.append("                        value += static_cast<std::uint32_t>((origin");
            writer_.number(i);
            if (column.slope != 0)
            {
                writer_.append(column.slope > 0 ? " + " : " - ");
                writer_.number(column.slope > 0 ? column.slope : -column.slope);
                writer_.append(" * static_cast<std::int32_t>(row)");
            }
            writer_.append(") >> ");
            writer_.number(std::countr_zero(static_cast<std::uint32_t>(column.divisor)));
            writer_.append("U);\n");
        }
        writer_.append("                    }\n                    return static_cast<std::int32_t>(value);\n"
                       "                };\n                return tail(rows, complete(sum, rows / period)");
        for (const auto& column : columns)
        {
            writer_.append(", ");
            truncatedLinear(plan, column.origin, 0);
        }
        writer_.append(");\n");
    }

    void writePeriodSum(const LinearPlan& plan,
                        std::span<const SumColumn> columns,
                        unsigned rows,
                        std::int32_t limit,
                        std::size_t externalCount)
    {
        // Periods are powers of two; their maximum is a common multiple.
        // Consecutive full blocks differ by the same sum modulo 2^32.
        writer_.append("        constexpr std::uint32_t period = ");
        writer_.number(rows);
        writer_.append("U;\n");
        std::uint32_t correction = 0;
        std::uint32_t blockDelta = 0;
        for (const auto& column : columns)
        {
            const auto period = column.divisor / column.gcd;
            const auto step = std::int64_t{column.slope} / column.gcd;
            const auto copies = static_cast<std::int64_t>(rows) / period;
            // For floor((b+s*i)/d), a cycle visits each reduced residue once.
            // Its sum is floor(b/g) + (s/g-1)*(period-1)/2. Subsequent
            // cycles add period*s/g per cycle. All accumulation wraps as i32.
            correction += static_cast<std::uint32_t>(copies * (step - 1) * (period - 1) / 2 +
                                                     period * step * copies * (copies - 1) / 2);
            blockDelta += static_cast<std::uint32_t>(step * copies) * rows;
        }
        writer_.append("        const auto complete = [&](std::uint32_t first, std::uint32_t blocks) noexcept\n"
                       "        {\n");
        if (blockDelta % 2U == 0)
        {
            // blocks*(blocks-1) is even, so either modular half of delta works.
            writer_.append("            return total + blocks * (first + (blocks - 1U) * ");
            writer_.number(static_cast<std::uint32_t>(static_cast<std::int32_t>(blockDelta) / 2));
            writer_.append("U);\n        };\n");
        }
        else
        {
            writer_.append("            const auto pairs = static_cast<std::uint32_t>(std::uint64_t{blocks} * "
                           "(blocks - 1U) / 2U);\n            return total + blocks * first + pairs * ");
            writer_.number(blockDelta);
            writer_.append("U;\n        };\n");
        }
        if (externalCount <= 1 && std::ranges::count(columns, true, &SumColumn::needsSign) >= 2)
        {
            writeLocalPeriods(plan, columns, rows, limit, correction);
            hasShortProjection_ = true;
        }
        writer_.append("        if constexpr (ShortProjectionOnly)\n        {\n            return {};\n        }\n");
        writer_.append("        do\n        {\n            if (rows < period)\n            {\n"
                       "                break;\n            }\n            std::uint32_t sum = 0;\n");
        for (const auto& column : columns)
        {
            const auto slope = column.slope;
            writer_.append("            {\n                auto origin = ");
            truncatedLinear(plan, column.origin, 0);
            writer_.append(";\n");
            if (column.needsSign)
            {
                if (slope != 0)
                {
                    writer_.append("                const auto last = origin ");
                    writer_.append(slope > 0 ? "+ " : "- ");
                    writer_.number(slope > 0 ? slope : -slope);
                    writer_.append(" * static_cast<std::int32_t>(rows - 1U);\n");
                }
                // Signed truncation equals floor after a bias for a wholly
                // nonpositive interval. A strict sign crossing keeps the row loop.
                writer_.append(slope < 0 ? "                if (last < 0)\n" : "                if (origin < 0)\n");
                writer_.append("                {\n");
                if (slope != 0)
                {
                    writer_.append(slope < 0 ? "                    if (origin > 0)\n"
                                             : "                    if (last > 0)\n");
                    writer_.append("                    {\n                        break;\n                    }\n");
                }
                writer_.append("                    origin += ");
                writer_.number(column.divisor - 1);
                writer_.append(";\n                }\n");
            }
            addPeriodOrigin(column, rows);
            writer_.append("            }\n");
        }
        writer_.append("            const auto first = sum + ");
        writer_.number(correction);
        writer_.append("U;\n");
    }

    void truncatedLinear(const LinearPlan& plan, Linear terms, int shift)
    {
        auto divisor = std::uint32_t{1} << -shift;
        while (divisor > 1 && std::ranges::all_of(terms,
                                                  [](auto c)
                                                  {
                                                      return c % 2 == 0;
                                                  }))
        {
            divisor /= 2;
            for (auto& c : terms)
            {
                c /= 2;
            }
        }
        if (divisor != 1)
        {
            writer_.append("truncateBinary<");
            writer_.number(std::countr_zero(divisor));
            writer_.append("U>");
        }
        writer_.append("(");
        if (terms[0] < 0)
        {
            writer_.append("-");
        }
        writer_.number(terms[0] < 0 ? -terms[0] : terms[0]);
        for (std::size_t i = 0; i < plan.count; ++i)
        {
            const auto c = terms[i + 1];
            if (!c)
            {
                continue;
            }
            writer_.append(c < 0 ? " - " : " + ");
            const auto magnitude = c < 0 ? -c : c;
            if (magnitude != 1)
            {
                writer_.number(magnitude);
                writer_.append(" * ");
            }
            name(plan.inputs[i]);
        }
        writer_.append(")");
    }

    void operation(const IrInstruction& op, const LinearPlan* linear = nullptr)
    {
        const auto v = values_[op.result - first_];
        writer_.append("                    [[maybe_unused]] const std::int32_t ");
        name(op.result);
        writer_.append(" = ");
        if (op.opcode == Op::LoadFloat || op.opcode == Op::LoadI32)
        {
            if (v.literal < 0)
            {
                writer_.append("-");
            }
            writer_.number(v.magnitude);
        }
        else
        {
            if (linear && v.firstShift < 0 && linear->forms[op.first - first_])
            {
                truncatedLinear(*linear, *linear->forms[op.first - first_], v.firstShift);
            }
            else
            {
                operand(op.first, v.firstShift);
            }
            switch (op.opcode)
            {
            case Op::AddI32Checked:
            case Op::AddFloat:
                writer_.append(" + ");
                operand(op.second, v.secondShift);
                break;
            case Op::SubtractI32Checked:
            case Op::SubtractFloat:
                writer_.append(" - ");
                operand(op.second, v.secondShift);
                break;
            case Op::MultiplyI32Checked:
            case Op::MultiplyFloat:
                writer_.append(" * ");
                operand(op.second, v.secondShift);
                break;
            default:
                break;
            }
        }
        writer_.append(";\n");
    }

    void write(std::int32_t limit, IrBlockId latch)
    {
        writer_.append("    if constexpr (!Metered)\n    {\n        const auto currentRow = ");
        writer_.reg(region_.index);
        writer_.append(";\n        const auto rowBound = ");
        writer_.reg(region_.bound);
        writer_.append(";\n        if (currentRow >= 0 && rowBound > currentRow &&\n"
                       "            rowBound <= ");
        writer_.number(static_cast<std::uint32_t>(limit));
        for (std::size_t i = 0; i < kRegisters; ++i)
        {
            const auto reg = first_ + static_cast<IrRegister>(i);
            if (inputs_[i] && reg != region_.index && reg != region_.bound)
            {
                writer_.append(" &&\n            ");
                writer_.reg(reg);
                writer_.append(" >= -");
                writer_.number(static_cast<std::uint32_t>(limit));
                writer_.append(" && ");
                writer_.reg(reg);
                writer_.append(" <= ");
                writer_.number(static_cast<std::uint32_t>(limit));
            }
        }
        writer_.append(")\n        {\n            auto slots = ");
        writer_.reg(region_.matrix);
        writer_.append(".writableRowPrefix(state.memory, currentRow, rowBound, ");
        writer_.number(region_.width);
        writer_.append("U);\n            if (!slots.empty())\n            {\n");
        for (std::size_t i = 0; i < kRegisters; ++i)
        {
            const auto reg = first_ + static_cast<IrRegister>(i);
            if (inputs_[i] && reg != region_.index)
            {
                writer_.append("                const auto ");
                name(reg);
                writer_.append(" = ");
                writer_.reg(reg);
                writer_.append(";\n");
            }
        }
        writer_.append("                auto* outputSlot = slots.data();\n"
                       "                for (auto row = currentRow; row < rowBound; ++row)\n"
                       "                {\n");
        for (const auto* op : std::span(region_.operations).first(region_.count))
        {
            operation(*op);
        }
        for (const auto reg : std::span(region_.stores).first(region_.width))
        {
            writer_.append("                    (outputSlot++)->get() = ");
            name(reg);
            writer_.append(";\n");
        }
        writer_.append("                }\n                ");
        writer_.reg(region_.index);
        writer_.append(" = rowBound - 1;\n                goto ");
        writer_.blockLabel(latch);
        writer_.append(";\n            }\n        }\n    }\n");
    }
};

} // namespace litrity::cpp_detail
