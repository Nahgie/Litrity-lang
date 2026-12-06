#include "Runtime/OperationFailure.h"
#include "VM/Quickening.h"
#include "VM/IntegerArithmetic.h"

#include <algorithm>
#include <limits>

namespace litrity::detail
{
namespace
{
template <ValueType Type, BytecodeOpcode Operation>
std::expected<void, RuntimeTrap>
integerHandler(const QuickenedInstruction& instruction, FrameRegisters& registers, SourceRange range)
{
    // Predecode proves these offsets and static types; retain defensive bounds,
    // initialization and kind checks as well as every required arithmetic check.
    const auto& left = registers.local(instruction.first);
    const auto& right = registers.local(instruction.second);
    auto& destination = registers.local(instruction.result);

    if (!left.initialized || !right.initialized || left.type != Type || right.type != Type ||
        destination.type != Type || left.enumType != kInvalidIrEnumId || right.enumType != kInvalidIrEnumId ||
        destination.enumType != kInvalidIrEnumId)
    {
        return std::unexpected(integerArithmeticTrap(
            RuntimeTrapKind::InvalidBytecode, range, "integer operation uses uninitialized or mismatched registers"));
    }

    if constexpr (Type == ValueType::I8 || Type == ValueType::I16 || Type == ValueType::I32 || Type == ValueType::I64)
    {
        auto result =
            checkedSignedInteger(Operation, left.scalar.signedInteger(), right.scalar.signedInteger(), Type, range);
        if (!result)
        {
            return std::unexpected(std::move(result.error()));
        }
        destination.scalar.setSignedInteger(*result);
    }
    else
    {
        auto result = checkedUnsignedInteger(
            Operation, left.scalar.unsignedInteger(), right.scalar.unsignedInteger(), Type, range);
        if (!result)
        {
            return std::unexpected(std::move(result.error()));
        }
        destination.scalar.setUnsignedInteger(*result);
    }

    destination.initialized = true;
    return {};
}

template <ValueType Type> QuickenedHandler handlerFor(BytecodeOpcode opcode) noexcept
{
    switch (opcode)
    {
    case BytecodeOpcode::AddI32Checked:
        return integerHandler<Type, BytecodeOpcode::AddI32Checked>;
    case BytecodeOpcode::SubtractI32Checked:
        return integerHandler<Type, BytecodeOpcode::SubtractI32Checked>;
    case BytecodeOpcode::MultiplyI32Checked:
        return integerHandler<Type, BytecodeOpcode::MultiplyI32Checked>;
    case BytecodeOpcode::DivideI32Checked:
        return integerHandler<Type, BytecodeOpcode::DivideI32Checked>;
    case BytecodeOpcode::RemainderI32Checked:
        return integerHandler<Type, BytecodeOpcode::RemainderI32Checked>;
    default:
        return nullptr;
    }
}

QuickenedHandler handlerFor(ValueType type, BytecodeOpcode opcode) noexcept
{
    switch (type)
    {
    case ValueType::I8:
        return handlerFor<ValueType::I8>(opcode);
    case ValueType::I16:
        return handlerFor<ValueType::I16>(opcode);
    case ValueType::I32:
        return handlerFor<ValueType::I32>(opcode);
    case ValueType::I64:
        return handlerFor<ValueType::I64>(opcode);
    case ValueType::U8:
        return handlerFor<ValueType::U8>(opcode);
    case ValueType::U16:
        return handlerFor<ValueType::U16>(opcode);
    case ValueType::U32:
        return handlerFor<ValueType::U32>(opcode);
    case ValueType::U64:
        return handlerFor<ValueType::U64>(opcode);
    default:
        return nullptr;
    }
}

QuickenedInstruction
decode(const BytecodeProgram& program, const BytecodeFunction& function, const BytecodeInstruction& instruction)
{
    const auto isLocal = [&](IrRegister reg)
    {
        return reg >= function.firstRegister && reg - function.firstRegister < function.registerCount &&
               reg < program.registerTypes.size() && reg < program.registerEnumTypes.size();
    };

    if (!isLocal(instruction.result) || !isLocal(instruction.first) || !isLocal(instruction.second))
    {
        return {};
    }

    const auto type = program.registerTypes[instruction.first];
    const auto handler = handlerFor(type, instruction.opcode);
    if (!handler || type != program.registerTypes[instruction.second] ||
        type != program.registerTypes[instruction.result] ||
        program.registerEnumTypes[instruction.first] != kInvalidIrEnumId ||
        program.registerEnumTypes[instruction.second] != kInvalidIrEnumId ||
        program.registerEnumTypes[instruction.result] != kInvalidIrEnumId)
    {
        return {};
    }

    return {handler,
            instruction.result - function.firstRegister,
            instruction.first - function.firstRegister,
            instruction.second - function.firstRegister};
}
}

std::span<const QuickenedInstruction> QuickeningState::observe(const BytecodeProgram& program, IrFunctionId functionId)
{
    if (!options_.enabled || functionId >= program.functions.size())
    {
        return {};
    }

    try
    {
        if (!cache_)
        {
            if (promotionDisabled_ || options_.maximumBytes < sizeof(Cache))
            {
                return {};
            }

            // A cold caller and its first callee need only observation counts.
            // Materialize the directory when one can promote or another function needs a slot.
            for (auto& observed : firstFunctions_)
            {
                if (observed.function == functionId || observed.function == kInvalidIrFunctionId)
                {
                    if (options_.hotThreshold > 1 && observed.heat < options_.hotThreshold - 1)
                    {
                        observed.function = functionId;
                        ++observed.heat;
                        return {};
                    }
                    break;
                }
            }
            cache_ = runtime::makeResourceObject<Cache>(resource_, resource_);
            for (std::size_t index = 0; index < firstFunctions_.size(); ++index)
            {
                static_cast<Heat&>(cache_->slots[index]) = firstFunctions_[index];
            }
            statistics_.cacheBytes = sizeof(Cache);
        }

        Slot* candidate = nullptr;
        for (auto& slot : cache_->slots)
        {
            if (slot.function == functionId)
            {
                candidate = &slot;
                break;
            }
            if (slot.function == kInvalidIrFunctionId)
            {
                // Slots are claimed in order and occupied slots stay occupied, so
                // no matching function can occur after the first empty slot.
                candidate = &slot;
                break;
            }
        }

        if (!candidate)
        {
            // A rejected function has never published an instruction span. Its
            // empty slot can be reused without invalidating any active frame.
            // Keep this second scan on full-directory misses only: existing
            // hits and admission to an empty prefix retain their usual cost.
            if (promotionDisabled_)
            {
                return {};
            }
            for (auto& slot : cache_->slots)
            {
                if (slot.fallback)
                {
                    candidate = &slot;
                    candidate->function = kInvalidIrFunctionId;
                    candidate->heat = 0;
                    candidate->fallback = false;
                    break;
                }
            }
            if (!candidate)
            {
                return {}; // Every slot may own a live span or accumulating heat.
            }
        }

        if (candidate->function == kInvalidIrFunctionId)
        {
            candidate->function = functionId;
        }
        if (!candidate->instructions.empty())
        {
            return candidate->instructions;
        }
        if (candidate->fallback || promotionDisabled_)
        {
            return {};
        }

        if (candidate->heat < std::max<std::uint32_t>(1U, options_.hotThreshold))
        {
            ++candidate->heat;
        }
        if (candidate->heat < std::max<std::uint32_t>(1U, options_.hotThreshold))
        {
            return {};
        }

        const auto& function = program.functions[functionId];
        const auto count = function.instructions.size();
        const auto remaining = options_.maximumBytes - statistics_.cacheBytes;
        if (count == 0 || count > remaining / sizeof(QuickenedInstruction))
        {
            candidate->fallback = true;
            return {};
        }

        // Ineligible functions need no instruction-cache allocation. The
        // session's program is immutable, including across allocator callbacks,
        // so this prefix can be reused after optional storage allocation.
        QuickenedInstruction firstDecoded;
        auto firstEligible = function.instructions.begin();
        for (; firstEligible != function.instructions.end(); ++firstEligible)
        {
            // The specialized binary arithmetic opcodes occupy one bytecode range.
            // During admission, skip other opcodes without loading register metadata.
            if (firstEligible->opcode < BytecodeOpcode::AddI32Checked ||
                firstEligible->opcode > BytecodeOpcode::RemainderI32Checked)
            {
                continue;
            }

            const auto decoded = decode(program, function, *firstEligible);
            if (decoded.handler)
            {
                firstDecoded = decoded;
                break;
            }
        }
        if (firstEligible == function.instructions.end())
        {
            candidate->fallback = true;
            return {};
        }

        runtime::ResourceVector<QuickenedInstruction> prepared{
            runtime::ResourceAllocator<QuickenedInstruction>(resource_)};
        prepared.reserve(count);
        if (prepared.capacity() > remaining / sizeof(QuickenedInstruction))
        {
            candidate->fallback = true;
            return {};
        }

        prepared.resize(static_cast<std::size_t>(firstEligible - function.instructions.begin()));
        prepared.push_back(firstDecoded);
        for (auto instruction = firstEligible + 1; instruction != function.instructions.end(); ++instruction)
        {
            prepared.push_back(decode(program, function, *instruction));
        }

        const auto bytes = prepared.capacity() * sizeof(QuickenedInstruction);
        candidate->instructions = std::move(prepared);
        statistics_.cacheBytes += bytes;
        ++statistics_.decodedFunctions;
        return candidate->instructions;
    }
    catch (const runtime::OperationFailure& cause)
    {
        if (cause.kind == runtime::OperationFailureKind::InternalFailure)
        {
            throw;
        }
        ++statistics_.allocationFallbacks;
        promotionDisabled_ = true;
        return {};
    }
    catch (const std::bad_alloc&)
    {
        ++statistics_.allocationFallbacks;
        promotionDisabled_ = true;
        return {}; // Optional optimization failure, not a language trap.
    }
}
}
