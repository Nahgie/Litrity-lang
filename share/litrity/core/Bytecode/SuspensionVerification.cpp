#include "Bytecode/SuspensionVerification.h"

#include <algorithm>
#include <span>
#include <vector>
#include <cstddef>
#include <limits>

namespace litrity::detail
{
namespace
{
struct Block
{
    BytecodeOffset begin = 0;
    BytecodeOffset end = 0;
};

bool hasArguments(BytecodeOpcode opcode) noexcept
{
    switch (opcode)
    {
    case BytecodeOpcode::Call:
    case BytecodeOpcode::NativeCall:
    case BytecodeOpcode::HostCall:
    case BytecodeOpcode::MakeStruct:
    case BytecodeOpcode::MakeArray:
    case BytecodeOpcode::MakeMap:
    case BytecodeOpcode::MakeContainer:
    case BytecodeOpcode::ContainerCall:
    case BytecodeOpcode::ConcatStrings:
    case BytecodeOpcode::LibraryCall:
    case BytecodeOpcode::FloatApproxEqual:
    case BytecodeOpcode::CreateOperation:
    case BytecodeOpcode::SpawnOperation:
    case BytecodeOpcode::GeneratorCreate:
        return true;
    default:
        return false;
    }
}

void set(std::span<std::uint64_t> words, std::size_t local) noexcept
{
    words[local / 64] |= std::uint64_t{1} << (local % 64);
}

bool test(std::span<const std::uint64_t> words, std::size_t local) noexcept
{
    return (words[local / 64] & (std::uint64_t{1} << (local % 64))) != 0;
}

void transfer(const BytecodeProgram& program,
              const BytecodeFunction& function,
              const BytecodeInstruction& instruction,
              std::span<std::uint64_t> live) noexcept
{
    const auto use = [&](IrRegister reg)
    {
        if (reg != kInvalidIrRegister)
        {
            set(live, reg - function.firstRegister);
        }
    };
    const auto define = [&](IrRegister reg)
    {
        if (reg == kInvalidIrRegister)
        {
            return;
        }
        const std::uint32_t local = reg - function.firstRegister;
        live[local / 64] &= ~(std::uint64_t{1} << (local % 64));
    };
    if (instruction.opcode == BytecodeOpcode::EndValueLifetime)
    {
        // Observable teardown retains the value until this point. This lifetime
        // use is independent of definite initialization of the payload.
        define(instruction.first);
        use(instruction.first);
        return;
    }
    switch (instruction.opcode)
    {
    case BytecodeOpcode::StoreArrayElement:
    case BytecodeOpcode::StoreMapValue:
        use(instruction.result);
        break;
    case BytecodeOpcode::StoreGlobal:
    case BytecodeOpcode::StoreStructField:
    case BytecodeOpcode::StoreReference:
    case BytecodeOpcode::ArrayPush:
    case BytecodeOpcode::ArrayResize:
    case BytecodeOpcode::ArrayReserve:
    case BytecodeOpcode::ArrayClear:
    case BytecodeOpcode::MapRemove:
    case BytecodeOpcode::MapClear:
    case BytecodeOpcode::Jump:
    case BytecodeOpcode::JumpIfFalse:
    case BytecodeOpcode::Assert:
    case BytecodeOpcode::Return:
    case BytecodeOpcode::CreateOperation:
    case BytecodeOpcode::SpawnOperation:
    case BytecodeOpcode::GeneratorCreate:
    case BytecodeOpcode::YieldTask:
    case BytecodeOpcode::GeneratorYield:
    case BytecodeOpcode::GeneratorClose:
    case BytecodeOpcode::OperationScopeEnd:
        break;
    default:
        define(instruction.result);
        break;
    }
    switch (instruction.opcode)
    {
    case BytecodeOpcode::GeneratorNext:
        define(instruction.first);
        break;
    case BytecodeOpcode::StringCodepointNext:
    case BytecodeOpcode::StringGraphemeNext:
        define(instruction.third);
        use(instruction.first);
        use(instruction.second);
        break;
    default:
        use(instruction.first);
        use(instruction.second);
        use(instruction.third);
        break;
    }
    if (hasArguments(instruction.opcode))
    {
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            use(program.callArguments[instruction.argumentOffset + index]);
        }
    }
}
}

