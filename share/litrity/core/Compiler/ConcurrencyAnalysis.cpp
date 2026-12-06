#include "Compiler/ConcurrencyAnalysis.h"
#include "Compiler/HostExecution.h"
#include "Compiler/VerificationCancellation.h"

#include <algorithm>
#include <span>
#include <stdexcept>
#include <vector>
#include <cstdint>
#include <limits>

namespace litrity::detail
{
namespace
{
using Result = std::expected<void, TypedIRVerificationError>;

Result fail(DiagnosticCode code, SourceRange range, std::string message)
{
    return std::unexpected(
        TypedIRVerificationError{range, std::move(message), TypedIRVerificationErrorKind::InvalidIr, code});
}

bool fits(std::uint32_t offset, std::uint32_t count, std::size_t size) noexcept
{
    return static_cast<std::uint64_t>(offset) + count <= size;
}

IrTypeMetadata returnType(const IrFunction& function)
{
    return {.type = function.returnType,
            .enumType = function.returnEnumType,
            .structType = function.returnStructType,
            .arrayType = function.returnArrayType,
            .containerType = function.returnContainerType};
}

IrTypeMetadata registerType(const TypedProgram& program, IrRegister reg)
{
    if (reg >= program.registerCount())
    {
        return {};
    }
    return program.registerMetadata(reg);
}

bool resultMatches(const TypedProgram& program, IrRegister reg, IrTypeMetadata type)
{
    return type.type == ValueType::Void ? reg == kInvalidIrRegister : registerType(program, reg) == type;
}

std::expected<bool, TypedIRVerificationError>
hasReferences(const TypedProgram& program, const IrFunction& function, VerificationCancellation& cancellation)
{
    if (!fits(function.parameterOffset, function.parameterCount, program.parameterRegisterCount()))
    {
        return true;
    }
    for (std::uint32_t index = 0; index < function.parameterCount; ++index)
    {
        if (cancellation.poll())
        {
            return verificationCancelled(function.range);
        }
        const auto reg = program.parameterRegister(function.parameterOffset + index);
        if (reg >= program.registerCount() || program.registerType(reg) == ValueType::Reference)
        {
            return true;
        }
    }
    return false;
}
}

Result verifyConcurrencyInstruction(const TypedProgram& program,
                                    IrFunctionId owner,
                                    const IrInstruction& instruction,
                                    VerificationCancellation& cancellation)
{
    const auto& function = program.function(owner);
    const auto invalid = [&]()
    {
        return fail(DiagnosticCode::InternalFailure, instruction.range, "invalid concurrency instruction contract");
    };
    if (instruction.opcode == IrOpcode::Call)
    {
        const auto& callee = program.function(instruction.callee);
        if (callee.kind != FunctionKind::Ordinary || callee.isEntry || callee.isInitializer)
        {
            return fail(DiagnosticCode::InvalidDirectCallKind,
                        instruction.range,
                        "ordinary calls cannot invoke async, generator, entry or initializer functions");
        }
    }
    const bool concurrency =
        instruction.opcode >= IrOpcode::CreateOperation && instruction.opcode <= IrOpcode::OperationScopeEnd;
    if (!concurrency)
    {
        return instruction.operation == kInvalidIrOperationId ? Result{} : invalid();
    }

    if (instruction.second != kInvalidIrRegister || instruction.third != kInvalidIrRegister ||
        instruction.target != kInvalidIrBlockId || instruction.global != kInvalidIrGlobalId ||
        instruction.stringConstant != kInvalidIrStringId || instruction.enumType != kInvalidIrEnumId ||
        instruction.structType != kInvalidIrStructId || instruction.arrayType != kInvalidIrArrayId ||
        instruction.containerType != kInvalidIrContainerId || instruction.referenceType != kInvalidIrReferenceId ||
        instruction.immediate != 0 || instruction.unsignedImmediate != 0 || instruction.floatImmediate != 0 ||
        instruction.fieldIndex != 0)
    {
        return invalid();
    }
    const bool creates = instruction.opcode == IrOpcode::CreateOperation ||
                         instruction.opcode == IrOpcode::SpawnOperation ||
                         instruction.opcode == IrOpcode::GeneratorCreate;
    if (!creates && instruction.callee != kInvalidIrFunctionId)
    {
        return invalid();
    }
    if (!creates && instruction.opcode != IrOpcode::AwaitAll &&
        (instruction.argumentCount != 0 || instruction.argumentOffset != 0))
    {
        return invalid();
    }
    if (instruction.opcode != IrOpcode::GeneratorNext && instruction.opcode != IrOpcode::GeneratorYield &&
        instruction.first != kInvalidIrRegister)
    {
        return invalid();
    }

    switch (instruction.opcode)
    {
    case IrOpcode::CreateOperation:
    case IrOpcode::SpawnOperation:
    case IrOpcode::AwaitOperation:
    case IrOpcode::AwaitAll:
    case IrOpcode::YieldTask:
        if (function.kind != FunctionKind::Async && !function.isEntry)
        {
            return fail(DiagnosticCode::AsyncOperationOutsideAsyncContext,
                        instruction.range,
                        "concurrency operation requires async or executable main context");
        }
        break;
    default:
        break;
    }

    if (instruction.opcode == IrOpcode::YieldTask || instruction.opcode == IrOpcode::GeneratorYield)
    {
        if (instruction.operation != kInvalidIrOperationId || instruction.result != kInvalidIrRegister ||
            instruction.argumentCount != 0)
        {
            return invalid();
        }
        if (instruction.opcode == IrOpcode::YieldTask)
        {
            return instruction.first == kInvalidIrRegister ? Result{} : invalid();
        }
        if (function.kind != FunctionKind::Generator ||
            !resultMatches(program, instruction.first, returnType(function)))
        {
            return invalid();
        }
        return {};
    }

    if (instruction.opcode == IrOpcode::AwaitAll)
    {
        if (instruction.operation != kInvalidIrOperationId || instruction.argumentCount < 2 ||
            !fits(instruction.argumentOffset, instruction.argumentCount, program.operationArgumentCount()))
        {
            return invalid();
        }
        IrTypeMetadata element;
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(instruction.range);
            }
            const auto operation = program.operationArgument(instruction.argumentOffset + index);
            if (operation >= program.operationCount())
            {
                return invalid();
            }
            const auto& pending = program.operation(operation);
            if (pending.owner != owner || pending.callee >= program.functionCount())
            {
                return invalid();
            }
            const auto& callee = program.function(pending.callee);
            if (callee.kind == FunctionKind::Generator)
            {
                return fail(DiagnosticCode::InvalidAllOperation,
                            instruction.range,
                            "all cannot consume a generator or borrowed operation");
            }
            auto references = hasReferences(program, callee, cancellation);
            if (!references)
            {
                return std::unexpected(std::move(references.error()));
            }
            if (*references)
            {
                return fail(DiagnosticCode::InvalidAllOperation,
                            instruction.range,
                            "all cannot consume a generator or borrowed operation");
            }
            const auto type = returnType(callee);
            if (index == 0)
            {
                element = type;
            }
            else if (type != element)
            {
                return fail(
                    DiagnosticCode::AllResultTypeMismatch, instruction.range, "all requires homogeneous result types");
            }
        }
        if (element.type == ValueType::Void)
        {
            return instruction.result == kInvalidIrRegister ? Result{} : invalid();
        }
        const auto result = registerType(program, instruction.result);
        if (result.type != ValueType::DynamicArray || result.arrayType >= program.arrayTypeCount() ||
            program.arrayType(result.arrayType).element != element)
        {
            return invalid();
        }
        return {};
    }

    if (instruction.operation >= program.operationCount())
    {
        return invalid();
    }
    const auto& operation = program.operation(instruction.operation);
    if (operation.owner != owner || operation.callee >= program.functionCount())
    {
        return invalid();
    }
    const auto& callee = program.function(operation.callee);
    switch (instruction.opcode)
    {
    case IrOpcode::CreateOperation:
    case IrOpcode::SpawnOperation:
    case IrOpcode::GeneratorCreate:
        if (instruction.callee != operation.callee || instruction.result != kInvalidIrRegister || callee.isEntry ||
            callee.isInitializer ||
            !fits(callee.parameterOffset, callee.parameterCount, program.parameterRegisterCount()) ||
            instruction.argumentCount != callee.parameterCount ||
            !fits(instruction.argumentOffset, instruction.argumentCount, program.callArgumentCount()))
        {
            return invalid();
        }
        if (instruction.opcode == IrOpcode::CreateOperation && callee.kind != FunctionKind::Async)
        {
            return invalid();
        }
        if ((instruction.opcode == IrOpcode::GeneratorCreate) != (callee.kind == FunctionKind::Generator))
        {
            return invalid();
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(instruction.range);
            }
            const auto argument = program.callArgument(instruction.argumentOffset + index);
            const auto parameter = program.parameterRegister(callee.parameterOffset + index);
            if (argument < function.firstRegister ||
                argument >= static_cast<std::uint64_t>(function.firstRegister) + function.registerCount ||
                parameter >= program.registerCount() ||
                registerType(program, argument) != registerType(program, parameter))
            {
                return invalid();
            }
            if (instruction.opcode != IrOpcode::CreateOperation &&
                program.registerType(argument) == ValueType::Reference)
            {
                return fail(DiagnosticCode::OperationReferenceTransferForbidden,
                            instruction.range,
                            "spawn and generator boundaries cannot transfer references");
            }
        }
        if (instruction.opcode == IrOpcode::CreateOperation)
        {
            auto references = hasReferences(program, callee, cancellation);
            if (!references)
            {
                return std::unexpected(std::move(references.error()));
            }
            if (!*references)
            {
                return {};
            }
            if (instruction.next >= program.instructionCount())
            {
                return invalid();
            }
            const auto& next = program.instruction(instruction.next);
            if (next.opcode != IrOpcode::AwaitOperation || next.operation != instruction.operation)
            {
                return fail(DiagnosticCode::BorrowedOperationRequiresDirectAwait,
                            instruction.range,
                            "borrowed operation requires an immediate direct await");
            }
            std::vector<IrRegister> exclusive;
            for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(instruction.range);
                }
                const auto reg = program.callArgument(instruction.argumentOffset + index);
                if (program.registerType(reg) == ValueType::Reference &&
                    !program.referenceType(program.registerReferenceType(reg)).readOnly)
                {
                    exclusive.push_back(reg);
                }
            }
            std::sort(exclusive.begin(), exclusive.end());
            if (cancellation.requested())
            {
                return verificationCancelled(instruction.range);
            }
            if (std::adjacent_find(exclusive.begin(), exclusive.end()) != exclusive.end())
            {
                return fail(DiagnosticCode::MutableBorrowNotExclusive,
                            instruction.range,
                            "mutable async borrow must be exclusive");
            }
        }
        return {};
    case IrOpcode::AwaitOperation:
        return callee.kind != FunctionKind::Generator && resultMatches(program, instruction.result, returnType(callee))
                   ? Result{}
                   : invalid();
    case IrOpcode::GeneratorNext:
    {
        if (callee.kind != FunctionKind::Generator ||
            registerType(program, instruction.result).type != ValueType::Bool ||
            !resultMatches(program, instruction.first, returnType(callee)) || instruction.result == instruction.first ||
            instruction.next >= program.instructionCount())
        {
            return invalid();
        }
        const auto& branch = program.instruction(instruction.next);
        if (branch.opcode != IrOpcode::JumpIfFalse || branch.first != instruction.result)
        {
            return fail(DiagnosticCode::InternalFailure,
                        instruction.range,
                        "generator next must branch on element availability immediately");
        }
        return {};
    }
    case IrOpcode::GeneratorClose:
        if (callee.kind != FunctionKind::Generator)
        {
            return invalid();
        }
        [[fallthrough]];
    case IrOpcode::OperationScopeEnd:
        return instruction.result == kInvalidIrRegister ? Result{} : invalid();
    default:
        return invalid();
    }
}

