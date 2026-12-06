#include "Compiler/SuspensionAnalysis.h"
#include "Compiler/IrCallArguments.h"
#include "Compiler/ReferenceArgumentVerification.h"
#include "Compiler/VerificationCancellation.h"

#include <algorithm>
#include <bit>
#include <span>
#include <stdexcept>
#include <vector>
#include <cstdint>
#include <limits>

namespace litrity::detail
{
bool isSuspensionOpcode(IrOpcode opcode) noexcept
{
    switch (opcode)
    {
    case IrOpcode::SpawnOperation:
    case IrOpcode::OperationScopeEnd:
    case IrOpcode::AwaitOperation:
    case IrOpcode::AwaitAll:
    case IrOpcode::YieldTask:
    case IrOpcode::GeneratorNext:
    case IrOpcode::GeneratorYield:
        return true;
    default:
        return false;
    }
}

namespace
{
using Result = std::expected<void, TypedIRVerificationError>;

Result fail(DiagnosticCode code, SourceRange range, std::string message)
{
    return std::unexpected(
        TypedIRVerificationError{range, std::move(message), TypedIRVerificationErrorKind::InvalidIr, code});
}

// Function-local packed sets avoid allocating a program-sized matrix for each
// function. Ordinary functions without a suspension never allocate these sets.
enum class LiveMergeResult : std::uint8_t
{
    Unchanged,
    Changed,
    Cancelled
};

class LiveSetView
{
public:
    explicit LiveSetView(std::span<std::uint64_t> words) noexcept
        : words_(words)
    {
    }

    bool test(std::uint32_t local) const noexcept
    {
        return (words_[local / 64] & (std::uint64_t{1} << (local % 64))) != 0;
    }

    void set(std::uint32_t local) noexcept
    {
        words_[local / 64] |= std::uint64_t{1} << (local % 64);
    }

    void reset(std::uint32_t local) noexcept
    {
        words_[local / 64] &= ~(std::uint64_t{1} << (local % 64));
    }

    void clear() noexcept
    {
        std::fill(words_.begin(), words_.end(), 0);
    }

    void copyFrom(const LiveSetView& other) noexcept
    {
        // Both sets are created once with this function's register count.
        std::copy(other.words_.begin(), other.words_.end(), words_.begin());
    }

    LiveMergeResult merge(const LiveSetView& other, VerificationCancellation& cancellation) noexcept
    {
        bool changed = false;
        const auto mergeWords = [&](std::size_t begin, std::size_t end)
        {
            for (auto index = begin; index < end; ++index)
            {
                const std::uint64_t joined = words_[index] | other.words_[index];
                changed |= joined != words_[index];
                words_[index] = joined;
            }
        };
        if (!cancellation.possible())
        {
            mergeWords(0, words_.size());
        }
        else
        {
            for (std::size_t begin = 0; begin < words_.size();)
            {
                const auto end = begin + std::min<std::size_t>(std::size_t{1024}, words_.size() - begin);
                if (cancellation.pollBatch(static_cast<std::uint32_t>(end - begin)))
                {
                    return LiveMergeResult::Cancelled;
                }
                mergeWords(begin, end);
                begin = end;
            }
        }
        return changed ? LiveMergeResult::Changed : LiveMergeResult::Unchanged;
    }

