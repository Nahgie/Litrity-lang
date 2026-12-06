#include "Bytecode/ConcurrencyVerification.h"
#include "Compiler/HostExecution.h"

#include <algorithm>
#include <span>
#include <vector>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace litrity::detail
{
namespace
{
bool creates(BytecodeOpcode opcode) noexcept
{
    switch (opcode)
    {
    case BytecodeOpcode::CreateOperation:
    case BytecodeOpcode::SpawnOperation:
    case BytecodeOpcode::GeneratorCreate:
        return true;
    default:
        return false;
    }
}

bool suspends(BytecodeOpcode opcode) noexcept
{
    switch (opcode)
    {
    case BytecodeOpcode::SpawnOperation:
    case BytecodeOpcode::OperationScopeEnd:
    case BytecodeOpcode::AwaitOperation:
    case BytecodeOpcode::AwaitAll:
    case BytecodeOpcode::YieldTask:
    case BytecodeOpcode::GeneratorNext:
    case BytecodeOpcode::GeneratorYield:
        return true;
    default:
        return false;
    }
}

IrTypeMetadata resultType(const BytecodeFunction& function) noexcept
{
    return {.type = function.returnType,
            .enumType = function.returnEnumType,
            .structType = function.returnStructType,
            .arrayType = function.returnArrayType,
            .containerType = function.returnContainerType};
}

IrTypeMetadata registerType(const BytecodeProgram& program, IrRegister reg) noexcept
{
    if (reg >= program.registerTypes.size())
    {
        return {};
    }
    return {.type = program.registerTypes[reg],
            .enumType = program.registerEnumTypes[reg],
            .structType = program.registerStructTypes[reg],
            .arrayType = program.registerArrayTypes[reg],
            .containerType = program.registerContainerTypes[reg],
            .referenceType = program.registerReferenceTypes[reg]};
}

bool matches(const BytecodeProgram& program, IrRegister reg, IrTypeMetadata type) noexcept
{
    return type.type == ValueType::Void ? reg == kInvalidIrRegister : registerType(program, reg) == type;
}

bool hasReferences(const BytecodeProgram& program, const BytecodeFunction& function) noexcept
{
    for (const auto reg : function.parameterRegisters)
    {
        if (reg >= program.registerTypes.size() || program.registerTypes[reg] == ValueType::Reference)
        {
            return true;
        }
    }
    return false;
}

constexpr std::uint8_t absent = 1;
constexpr std::uint8_t cold = 2;
constexpr std::uint8_t scheduled = 4;
constexpr std::uint8_t generator = 8;
constexpr std::uint8_t consumed = 16;
constexpr std::uint8_t active = cold | scheduled | generator;

VerificationResult
ownership(const BytecodeFunction& function, VerificationBudget& budget, std::uint64_t persistentScratchBytes)
{
    const auto count = function.instructions.size();
    const auto slots = function.concurrency->callees.size();
    if (slots == 0)
    {
        return {};
    }
    std::uint64_t cells = 0;
    std::uint64_t scratch = persistentScratchBytes;
    if (!checkedMultiply(count, slots, cells) || cells > std::numeric_limits<std::size_t>::max() ||
        !addStorage<std::uint8_t>(cells, scratch) || !addStorage<std::uint8_t>(slots, scratch) ||
        !addStorage<std::uint8_t>(count, scratch) || !addStorage<std::uint8_t>(count, scratch) ||
        !addStorage<BytecodeOffset>(count, scratch))
    {
        return resourceLimit(function.range, "concurrency ownership storage overflows its host index domain");
    }
    if (auto checked = requireScratch(budget, scratch, function.range); !checked)
    {
        return checked;
    }
    if (auto checked = consumeWork(budget, cells + count, function.range); !checked)
    {
        return checked;
    }
    std::pmr::vector<std::uint8_t> incoming(static_cast<std::size_t>(cells), 0, budget.resource());
    std::pmr::vector<std::uint8_t> state(slots, 0, budget.resource());
    std::pmr::vector<std::uint8_t> seen(count, 0, budget.resource()), queued(count, 0, budget.resource());
    std::pmr::vector<BytecodeOffset> worklist(count, 0, budget.resource());
    std::size_t head = 0;
    std::size_t tail = 0;
    std::size_t size = 0;
    const auto enqueue = [&](BytecodeOffset offset)
    {
        if (queued[offset])
        {
            return;
        }
        queued[offset] = 1;
        worklist[tail] = offset;
        tail = (tail + 1) % count;
        ++size;
    };
    std::fill_n(incoming.begin() + function.entryOffset * slots, slots, absent);
    seen[function.entryOffset] = 1;
    enqueue(function.entryOffset);
    const auto merge = [&](BytecodeOffset offset) -> VerificationResult
    {
        if (offset >= count)
        {
            return fail(function.range, "concurrent execution falls past its function");
        }
        if (auto checked = consumeWork(budget, slots, function.range); !checked)
        {
            return checked;
        }
        bool changed = !seen[offset];
        seen[offset] = 1;
        auto target = std::span(incoming).subspan(offset * slots, slots);
        for (std::size_t index = 0; index < slots; ++index)
        {
            const auto joined = static_cast<std::uint8_t>(target[index] | state[index]);
            changed |= joined != target[index];
            target[index] = joined;
        }
        if (changed)
        {
            enqueue(offset);
        }
        return {};
    };
    while (size != 0)
    {
        const auto offset = worklist[head];
        head = (head + 1) % count;
        --size;
        queued[offset] = 0;
        const auto& instruction = function.instructions[offset];
        if (auto checked = consumeWork(budget, slots + instruction.argumentCount + 1ULL, instruction.range); !checked)
        {
            return checked;
        }
        std::copy_n(incoming.begin() + offset * slots, slots, state.begin());
        const auto consume = [&](IrOperationId operation) -> VerificationResult
        {
            auto& value = state[operation];
            if (value != cold && value != scheduled)
            {
                return fail(instruction.range, "operation must be consumed exactly once on every path");
            }
            value = consumed;
            return {};
        };
        switch (instruction.opcode)
        {
        case BytecodeOpcode::CreateOperation:
        case BytecodeOpcode::SpawnOperation:
        case BytecodeOpcode::GeneratorCreate:
            if (state[instruction.operation] & active)
            {
                return fail(instruction.range, "operation creation overwrites an unconsumed operation");
            }
            state[instruction.operation] = instruction.opcode == BytecodeOpcode::CreateOperation  ? cold
                                           : instruction.opcode == BytecodeOpcode::SpawnOperation ? scheduled
                                                                                                  : generator;
            break;
        case BytecodeOpcode::AwaitOperation:
            if (auto checked = consume(instruction.operation); !checked)
            {
                return checked;
            }
            break;
        case BytecodeOpcode::AwaitAll:
            for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
            {
                if (auto checked = consume(function.concurrency->arguments[instruction.argumentOffset + index]);
                    !checked)
                {
                    return checked;
                }
            }
            break;
        case BytecodeOpcode::GeneratorNext:
        case BytecodeOpcode::GeneratorClose:
            if (state[instruction.operation] != generator)
            {
                return fail(instruction.range, "generator is absent or already closed");
            }
            if (instruction.opcode == BytecodeOpcode::GeneratorClose)
            {
                state[instruction.operation] = consumed;
            }
            break;
        case BytecodeOpcode::OperationScopeEnd:
            if (state[instruction.operation] & active)
            {
                return fail(instruction.range, "scope ends with an unconsumed operation");
            }
            break;
        case BytecodeOpcode::Return:
            for (const auto value : state)
            {
                if (value & active)
                {
                    return fail(instruction.range, "return leaves an unconsumed operation or unclosed generator");
                }
            }
            continue;
        case BytecodeOpcode::Jump:
            if (auto checked = merge(instruction.target); !checked)
            {
                return checked;
            }
            continue;
        case BytecodeOpcode::JumpIfFalse:
            if (auto checked = merge(instruction.target); !checked)
            {
                return checked;
            }
            break;
        default:
            break;
        }
        if (auto checked = merge(offset + 1); !checked)
        {
            return checked;
        }
    }
    return {};
}
}

VerificationResult verifyConcurrencyInstruction(const BytecodeProgram& program,
                                                IrFunctionId owner,
                                                BytecodeOffset offset,
                                                VerificationBudget& budget)
{
    const auto& function = program.functions[owner];
    const auto& instruction = function.instructions[offset];
    const auto invalid = [&]()
    {
        return fail(instruction.range, "invalid concurrency instruction contract");
    };
    if (instruction.opcode == BytecodeOpcode::Call &&
        (functionKind(program.functions[instruction.callee]) != FunctionKind::Ordinary ||
         instruction.callee == program.entryFunction || instruction.callee == program.initializerFunction))
    {
        return fail(instruction.range, "ordinary calls cannot invoke async, generator, entry or initializer functions");
    }
    if (instruction.opcode < BytecodeOpcode::CreateOperation || instruction.opcode > BytecodeOpcode::OperationScopeEnd)
    {
        return instruction.operation == kInvalidIrOperationId ? VerificationResult{} : invalid();
    }
    if (!function.concurrency)
    {
        return fail(instruction.range, "concurrency instruction has no owning metadata");
    }
    if (instruction.second != kInvalidIrRegister || instruction.third != kInvalidIrRegister ||
        instruction.target != kInvalidBytecodeOffset || instruction.global != kInvalidIrGlobalId ||
        instruction.stringConstant != kInvalidIrStringId || instruction.enumType != kInvalidIrEnumId ||
        instruction.structType != kInvalidIrStructId || instruction.arrayType != kInvalidIrArrayId ||
        instruction.containerType != kInvalidIrContainerId || instruction.referenceType != kInvalidIrReferenceId ||
        instruction.immediate != 0 || instruction.unsignedImmediate != 0 || instruction.floatImmediate != 0 ||
        instruction.fieldIndex != 0)
    {
        return invalid();
    }
    if (!creates(instruction.opcode) && instruction.callee != kInvalidIrFunctionId)
    {
        return invalid();
    }
    if (!creates(instruction.opcode) && instruction.opcode != BytecodeOpcode::AwaitAll &&
        (instruction.argumentCount != 0 || instruction.argumentOffset != 0))
    {
        return invalid();
    }
    if (instruction.opcode != BytecodeOpcode::GeneratorNext && instruction.opcode != BytecodeOpcode::GeneratorYield &&
        instruction.first != kInvalidIrRegister)
    {
        return invalid();
    }
    switch (instruction.opcode)
    {
    case BytecodeOpcode::CreateOperation:
    case BytecodeOpcode::SpawnOperation:
    case BytecodeOpcode::AwaitOperation:
    case BytecodeOpcode::AwaitAll:
    case BytecodeOpcode::YieldTask:
        if (functionKind(function) != FunctionKind::Async && owner != program.entryFunction)
        {
            return fail(instruction.range, "concurrency operation requires async or executable main context");
        }
        break;
    default:
        break;
    }
    if (instruction.opcode == BytecodeOpcode::YieldTask || instruction.opcode == BytecodeOpcode::GeneratorYield)
    {
        if (instruction.operation != kInvalidIrOperationId || instruction.result != kInvalidIrRegister)
        {
            return invalid();
        }
        if (instruction.opcode == BytecodeOpcode::GeneratorYield &&
            (functionKind(function) != FunctionKind::Generator ||
             !matches(program, instruction.first, resultType(function))))
        {
            return invalid();
        }
        return {};
    }
    const auto& metadata = *function.concurrency;
    if (instruction.opcode == BytecodeOpcode::AwaitAll)
    {
        if (instruction.operation != kInvalidIrOperationId || instruction.argumentCount < 2 ||
            !rangeFits(instruction.argumentOffset, instruction.argumentCount, metadata.arguments.size()))
        {
            return invalid();
        }
        IrTypeMetadata element;
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            const auto operation = metadata.arguments[instruction.argumentOffset + index];
            if (operation >= metadata.callees.size() || metadata.callees[operation] >= program.functions.size())
            {
                return invalid();
            }
            const auto& callee = program.functions[metadata.callees[operation]];
            if (auto work = consumeWork(budget, callee.parameterRegisters.size() + 1ULL, instruction.range); !work)
            {
                return work;
            }
            if (functionKind(callee) == FunctionKind::Generator || hasReferences(program, callee))
            {
                return fail(instruction.range, "all cannot consume a generator or borrowed operation");
            }
            if (index == 0)
            {
                element = resultType(callee);
            }
            else if (element != resultType(callee))
            {
                return fail(instruction.range, "all requires homogeneous result types");
            }
        }
        if (element.type == ValueType::Void)
        {
            return instruction.result == kInvalidIrRegister ? VerificationResult{} : invalid();
        }
        const auto result = registerType(program, instruction.result);
        if (result.type != ValueType::DynamicArray || result.arrayType >= program.arrayTypes.size() ||
            program.arrayTypes[result.arrayType].element != element)
        {
            return invalid();
        }
        return {};
    }
    if (instruction.operation >= metadata.callees.size() ||
        metadata.callees[instruction.operation] >= program.functions.size())
    {
        return invalid();
    }
    const auto calleeId = metadata.callees[instruction.operation];
    const auto& callee = program.functions[calleeId];
    switch (instruction.opcode)
    {
    case BytecodeOpcode::CreateOperation:
    case BytecodeOpcode::SpawnOperation:
    case BytecodeOpcode::GeneratorCreate:
        if (instruction.callee != calleeId || instruction.result != kInvalidIrRegister ||
            calleeId == program.entryFunction || calleeId == program.initializerFunction ||
            instruction.argumentCount != callee.parameterRegisters.size() ||
            !rangeFits(instruction.argumentOffset, instruction.argumentCount, program.callArguments.size()))
        {
            return invalid();
        }
        if (instruction.opcode == BytecodeOpcode::CreateOperation && functionKind(callee) != FunctionKind::Async)
        {
            return invalid();
        }
        if ((instruction.opcode == BytecodeOpcode::GeneratorCreate) !=
            (functionKind(callee) == FunctionKind::Generator))
        {
            return invalid();
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            const auto argument = program.callArguments[instruction.argumentOffset + index];
            const auto parameter = callee.parameterRegisters[index];
            if (argument < function.firstRegister ||
                argument >= static_cast<std::uint64_t>(function.firstRegister) + function.registerCount ||
                parameter >= program.registerTypes.size() ||
                registerType(program, argument) != registerType(program, parameter))
            {
                return invalid();
            }
            if (program.registerTypes[argument] == ValueType::Reference)
            {
                if (instruction.opcode != BytecodeOpcode::CreateOperation)
                {
                    return fail(instruction.range, "spawn and generator boundaries cannot transfer references");
                }
                if (offset + 1 >= function.instructions.size() ||
                    function.instructions[offset + 1].opcode != BytecodeOpcode::AwaitOperation ||
                    function.instructions[offset + 1].operation != instruction.operation)
                {
                    return fail(instruction.range, "borrowed operation requires an immediate direct await");
                }
            }
        }
        return {};
    case BytecodeOpcode::AwaitOperation:
        return functionKind(callee) != FunctionKind::Generator &&
                       matches(program, instruction.result, resultType(callee))
                   ? VerificationResult{}
                   : invalid();
    case BytecodeOpcode::GeneratorNext:
        if (functionKind(callee) != FunctionKind::Generator ||
            registerType(program, instruction.result) != IrTypeMetadata{.type = ValueType::Bool} ||
            !matches(program, instruction.first, resultType(callee)) || instruction.result == instruction.first ||
            offset + 1 >= function.instructions.size())
        {
            return invalid();
        }
        if (function.instructions[offset + 1].opcode != BytecodeOpcode::JumpIfFalse ||
            function.instructions[offset + 1].first != instruction.result)
        {
            return fail(instruction.range, "generator next must branch on element availability immediately");
        }
        return {};
    case BytecodeOpcode::GeneratorClose:
        if (functionKind(callee) != FunctionKind::Generator)
        {
            return invalid();
        }
        [[fallthrough]];
    case BytecodeOpcode::OperationScopeEnd:
        return instruction.result == kInvalidIrRegister ? VerificationResult{} : invalid();
    default:
        return invalid();
    }
}