namespace
{
// Bit sets retain all possible incoming ownership states. No path may consume
// an absent/already-consumed handle or overwrite a live operation in a loop.
constexpr std::uint8_t kAbsent = 1;
constexpr std::uint8_t kCold = 2;
constexpr std::uint8_t kScheduled = 4;
constexpr std::uint8_t kGenerator = 8;
constexpr std::uint8_t kConsumed = 16;
constexpr std::uint8_t kActive = kCold | kScheduled | kGenerator;

Result verifyOwnership(const TypedProgram& program, IrFunctionId owner, VerificationCancellation& cancellation)
{
    const auto& function = program.function(owner);
    std::vector<IrOperationId> locals;
    std::vector<std::uint32_t> localIndex(program.operationCount(), std::numeric_limits<std::uint32_t>::max());
    for (IrOperationId id = 0; id < program.operationCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled(function.range);
        }
        if (program.operation(id).owner == owner)
        {
            localIndex[id] = static_cast<std::uint32_t>(locals.size());
            locals.push_back(id);
        }
    }
    if (locals.empty())
    {
        return {};
    }
    if (static_cast<std::uint64_t>(function.blockCount) * locals.size() > std::uint64_t{16} * 1024U * 1024U)
    {
        return fail(DiagnosticCode::ConcurrencyAnalysisLimitExceeded,
                    function.range,
                    "concurrency ownership analysis exceeds its state budget");
    }
    const auto stateSize = locals.size();
    std::vector<std::uint8_t> incoming;
    if (function.blockCount > incoming.max_size() / stateSize)
    {
        throw std::length_error("concurrency ownership state exceeds container size");
    }
    incoming.resize(function.blockCount * stateSize, 0);
    std::vector<std::uint8_t> state(stateSize);
    std::vector<bool> queued(function.blockCount, false), seen(function.blockCount, false);
    std::vector<IrBlockId> work(function.blockCount);
    std::size_t head = 0;
    std::size_t tail = 0;
    std::size_t pending = 0;
    const auto incomingState = [&](std::size_t block)
    {
        return std::span(incoming).subspan(block * stateSize, stateSize);
    };
    const auto enqueue = [&](IrBlockId block)
    {
        const std::uint32_t local = block - function.firstBlock;
        if (queued[local])
        {
            return;
        }
        work[tail] = block;
        if (++tail == work.size())
        {
            tail = 0;
        }
        ++pending;
        queued[local] = true;
    };
    const std::uint32_t entry = function.entryBlock - function.firstBlock;
    const auto entryState = incomingState(entry);
    std::fill(entryState.begin(), entryState.end(), kAbsent);
    seen[entry] = true;
    enqueue(function.entryBlock);
    const auto merge = [&](IrBlockId block)
    {
        const std::uint32_t index = block - function.firstBlock;
        const auto target = incomingState(index);
        bool changed = !seen[index];
        seen[index] = true;
        const auto mergeItems = [&](std::size_t begin, std::size_t end)
        {
            for (auto item = begin; item < end; ++item)
            {
                const auto joined = static_cast<std::uint8_t>(target[item] | state[item]);
                changed |= target[item] != joined;
                target[item] = joined;
            }
        };
        if (!cancellation.possible())
        {
            mergeItems(0, stateSize);
        }
        else
        {
            for (std::size_t begin = 0; begin < stateSize;)
            {
                const auto end = begin + std::min<std::size_t>(std::size_t{1024}, stateSize - begin);
                if (cancellation.pollBatch(static_cast<std::uint32_t>(end - begin)))
                {
                    return false;
                }
                mergeItems(begin, end);
                begin = end;
            }
        }
        if (changed)
        {
            enqueue(block);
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
        queued[block - function.firstBlock] = false;
        const auto source = incomingState(block - function.firstBlock);
        std::copy(source.begin(), source.end(), state.begin());
        const auto consume = [&](IrOperationId operation, SourceRange range) -> Result
        {
            auto& value = state[localIndex[operation]];
            if (value != kCold && value != kScheduled)
            {
                return fail(DiagnosticCode::OperationPathConsumptionMismatch,
                            range,
                            "operation must be consumed exactly once on every path");
            }
            value = kConsumed;
            return {};
        };
        for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
             id = program.instruction(id).next)
        {
            if (cancellation.poll())
            {
                return verificationCancelled(function.range);
            }
            const auto& instruction = program.instruction(id);
            const auto index = instruction.operation == kInvalidIrOperationId
                                   ? std::numeric_limits<std::uint32_t>::max()
                                   : localIndex[instruction.operation];
            switch (instruction.opcode)
            {
            case IrOpcode::CreateOperation:
            case IrOpcode::SpawnOperation:
            case IrOpcode::GeneratorCreate:
                if (state[index] & kActive)
                {
                    return fail(DiagnosticCode::OperationOverwriteForbidden,
                                instruction.range,
                                "operation creation overwrites an unconsumed operation");
                }
                state[index] = instruction.opcode == IrOpcode::CreateOperation  ? kCold
                               : instruction.opcode == IrOpcode::SpawnOperation ? kScheduled
                                                                                : kGenerator;
                break;
            case IrOpcode::AwaitOperation:
                if (auto checked = consume(instruction.operation, instruction.range); !checked)
                {
                    return checked;
                }
                break;
            case IrOpcode::AwaitAll:
                for (std::uint32_t operand = 0; operand < instruction.argumentCount; ++operand)
                {
                    if (cancellation.poll())
                    {
                        return verificationCancelled(instruction.range);
                    }
                    if (auto checked =
                            consume(program.operationArgument(instruction.argumentOffset + operand), instruction.range);
                        !checked)
                    {
                        return checked;
                    }
                }
                break;
            case IrOpcode::GeneratorNext:
            case IrOpcode::GeneratorClose:
                if (state[index] != kGenerator)
                {
                    return fail(DiagnosticCode::InvalidGeneratorLifecycle,
                                instruction.range,
                                "generator is absent or already closed");
                }
                if (instruction.opcode == IrOpcode::GeneratorClose)
                {
                    state[index] = kConsumed;
                }
                break;
            case IrOpcode::OperationScopeEnd:
                if (state[index] & kActive)
                {
                    return fail(DiagnosticCode::UnconsumedOperationAtScopeEnd,
                                instruction.range,
                                "scope ends with an unconsumed operation");
                }
                break;
            case IrOpcode::Return:
                for (const auto value : state)
                {
                    if (cancellation.poll())
                    {
                        return verificationCancelled(instruction.range);
                    }
                    if (value & kActive)
                    {
                        return fail(DiagnosticCode::UnconsumedOperationAtReturn,
                                    instruction.range,
                                    "return leaves an unconsumed operation or unclosed generator");
                    }
                }
                break;
            case IrOpcode::Jump:
            case IrOpcode::JumpIfFalse:
                if (!merge(instruction.target))
                {
                    return verificationCancelled(instruction.range);
                }
                break;
            default:
                break;
            }
        }
    }
    return {};
}

