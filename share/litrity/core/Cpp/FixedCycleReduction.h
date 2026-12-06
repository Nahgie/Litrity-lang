#pragma once

#include "Cpp/ReductionCursor.h"
#include "Runtime/IntegerWrapping.h"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <numeric>
#include <optional>

namespace litrity::cpp_detail
{
// A literal array updated at (seed + counter) % extent depends only on the seed's
// phase while the signed index sum stays in range. Match the full update and final sum.
class FixedCycleReduction
{
public:
    static constexpr unsigned kMaximumExtent = 16;
    std::array<std::int32_t, kMaximumExtent> sums{};
    unsigned extent = 0;
    std::uint32_t maximumSeed = 0;
    IrRegister owner = kInvalidIrRegister;

    struct PackedSums
    {
        std::uint32_t base;
        std::uint32_t stride;
        unsigned bits;
        std::uint64_t digits;
    };

    // A short progression can encode every phase in one immediate. All
    // differences are nonnegative, including when the signed sums cross zero.
    [[nodiscard]] std::optional<PackedSums> pack() const noexcept
    {
        if (extent == 0 || extent > sums.size())
        {
            return {};
        }
        const auto phases = std::span(sums).first(extent);
        const auto [low, high] = std::ranges::minmax(phases);
        const auto base = static_cast<std::uint32_t>(low);
        std::uint32_t stride = 0;
        for (auto value : phases)
        {
            stride = std::gcd(stride, static_cast<std::uint32_t>(static_cast<std::uint32_t>(value) - base));
        }
        PackedSums packed{base, stride, 0, 0};
        if (stride == 0)
        {
            return packed;
        }
        const auto distance = static_cast<std::uint32_t>(static_cast<std::uint32_t>(high) - base);
        packed.bits = std::bit_width(static_cast<std::uint32_t>(distance / stride));
        if (extent * packed.bits > 64)
        {
            return {};
        }
        for (unsigned i = 0; i < extent; ++i)
        {
            const auto delta = static_cast<std::uint32_t>(static_cast<std::uint32_t>(phases[i]) - base);
            packed.digits |= static_cast<std::uint64_t>(delta / stride) << (i * packed.bits);
        }
        return packed;
    }

    [[nodiscard]] static FixedCycleReduction select(const TypedProgram& p, const IrFunction& f, IrRegister input)
    {
        using Op = IrOpcode;
        using Type = ValueType;
        if (f.blockCount != 9 || f.registerCount > 64 || p.integerOverflowMode() != IntegerOverflowMode::Wrapping)
        {
            return {};
        }
        unsigned size = 0;
        auto id = p.block(f.entryBlock).firstInstruction;
        while (id != kInvalidIrInstructionId && p.instruction(id).opcode == Op::LoadI32 && size < kMaximumExtent)
        {
            ++size;
            id = p.instruction(id).next;
        }
        if (size == 0 || id == kInvalidIrInstructionId || p.instruction(id).opcode != Op::MakeArray)
        {
            return {};
        }
        ReductionCursor ir(p, f, input);
        std::array<IrRegister, kMaximumExtent> arguments;
        std::array<std::int32_t, kMaximumExtent> initial{};
        for (unsigned i = 0; i < size; ++i)
        {
            std::int64_t value;
            arguments[i] = ir.literal(Type::I32, value);
            initial[i] = static_cast<std::int32_t>(value);
        }
        const auto literal = ir.fixedLiteral(std::span(arguments).first(size));
        const auto owner = ir.define(Op::Move, Type::FixedArray, literal);
        ir.end(literal);
        const auto counter = ir.define(Op::Move, Type::I32, ir.constant(Type::I32, 0));
        const auto header = ir.jump();
        ir.block(header);
        std::int64_t count, factor, divisor, identity;
        const auto exit = ir.condition(counter, ir.literal(Type::I32, count));
        ir.block(ir.jump());
        const auto address = ir.define(Op::AddI32Checked, Type::I32, counter, input);
        const auto remainder = ir.define(Op::RemainderI32Checked, Type::I32, address, ir.constant(Type::I32, size));
        const auto index = ir.define(Op::Move, Type::I32, remainder);
        const auto element = ir.define(Op::LoadArrayElement, Type::I32, owner, index);
        const auto product = ir.define(Op::MultiplyI32Checked, Type::I32, element, ir.literal(Type::I32, factor));
        const auto dividend = ir.define(Op::AddI32Checked, Type::I32, product, counter);
        ir.storeElement(
            owner, index, ir.define(Op::RemainderI32Checked, Type::I32, dividend, ir.literal(Type::I32, divisor)));
        ir.block(ir.jump());
        ir.define(Op::Move, Type::I32, counter);
        ir.advance(Type::I32, counter, ir.constant(Type::I32, 1), header);
        ir.block(exit);
        const auto sum = ir.define(Op::Move, Type::I32, ir.literal(Type::I32, identity));
        const auto snapshot = ir.define(Op::Move, Type::FixedArray, owner);
        const auto range = ir.range(snapshot, Op::ArrayLength);
        const auto term = ir.define(Op::LoadArrayElement, Type::I32, snapshot, range.index);
        ir.assign(sum, ir.define(Op::AddI32Checked, Type::I32, sum, term));
        ir.block(ir.jump());
        ir.advance(Type::U64, range.index, range.step, range.header);
        ir.block(range.exit);
        ir.end(snapshot);
        ir.end(owner);
        // Bound the entire compile-time replay. A positive divisor also excludes INT_MIN / -1.
        if (!ir.returns(sum) || count <= 0 || count > 32768 / size || divisor <= 0 ||
            divisor > std::numeric_limits<std::int32_t>::max())
        {
            return {};
        }
        FixedCycleReduction result;
        result.extent = size;
        result.owner = owner;
        result.maximumSeed = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max() - (count - 1));
        for (unsigned phase = 0; phase < size; ++phase)
        {
            auto values = initial;
            for (std::int32_t i = 0; i < count; ++i)
            {
                auto& slot = values[(phase + static_cast<unsigned>(i)) % size];
                slot = runtime::wrappingAdd(runtime::wrappingMultiply(slot, static_cast<std::int32_t>(factor)), i) %
                       static_cast<std::int32_t>(divisor);
            }
            auto total = static_cast<std::int32_t>(identity);
            for (unsigned i = 0; i < size; ++i)
            {
                total = runtime::wrappingAdd(total, values[i]);
            }
            result.sums[phase] = total;
        }
        return result;
    }
};
}