VerificationResult verifyConcurrencyFunction(const BytecodeProgram& program,
                                             IrFunctionId owner,
                                             VerificationBudget& budget,
                                             std::uint64_t persistentScratchBytes)
{
    const auto& function = program.functions[owner];
    if (!function.concurrency)
    {
        return {};
    }
    const auto& metadata = *function.concurrency;
    if (metadata.kind > FunctionKind::Generator ||
        ((owner == program.entryFunction || owner == program.initializerFunction) &&
         metadata.kind != FunctionKind::Ordinary))
    {
        return fail(function.range, "invalid concurrency function kind");
    }
    if (auto work = consumeWork(budget, function.parameterRegisters.size(), function.range); !work)
    {
        return work;
    }
    if (metadata.kind == FunctionKind::Generator &&
        (function.returnType == ValueType::Void || hasReferences(program, function)))
    {
        return fail(function.range, "generator requires non-void elements and value parameters");
    }
    if (metadata.callees.size() >= kInvalidIrOperationId ||
        metadata.arguments.size() > std::numeric_limits<std::uint32_t>::max() ||
        metadata.liveRegisters.size() > std::numeric_limits<std::uint32_t>::max() ||
        metadata.cleanup.size() > std::numeric_limits<std::uint32_t>::max() ||
        metadata.suspensions.size() > function.instructions.size())
    {
        return fail(function.range, "concurrency table exceeds its index domain");
    }
    std::uint64_t scratch = persistentScratchBytes;
    std::uint64_t workUnits = 0;
    if (!addStorage<std::uint8_t>(function.instructions.size(), scratch) ||
        !addStorage<std::uint8_t>(metadata.callees.size(), scratch) ||
        !checkedMultiply(function.instructions.size(), 3, workUnits) ||
        !addStorage<std::uint8_t>(metadata.callees.size(), scratch) ||
        !checkedAdd(workUnits, metadata.callees.size()) || !checkedAdd(workUnits, metadata.arguments.size()) ||
        !checkedAdd(workUnits, metadata.liveRegisters.size()) || !checkedAdd(workUnits, metadata.cleanup.size()) ||
        !checkedAdd(workUnits, metadata.suspensions.size()))
    {
        return resourceLimit(function.range, "concurrency metadata verification size overflows u64");
    }
    if (auto checked = requireScratch(budget, scratch, function.range); !checked)
    {
        return checked;
    }
    if (auto checked = consumeWork(budget, workUnits, function.range); !checked)
    {
        return checked;
    }
    {
        // All vectors die before the ownership matrix is allocated. Scratch
        // accounting therefore bounds simultaneously live temporary payloads.
        std::pmr::vector<std::uint8_t> flags(function.instructions.size(), 0, budget.resource());
        std::pmr::vector<std::uint8_t> created(metadata.callees.size(), 0, budget.resource());
        std::pmr::vector<std::uint8_t> cleanupSeen(metadata.callees.size(), 0, budget.resource());
        std::size_t arguments = 0;
        std::size_t suspensionCount = 0;
        for (BytecodeOffset offset = 0; offset < function.instructions.size(); ++offset)
        {
            const auto& instruction = function.instructions[offset];
            if (creates(instruction.opcode))
            {
                if (created[instruction.operation])
                {
                    return fail(instruction.range, "operation has more than one creation site");
                }
                created[instruction.operation] = 1;
                if (instruction.opcode == BytecodeOpcode::CreateOperation)
                {
                    // Argument count was charged by the instruction verifier.
                    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                    {
                        if (program.registerTypes[program.callArguments[instruction.argumentOffset + index]] ==
                            ValueType::Reference)
                        {
                            flags[offset + 1] |= 1;
                        }
                    }
                }
            }
            if (instruction.opcode == BytecodeOpcode::AwaitAll)
            {
                if (instruction.argumentOffset != arguments)
                {
                    return fail(instruction.range, "aggregate argument slices overlap or leave gaps");
                }
                arguments += instruction.argumentCount;
            }
            if (instruction.opcode == BytecodeOpcode::GeneratorNext)
            {
                flags[offset + 1] |= 1;
            }
            if (suspends(instruction.opcode))
            {
                ++suspensionCount;
            }
        }
        if (arguments != metadata.arguments.size())
        {
            return fail(function.range, "unowned aggregate argument metadata");
        }
        for (const auto exists : created)
        {
            if (!exists)
            {
                return fail(function.range, "operation has no creation site");
            }
        }
        if (flags[function.entryOffset] & 1)
        {
            return fail(function.range, "function entry bypasses a paired concurrency instruction");
        }
        for (const auto& instruction : function.instructions)
        {
            if ((instruction.opcode == BytecodeOpcode::Jump || instruction.opcode == BytecodeOpcode::JumpIfFalse) &&
                (flags[instruction.target] & 1))
            {
                return fail(instruction.range, "branch bypasses a paired concurrency instruction");
            }
        }
        if (suspensionCount != metadata.suspensions.size())
        {
            return fail(function.range, "missing or excess suspension metadata");
        }
        std::size_t liveOffset = 0;
        std::size_t cleanupOffset = 0;
        for (const auto& point : metadata.suspensions)
        {
            if (point.instruction >= function.instructions.size() || point.resume >= function.instructions.size() ||
                point.resume != point.instruction + 1 || !suspends(function.instructions[point.instruction].opcode) ||
                (flags[point.instruction] & 2) || point.liveOffset != liveOffset ||
                point.cleanupOffset != cleanupOffset ||
                !rangeFits(point.liveOffset, point.liveCount, metadata.liveRegisters.size()) ||
                !rangeFits(point.cleanupOffset, point.cleanupCount, metadata.cleanup.size()) ||
                point.cleanupCount != metadata.callees.size())
            {
                return fail(function.range, "invalid suspension frame or resume metadata");
            }
            flags[point.instruction] |= 2;
            IrRegister previous = kInvalidIrRegister;
            for (std::uint32_t index = 0; index < point.liveCount; ++index)
            {
                const auto reg = metadata.liveRegisters[liveOffset++];
                if (reg < function.firstRegister ||
                    reg >= static_cast<std::uint64_t>(function.firstRegister) + function.registerCount ||
                    (index != 0 && reg <= previous))
                {
                    return fail(function.range, "invalid suspension live register set");
                }
                previous = reg;
            }
            if (auto work = consumeWork(budget, cleanupSeen.size(), function.range); !work)
            {
                return work;
            }
            std::fill(cleanupSeen.begin(), cleanupSeen.end(), std::uint8_t{0});
            for (std::uint32_t index = 0; index < point.cleanupCount; ++index)
            {
                const auto operation = metadata.cleanup[cleanupOffset++];
                if (operation >= cleanupSeen.size() || cleanupSeen[operation])
                {
                    return fail(function.range, "invalid suspension cleanup set");
                }
                cleanupSeen[operation] = 1;
            }
        }
        if (liveOffset != metadata.liveRegisters.size() || cleanupOffset != metadata.cleanup.size())
        {
            return fail(function.range, "unowned suspension metadata");
        }
    }
    return ownership(function, budget, persistentScratchBytes);
}