Result verifyParallelEffects(const TypedProgram& program, VerificationCancellation& cancellation)
{
    for (IrFunctionId functionId = 0; functionId < program.functionCount(); ++functionId)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const auto& function = program.function(functionId);
        const bool blocking = isBlockingHostFunction(program, functionId);
        for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
        {
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(function.range);
                }
                const auto& instruction = program.instruction(id);
                if (instruction.opcode == IrOpcode::HostCall &&
                    program.hostBindings()[instruction.callee].executor == interop::HostExecutor::Blocking && !blocking)
                {
                    return fail(DiagnosticCode::InvalidBlockingHostCall,
                                instruction.range,
                                "Blocking host calls require an isolated cold async adapter");
                }
            }
        }
    }
    std::vector<bool> parallel(program.functionCount(), false);
    std::vector<IrFunctionId> pending;
    const auto visit = [&](IrFunctionId function)
    {
        if (!parallel[function])
        {
            parallel[function] = true;
            pending.push_back(function);
        }
    };
    // Source constants are folded and have no runtime global slot. Every
    // remaining global slot is mutable; link visibility cannot grant sharing.
    for (IrInstructionId id = 0; id < program.instructionCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const auto& instruction = program.instruction(id);
        if (instruction.opcode == IrOpcode::SpawnOperation)
        {
            visit(instruction.callee);
        }
        else if (instruction.opcode == IrOpcode::AwaitAll)
        {
            for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(instruction.range);
                }
                visit(program.operation(program.operationArgument(instruction.argumentOffset + index)).callee);
            }
        }
    }
    for (std::size_t next = 0; next < pending.size(); ++next)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const auto functionId = pending[next];
        const auto& function = program.function(functionId);
        for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
        {
            if (!program.block(block).reachable)
            {
                continue;
            }
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(function.range);
                }
                const auto& instruction = program.instruction(id);
                switch (instruction.opcode)
                {
                case IrOpcode::LoadGlobal:
                case IrOpcode::StoreGlobal:
                case IrOpcode::MakeReference:
                    if (instruction.global != kInvalidIrGlobalId)
                    {
                        return fail(DiagnosticCode::ParallelGlobalAccessForbidden,
                                    instruction.range,
                                    "parallel call graph cannot access mutable global storage in '" +
                                        std::string(function.name) + "'");
                    }
                    break;
                case IrOpcode::HostCall:
                    if (interop::requiresConcurrentHost(program.hostBindings()[instruction.callee].executor))
                    {
                        break;
                    }
                    [[fallthrough]];
                case IrOpcode::NativeCall:
                    if (instruction.opcode == IrOpcode::NativeCall &&
                        program.nativeBindings()[instruction.callee].threading == interop::NativeThreading::Concurrent)
                    {
                        break;
                    }
                    return fail(DiagnosticCode::ParallelForeignContractRequired,
                                instruction.range,
                                "parallel foreign call requires a verified sharing and executor contract in '" +
                                    std::string(function.name) + "'");
                case IrOpcode::Call:
                case IrOpcode::CreateOperation:
                case IrOpcode::SpawnOperation:
                case IrOpcode::GeneratorCreate:
                    visit(instruction.callee);
                    break;
                default:
                    break;
                }
            }
        }
    }
    bool workerImports = false;
    for (const auto& binding : program.hostBindings())
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        workerImports |= binding.executor == interop::HostExecutor::Worker;
    }
    if (!workerImports)
    {
        return {};
    }
    std::fill(parallel.begin(), parallel.end(), false);
    pending.clear();
    std::vector<bool> spawned(program.operationCount(), false);
    for (IrInstructionId id = 0; id < program.instructionCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const auto& instruction = program.instruction(id);
        if (instruction.opcode == IrOpcode::SpawnOperation)
        {
            spawned[instruction.operation] = true;
        }
    }
    for (IrFunctionId id = 0; id < program.functionCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        if (program.function(id).isEntry || program.function(id).isInitializer)
        {
            visit(id);
        }
    }
    for (std::size_t next = 0; next < pending.size(); ++next)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const auto& function = program.function(pending[next]);
        for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
        {
            if (!program.block(block).reachable)
            {
                continue;
            }
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(function.range);
                }
                const auto& instruction = program.instruction(id);
                switch (instruction.opcode)
                {
                case IrOpcode::HostCall:
                    if (program.hostBindings()[instruction.callee].executor == interop::HostExecutor::Worker)
                    {
                        return fail(DiagnosticCode::CallerWorkerExecutorConflict,
                                    instruction.range,
                                    "Caller entry/initializer call graph cannot invoke a Worker host function");
                    }
                    break;
                case IrOpcode::Call:
                case IrOpcode::GeneratorCreate:
                    visit(instruction.callee);
                    break;
                case IrOpcode::AwaitOperation:
                    if (!spawned[instruction.operation])
                    {
                        visit(program.operation(instruction.operation).callee);
                    }
                    break;
                default:
                    break;
                }
            }
        }
    }
    return {};
}

