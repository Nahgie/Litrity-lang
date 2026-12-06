#pragma once

#include <cstdint>

#include "Cpp/ScalarReferenceRegionPlan.h"
#include "Cpp/ReadOnlyAggregateLoopPlan.h"

#include <array>
#include <span>

namespace litrity::cpp_detail
{

// A versioned loop retains the original labels as its failure-capable path.
// Selection uses the region's complete reference-use and owner-epoch proofs;
// no scalar register is assumed SSA, constant, dead or loop invariant.
class ScalarReferenceLoopPlan
{
public:
    struct Cache
    {
        IrRegister reference;
        IrRegister owner;
    };

    struct Snapshot
    {
        IrInstructionId clone = kInvalidIrInstructionId;
        IrRegister reference = kInvalidIrRegister;
        IrRegister owner = kInvalidIrRegister;
        IrRegister destination = kInvalidIrRegister;
        bool preservesSourceOwner = false;
    };

    static constexpr std::size_t kMaximumSnapshotBlocks = 128;
    static constexpr std::size_t kMaximumSnapshotInstructions = 1024;

    static constexpr std::size_t kMaximumContinuationBlocks = 8;
    static constexpr std::size_t kMaximumContinuationInstructions = 128;

    struct Continuation
    {
        IrBlockId header = kInvalidIrBlockId;
        IrBlockId exit = kInvalidIrBlockId;
        IrRegister reference = kInvalidIrRegister;
        IrRegister owner = kInvalidIrRegister;
        IrRegister condition = kInvalidIrRegister;
        std::array<IrInstructionId, kMaximumContinuationInstructions> instructions{};
        std::size_t count = 0;
        std::size_t setup = 0;
        IrRegister counter = kInvalidIrRegister;
        IrRegister bound = kInvalidIrRegister;
        IrRegister increment = kInvalidIrRegister;
        IrInstructionId boundConstant = kInvalidIrInstructionId;
        IrInstructionId incrementConstant = kInvalidIrInstructionId;
    };

    [[nodiscard]] bool prepare(const TypedProgram& program,
                               IrFunctionId functionId,
                               const StaticReferencePlan& paths,
                               const ScalarReferenceRegionPlan& regions,
                               const ScalarAggregatePlan& aggregates,
                               const std::stop_token& stop)
    {
        cacheCount_ = 0;
        continuationCount_ = 0;
        snapshotCount_ = 0;
        if (stop.stop_requested())
        {
            return false;
        }
        const auto& function = program.function(functionId);
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const std::uint32_t block = function.firstBlock + offset;
            if (!program.block(block).reachable)
            {
                continue;
            }
            const auto loop = select(program, block, regions);
            if (loop.projection == kInvalidIrInstructionId)
            {
                continue;
            }
            const auto reference = program.instruction(loop.projection).first;
            if (cache(reference) == nullptr && cacheCount_ < caches_.size())
            {
                caches_[cacheCount_++] = {reference, paths.path(program, reference).root};
            }
            if (continuationCount_ < continuations_.size())
            {
                const auto* selected = cache(reference);
                if (selected != nullptr)
                {
                    auto continuation = selectContinuation(program, functionId, block, loop, *selected, stop);
                    if (stop.stop_requested())
                    {
                        return false;
                    }
                    if (continuation.header != kInvalidIrBlockId)
                    {
                        selectInterchange(program, loop, continuation, stop);
                        if (stop.stop_requested())
                        {
                            return false;
                        }
                        continuations_[continuationCount_++] = continuation;
                    }
                }
            }
        }
        return prepareSnapshots(program, functionId, aggregates, stop);
    }

    [[nodiscard]] std::span<const Cache> caches() const noexcept
    {
        return {caches_.data(), cacheCount_};
    }

    [[nodiscard]] const Cache* cache(IrRegister reference) const noexcept
    {
        for (const auto& value : caches())
        {
            if (value.reference == reference)
            {
                return &value;
            }
        }
        return nullptr;
    }

    [[nodiscard]] const Continuation* continuation(IrBlockId header) const noexcept
    {
        for (std::size_t index = 0; index < continuationCount_; ++index)
        {
            if (continuations_[index].header == header)
            {
                return &continuations_[index];
            }
        }
        return nullptr;
    }

    [[nodiscard]] const Snapshot* snapshotClone(IrInstructionId instruction) const noexcept
    {
        for (std::size_t index = 0; index < snapshotCount_; ++index)
        {
            if (snapshots_[index].clone == instruction)
            {
                return &snapshots_[index];
            }
        }
        return nullptr;
    }