    bool
    appendRegisters(std::vector<IrRegister>& registers, IrRegister first, VerificationCancellation& cancellation) const
    {
        for (std::size_t index = 0; index < words_.size(); ++index)
        {
            if (cancellation.poll())
            {
                return false;
            }
            auto word = words_[index];
            while (word != 0)
            {
                // Only valid local registers are set; tail padding stays zero.
                registers.push_back(first + static_cast<IrRegister>(index * 64 + std::countr_zero(word)));
                word &= word - 1;
            }
        }
        return true;
    }

private:
    std::span<std::uint64_t> words_;
};

bool transfer(const TypedProgram& program,
              const IrFunction& function,
              const IrInstruction& instruction,
              LiveSetView& live,
              VerificationCancellation& cancellation)
{
    const auto use = [&](IrRegister reg)
    {
        if (reg != kInvalidIrRegister)
        {
            live.set(reg - function.firstRegister);
        }
    };
    const auto define = [&](IrRegister reg)
    {
        if (reg != kInvalidIrRegister)
        {
            live.reset(reg - function.firstRegister);
        }
    };
    switch (instruction.opcode)
    {
    case IrOpcode::EndValueLifetime:
        // Destruction is an observable lifetime use, even without a later read.
        // Preserve the owner across an earlier suspension until this point.
        define(instruction.first);
        use(instruction.first);
        return true;
    case IrOpcode::StoreArrayElement:
    case IrOpcode::StoreMapValue:
        // These opcodes read the value carried in the result field.
        use(instruction.result);
        break;
    case IrOpcode::StoreGlobal:
    case IrOpcode::StoreStructField:
    case IrOpcode::StoreReference:
    case IrOpcode::ArrayPush:
    case IrOpcode::ArrayResize:
    case IrOpcode::ArrayReserve:
    case IrOpcode::ArrayClear:
    case IrOpcode::MapRemove:
    case IrOpcode::MapClear:
    case IrOpcode::Jump:
    case IrOpcode::JumpIfFalse:
    case IrOpcode::Assert:
    case IrOpcode::Return:
    case IrOpcode::CreateOperation:
    case IrOpcode::SpawnOperation:
    case IrOpcode::GeneratorCreate:
    case IrOpcode::YieldTask:
    case IrOpcode::GeneratorYield:
    case IrOpcode::GeneratorClose:
    case IrOpcode::OperationScopeEnd:
    case IrOpcode::ContainerCursorEnd:
        break;
    default:
        define(instruction.result);
        break;
    }
    switch (instruction.opcode)
    {
    case IrOpcode::GeneratorNext:
        define(instruction.first);
        break;
    case IrOpcode::StringCodepointNext:
    case IrOpcode::StringGraphemeNext:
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
    if (hasCallArguments(instruction.opcode))
    {
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (cancellation.poll())
            {
                return false;
            }
            use(program.callArgument(instruction.argumentOffset + index));
        }
    }
    return true;
}

template <class Emit> Result analyze(const TypedProgram& program, Emit&& emit, VerificationCancellation& cancellation)
{
    std::vector<std::vector<IrOperationId>> owned(program.functionCount());
    std::vector<IrInstructionId> creations(program.operationCount(), kInvalidIrInstructionId);
    for (IrOperationId id = 0; id < program.operationCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        owned[program.operation(id).owner].push_back(id);
    }
    for (IrInstructionId id = 0; id < program.instructionCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const auto& instruction = program.instruction(id);
        switch (instruction.opcode)
        {
        case IrOpcode::CreateOperation:
        case IrOpcode::SpawnOperation:
        case IrOpcode::GeneratorCreate:
            creations[instruction.operation] = id;
            break;
        default:
            break;
        }
    }
    for (IrFunctionId owner = 0; owner < program.functionCount(); ++owner)
    {
        if (cancellation.requested())
        {
            return verificationCancelled();
        }
        const auto& function = program.function(owner);
        bool suspends = false;
        for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(function.range);
            }
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(function.range);
                }
                suspends |= isSuspensionOpcode(program.instruction(id).opcode);
            }
        }
        if (!suspends)
        {
            continue;
        }
        const std::uint64_t words = (static_cast<std::uint64_t>(function.registerCount) + 63) / 64;
        if (words * function.blockCount > std::uint64_t{8} * 1024U * 1024U ||
            function.registerCount > std::uint64_t{1024} * 1024U || function.blockCount > std::uint64_t{1024} * 1024U)
        {
            return fail(DiagnosticCode::SuspensionAnalysisLimitExceeded,
                        function.range,
                        "suspension liveness exceeds its state budget");
        }

        std::vector<std::vector<IrInstructionId>> instructions(function.blockCount);
        std::vector<std::vector<std::uint32_t>> predecessors(function.blockCount);
        std::vector<std::uint32_t> referenceIndex(function.registerCount, std::numeric_limits<std::uint32_t>::max());
        std::vector<IrRegister> references;
        for (std::uint32_t local = 0; local < function.registerCount; ++local)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(function.range);
            }
            const auto type = program.registerType(function.firstRegister + local);
            if (type == ValueType::Reference || type == ValueType::ContainerCursor)
            {
                referenceIndex[local] = static_cast<std::uint32_t>(references.size());
                references.push_back(function.firstRegister + local);
            }
        }
        std::vector<std::vector<IrRegister>> referents(references.size());
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(function.range);
            }
            for (auto id = program.block(function.firstBlock + block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(function.range);
                }
                const auto& instruction = program.instruction(id);
                instructions[block].push_back(id);
                if (instruction.opcode == IrOpcode::Jump || instruction.opcode == IrOpcode::JumpIfFalse)
                {
                    predecessors[instruction.target - function.firstBlock].push_back(block);
                }
                if (instruction.result == kInvalidIrRegister ||
                    (program.registerType(instruction.result) != ValueType::Reference &&
                     program.registerType(instruction.result) != ValueType::ContainerCursor))
                {
                    continue;
                }
                // Reference values are storage locators. Retain the root value,
                // not just the locator, including through moves/field paths.
                switch (instruction.opcode)
                {
                case IrOpcode::ContainerCursorBegin:
                    if (instruction.immediate != static_cast<std::int64_t>(ContainerIterationMode::Snapshot))
                    {
                        referents[referenceIndex[instruction.result - function.firstRegister]].push_back(
                            instruction.first);
                    }
                    break;
                case IrOpcode::MakeReference:
                case IrOpcode::ReferenceStructField:
                case IrOpcode::ReferenceArrayElement:
                case IrOpcode::ReferenceContainerElement:
                case IrOpcode::ContainerCursorReference:
                case IrOpcode::Move:
                case IrOpcode::LoadStructField:
                    if (instruction.first != kInvalidIrRegister)
                    {
                        referents[referenceIndex[instruction.result - function.firstRegister]].push_back(
                            instruction.first);
                    }
                    break;
                default:
                    return fail(DiagnosticCode::UnprovenSuspensionReference,
                                instruction.range,
                                "unproven reference origin in a suspending frame");
                }
            }
        }

        std::vector<std::uint64_t> incoming;
        if (words != 0 && function.blockCount > incoming.max_size() / words)
        {
            throw std::length_error("suspension liveness state exceeds container size");
        }
        incoming.resize(static_cast<std::size_t>(words * function.blockCount), 0);
        const auto incomingState = [&](std::uint32_t block)
        {
            return LiveSetView(
                std::span(incoming).subspan(static_cast<std::size_t>(block * words), static_cast<std::size_t>(words)));
        };
        // At most one pending visit per block; wrapping indices never grow.
        std::vector<std::uint32_t> work(function.blockCount);
        std::vector<bool> queued(function.blockCount, true);
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(function.range);
            }
            work[block] = block;
        }
        std::size_t head = 0;
        std::size_t tail = 0;
        std::size_t pending = work.size();
        std::vector<std::uint64_t> liveWords(static_cast<std::size_t>(words), 0);
        LiveSetView live(liveWords);
        std::uint64_t remainingWork = std::uint64_t{64} * 1024U * 1024U;
        const auto branch = [&](const IrInstruction& instruction)
        {
            if (instruction.opcode == IrOpcode::Jump || instruction.opcode == IrOpcode::JumpIfFalse)
            {
                return live.merge(incomingState(instruction.target - function.firstBlock), cancellation) !=
                       LiveMergeResult::Cancelled;
            }
            return true;
        };
        while (pending != 0)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(function.range);
            }
            const auto block = work[head];
            if (++head == work.size())
            {
                head = 0;
            }
            --pending;
            queued[block] = false;
            const auto cost = instructions[block].size() + words * (predecessors[block].size() + 1);
            if (cost > remainingWork)
            {
                return fail(DiagnosticCode::SuspensionAnalysisLimitExceeded,
                            function.range,
                            "suspension liveness exceeds its work budget");
            }
            remainingWork -= cost;
            live.clear();
            for (auto it = instructions[block].rbegin(); it != instructions[block].rend(); ++it)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(function.range);
                }
                const auto& instruction = program.instruction(*it);
                if (!branch(instruction) || !transfer(program, function, instruction, live, cancellation))
                {
                    return verificationCancelled(instruction.range);
                }
            }
            switch (incomingState(block).merge(live, cancellation))
            {
            case LiveMergeResult::Cancelled:
                return verificationCancelled(function.range);
            case LiveMergeResult::Unchanged:
                break;
            case LiveMergeResult::Changed:
                for (const auto predecessor : predecessors[block])
                {
                    if (cancellation.poll())
                    {
                        return verificationCancelled(function.range);
                    }
                    if (queued[predecessor])
                    {
                        continue;
                    }
                    queued[predecessor] = true;
                    work[tail] = predecessor;
                    if (++tail == work.size())
                    {
                        tail = 0;
                    }
                    ++pending;
                }
                break;
            }
        }

        std::vector<IrRegister> roots;
        std::vector<IrRegister> kept;
        roots.reserve(references.size());
        std::vector<std::uint64_t> retainedWords(static_cast<std::size_t>(words), 0);
        LiveSetView retained(retainedWords);
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(function.range);
            }
            live.clear();
            for (auto it = instructions[block].rbegin(); it != instructions[block].rend(); ++it)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(function.range);
                }
                const auto& instruction = program.instruction(*it);
                if (!branch(instruction))
                {
                    return verificationCancelled(instruction.range);
                }
                const bool completedYield = instruction.opcode == IrOpcode::GeneratorYield;
                if (!completedYield && !transfer(program, function, instruction, live, cancellation))
                {
                    return verificationCancelled(instruction.range);
                }
                if (!isSuspensionOpcode(instruction.opcode))
                {
                    continue;
                }
                if (instruction.next == kInvalidIrInstructionId)
                {
                    return fail(
                        DiagnosticCode::InternalFailure, instruction.range, "suspension has no resume instruction");
                }
                retained.copyFrom(live);
                if (completedYield && !transfer(program, function, instruction, live, cancellation))
                {
                    return verificationCancelled(instruction.range);
                }
                if (instruction.opcode == IrOpcode::AwaitOperation)
                {
                    const auto& creation = program.instruction(creations[instruction.operation]);
                    for (std::uint32_t index = 0; index < creation.argumentCount; ++index)
                    {
                        if (cancellation.poll())
                        {
                            return verificationCancelled(instruction.range);
                        }
                        const auto reg = program.callArgument(creation.argumentOffset + index);
                        if (program.registerType(reg) == ValueType::Reference)
                        {
                            retained.set(reg - function.firstRegister);
                        }
                    }
                }
                roots.clear();
                for (const auto reg : references)
                {
                    if (cancellation.poll())
                    {
                        return verificationCancelled(instruction.range);
                    }
                    if (retained.test(reg - function.firstRegister))
                    {
                        roots.push_back(reg);
                    }
                }
                for (std::size_t index = 0; index < roots.size(); ++index)
                {
                    if (cancellation.poll())
                    {
                        return verificationCancelled(instruction.range);
                    }
                    for (const auto root : referents[referenceIndex[roots[index] - function.firstRegister]])
                    {
                        if (cancellation.poll())
                        {
                            return verificationCancelled(instruction.range);
                        }
                        const std::uint32_t local = root - function.firstRegister;
                        if (retained.test(local))
                        {
                            continue;
                        }
                        retained.set(local);
                        if (referenceIndex[local] != std::numeric_limits<std::uint32_t>::max())
                        {
                            roots.push_back(root);
                        }
                    }
                }
                if (instruction.opcode == IrOpcode::GeneratorYield &&
                    std::ranges::any_of(roots,
                                        [&](IrRegister reg)
                                        {
                                            return program.registerType(reg) == ValueType::Reference;
                                        }))
                {
                    return fail(DiagnosticCode::ReferenceAcrossGeneratorYield,
                                instruction.range,
                                "a reference cannot remain live across generator yield");
                }
                kept.clear();
                if (!retained.appendRegisters(kept, function.firstRegister, cancellation))
                {
                    return verificationCancelled(instruction.range);
                }
                const IrSuspension suspension{.owner = owner, .instruction = *it, .resume = instruction.next};
                if (auto result = emit(suspension, kept, owned[owner]); !result)
                {
                    return result;
                }
            }
        }
    }
    return {};
}
}