Result verifyConcurrencyProgramImpl(const TypedProgram& program, VerificationCancellation& cancellation)
{
    if (!program.requiresConcurrency())
    {
        return program.hostBindings().empty() ? Result{} : verifyParallelEffects(program, cancellation);
    }
    std::vector<bool> created(program.operationCount(), false);
    for (IrFunctionId function = 0; function < program.functionCount(); ++function)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const auto& declaration = program.function(function);
        if (declaration.kind > FunctionKind::Generator ||
            ((declaration.isEntry || declaration.isInitializer) && declaration.kind != FunctionKind::Ordinary))
        {
            return fail(DiagnosticCode::InternalFailure, declaration.range, "invalid concurrency function kind");
        }
        if (declaration.kind == FunctionKind::Generator)
        {
            if (declaration.returnType == ValueType::Void)
            {
                return fail(DiagnosticCode::InvalidGeneratorSignature,
                            declaration.range,
                            "generator requires non-void elements and value parameters");
            }
            auto references = hasReferences(program, declaration, cancellation);
            if (!references)
            {
                return std::unexpected(std::move(references.error()));
            }
            if (*references)
            {
                return fail(DiagnosticCode::InvalidGeneratorSignature,
                            declaration.range,
                            "generator requires non-void elements and value parameters");
            }
        }
        for (auto block = declaration.firstBlock; block < declaration.firstBlock + declaration.blockCount; ++block)
        {
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (cancellation.poll())
                {
                    return verificationCancelled(declaration.range);
                }
                const auto& instruction = program.instruction(id);
                if (auto checked = verifyConcurrencyInstruction(program, function, instruction, cancellation); !checked)
                {
                    return checked;
                }
                switch (instruction.opcode)
                {
                case IrOpcode::CreateOperation:
                case IrOpcode::SpawnOperation:
                case IrOpcode::GeneratorCreate:
                    if (created[instruction.operation])
                    {
                        return fail(DiagnosticCode::InternalFailure,
                                    instruction.range,
                                    "operation has more than one creation site");
                    }
                    created[instruction.operation] = true;
                    break;
                default:
                    break;
                }
            }
        }
    }
    for (const bool exists : created)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        if (!exists)
        {
            return fail(DiagnosticCode::InternalFailure, {}, "operation has no creation site");
        }
    }
    for (IrFunctionId function = 0; function < program.functionCount(); ++function)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        if (auto checked = verifyOwnership(program, function, cancellation); !checked)
        {
            return checked;
        }
    }
    return verifyParallelEffects(program, cancellation);
}
}

Result verifyConcurrencyProgram(const TypedProgram& program, std::stop_token stop)
{
    VerificationCancellation cancellation(stop);
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    auto result = verifyConcurrencyProgramImpl(program, cancellation);
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    return result;
}
}
