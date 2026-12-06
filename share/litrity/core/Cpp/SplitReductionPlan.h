#pragma once

#include "Cpp/ReductionCursor.h"

#include <bitset>
#include <cstdint>
#include <optional>
#include <string_view>

namespace litrity::cpp_detail
{

// Recognize an invariant decimal-plus-literal split whose fields are private
// byte-polynomial reductions. Match actual definitions, uses and CFG edges.
// Every instruction from entry to return is consumed, including owner cleanup.
struct SplitReductionPlan
{
    std::string_view suffix;
    unsigned separator;
    std::uint32_t initial;
    std::uint32_t count;
    std::uint32_t fieldInitial;
    std::uint32_t radix;
    std::uint32_t bias;

    [[nodiscard]] static std::optional<SplitReductionPlan> select(const TypedProgram& program,
                                                                  const IrFunction& function);
};


inline std::optional<SplitReductionPlan> SplitReductionPlan::select(const TypedProgram& program,
                                                                    const IrFunction& function)
{
    using Op = IrOpcode;
    using Type = ValueType;
    if (program.integerOverflowMode() != IntegerOverflowMode::Wrapping || function.kind != FunctionKind::Ordinary ||
        function.parameterCount != 1 || function.returnType != Type::I32 || function.blockCount > 16 ||
        function.registerCount > 64)
    {
        return {};
    }
    const auto parameter = program.parameterRegister(function.parameterOffset);
    if (program.registerType(parameter) != Type::I32 || program.registerEnumType(parameter) != kInvalidIrEnumId ||
        function.returnEnumType != kInvalidIrEnumId)
    {
        return {};
    }
    ReductionCursor ir(program, function, parameter);
    std::int64_t initial, start, bound, fieldInitial, radix, bias;
    const auto sum = ir.define(Op::Move, Type::I32, ir.literal(Type::I32, initial));
    const auto counter = ir.define(Op::Move, Type::I32, ir.literal(Type::I32, start));
    const auto repeat = ir.jump();
    ir.block(repeat);
    const auto limit = ir.literal(Type::I32, bound);
    const auto finish = ir.condition(counter, limit);
    ir.block(ir.jump());

    std::string_view suffix, delimiter;
    const auto decimal = ir.define(Op::ScalarToString, Type::String, parameter);
    const auto tail = ir.text(suffix);
    const auto joined = ir.define(Op::ConcatString, Type::String, decimal, tail);
    const auto text = ir.define(Op::Move, Type::String, joined);
    ir.end(joined);
    ir.end(tail);
    ir.end(decimal);
    const auto input = ir.define(Op::Move, Type::String, text);
    const auto separator = ir.text(delimiter);
    const auto split = ir.define(Op::StringSplit, Type::DynamicArray, input, separator);
    const auto fields = ir.define(Op::Move, Type::DynamicArray, split);
    ir.end(split);
    ir.end(separator);
    ir.end(input);
    const auto snapshot = ir.define(Op::Move, Type::DynamicArray, fields);
    const auto outer = ir.range(snapshot, Op::ArrayLength);
    const auto field = ir.define(Op::LoadArrayElement, Type::String, snapshot, outer.index);
    const auto value = ir.define(Op::Move, Type::I32, ir.literal(Type::I32, fieldInitial));
    const auto view = ir.define(Op::MakeStringBytesView, Type::StringBytesView, field);
    const auto bytes = ir.define(Op::Move, Type::StringBytesView, view);
    const auto inner = ir.range(bytes, Op::StringViewLength);
    const auto byte = ir.define(Op::StringViewIndex, Type::U8, bytes, inner.index);
    const auto base = ir.literal(Type::I32, radix);
    const auto scaled = ir.define(Op::MultiplyI32Checked, Type::I32, value, base);
    const auto widened = ir.define(Op::ConvertIntegerChecked, Type::I32, byte);
    const auto added = ir.define(Op::AddI32Checked, Type::I32, scaled, widened);
    const auto offset = ir.literal(Type::I32, bias);
    ir.assign(value, ir.define(Op::SubtractI32Checked, Type::I32, added, offset));
    ir.block(ir.jump());
    ir.advance(Type::U64, inner.index, inner.step, inner.header);
    ir.block(inner.exit);
    ir.end(bytes);
    ir.end(view);
    ir.assign(sum, ir.define(Op::AddI32Checked, Type::I32, sum, value));
    ir.end(field);
    ir.block(ir.jump());
    ir.advance(Type::U64, outer.index, outer.step, outer.header);
    ir.block(outer.exit);
    ir.end(snapshot);
    ir.end(fields);
    ir.end(text);
    ir.block(ir.jump());
    ir.define(Op::Move, Type::I32, counter);
    const auto step = ir.constant(Type::I32, 1);
    ir.advance(Type::I32, counter, step, repeat);
    ir.block(finish);
    // Bound the elided local storage, including the decimal i32 prefix. A
    // nonempty single-byte UTF-8 separator cannot split a scalar internally.
    if (!ir.returns(sum) || delimiter.size() != 1 || suffix.size() > 20 || bound <= start)
    {
        return {};
    }
    return SplitReductionPlan{suffix,
                              static_cast<unsigned char>(delimiter.front()),
                              static_cast<std::uint32_t>(initial),
                              static_cast<std::uint32_t>(bound - start),
                              static_cast<std::uint32_t>(fieldInitial),
                              static_cast<std::uint32_t>(radix),
                              static_cast<std::uint32_t>(bias)};
}

}