VerificationResult verifyConcurrencyEffects(const BytecodeProgram& program,
                                            VerificationBudget& budget,
                                            std::uint64_t persistentScratchBytes)
{
    bool uses = false;
    for (const auto& function : program.functions)
    {
        uses |= static_cast<bool>(function.concurrency);
    }
    bool workerImports = false;
    for (const auto& binding : program.hostBindings)
    {
        workerImports |= interop::requiresConcurrentHost(binding.executor);
    }
    uses |= workerImports;
    if (!uses)
    {
        return {};
    }
    std::uint64_t scratch = persistentScratchBytes;
    if (!addStorage<std::uint8_t>(program.functions.size(), scratch) ||
        !addStorage<IrFunctionId>(program.functions.size(), scratch))
    {
        return resourceLimit({}, "parallel effect verification storage overflows u64");
    }
    if (auto checked = requireScratch(budget, scratch); !checked)
    {
        return checked;
    }
    std::pmr::vector<std::uint8_t> parallel(program.functions.size(), 0, budget.resource());
    std::pmr::vector<IrFunctionId> pending(program.functions.size(), 0, budget.resource());
    std::size_t size = 0;
    const auto visit = [&](IrFunctionId callee)
    {
        if (!parallel[callee])
        {
            parallel[callee] = 1;
            pending[size++] = callee;
        }
    };
    for (IrFunctionId functionId = 0; functionId < program.functions.size(); ++functionId)
    {
        const auto& function = program.functions[functionId];
        const bool blocking = isBlockingHostFunction(program, functionId);
        if (auto work = consumeWork(budget, function.instructions.size() + 1ULL, function.range); !work)
        {
            return work;
        }
        for (const auto& instruction : function.instructions)
        {
            if (instruction.opcode == BytecodeOpcode::HostCall &&
                program.hostBindings[instruction.callee].executor == interop::HostExecutor::Blocking && !blocking)
            {
                return fail(instruction.range, "Blocking host calls require an isolated cold async adapter");
            }
            if (instruction.opcode == BytecodeOpcode::SpawnOperation)
            {
                visit(instruction.callee);
            }
            else if (instruction.opcode == BytecodeOpcode::AwaitAll)
            {
                if (auto work = consumeWork(budget, instruction.argumentCount, instruction.range); !work)
                {
                    return work;
                }
                for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                {
                    visit(function.concurrency
                              ->callees[function.concurrency->arguments[instruction.argumentOffset + index]]);
                }
            }
        }
    }
    for (std::size_t next = 0; next < size; ++next)
    {
        const auto& function = program.functions[pending[next]];
        if (auto work = consumeWork(budget, function.instructions.size() + 1ULL, function.range); !work)
        {
            return work;
        }
        for (const auto& instruction : function.instructions)
        {
            switch (instruction.opcode)
            {
            case BytecodeOpcode::LoadGlobal:
            case BytecodeOpcode::StoreGlobal:
            case BytecodeOpcode::MakeReference:
                if (instruction.global != kInvalidIrGlobalId)
                {
                    return fail(instruction.range, "parallel call graph cannot access mutable global storage");
                }
                break;
            case BytecodeOpcode::HostCall:
                if (interop::requiresConcurrentHost(program.hostBindings[instruction.callee].executor))
                {
                    break;
                }
                [[fallthrough]];
            case BytecodeOpcode::NativeCall:
                if (instruction.opcode == BytecodeOpcode::NativeCall &&
                    program.nativeBindings[instruction.callee].threading == interop::NativeThreading::Concurrent)
                {
                    break;
                }
                return fail(instruction.range,
                            "parallel foreign call requires a verified sharing and executor contract");
            case BytecodeOpcode::Call:
            case BytecodeOpcode::CreateOperation:
            case BytecodeOpcode::SpawnOperation:
            case BytecodeOpcode::GeneratorCreate:
                visit(instruction.callee);
                break;
            default:
                break;
            }
        }
    }
    if (!workerImports)
    {
        return {};
    }
    std::fill(parallel.begin(), parallel.end(), std::uint8_t{0});
    size = 0;
    if (program.entryFunction != kInvalidIrFunctionId)
    {
        visit(program.entryFunction);
    }
    if (program.initializerFunction != kInvalidIrFunctionId)
    {
        visit(program.initializerFunction);
    }
    for (std::size_t next = 0; next < size; ++next)
    {
        const auto& function = program.functions[pending[next]];
        const auto count = function.concurrency ? function.concurrency->callees.size() : 0;
        std::uint64_t callerScratch = scratch;
        if (!addStorage<std::uint8_t>(count, callerScratch))
        {
            return resourceLimit(function.range, "host executor verification storage overflows u64");
        }
        if (auto checked = requireScratch(budget, callerScratch); !checked)
        {
            return checked;
        }
        if (auto checked = consumeWork(budget, 2ULL * function.instructions.size() + count + 1, function.range);
            !checked)
        {
            return checked;
        }
        std::pmr::vector<std::uint8_t> spawned(count, 0, budget.resource());
        for (const auto& instruction : function.instructions)
        {
            if (instruction.opcode == BytecodeOpcode::SpawnOperation)
            {
                spawned[instruction.operation] = 1;
            }
        }
        for (const auto& instruction : function.instructions)
        {
            switch (instruction.opcode)
            {
            case BytecodeOpcode::HostCall:
                if (program.hostBindings[instruction.callee].executor == interop::HostExecutor::Worker)
                {
                    return fail(instruction.range,
                                "Caller entry/initializer call graph cannot invoke a Worker host function");
                }
                break;
            case BytecodeOpcode::Call:
            case BytecodeOpcode::GeneratorCreate:
                visit(instruction.callee);
                break;
            case BytecodeOpcode::AwaitOperation:
                if (!spawned[instruction.operation])
                {
                    visit(function.concurrency->callees[instruction.operation]);
                }
                break;
            default:
                break;
            }
        }
    }
    return {};
}
}