VerificationResult verifyConcurrencyFrames(const BytecodeProgram& program,
                                           IrFunctionId owner,
                                           VerificationBudget& budget,
                                           std::uint64_t persistentScratchBytes)
{
    const auto& function = program.functions[owner];
    if (!function.concurrency || function.concurrency->suspensions.empty())
    {
        return {};
    }
    const auto& metadata = *function.concurrency;
    const auto count = function.instructions.size();
    const std::size_t registers = function.registerCount;
    const std::uint64_t words = (static_cast<std::uint64_t>(registers) + 63) / 64;
    const std::uint64_t roots = static_cast<std::uint64_t>(registers) + program.globalTypes.size();
    std::uint64_t scratch = persistentScratchBytes;
    if (registers == std::numeric_limits<std::size_t>::max() || roots > std::numeric_limits<std::size_t>::max() ||
        !addStorage<std::uint8_t>(count, scratch) || !addStorage<BytecodeOffset>(count, scratch))
    {
        return resourceLimit(function.range, "suspension CFG storage overflows its host index domain");
    }
    if (auto checked = requireScratch(budget, scratch, function.range); !checked)
    {
        return checked;
    }
    if (auto checked = consumeWork(budget, count, function.range); !checked)
    {
        return checked;
    }
    std::pmr::vector<std::uint8_t> leaders(count, 0, budget.resource());
    std::pmr::vector<BytecodeOffset> blockAt(count, 0, budget.resource());
    leaders[0] = leaders[function.entryOffset] = 1;
    for (BytecodeOffset offset = 0; offset < count; ++offset)
    {
        const auto& instruction = function.instructions[offset];
        switch (instruction.opcode)
        {
        case BytecodeOpcode::Jump:
        case BytecodeOpcode::JumpIfFalse:
            leaders[instruction.target] = 1;
            [[fallthrough]];
        case BytecodeOpcode::Return:
            if (offset + 1 < count)
            {
                leaders[offset + 1] = 1;
            }
            break;
        default:
            break;
        }
    }
    std::size_t blockCount = 0;
    for (const auto leader : leaders)
    {
        blockCount += leader != 0;
    }
    std::uint64_t matrix = 0;
    if (!checkedMultiply(words, blockCount, matrix) || matrix > std::numeric_limits<std::size_t>::max() ||
        !addStorage<Block>(blockCount, scratch) || !addStorage<std::uint64_t>(matrix, scratch) ||
        !addStorage<std::uint64_t>(words * 2, scratch) ||
        !addStorage<std::size_t>(static_cast<std::uint64_t>(registers) + 1, scratch) ||
        !addStorage<std::size_t>(registers, scratch) || !addStorage<std::size_t>(count, scratch) ||
        !addStorage<std::uint8_t>(registers, scratch) || !addStorage<std::uint32_t>(roots, scratch) ||
        !addStorage<std::size_t>(roots, scratch) || !addStorage<std::size_t>(count, scratch) ||
        !addStorage<BytecodeOffset>(metadata.callees.size(), scratch))
    {
        return resourceLimit(function.range, "suspension frame verification storage overflows u64");
    }
    if (auto checked = requireScratch(budget, scratch, function.range); !checked)
    {
        return checked;
    }
    // Charge initialization before allocating the packed matrix and origin graph.
    std::uint64_t setupWork = matrix;
    if (!checkedAdd(setupWork, count) || !checkedAdd(setupWork, registers) || !checkedAdd(setupWork, roots))
    {
        return resourceLimit(function.range, "suspension frame verification work overflows u64");
    }
    if (auto checked = consumeWork(budget, setupWork, function.range); !checked)
    {
        return checked;
    }
    std::pmr::vector<Block> blocks(blockCount, budget.resource());
    blocks.clear();
    for (BytecodeOffset offset = 0; offset < count; ++offset)
    {
        if (leaders[offset])
        {
            if (!blocks.empty())
            {
                blocks.back().end = offset;
            }
            blocks.push_back({offset, count});
        }
        blockAt[offset] = blocks.size() - 1;
    }
    std::pmr::vector<std::uint64_t> incoming(static_cast<std::size_t>(matrix), 0, budget.resource());
    std::pmr::vector<std::uint64_t> live(static_cast<std::size_t>(words), 0, budget.resource());
    std::pmr::vector<std::uint64_t> retained(static_cast<std::size_t>(words), 0, budget.resource());
    std::pmr::vector<std::size_t> originOffsets(registers + 1, 0, budget.resource());
    std::pmr::vector<std::size_t> cursors(registers, 0, budget.resource());
    std::pmr::vector<std::size_t> origins(count, 0, budget.resource());
    std::pmr::vector<std::uint8_t> parameters(registers, 0, budget.resource());
    std::pmr::vector<std::uint32_t> visited(static_cast<std::size_t>(roots), 0, budget.resource());
    std::pmr::vector<std::size_t> pending(static_cast<std::size_t>(roots), 0, budget.resource());
    std::pmr::vector<std::size_t> pointAt(count, std::numeric_limits<std::size_t>::max(), budget.resource());
    std::pmr::vector<BytecodeOffset> creationAt(metadata.callees.size(), kInvalidBytecodeOffset, budget.resource());
    for (const auto reg : function.parameterRegisters)
    {
        parameters[reg - function.firstRegister] = 1;
    }
    for (std::size_t index = 0; index < metadata.suspensions.size(); ++index)
    {
        pointAt[metadata.suspensions[index].instruction] = index;
    }
    const auto isReference = [&](std::size_t local)
    {
        return local < registers && program.registerTypes[function.firstRegister + local] == ValueType::Reference;
    };
    const auto isCursor = [&](std::size_t local)
    {
        return local < registers && program.registerTypes[function.firstRegister + local] == ValueType::ContainerCursor;
    };
    for (BytecodeOffset offset = 0; offset < count; ++offset)
    {
        const auto& instruction = function.instructions[offset];
        switch (instruction.opcode)
        {
        case BytecodeOpcode::CreateOperation:
        case BytecodeOpcode::SpawnOperation:
        case BytecodeOpcode::GeneratorCreate:
            creationAt[instruction.operation] = offset;
            break;
        default:
            break;
        }
        if (instruction.result == kInvalidIrRegister || (!isReference(instruction.result - function.firstRegister) &&
                                                         !isCursor(instruction.result - function.firstRegister)))
        {
            continue;
        }
        switch (instruction.opcode)
        {
        case BytecodeOpcode::ContainerCursorBegin:
            if (instruction.immediate == static_cast<std::int64_t>(ContainerIterationMode::Snapshot))
            {
                break;
            }
            [[fallthrough]];
        case BytecodeOpcode::ContainerCursorReference:
        case BytecodeOpcode::ReferenceContainerElement:
        case BytecodeOpcode::MakeReference:
        case BytecodeOpcode::ReferenceStructField:
        case BytecodeOpcode::ReferenceArrayElement:
        case BytecodeOpcode::Move:
        case BytecodeOpcode::LoadStructField:
            if (instruction.first != kInvalidIrRegister || instruction.global != kInvalidIrGlobalId)
            {
                ++originOffsets[instruction.result - function.firstRegister + 1];
            }
            break;
        default:
            return fail(instruction.range, "unproven reference origin in a suspending frame");
        }
    }
    for (std::size_t local = 0; local < registers; ++local)
    {
        originOffsets[local + 1] += originOffsets[local];
        cursors[local] = originOffsets[local];
    }
    for (const auto& instruction : function.instructions)
    {
        if (instruction.result == kInvalidIrRegister || (!isReference(instruction.result - function.firstRegister) &&
                                                         !isCursor(instruction.result - function.firstRegister)))
        {
            continue;
        }
        if (instruction.opcode == BytecodeOpcode::ContainerCursorBegin &&
            instruction.immediate == static_cast<std::int64_t>(ContainerIterationMode::Snapshot))
        {
            continue;
        }
        if (instruction.first != kInvalidIrRegister)
        {
            origins[cursors[instruction.result - function.firstRegister]++] =
                instruction.first - function.firstRegister;
        }
        else if (instruction.global != kInvalidIrGlobalId)
        {
            origins[cursors[instruction.result - function.firstRegister]++] = registers + instruction.global;
        }
    }
    const auto hasOrigin = [&](std::size_t local)
    {
        return isReference(local) || (isCursor(local) && originOffsets[local + 1] != originOffsets[local]);
    };
    std::uint32_t traversal = 0;
    std::size_t pendingCount = 0;
    const auto beginTraversal = [&]() -> VerificationResult
    {
        pendingCount = 0;
        if (++traversal == 0)
        {
            if (auto work = consumeWork(budget, roots, function.range); !work)
            {
                return work;
            }
            std::fill(visited.begin(), visited.end(), std::uint32_t{0});
            traversal = 1;
        }
        return {};
    };
    const auto enqueue = [&](std::size_t root)
    {
        if (visited[root] == traversal)
        {
            return;
        }
        visited[root] = traversal;
        pending[pendingCount++] = root;
    };
    // Frame liveness retains complete owners; the independent reference-argument
    // verifier checks whether their projected call locations overlap.
    for (const auto& instruction : function.instructions)
    {
        if (instruction.opcode != BytecodeOpcode::CreateOperation)
        {
            continue;
        }
        if (auto work = consumeWork(budget, roots + instruction.argumentCount, instruction.range); !work)
        {
            return work;
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            const auto reg = program.callArguments[instruction.argumentOffset + index];
            if (!isReference(reg - function.firstRegister))
            {
                continue;
            }
            if (auto checked = beginTraversal(); !checked)
            {
                return checked;
            }
            enqueue(reg - function.firstRegister);
            bool found = false;
            for (std::size_t next = 0; next < pendingCount; ++next)
            {
                const auto root = pending[next];
                const std::size_t edges = hasOrigin(root) ? originOffsets[root + 1] - originOffsets[root] : 0;
                if (auto work = consumeWork(budget, edges + 1ULL, instruction.range); !work)
                {
                    return work;
                }
                if (!hasOrigin(root) || parameters[root])
                {
                    found = true;
                }
                if (hasOrigin(root))
                {
                    for (auto edge = originOffsets[root]; edge < originOffsets[root + 1]; ++edge)
                    {
                        enqueue(origins[edge]);
                    }
                }
            }
            if (!found)
            {
                return fail(instruction.range, "async borrow has no proven storage owner");
            }
        }
    }
    const auto mergeSuccessor = [&](BytecodeOffset offset) -> VerificationResult
    {
        if (offset >= count)
        {
            return fail(function.range, "suspending execution falls past its function");
        }
        const auto base = blockAt[offset] * static_cast<std::size_t>(words);
        if (auto work = consumeWork(budget, words, function.range); !work)
        {
            return work;
        }
        for (std::size_t word = 0; word < words; ++word)
        {
            live[word] |= incoming[base + word];
        }
        return {};
    };
    const auto seed = [&](const Block& block) -> VerificationResult
    {
        if (auto work = consumeWork(budget, words, function.range); !work)
        {
            return work;
        }
        std::fill(live.begin(), live.end(), std::uint64_t{0});
        const auto& last = function.instructions[block.end - 1];
        switch (last.opcode)
        {
        case BytecodeOpcode::Return:
            return {};
        case BytecodeOpcode::Jump:
            return mergeSuccessor(last.target);
        case BytecodeOpcode::JumpIfFalse:
            if (auto checked = mergeSuccessor(last.target); !checked)
            {
                return checked;
            }
            break;
        default:
            break;
        }
        return mergeSuccessor(block.end);
    };
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (std::size_t index = blocks.size(); index-- != 0;)
        {
            const auto& block = blocks[index];
            if (auto checked = seed(block); !checked)
            {
                return checked;
            }
            for (auto offset = block.end; offset-- != block.begin;)
            {
                const auto& instruction = function.instructions[offset];
                if (auto work = consumeWork(budget, instruction.argumentCount + 1ULL, instruction.range); !work)
                {
                    return work;
                }
                transfer(program, function, instruction, live);
            }
            if (auto work = consumeWork(budget, words, function.range); !work)
            {
                return work;
            }
            for (std::size_t word = 0; word < words; ++word)
            {
                auto& value = incoming[index * static_cast<std::size_t>(words) + word];
                const std::uint64_t joined = value | live[word];
                changed |= value != joined;
                value = joined;
            }
        }
    }
    for (const auto& block : blocks)
    {
        if (auto checked = seed(block); !checked)
        {
            return checked;
        }
        for (auto offset = block.end; offset-- != block.begin;)
        {
            const auto& instruction = function.instructions[offset];
            if (auto work = consumeWork(budget, instruction.argumentCount + 1ULL, instruction.range); !work)
            {
                return work;
            }
            const bool completedYield = instruction.opcode == BytecodeOpcode::GeneratorYield;
            if (!completedYield)
            {
                transfer(program, function, instruction, live);
            }
            if (pointAt[offset] == std::numeric_limits<std::size_t>::max())
            {
                continue;
            }
            const auto& point = metadata.suspensions[pointAt[offset]];
            if (auto work = consumeWork(budget, words + registers, instruction.range); !work)
            {
                return work;
            }
            std::copy(live.begin(), live.end(), retained.begin());
            if (completedYield)
            {
                transfer(program, function, instruction, live);
            }
            if (instruction.opcode == BytecodeOpcode::AwaitOperation)
            {
                const auto& creation = function.instructions[creationAt[instruction.operation]];
                if (auto work = consumeWork(budget, creation.argumentCount, instruction.range); !work)
                {
                    return work;
                }
                for (std::uint32_t index = 0; index < creation.argumentCount; ++index)
                {
                    const std::uint32_t local =
                        program.callArguments[creation.argumentOffset + index] - function.firstRegister;
                    if (isReference(local))
                    {
                        set(retained, local);
                    }
                }
            }
            if (auto checked = beginTraversal(); !checked)
            {
                return checked;
            }
            for (std::size_t local = 0; local < registers; ++local)
            {
                if (hasOrigin(local) && test(retained, local))
                {
                    enqueue(local);
                }
            }
            if (instruction.opcode == BytecodeOpcode::GeneratorYield && pendingCount != 0)
            {
                return fail(instruction.range, "a reference cannot remain live across generator yield");
            }
            for (std::size_t next = 0; next < pendingCount; ++next)
            {
                const auto root = pending[next];
                if (root < registers)
                {
                    set(retained, root);
                }
                const std::size_t edges = hasOrigin(root) ? originOffsets[root + 1] - originOffsets[root] : 0;
                if (auto work = consumeWork(budget, edges + 1ULL, instruction.range); !work)
                {
                    return work;
                }
                if (hasOrigin(root))
                {
                    for (auto edge = originOffsets[root]; edge < originOffsets[root + 1]; ++edge)
                    {
                        enqueue(origins[edge]);
                    }
                }
            }
            if (auto work = consumeWork(budget, registers, instruction.range); !work)
            {
                return work;
            }
            std::size_t index = 0;
            for (std::size_t local = 0; local < registers; ++local)
            {
                if (test(retained, local))
                {
                    if (index >= point.liveCount ||
                        metadata.liveRegisters[point.liveOffset + index] != function.firstRegister + local)
                    {
                        return fail(instruction.range,
                                    "suspension live values or borrow owners do not match control flow");
                    }
                    ++index;
                }
            }
            if (index != point.liveCount)
            {
                return fail(instruction.range, "suspension live values or borrow owners do not match control flow");
            }
        }
    }
    return {};
}
}