    [[nodiscard]] const Snapshot* snapshot(IrRegister destination) const noexcept
    {
        for (std::size_t index = 0; index < snapshotCount_; ++index)
        {
            if (snapshots_[index].destination == destination)
            {
                return &snapshots_[index];
            }
        }
        return nullptr;
    }

    [[nodiscard]] bool snapshotRead(const IrInstruction& value) const noexcept
    {
        return (value.opcode == IrOpcode::ArrayLength || value.opcode == IrOpcode::ArrayCapacity) &&
               snapshot(value.first) != nullptr && value.second == kInvalidIrRegister &&
               value.third == kInvalidIrRegister;
    }

    [[nodiscard]] bool preserves(const TypedProgram& program, const IrInstruction& value) const noexcept
    {
        // Default-deny every operation that could define an owner or alias,
        // retire managed storage, invoke a callback, allocate or affect domain
        // state. This covers implicit outputs without a reaching-definitions
        // assumption. Runtime cache state follows every actual CFG edge.
        if (value.opcode == IrOpcode::MakeReference)
        {
            const auto* selected = cache(value.result);
            return selected != nullptr && selected->owner == value.first && value.global == kInvalidIrGlobalId;
        }
        if (value.opcode == IrOpcode::EndValueLifetime)
        {
            return cache(value.first) != nullptr;
        }
        if (value.opcode == IrOpcode::ArrayLength || value.opcode == IrOpcode::ArrayCapacity)
        {
            return cache(value.first) != nullptr && value.second == kInvalidIrRegister &&
                   value.third == kInvalidIrRegister;
        }
        bool scalar = arithmetic(value.opcode);
        switch (value.opcode)
        {
        case IrOpcode::LoadBool:
        case IrOpcode::NotBool:
        case IrOpcode::EqualBool:
        case IrOpcode::NotEqualBool:
        case IrOpcode::EqualI32:
        case IrOpcode::NotEqualI32:
        case IrOpcode::LessI32:
        case IrOpcode::LessEqualI32:
        case IrOpcode::GreaterI32:
        case IrOpcode::GreaterEqualI32:
        case IrOpcode::Jump:
        case IrOpcode::JumpIfFalse:
            scalar = true;
            break;
        default:
            break;
        }
        if (!scalar)
        {
            return false;
        }
        for (const auto operand : {value.result, value.first, value.second, value.third})
        {
            if (operand != kInvalidIrRegister && !plainInteger(program, operand) &&
                program.registerType(operand) != ValueType::Bool)
            {
                return false;
            }
        }
        return true;
    }

    struct Loop
    {
        IrBlockId body = kInvalidIrBlockId;
        IrBlockId latch = kInvalidIrBlockId;
        IrBlockId exit = kInvalidIrBlockId;
        IrRegister index = kInvalidIrRegister;
        IrRegister limit = kInvalidIrRegister;
        IrRegister step = kInvalidIrRegister;
        IrRegister condition = kInvalidIrRegister;
        IrInstructionId projection = kInvalidIrInstructionId;
        IrInstructionId end = kInvalidIrInstructionId;
    };

    [[nodiscard]] static Loop inductionHeader(const TypedProgram& program, IrBlockId header) noexcept
    {
        Loop result;
        if (program.integerOverflowMode() != IntegerOverflowMode::Wrapping)
        {
            return result;
        }
        std::array<IrInstructionId, 3> head{};
        if (!instructions(program, header, head))
        {
            return result;
        }
        const auto& compare = program.instruction(head[0]);
        const auto& branch = program.instruction(head[1]);
        const auto& jump = program.instruction(head[2]);
        if (compare.opcode != IrOpcode::LessI32 || branch.opcode != IrOpcode::JumpIfFalse ||
            jump.opcode != IrOpcode::Jump || branch.first != compare.result || !unsignedIndex(program, compare.first) ||
            !unsignedIndex(program, compare.second) || compare.first == compare.second || jump.target == header ||
            branch.target == header || branch.target == jump.target)
        {
            return result;
        }
        result.body = jump.target;
        result.exit = branch.target;
        result.index = compare.first;
        result.limit = compare.second;
        result.condition = compare.result;
        return result;
    }