Result buildSuspensionMetadata(TypedProgram& program, std::stop_token stop)
{
    VerificationCancellation cancellation(stop);
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (program.suspensionCount() != 0)
    {
        return fail(DiagnosticCode::InternalFailure, {}, "suspension metadata already exists");
    }
    auto checked = verifyReferenceArguments(program, stop);
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (!checked)
    {
        return checked;
    }
    auto result = analyze(
        program,
        [&](IrSuspension suspension, std::span<const IrRegister> live, std::span<const IrOperationId> cleanup) -> Result
        {
            if (static_cast<std::uint64_t>(program.suspensionRegisterCount()) + live.size() >
                    std::numeric_limits<std::uint32_t>::max() ||
                static_cast<std::uint64_t>(program.suspensionCleanupCount()) + cleanup.size() >
                    std::numeric_limits<std::uint32_t>::max())
            {
                return fail(DiagnosticCode::SuspensionMetadataLimitExceeded,
                            {},
                            "suspension metadata exceeds its encoding limit");
            }
            program.addSuspension(suspension, live, cleanup);
            return {};
        },
        cancellation);
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    return result;
}

Result verifySuspensionMetadata(const TypedProgram& program, std::stop_token stop)
{
    VerificationCancellation cancellation(stop);
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (!program.requiresConcurrency())
    {
        return {};
    }
    std::size_t index = 0;
    std::size_t liveOffset = 0;
    std::size_t cleanupOffset = 0;
    auto result = analyze(
        program,
        [&](IrSuspension expected, std::span<const IrRegister> live, std::span<const IrOperationId> cleanup) -> Result
        {
            const auto range = program.instruction(expected.instruction).range;
            if (index >= program.suspensionCount())
            {
                return fail(DiagnosticCode::InternalFailure, range, "missing suspension metadata");
            }
            const auto& record = program.suspension(index++);
            if (record.owner != expected.owner || record.instruction != expected.instruction ||
                record.resume != expected.resume || record.liveOffset != liveOffset ||
                record.liveCount != live.size() || record.cleanupOffset != cleanupOffset ||
                record.cleanupCount != cleanup.size() || liveOffset + live.size() > program.suspensionRegisterCount() ||
                cleanupOffset + cleanup.size() > program.suspensionCleanupCount())
            {
                return fail(DiagnosticCode::InternalFailure, range, "invalid suspension frame or resume metadata");
            }
            for (const auto reg : live)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(range);
                }
                if (program.suspensionRegister(liveOffset++) != reg)
                {
                    return fail(DiagnosticCode::InternalFailure, range, "invalid suspension live register set");
                }
            }
            for (const auto operation : cleanup)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(range);
                }
                if (program.suspensionCleanup(cleanupOffset++) != operation)
                {
                    return fail(DiagnosticCode::InternalFailure, range, "invalid suspension cleanup set");
                }
            }
            return {};
        },
        cancellation);
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (!result)
    {
        return result;
    }
    if (index != program.suspensionCount() || liveOffset != program.suspensionRegisterCount() ||
        cleanupOffset != program.suspensionCleanupCount())
    {
        return fail(DiagnosticCode::InternalFailure, {}, "unowned suspension metadata");
    }
    return {};
}
}
