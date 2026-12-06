#pragma once

#include "Compiler/TypedIR.h"
#include "Compiler/HostExecution.h"
#include "Cpp/FixedArrayLiteralPlan.h"

#include <algorithm>
#include <memory_resource>
#include <span>
#include <stop_token>
#include <vector>

namespace litrity::cpp_detail
{

// Index typed continuations once. Proven small acyclic calls retain a bounded
// native C++ path; recursive calls, large frames and generators use explicit storage.
class ExecutionPlan
{
public:
    enum class TaskStateKind : std::uint8_t
    {
        Borrowed,
        Independent,
        Adaptive
    };

    static constexpr std::uint32_t kMaximumDirectRegisters = 64;
    static constexpr std::uint8_t kMaximumDirectDepth = 4;

    explicit ExecutionPlan(std::pmr::memory_resource* resource)
        : operationOffsets_(resource)
        , operations_(resource)
        , suspensionOffsets_(resource)
        , suspensions_(resource)
        , framed_(resource)
        , resumeOffsets_(resource)
        , resumes_(resource)
        , operationUses_(resource)
    {
    }

    [[nodiscard]] bool prepare(const TypedProgram& program, const std::stop_token& stop)
    {
        const auto functions = program.functionCount();
        operationUses_.resize(program.operationCount());

        struct DirectCall
        {
            std::uint32_t registers = 0;
            std::uint32_t localRegisters = 0;
            std::uint8_t depth = 0;
            bool forbidden = false;
            bool worker = false;
        };

        auto* resource = operations_.get_allocator().resource();
        std::pmr::vector<DirectCall> direct(functions, resource);
        std::pmr::vector<std::size_t> callOffsets(resource);
        std::pmr::vector<IrFunctionId> callees(resource);
        callOffsets.reserve(functions + 1);
        // Bound both native nesting and scalar scratch along every direct chain.
        // Recursion, larger frames and any suspension retain explicit storage.
        FixedArrayLiteralPlan literals;
        for (IrFunctionId function = 0; function < functions; ++function)
        {
            callOffsets.push_back(callees.size());
            const auto& body = program.function(function);
            if (!literals.prepare(program, function, stop, true))
            {
                return false;
            }
            // Only scratch actually removed by the emitter is discounted. The
            // original register count still defines logical admission/work.
            direct[function].localRegisters = body.registerCount - literals.count();
            direct[function].forbidden |=
                body.kind != FunctionKind::Ordinary || direct[function].localRegisters > kMaximumDirectRegisters;
            for (std::uint32_t block = 0; block < body.blockCount; ++block)
            {
                const auto& source = program.block(body.firstBlock + block);
                if (!source.reachable)
                {
                    continue;
                }
                for (auto instruction = source.firstInstruction; instruction != kInvalidIrInstructionId;
                     instruction = program.instruction(instruction).next)
                {
                    if (stop.stop_requested())
                    {
                        return false;
                    }
                    const auto& value = program.instruction(instruction);
                    switch (value.opcode)
                    {
                    case IrOpcode::CreateOperation:
                        if (isBlockingHostFunction(program, value.callee))
                        {
                            operationUses_[value.operation] |= kScheduledCreation;
                            direct[value.callee].worker = true;
                            independentTasks_ = true;
                        }
                        break;
                    case IrOpcode::SpawnOperation:
                        operationUses_[value.operation] |= kScheduledCreation;
                        direct[value.callee].worker = true;
                        independentTasks_ = true;
                        break;
                    case IrOpcode::AwaitOperation:
                        operationUses_[value.operation] |= kDirectConsumer;
                        break;
                    case IrOpcode::AwaitAll:
                        for (std::uint32_t index = 0; index < value.argumentCount; ++index)
                        {
                            if (stop.stop_requested())
                            {
                                return false;
                            }
                            operationUses_[program.operationArgument(value.argumentOffset + index)] |= kWorkerConsumer;
                            direct[program.operation(program.operationArgument(value.argumentOffset + index)).callee]
                                .worker = true;
                        }
                        independentTasks_ = true;
                        break;
                    default:
                        break;
                    }
                    direct[function].forbidden |=
                        value.opcode == IrOpcode::GeneratorCreate ||
                        (value.opcode >= IrOpcode::CreateOperation && value.opcode <= IrOpcode::YieldTask) ||
                        value.opcode == IrOpcode::OperationScopeEnd;
                    if (value.opcode == IrOpcode::CreateOperation || value.opcode == IrOpcode::SpawnOperation)
                    {
                        direct[value.callee].forbidden = true;
                    }
                    if (value.opcode == IrOpcode::Call)
                    {
                        callees.push_back(value.callee);
                    }
                }
            }
        }
        callOffsets.push_back(callees.size());
        for (std::uint8_t pass = 0; pass < kMaximumDirectDepth; ++pass)
        {
            bool changed = false;
            for (IrFunctionId function = 0; function < functions; ++function)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                auto& selected = direct[function];
                if (selected.forbidden || selected.depth != 0)
                {
                    continue;
                }
                std::uint8_t depth = 0;
                std::uint32_t registers = 0;
                bool bounded = true;
                for (auto index = callOffsets[function]; index < callOffsets[function + 1]; ++index)
                {
                    const auto& callee = direct[callees[index]];
                    if (callee.depth == 0)
                    {
                        bounded = false;
                        break;
                    }
                    depth = std::max(depth, callee.depth);
                    registers = std::max(registers, callee.registers);
                }
                if (bounded && depth < kMaximumDirectDepth &&
                    selected.localRegisters <= kMaximumDirectRegisters - registers)
                {
                    selected.depth = depth + 1;
                    selected.registers = registers + selected.localRegisters;
                    changed = true;
                }
            }
            if (!changed)
            {
                break;
            }
        }
        for (const auto& candidate : direct)
        {
            hasFrames_ |= candidate.depth == 0;
        }
        if (!hasFrames_)
        {
            return true;
        }
        framed_.resize(functions);
        for (IrFunctionId function = 0; function < functions; ++function)
        {
            framed_[function] =
                static_cast<std::uint8_t>(direct[function].depth == 0) | (direct[function].worker ? kWorkerEntry : 0);
        }
        resumeOffsets_.reserve(functions + 1);
        for (IrFunctionId function = 0; function < functions; ++function)
        {
            resumeOffsets_.push_back(resumes_.size());
            if (!framed_[function])
            {
                continue;
            }
            const auto& body = program.function(function);
            for (std::uint32_t block = 0; block < body.blockCount; ++block)
            {
                const auto& source = program.block(body.firstBlock + block);
                if (!source.reachable)
                {
                    continue;
                }
                for (auto id = source.firstInstruction; id != kInvalidIrInstructionId;
                     id = program.instruction(id).next)
                {
                    if (stop.stop_requested())
                    {
                        return false;
                    }
                    const auto& instruction = program.instruction(id);
                    if (instruction.opcode == IrOpcode::Call && framed_[instruction.callee] != 0)
                    {
                        framed_[function] |= kOwnsCallFrame;
                    }
                    if (instruction.opcode == IrOpcode::GeneratorYield ||
                        instruction.opcode == IrOpcode::GeneratorNext || instruction.opcode == IrOpcode::YieldTask ||
                        (instruction.opcode == IrOpcode::Call && framed_[instruction.callee]))
                    {
                        resumes_.push_back(resumeKey(instruction.next, false));
                    }
                    if (instruction.opcode == IrOpcode::AwaitOperation || instruction.opcode == IrOpcode::AwaitAll)
                    {
                        resumes_.push_back(resumeKey(id, true));
                    }
                }
            }
        }
        resumeOffsets_.push_back(resumes_.size());
        for (IrFunctionId function = 0; function < functions; ++function)
        {
            std::ranges::sort(std::span(resumes_).subspan(resumeOffsets_[function],
                                                          resumeOffsets_[function + 1] - resumeOffsets_[function]));
        }
        if (program.operationCount() == 0 && program.suspensionCount() == 0)
        {
            return true;
        }
        operationOffsets_.resize(functions + 1);
        suspensionOffsets_.resize(functions + 1);
        for (std::size_t index = 0; index < program.operationCount(); ++index)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            ++operationOffsets_[program.operation(static_cast<IrOperationId>(index)).owner + 1];
        }
        for (std::size_t index = 0; index < program.suspensionCount(); ++index)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            ++suspensionOffsets_[program.suspension(index).owner + 1];
        }
        for (std::size_t index = 1; index <= functions; ++index)
        {
            operationOffsets_[index] += operationOffsets_[index - 1];
            suspensionOffsets_[index] += suspensionOffsets_[index - 1];
        }
        std::pmr::vector<std::size_t> cursor(operationOffsets_, resource);
        operations_.resize(program.operationCount());
        for (IrOperationId index = 0; index < program.operationCount(); ++index)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            operations_[cursor[program.operation(index).owner]++] = index;
        }
        cursor.assign(suspensionOffsets_.begin(), suspensionOffsets_.end());
        suspensions_.resize(suspensionOffsets_.back());
        for (std::size_t index = 0; index < program.suspensionCount(); ++index)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto& suspension = program.suspension(index);
            suspensions_[cursor[suspension.owner]++] = index;
        }
        for (IrFunctionId function = 0; function < functions; ++function)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            auto values = std::span(suspensions_)
                              .subspan(suspensionOffsets_[function],
                                       suspensionOffsets_[function + 1] - suspensionOffsets_[function]);
            std::ranges::sort(values,
                              [&](std::size_t left, std::size_t right)
                              {
                                  return program.suspension(left).instruction < program.suspension(right).instruction;
                              });
        }
        return true;
    }

    [[nodiscard]] bool framed(IrFunctionId function) const noexcept
    {
        return hasFrames_ && framed_[function] != 0;
    }

    [[nodiscard]] bool ownsCallFrame(IrFunctionId function) const noexcept
    {
        return hasFrames_ && (framed_[function] & kOwnsCallFrame) != 0;
    }

    [[nodiscard]] bool hasFrames() const noexcept
    {
        return hasFrames_;
    }

    [[nodiscard]] bool hasIndependentTasks() const noexcept
    {
        return independentTasks_;
    }

    [[nodiscard]] bool preparesWorker(IrFunctionId function) const noexcept
    {
        return hasFrames_ && (framed_[function] & kWorkerEntry) != 0;
    }

    [[nodiscard]] TaskStateKind taskState(IrOperationId operation) const noexcept
    {
        const auto uses = operationUses_[operation];
        if ((uses & kScheduledCreation) != 0 || uses == kWorkerConsumer)
        {
            return TaskStateKind::Independent;
        }
        return (uses & kWorkerConsumer) != 0 ? TaskStateKind::Adaptive : TaskStateKind::Borrowed;
    }

    [[nodiscard]] std::span<const std::uint64_t> resumes(IrFunctionId function) const noexcept
    {
        return std::span(resumes_).subspan(resumeOffsets_[function],
                                           resumeOffsets_[function + 1] - resumeOffsets_[function]);
    }

    [[nodiscard]] std::uint32_t
    resumeIndex(IrFunctionId function, IrInstructionId instruction, bool retry) const noexcept
    {
        const auto entries = resumes(function);
        const auto key = resumeKey(instruction, retry);
        const auto found = std::lower_bound(entries.begin(), entries.end(), key);
        return found != entries.end() && *found == key ? static_cast<std::uint32_t>(found - entries.begin())
                                                       : kInvalidIrInstructionId;
    }

    [[nodiscard]] std::span<const IrOperationId> operations(IrFunctionId function) const noexcept
    {
        return operationOffsets_.empty() ? std::span<const IrOperationId>{}
                                         : std::span(operations_)
                                               .subspan(operationOffsets_[function],
                                                        operationOffsets_[function + 1] - operationOffsets_[function]);
    }

    [[nodiscard]] std::span<const std::size_t> suspensions(IrFunctionId function) const noexcept
    {
        return suspensionOffsets_.empty()
                   ? std::span<const std::size_t>{}
                   : std::span(suspensions_)
                         .subspan(suspensionOffsets_[function],
                                  suspensionOffsets_[function + 1] - suspensionOffsets_[function]);
    }

    [[nodiscard]] const IrSuspension*
    find(const TypedProgram& program, IrFunctionId function, IrInstructionId instruction) const noexcept
    {
        const auto values = suspensions(function);
        const auto found = std::lower_bound(values.begin(),
                                            values.end(),
                                            instruction,
                                            [&](std::size_t index, IrInstructionId value)
                                            {
                                                return program.suspension(index).instruction < value;
                                            });
        return found != values.end() && program.suspension(*found).instruction == instruction
                   ? &program.suspension(*found)
                   : nullptr;
    }

private:
    static constexpr std::uint8_t kOwnsCallFrame = 2;
    static constexpr std::uint8_t kWorkerEntry = 4;
    static constexpr std::uint8_t kDirectConsumer = 1;
    static constexpr std::uint8_t kWorkerConsumer = 2;
    static constexpr std::uint8_t kScheduledCreation = 4;
    std::pmr::vector<std::size_t> operationOffsets_;
    std::pmr::vector<IrOperationId> operations_;
    std::pmr::vector<std::size_t> suspensionOffsets_;
    std::pmr::vector<std::size_t> suspensions_;
    std::pmr::vector<std::uint8_t> framed_;
    std::pmr::vector<std::size_t> resumeOffsets_;
    std::pmr::vector<std::uint64_t> resumes_;
    std::pmr::vector<std::uint8_t> operationUses_;
    bool hasFrames_ = false;
    bool independentTasks_ = false;

    [[nodiscard]] static constexpr std::uint64_t resumeKey(IrInstructionId instruction, bool retry) noexcept
    {
        return static_cast<std::uint64_t>(instruction) * 2 + retry;
    }
};

}