    [[nodiscard]] static bool
    inductionLatch(const TypedProgram& program, IrBlockId header, IrBlockId latchId, Loop& loop) noexcept
    {
        if (latchId == header || latchId == loop.body || latchId == loop.exit)
        {
            return false;
        }
        std::array<IrInstructionId, 3> latch{};
        if (!program.block(latchId).reachable || !instructions(program, latchId, latch))
        {
            return false;
        }
        const auto& add = program.instruction(latch[0]);
        const auto& move = program.instruction(latch[1]);
        const auto& back = program.instruction(latch[2]);
        if (add.opcode != IrOpcode::AddI32Checked || add.first != loop.index || !unsignedIndex(program, add.second) ||
            !unsignedIndex(program, add.result) || move.opcode != IrOpcode::Move || move.first != add.result ||
            move.result != loop.index || back.opcode != IrOpcode::Jump || back.target != header)
        {
            return false;
        }
        const std::array invariant{loop.index, loop.limit, add.second, loop.condition};
        for (std::size_t left = 0; left < invariant.size(); ++left)
        {
            if (add.result == invariant[left])
            {
                return false;
            }
            for (std::size_t right = left + 1; right < invariant.size(); ++right)
            {
                if (invariant[left] == invariant[right])
                {
                    return false;
                }
            }
        }
        loop.latch = latchId;
        loop.step = add.second;
        return true;
    }

    [[nodiscard]] static Loop
    select(const TypedProgram& program, IrBlockId header, const ScalarReferenceRegionPlan& regions) noexcept
    {
        auto result = inductionHeader(program, header);
        if (result.body == kInvalidIrBlockId)
        {
            return {};
        }
        const auto& body = program.block(result.body);
        if (!body.reachable || body.firstInstruction == kInvalidIrInstructionId)
        {
            return {};
        }
        const auto& projection = program.instruction(body.firstInstruction);
        const auto end = regions.end(projection.result, body.firstInstruction);
        if (projection.opcode != IrOpcode::ReferenceArrayElement || end == kInvalidIrInstructionId ||
            projection.second != result.index || !regions.epoch(projection.first))
        {
            return {};
        }
        const auto next = program.instruction(end).next;
        if (next == kInvalidIrInstructionId || next != body.lastInstruction ||
            program.instruction(next).opcode != IrOpcode::Jump ||
            !inductionLatch(program, header, program.instruction(next).target, result))
        {
            return {};
        }
        const std::array invariant{result.index, result.limit, result.step, result.condition};
        for (auto id = projection.next;; id = program.instruction(id).next)
        {
            const auto& value = program.instruction(id);
            for (const auto reg : invariant)
            {
                if (value.result == reg)
                {
                    return {};
                }
            }
            switch (value.opcode)
            {
            case IrOpcode::ReferenceStructField:
            case IrOpcode::EndValueLifetime:
                break;
            case IrOpcode::LoadReference:
            case IrOpcode::LoadReferenceFieldPath:
                if (!plainInteger(program, value.result))
                {
                    return {};
                }
                break;
            case IrOpcode::StoreReference:
                if (!plainInteger(program, value.second))
                {
                    return {};
                }
                break;
            default:
                if (!arithmetic(value.opcode) || !plainInteger(program, value.result) ||
                    (value.first != kInvalidIrRegister && !plainInteger(program, value.first)) ||
                    (value.second != kInvalidIrRegister && !plainInteger(program, value.second)) ||
                    value.third != kInvalidIrRegister)
                {
                    return {};
                }
                break;
            }
            if (id == end)
            {
                break;
            }
        }
        // Guard values are read at the actual header on every entry. In
        // particular the step is dynamically checked as exactly one, not
        // inferred from a possibly non-dominating or overwritten constant.
        result.projection = body.firstInstruction;
        result.end = end;
        return result;
    }

private:
    std::array<Cache, ScalarReferenceRegionPlan::kMaximumEpochs> caches_{};
    std::size_t cacheCount_ = 0;
    std::array<Continuation, ScalarReferenceRegionPlan::kMaximumEpochs> continuations_{};
    std::size_t continuationCount_ = 0;
    std::array<Snapshot, ScalarReferenceRegionPlan::kMaximumEpochs> snapshots_{};
    std::size_t snapshotCount_ = 0;

    // A snapshot is initially empty only when its unique definition cannot be
    // re-entered and no address, argument or writable alias ever escapes. The
    // existing per-instruction cache invalidation handles every intervening
    // effect; no CFG join or storage-identity equality creates a certificate.
    [[nodiscard]] bool prepareSnapshots(const TypedProgram& program,
                                        IrFunctionId functionId,
                                        const ScalarAggregatePlan& aggregates,
                                        const std::stop_token& stop)
    {
        const auto& function = program.function(functionId);
        if (cacheCount_ == 0 || function.blockCount > kMaximumSnapshotBlocks)
        {
            return !stop.stop_requested();
        }
        for (std::uint32_t offset = 0; offset < function.blockCount && snapshotCount_ < snapshots_.size(); ++offset)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto loop =
                ReadOnlyAggregateLoopPlan::select(program, functionId, function.firstBlock + offset, aggregates);
            if (loop.load == kInvalidIrInstructionId)
            {
                continue;
            }
            const auto destination = program.instruction(loop.load).first;
            if (snapshot(destination) != nullptr)
            {
                continue;
            }
            const auto definition = emptySnapshotDefinition(program, functionId, destination, stop);
            if (stop.stop_requested())
            {
                return false;
            }
            if (definition == kInvalidIrInstructionId)
            {
                continue;
            }
            const auto& clone = program.instruction(definition);
            for (const auto& candidate : caches())
            {
                if (candidate.owner == clone.first)
                {
                    const bool retired =
                        sourceRetiredAfterClone(program, functionId, definition, candidate.owner, stop);
                    if (stop.stop_requested())
                    {
                        return false;
                    }
                    snapshots_[snapshotCount_++] = {
                        definition, candidate.reference, candidate.owner, destination, retired};
                    break;
                }
            }
        }
        return true;
    }

    // Keeping the old writable owner tag is valid only if no reachable suffix
    // can consume that permission. Reject all reference operands as well as
    // owner uses: a previously formed descriptor can access the owner without
    // mentioning its register again. Ordinary instruction invalidation still
    // applies; this proof never manufactures a span or skips owner retirement.
    [[nodiscard]] static bool sourceRetiredAfterClone(const TypedProgram& program,
                                                      IrFunctionId functionId,
                                                      IrInstructionId clone,
                                                      IrRegister owner,
                                                      const std::stop_token& stop) noexcept
    {
        const auto& function = program.function(functionId);
        IrBlockId definingBlock = kInvalidIrBlockId;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const std::uint32_t block = function.firstBlock + offset;
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (id == clone)
                {
                    definingBlock = block;
                    break;
                }
            }
        }
        if (definingBlock == kInvalidIrBlockId)
        {
            return false;
        }
        const auto reference = [&](IrRegister value) noexcept
        {
            return value != kInvalidIrRegister && program.registerType(value) == ValueType::Reference;
        };
        std::array<IrBlockId, kMaximumSnapshotBlocks> pending{};
        std::array<bool, kMaximumSnapshotBlocks> queued{};
        std::size_t count = 1;
        std::size_t visited = 0;
        pending[0] = definingBlock;
        queued[definingBlock - function.firstBlock] = true;
        for (std::size_t cursor = 0; cursor < count; ++cursor)
        {
            const auto first =
                cursor == 0 ? program.instruction(clone).next : program.block(pending[cursor]).firstInstruction;
            for (auto id = first; id != kInvalidIrInstructionId; id = program.instruction(id).next)
            {
                if (stop.stop_requested() || ++visited > kMaximumSnapshotInstructions)
                {
                    return false;
                }
                const auto& value = program.instruction(id);
                if (value.result == owner || value.second == owner || value.third == owner ||
                    (value.first == owner && value.opcode != IrOpcode::EndValueLifetime) || reference(value.result) ||
                    reference(value.first) || reference(value.second) || reference(value.third))
                {
                    return false;
                }
                if (value.argumentOffset > program.callArgumentCount() ||
                    value.argumentCount > program.callArgumentCount() - value.argumentOffset ||
                    value.argumentCount > kMaximumSnapshotInstructions - visited)
                {
                    return false;
                }
                visited += value.argumentCount;
                for (std::uint32_t index = 0; index < value.argumentCount; ++index)
                {
                    const auto argument = program.callArgument(value.argumentOffset + index);
                    if (argument == owner || reference(argument))
                    {
                        return false;
                    }
                }
                if (value.opcode == IrOpcode::Jump || value.opcode == IrOpcode::JumpIfFalse)
                {
                    if (value.target == definingBlock || value.target < function.firstBlock ||
                        value.target - function.firstBlock >= function.blockCount)
                    {
                        return false;
                    }
                    const std::uint32_t index = value.target - function.firstBlock;
                    if (!queued[index])
                    {
                        queued[index] = true;
                        pending[count++] = value.target;
                    }
                }
            }
        }
        return true;
    }

    [[nodiscard]] static IrInstructionId emptySnapshotDefinition(const TypedProgram& program,
                                                                 IrFunctionId functionId,
                                                                 IrRegister destination,
                                                                 const std::stop_token& stop) noexcept
    {
        const auto& function = program.function(functionId);
        if (destination < function.firstRegister || destination - function.firstRegister >= function.registerCount)
        {
            return kInvalidIrInstructionId;
        }
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            if (program.parameterRegister(function.parameterOffset + index) == destination)
            {
                return kInvalidIrInstructionId;
            }
        }
        IrInstructionId definition = kInvalidIrInstructionId;
        IrBlockId definingBlock = kInvalidIrBlockId;
        std::size_t visited = 0;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const std::uint32_t block = function.firstBlock + offset;
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (stop.stop_requested() || ++visited > kMaximumSnapshotInstructions)
                {
                    return kInvalidIrInstructionId;
                }
                const auto& value = program.instruction(id);
                if (value.result == destination)
                {
                    if (definition != kInvalidIrInstructionId || value.opcode != IrOpcode::Move ||
                        value.first == destination || value.first == kInvalidIrRegister ||
                        program.registerType(value.first) != ValueType::DynamicArray ||
                        program.registerArrayType(value.first) != program.registerArrayType(destination))
                    {
                        return kInvalidIrInstructionId;
                    }
                    definition = id;
                    definingBlock = block;
                }
                if (value.second == destination || value.third == destination)
                {
                    return kInvalidIrInstructionId;
                }
                if (value.first == destination && value.opcode != IrOpcode::ArrayLength &&
                    value.opcode != IrOpcode::ArrayCapacity && value.opcode != IrOpcode::LoadArrayElement &&
                    value.opcode != IrOpcode::EndValueLifetime)
                {
                    return kInvalidIrInstructionId;
                }
                if (value.argumentOffset > program.callArgumentCount() ||
                    value.argumentCount > program.callArgumentCount() - value.argumentOffset ||
                    value.argumentCount > kMaximumSnapshotInstructions - visited)
                {
                    return kInvalidIrInstructionId;
                }
                visited += value.argumentCount;
                for (std::uint32_t index = 0; index < value.argumentCount; ++index)
                {
                    if (program.callArgument(value.argumentOffset + index) == destination)
                    {
                        return kInvalidIrInstructionId;
                    }
                }
            }
        }
        if (definition == kInvalidIrInstructionId || !program.block(definingBlock).reachable)
        {
            return kInvalidIrInstructionId;
        }
        // A single syntactic definition in a cycle is not a single dynamic
        // definition: a repeated clone could retire the previous snapshot and
        // invoke a deallocator. Reject every path back to this block.
        std::array<IrBlockId, kMaximumSnapshotBlocks> pending{};
        std::array<bool, kMaximumSnapshotBlocks> queued{};
        std::size_t count = 1;
        pending[0] = definingBlock;
        queued[definingBlock - function.firstBlock] = true;
        for (std::size_t cursor = 0; cursor < count; ++cursor)
        {
            if (stop.stop_requested())
            {
                return kInvalidIrInstructionId;
            }
            for (auto id = program.block(pending[cursor]).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                const auto& value = program.instruction(id);
                if (value.opcode != IrOpcode::Jump && value.opcode != IrOpcode::JumpIfFalse)
                {
                    continue;
                }
                if (value.target == definingBlock)
                {
                    return kInvalidIrInstructionId;
                }
                if (value.target < function.firstBlock || value.target - function.firstBlock >= function.blockCount)
                {
                    return kInvalidIrInstructionId;
                }
                const std::uint32_t index = value.target - function.firstBlock;
                if (!queued[index])
                {
                    queued[index] = true;
                    pending[count++] = value.target;
                }
            }
        }
        return definition;
    }

    class Registers
    {
    public:
        [[nodiscard]] bool contains(IrRegister value) const noexcept
        {
            for (std::size_t index = 0; index < count_; ++index)
            {
                if (values_[index] == value)
                {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] bool add(IrRegister value) noexcept
        {
            if (value == kInvalidIrRegister || contains(value))
            {
                return true;
            }
            if (count_ == values_.size())
            {
                return false;
            }
            values_[count_++] = value;
            return true;
        }

        [[nodiscard]] std::span<const IrRegister> values() const noexcept
        {
            return {values_.data(), count_};
        }

    private:
        std::array<IrRegister, kMaximumContinuationInstructions> values_{};
        std::size_t count_ = 0;
    };

    static void selectInterchange(const TypedProgram& program,
                                  const Loop& loop,
                                  Continuation& continuation,
                                  const std::stop_token& stop) noexcept
    {
        if (continuation.setup == 0)
        {
            return;
        }
        const auto& compare = program.instruction(continuation.instructions[continuation.setup - 1]);
        if (compare.opcode != IrOpcode::LessI32 || compare.result != continuation.condition ||
            (program.registerType(compare.first) != ValueType::I32 &&
             program.registerType(compare.first) != ValueType::U32) ||
            program.registerType(compare.first) != program.registerType(compare.second) ||
            compare.first == compare.second)
        {
            return;
        }
        const auto counter = compare.first;
        const auto bound = compare.second;
        IrInstructionId addId = kInvalidIrInstructionId;
        std::size_t addPosition = 0;
        std::size_t counterWrites = 0;
        std::size_t conditionWrites = 0;
        std::size_t boundWrites = 0;
        IrInstructionId boundConstant = kInvalidIrInstructionId;
        for (std::size_t index = 0; index < continuation.count; ++index)
        {
            if (stop.stop_requested())
            {
                return;
            }
            const auto id = continuation.instructions[index];
            const auto& value = program.instruction(id);
            conditionWrites += value.result == compare.result;
            if (value.result == bound)
            {
                ++boundWrites;
                if (value.opcode != IrOpcode::LoadI32 || index >= continuation.setup - 1)
                {
                    return;
                }
                boundConstant = id;
            }
            if (value.result != counter)
            {
                continue;
            }
            ++counterWrites;
            if (value.opcode != IrOpcode::Move || index == 0 || index >= continuation.setup - 1)
            {
                return;
            }
            // The immediately preceding arithmetic instruction supplies the
            // only counter update; no reaching-definition guess is needed.
            addPosition = index - 1;
            addId = continuation.instructions[addPosition];
            const auto& add = program.instruction(addId);
            if (add.opcode != IrOpcode::AddI32Checked || add.first != counter || add.result != value.first ||
                add.result == counter || add.second == counter || add.second == bound)
            {
                return;
            }
        }
        if (counterWrites != 1 || conditionWrites != 1 || boundWrites > 1 || addId == kInvalidIrInstructionId)
        {
            return;
        }
        const auto increment = program.instruction(addId).second;
        IrInstructionId incrementConstant = kInvalidIrInstructionId;
        std::size_t incrementWrites = 0;
        for (std::size_t index = 0; index < continuation.count; ++index)
        {
            const auto id = continuation.instructions[index];
            const auto& value = program.instruction(id);
            if (value.result == increment)
            {
                const bool one = isSignedIntegerType(program.registerType(value.result)) ? value.immediate == 1
                                                                                         : value.unsignedImmediate == 1;
                if (++incrementWrites != 1 || value.opcode != IrOpcode::LoadI32 || !one || index >= addPosition)
                {
                    return;
                }
                incrementConstant = id;
            }
        }

        Registers bodyWrites;
        Registers bodyLive;
        Registers defined;
        const auto bodyRead = [&](IrRegister value)
        {
            return defined.contains(value) || bodyLive.add(value);
        };
        for (auto id = program.instruction(loop.projection).next;; id = program.instruction(id).next)
        {
            if (stop.stop_requested())
            {
                return;
            }
            const auto& value = program.instruction(id);
            if (value.opcode == IrOpcode::StoreReference)
            {
                if (!bodyRead(value.second))
                {
                    return;
                }
            }
            else if (value.opcode != IrOpcode::ReferenceStructField && value.opcode != IrOpcode::EndValueLifetime)
            {
                if (value.opcode != IrOpcode::LoadReference && value.opcode != IrOpcode::LoadReferenceFieldPath &&
                    (!bodyRead(value.first) || !bodyRead(value.second)))
                {
                    return;
                }
                if (!bodyWrites.add(value.result) || !defined.add(value.result))
                {
                    return;
                }
            }
            if (id == loop.end)
            {
                break;
            }
        }
        const auto innerNext = program.instruction(program.block(loop.latch).firstInstruction).result;
        for (const auto value : bodyLive.values())
        {
            if (bodyWrites.contains(value) || value == innerNext || value == loop.condition)
            {
                return;
            }
        }
        Registers continuationWrites;
        Registers continuationLive;
        Registers continuationDefined;
        for (std::size_t index = 0; index < continuation.count; ++index)
        {
            if (stop.stop_requested())
            {
                return;
            }
            const auto& value = program.instruction(continuation.instructions[index]);
            if (value.opcode == IrOpcode::MakeReference)
            {
                continue;
            }
            if (value.opcode != IrOpcode::ArrayLength)
            {
                for (const auto input : {value.first, value.second})
                {
                    if (bodyWrites.contains(input) ||
                        (!continuationDefined.contains(input) && !continuationLive.add(input)))
                    {
                        return;
                    }
                }
            }
            if (!continuationWrites.add(value.result) || !continuationDefined.add(value.result))
            {
                return;
            }
        }
        for (const auto value : bodyLive.values())
        {
            if (continuationWrites.contains(value) && value != counter && value != loop.index && value != loop.limit &&
                value != loop.step)
            {
                return;
            }
        }
        for (const auto value : continuationLive.values())
        {
            // Snapshot only the counter. Inner completed-state controls are
            // synthesized explicitly. Any other recurrence stays in order.
            if (continuationWrites.contains(value) && value != counter && value != loop.index && value != loop.limit &&
                value != loop.step && value != innerNext && value != loop.condition)
            {
                return;
            }
        }
        continuation.counter = counter;
        continuation.bound = bound;
        continuation.increment = increment;
        continuation.boundConstant = boundConstant;
        continuation.incrementConstant = incrementConstant;
    }

    [[nodiscard]] static bool continuationScalar(const TypedProgram& program, const IrInstruction& value) noexcept
    {
        bool allowed = arithmetic(value.opcode);
        switch (value.opcode)
        {
        case IrOpcode::LoadBool:
        case IrOpcode::NotBool:
        case IrOpcode::EqualBool:
        case IrOpcode::NotEqualBool:
        case IrOpcode::EqualI32:
        case IrOpcode::NotEqualI32:
        case IrOpcode::LessI32:
        case IrOpcode::LessEqualI32:
        case IrOpcode::GreaterI32:
        case IrOpcode::GreaterEqualI32:
            allowed = true;
            break;
        default:
            break;
        }
        if (!allowed || value.result == kInvalidIrRegister || value.third != kInvalidIrRegister)
        {
            return false;
        }
        for (const auto operand : {value.result, value.first, value.second})
        {
            if (operand != kInvalidIrRegister && !plainInteger(program, operand) &&
                program.registerType(operand) != ValueType::Bool)
            {
                return false;
            }
        }
        return true;
    }

public:
    [[nodiscard]] static Continuation selectContinuation(const TypedProgram& program,
                                                         IrFunctionId functionId,
                                                         IrBlockId header,
                                                         const Loop& loop,
                                                         const Cache& cache,
                                                         const std::stop_token& stop) noexcept
    {
        Continuation result;
        result.reference = cache.reference;
        result.owner = cache.owner;
        const auto& function = program.function(functionId);
        const auto inFunction = [&](IrBlockId block)
        {
            return block >= function.firstBlock && block - function.firstBlock < function.blockCount &&
                   program.block(block).reachable;
        };
        if (!inFunction(loop.exit) || loop.exit == header || loop.exit == loop.body || loop.exit == loop.latch)
        {
            return {};
        }
        const auto endId = program.block(loop.exit).firstInstruction;
        if (endId == kInvalidIrInstructionId)
        {
            return {};
        }
        const auto& end = program.instruction(endId);
        if (end.opcode != IrOpcode::EndValueLifetime || end.first != cache.reference ||
            end.next == kInvalidIrInstructionId)
        {
            return {};
        }
        enum class Fact : std::uint8_t
        {
            Unknown,
            Zero,
            One,
            Length
        };

        struct Definition
        {
            IrRegister value;
            Fact fact;
        };

        std::array<Definition, kMaximumContinuationInstructions> definitions{};
        std::size_t definitionCount = 0;
        const auto fact = [&](IrRegister value)
        {
            for (std::size_t index = 0; index < definitionCount; ++index)
            {
                if (definitions[index].value == value)
                {
                    return definitions[index].fact;
                }
            }
            return Fact::Unknown;
        };
        const auto define = [&](IrRegister value, Fact known)
        {
            for (std::size_t index = 0; index < definitionCount; ++index)
            {
                if (definitions[index].value == value)
                {
                    definitions[index].fact = known;
                    return;
                }
            }
            // At most one new result per admitted instruction.
            definitions[definitionCount++] = {value, known};
        };
        std::array<IrBlockId, kMaximumContinuationBlocks> blocks{};
        std::size_t blockCount = 0;
        std::size_t visited = 1;
        bool setup = false;
        bool rootDefined = false;
        bool lengthDefined = false;
        auto block = loop.exit;
        for (;;)
        {
            if (stop.stop_requested() || !inFunction(block) || block == header || block == loop.body ||
                block == loop.latch || blockCount == blocks.size())
            {
                return {};
            }
            for (std::size_t index = 0; index < blockCount; ++index)
            {
                if (blocks[index] == block)
                {
                    return {};
                }
            }
            blocks[blockCount++] = block;
            auto id = block == loop.exit ? end.next : program.block(block).firstInstruction;
            if (id == kInvalidIrInstructionId)
            {
                return {};
            }
            for (;;)
            {
                if (stop.stop_requested() || ++visited > kMaximumContinuationInstructions)
                {
                    return {};
                }
                const auto& value = program.instruction(id);
                if (value.opcode == IrOpcode::JumpIfFalse)
                {
                    if (setup || program.registerType(value.first) != ValueType::Bool ||
                        value.next == kInvalidIrInstructionId || !inFunction(value.target))
                    {
                        return {};
                    }
                    const auto& next = program.instruction(value.next);
                    if (next.opcode != IrOpcode::Jump || next.next != kInvalidIrInstructionId ||
                        next.target == value.target || ++visited > kMaximumContinuationInstructions)
                    {
                        return {};
                    }
                    result.exit = value.target;
                    result.condition = value.first;
                    result.setup = result.count;
                    setup = true;
                    block = next.target;
                    break;
                }
                if (value.opcode == IrOpcode::Jump)
                {
                    if (value.next != kInvalidIrInstructionId)
                    {
                        return {};
                    }
                    if (setup && value.target == header)
                    {
                        if (!rootDefined || !lengthDefined || fact(loop.index) != Fact::Zero ||
                            fact(loop.step) != Fact::One || fact(loop.limit) != Fact::Length || result.exit == header ||
                            result.exit == loop.body || result.exit == loop.latch)
                        {
                            return {};
                        }
                        for (std::size_t index = 0; index < blockCount; ++index)
                        {
                            if (result.exit == blocks[index])
                            {
                                return {};
                            }
                        }
                        result.header = header;
                        return result;
                    }
                    block = value.target;
                    break;
                }
                if (value.next == kInvalidIrInstructionId)
                {
                    return {};
                }
                auto known = Fact::Unknown;
                if (setup && value.opcode == IrOpcode::MakeReference)
                {
                    if (rootDefined || value.result != cache.reference || value.first != cache.owner ||
                        value.global != kInvalidIrGlobalId || value.second != kInvalidIrRegister ||
                        value.third != kInvalidIrRegister)
                    {
                        return {};
                    }
                    rootDefined = true;
                }
                else if (setup && value.opcode == IrOpcode::ArrayLength)
                {
                    if (!rootDefined || lengthDefined || value.first != cache.reference || value.result != loop.limit ||
                        value.second != kInvalidIrRegister || value.third != kInvalidIrRegister)
                    {
                        return {};
                    }
                    lengthDefined = true;
                    known = Fact::Length;
                }
                else if (!continuationScalar(program, value))
                {
                    // This includes the root-inactive gap, not just the region
                    // epoch. Unknown instructions and implicit outputs fail.
                    return {};
                }
                else if (setup && unsignedIndex(program, value.result))
                {
                    if (value.opcode == IrOpcode::LoadI32 && value.unsignedImmediate <= 1)
                    {
                        known = value.unsignedImmediate == 0 ? Fact::Zero : Fact::One;
                    }
                    else if (value.opcode == IrOpcode::Move && unsignedIndex(program, value.first))
                    {
                        known = fact(value.first);
                    }
                }
                if (setup)
                {
                    define(value.result, known);
                }
                result.instructions[result.count++] = id;
                id = value.next;
            }
        }
    }

private:
    [[nodiscard]] static bool
    instructions(const TypedProgram& program, IrBlockId block, std::array<IrInstructionId, 3>& values) noexcept
    {
        auto id = program.block(block).firstInstruction;
        for (auto& value : values)
        {
            if (id == kInvalidIrInstructionId)
            {
                return false;
            }
            value = id;
            id = program.instruction(id).next;
        }
        return id == kInvalidIrInstructionId;
    }

    [[nodiscard]] static bool plainInteger(const TypedProgram& program, IrRegister value) noexcept
    {
        return value != kInvalidIrRegister && isIntegerType(program.registerType(value)) &&
               program.registerEnumType(value) == kInvalidIrEnumId;
    }

    [[nodiscard]] static bool unsignedIndex(const TypedProgram& program, IrRegister value) noexcept
    {
        return plainInteger(program, value) && program.registerType(value) == ValueType::U64;
    }

    [[nodiscard]] static bool arithmetic(IrOpcode opcode) noexcept
    {
        switch (opcode)
        {
        case IrOpcode::LoadI32:
        case IrOpcode::Move:
        case IrOpcode::AddI32Checked:
        case IrOpcode::SubtractI32Checked:
        case IrOpcode::MultiplyI32Checked:
        case IrOpcode::NegateI32Checked:
        case IrOpcode::BitwiseAndI32:
        case IrOpcode::BitwiseOrI32:
        case IrOpcode::BitwiseXorI32:
        case IrOpcode::BitwiseNotI32:
            return true;
        default:
            return false;
        }
    }
};

}
