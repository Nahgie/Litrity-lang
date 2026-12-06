#include "Compiler/GlobalBorrowVerification.h"
#include "Compiler/VerificationCancellation.h"
#include "Bytecode/VerificationBudget.h"
#include "Runtime/GlobalBorrowGraph.h"
#include "Runtime/HostOwnership.h"
#include <cstdint>
#include <limits>

namespace litrity::detail
{
namespace
{
using runtime::GlobalBorrowGraph;
using runtime::GlobalBorrowFunction;
using runtime::GlobalBorrowBlock;
using runtime::kNoBorrowNode;

template <class Visit, class Parameter, class RegisterType, class Cancellation>
bool arrayIndexConstants(std::uint32_t firstRegister,
                         std::uint32_t registerCount,
                         std::uint32_t parameterCount,
                         Visit&& visit,
                         Parameter&& parameter,
                         RegisterType&& registerType,
                         GlobalBorrowGraph& graph,
                         runtime::VerificationBuffer<std::uint64_t>& constants,
                         Cancellation& cancellation)
{
    bool needed = false;
    visit(
        [&](const auto& instruction)
        {
            if (cancellation.poll())
            {
                return false;
            }
            graph.spend(1);
            needed = instruction.opcode == decltype(instruction.opcode)::ReferenceArrayElement ||
                     instruction.opcode == decltype(instruction.opcode)::ReferenceContainerElement;
            return !needed;
        });
    if (cancellation.requested())
    {
        return false;
    }
    if (!needed)
    {
        return true;
    }
    graph.spend(3ULL * registerCount + parameterCount);
    constants.assign(registerCount, std::numeric_limits<std::uint64_t>::max());
    runtime::VerificationBuffer<std::uint8_t> definitions(registerCount, 0, graph.memory());
    for (std::uint32_t index = 0; index < parameterCount; ++index)
    {
        if (cancellation.poll())
        {
            return false;
        }
        definitions[parameter(index) - firstRegister] = 2;
    }
    visit(
        [&](const auto& instruction)
        {
            if (cancellation.poll())
            {
                return false;
            }
            using Opcode = decltype(instruction.opcode);
            graph.spend(1);
            if (instruction.result >= firstRegister && instruction.result - firstRegister < registerCount)
            {
                const std::uint32_t local = instruction.result - firstRegister;
                if (definitions[local] < 2)
                {
                    ++definitions[local];
                }
                if (instruction.opcode == Opcode::LoadI32)
                {
                    const auto type = registerType(instruction.result);
                    if (isUnsignedIntegerType(type))
                    {
                        constants[local] = instruction.unsignedImmediate;
                    }
                    else if (isSignedIntegerType(type) && instruction.immediate >= 0)
                    {
                        constants[local] = static_cast<std::uint64_t>(instruction.immediate);
                    }
                }
            }
            const auto invalidateConstant = [&](std::uint32_t reg)
            {
                if (reg >= firstRegister && reg - firstRegister < registerCount)
                {
                    definitions[reg - firstRegister] = 2;
                }
            };
            if (instruction.opcode == Opcode::MakeReference)
            {
                invalidateConstant(instruction.first);
            }
            // These instructions also write operands outside result. A previous
            // literal cannot prove a later projection disjoint.
            if (instruction.opcode == Opcode::StringCodepointNext || instruction.opcode == Opcode::StringGraphemeNext)
            {
                invalidateConstant(instruction.second);
                invalidateConstant(instruction.third);
            }
            else if (instruction.opcode == Opcode::GeneratorNext)
            {
                invalidateConstant(instruction.first);
            }
            return true;
        });
    if (cancellation.requested())
    {
        return false;
    }
    for (std::uint32_t index = 0; index < registerCount; ++index)
    {
        if (cancellation.poll())
        {
            return false;
        }
        if (definitions[index] != 1)
        {
            constants[index] = std::numeric_limits<std::uint64_t>::max();
        }
    }
    return !cancellation.requested();
}

template <class Cancellation>
bool buildGraph(const TypedProgram& program,
                const runtime::HostOwnershipTypes& ownership,
                GlobalBorrowGraph& graph,
                Cancellation& cancellation)
{
    if (cancellation.requested())
    {
        return false;
    }
    graph.spend(program.operationCount());
    runtime::VerificationBuffer<IrInstructionId> creations(
        program.operationCount(), kInvalidIrInstructionId, graph.memory());
    if (!creations.empty())
    {
        for (IrInstructionId id = 0; id < program.instructionCount(); ++id)
        {
            if (cancellation.poll())
            {
                return false;
            }
            graph.spend(1);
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
    }
    runtime::VerificationBuffer<std::uint32_t> references(graph.memory());
    for (IrFunctionId owner = 0; owner < program.functionCount(); ++owner)
    {
        if (cancellation.poll())
        {
            return false;
        }
        const auto& source = program.function(owner);
        GlobalBorrowFunction function{GlobalBorrowGraph::index(graph.blocks.size()),
                                      source.blockCount,
                                      GlobalBorrowGraph::index(graph.readOnly.size()),
                                      0};
        function.entryBlock = function.firstBlock + source.entryBlock - source.firstBlock;
        graph.spend(source.registerCount);
        references.assign(source.registerCount, kNoBorrowNode);
        for (std::uint32_t local = 0; local < source.registerCount; ++local)
        {
            if (cancellation.poll())
            {
                return false;
            }
            const std::uint32_t reg = source.firstRegister + local;
            const bool isReference = program.registerType(reg) == ValueType::Reference;
            if (!isReference && program.registerType(reg) != ValueType::ContainerCursor &&
                !ownership.containsUnique({.type = program.registerType(reg),
                                           .structType = program.registerStructType(reg),
                                           .arrayType = program.registerArrayType(reg),
                                           .containerType = program.registerContainerType(reg)}))
            {
                continue;
            }
            references[local] = GlobalBorrowGraph::index(graph.readOnly.size());
            graph.readOnly.push_back(!isReference ||
                                     program.referenceType(program.registerReferenceType(reg)).readOnly);
        }
        function.referenceCount = GlobalBorrowGraph::index(graph.readOnly.size()) - function.firstReference;
        const auto reference = [&](std::uint32_t reg)
        {
            return reg >= source.firstRegister && reg - source.firstRegister < source.registerCount
                       ? references[reg - source.firstRegister]
                       : kNoBorrowNode;
        };
        const auto argument = [&](std::uint32_t index)
        {
            return program.callArgument(index);
        };
        graph.spend(source.parameterCount);
        for (std::uint32_t index = 0; index < source.parameterCount; ++index)
        {
            if (cancellation.poll())
            {
                return false;
            }
            const auto node = reference(program.parameterRegister(source.parameterOffset + index));
            if (node != kNoBorrowNode)
            {
                graph.parameters.push_back(node);
            }
        }
        const auto visit = [&](auto&& visitor)
        {
            for (auto block = source.firstBlock; block < source.firstBlock + source.blockCount; ++block)
            {
                if (cancellation.poll())
                {
                    return;
                }
                for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                     id = program.instruction(id).next)
                {
                    if (!visitor(program.instruction(id)))
                    {
                        return;
                    }
                }
            }
        };
        runtime::VerificationBuffer<std::uint64_t> indices(graph.memory());
        if (!arrayIndexConstants(
                source.firstRegister,
                source.registerCount,
                source.parameterCount,
                visit,
                [&](auto index)
                {
                    return program.parameterRegister(source.parameterOffset + index);
                },
                [&](auto reg)
                {
                    return program.registerType(reg);
                },
                graph,
                indices,
                cancellation))
        {
            return false;
        }
        for (auto block = source.firstBlock; block < source.firstBlock + source.blockCount; ++block)
        {
            if (cancellation.poll())
            {
                return false;
            }
            GlobalBorrowBlock target{GlobalBorrowGraph::index(graph.instructions.size()), 0, kNoBorrowNode};
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                const auto& instruction = program.instruction(id);
                if (instruction.opcode == IrOpcode::ContainerCursorBegin)
                {
                    graph.readOnly[reference(instruction.result)] =
                        instruction.immediate != static_cast<std::int64_t>(ContainerIterationMode::MutableBorrow);
                }
                auto branch = kNoBorrowNode;
                auto callee = kNoBorrowNode;
                std::uint32_t loanOffset = 0;
                std::uint32_t loanCount = 0;
                switch (instruction.opcode)
                {
                case IrOpcode::Jump:
                case IrOpcode::JumpIfFalse:
                    branch = function.firstBlock + instruction.target - source.firstBlock;
                    break;
                case IrOpcode::Call:
                case IrOpcode::SpawnOperation:
                    callee = instruction.callee;
                    break;
                case IrOpcode::AwaitOperation:
                case IrOpcode::GeneratorNext:
                    callee = program.operation(instruction.operation).callee;
                    if (instruction.opcode == IrOpcode::AwaitOperation)
                    {
                        const auto& creation = program.instruction(creations[instruction.operation]);
                        loanOffset = creation.argumentOffset;
                        loanCount = creation.argumentCount;
                    }
                    break;
                case IrOpcode::AwaitAll:
                    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                    {
                        if (cancellation.poll())
                        {
                            return false;
                        }
                        graph.spend(1);
                        const auto operation = program.operationArgument(instruction.argumentOffset + index);
                        if (!runtime::appendGlobalBorrowInstruction(graph,
                                                                    instruction,
                                                                    reference,
                                                                    argument,
                                                                    kNoBorrowNode,
                                                                    program.operation(operation).callee,
                                                                    0,
                                                                    0,
                                                                    std::numeric_limits<std::uint64_t>::max(),
                                                                    cancellation))
                        {
                            return false;
                        }
                    }
                    continue;
                default:
                    break;
                }
                const bool matrix = instruction.opcode == IrOpcode::ReferenceContainerElement &&
                                    instruction.immediate == static_cast<std::int64_t>(ContainerProjection::Matrix);
                const bool indexed = instruction.opcode == IrOpcode::ReferenceArrayElement || matrix ||
                                     (instruction.opcode == IrOpcode::ReferenceContainerElement &&
                                      instruction.immediate == static_cast<std::int64_t>(ContainerProjection::Index));
                const auto index = indexed && instruction.second != kInvalidIrRegister
                                       ? indices[instruction.second - source.firstRegister]
                                       : std::numeric_limits<std::uint64_t>::max();
                const auto secondIndex = matrix && instruction.third != kInvalidIrRegister
                                             ? indices[instruction.third - source.firstRegister]
                                             : std::numeric_limits<std::uint64_t>::max();
                if (!runtime::appendGlobalBorrowInstruction(graph,
                                                            instruction,
                                                            reference,
                                                            argument,
                                                            branch,
                                                            callee,
                                                            loanOffset,
                                                            loanCount,
                                                            index,
                                                            cancellation,
                                                            secondIndex,
                                                            instruction.opcode == IrOpcode::Move &&
                                                                program.registerType(instruction.result) ==
                                                                    ValueType::Reference))
                {
                    return false;
                }
            }
            target.instructionCount = GlobalBorrowGraph::index(graph.instructions.size()) - target.firstInstruction;
            graph.blocks.push_back(target);
        }
        graph.functions.push_back(function);
    }
    return !cancellation.requested();
}

void buildGraph(const BytecodeProgram& program, const runtime::HostOwnershipTypes& ownership, GlobalBorrowGraph& graph)
{
    runtime::VerificationBuffer<std::uint32_t> references(graph.memory());
    runtime::VerificationBuffer<BytecodeOffset> leaders(graph.memory()), creations(graph.memory());
    for (const auto& source : program.functions)
    {
        GlobalBorrowFunction function{
            GlobalBorrowGraph::index(graph.blocks.size()), 0, GlobalBorrowGraph::index(graph.readOnly.size()), 0};
        graph.spend(source.registerCount);
        references.assign(source.registerCount, kNoBorrowNode);
        for (std::uint32_t local = 0; local < source.registerCount; ++local)
        {
            const std::uint32_t reg = source.firstRegister + local;
            const bool isReference = program.registerTypes[reg] == ValueType::Reference;
            if (!isReference && program.registerTypes[reg] != ValueType::ContainerCursor &&
                !ownership.containsUnique({.type = program.registerTypes[reg],
                                           .structType = program.registerStructTypes[reg],
                                           .arrayType = program.registerArrayTypes[reg],
                                           .containerType = program.registerContainerTypes[reg]}))
            {
                continue;
            }
            references[local] = GlobalBorrowGraph::index(graph.readOnly.size());
            graph.readOnly.push_back(!isReference ||
                                     program.referenceTypes[program.registerReferenceTypes[reg]].readOnly);
        }
        function.referenceCount = GlobalBorrowGraph::index(graph.readOnly.size()) - function.firstReference;
        const auto reference = [&](std::uint32_t reg)
        {
            return reg >= source.firstRegister && reg - source.firstRegister < source.registerCount
                       ? references[reg - source.firstRegister]
                       : kNoBorrowNode;
        };
        const auto argument = [&](std::uint32_t index)
        {
            return program.callArguments[index];
        };
        graph.spend(source.parameterRegisters.size());
        for (const auto parameter : source.parameterRegisters)
        {
            const auto node = reference(parameter);
            if (node != kNoBorrowNode)
            {
                graph.parameters.push_back(node);
            }
        }
        const auto visit = [&](auto&& visitor)
        {
            for (const auto& instruction : source.instructions)
            {
                if (!visitor(instruction))
                {
                    return;
                }
            }
        };
        runtime::VerificationBuffer<std::uint64_t> indices(graph.memory());
        UncancelledVerification cancellation;
        static_cast<void>(arrayIndexConstants(
            source.firstRegister,
            source.registerCount,
            static_cast<std::uint32_t>(source.parameterRegisters.size()),
            visit,
            [&](auto index)
            {
                return source.parameterRegisters[index];
            },
            [&](auto reg)
            {
                return program.registerTypes[reg];
            },
            graph,
            indices,
            cancellation));
        creations.assign(source.concurrency ? source.concurrency->callees.size() : 0, kInvalidBytecodeOffset);
        leaders.clear();
        leaders.push_back(0);
        leaders.push_back(source.entryOffset);
        graph.spend(creations.size() + source.instructions.size());
        for (BytecodeOffset at = 0; at < source.instructions.size(); ++at)
        {
            const auto& instruction = source.instructions[at];
            switch (instruction.opcode)
            {
            case BytecodeOpcode::CreateOperation:
            case BytecodeOpcode::SpawnOperation:
            case BytecodeOpcode::GeneratorCreate:
                creations[instruction.operation] = at;
                break;
            case BytecodeOpcode::Jump:
            case BytecodeOpcode::JumpIfFalse:
                leaders.push_back(instruction.target);
                [[fallthrough]];
            case BytecodeOpcode::Return:
                if (at + 1 < source.instructions.size())
                {
                    leaders.push_back(at + 1);
                }
                break;
            default:
                break;
            }
        }
        runtime::sortVerificationValues(std::span{leaders},
                                        [&](auto left, auto right)
                                        {
                                            graph.spend(1);
                                            return left < right;
                                        });
        graph.spend(leaders.size());
        leaders.erase(std::unique(leaders.begin(), leaders.end()), leaders.end());
        function.blockCount = GlobalBorrowGraph::index(leaders.size());
        const auto entry = runtime::lowerBoundVerificationValue(std::span{leaders},
                                                                source.entryOffset,
                                                                [&](auto left, auto right)
                                                                {
                                                                    graph.spend(1);
                                                                    return left < right;
                                                                });
        function.entryBlock = function.firstBlock + GlobalBorrowGraph::index(entry);
        for (std::uint32_t block = 0; block < leaders.size(); ++block)
        {
            GlobalBorrowBlock target{GlobalBorrowGraph::index(graph.instructions.size()),
                                     0,
                                     block + 1 < leaders.size() ? function.firstBlock + block + 1 : kNoBorrowNode};
            const auto end = block + 1 < leaders.size() ? leaders[block + 1] : source.instructions.size();
            for (auto at = leaders[block]; at < end; ++at)
            {
                const auto& instruction = source.instructions[at];
                if (instruction.opcode == BytecodeOpcode::ContainerCursorBegin)
                {
                    graph.readOnly[reference(instruction.result)] =
                        instruction.immediate != static_cast<std::int64_t>(ContainerIterationMode::MutableBorrow);
                }
                auto branch = kNoBorrowNode;
                auto callee = kNoBorrowNode;
                std::uint32_t loanOffset = 0;
                std::uint32_t loanCount = 0;
                switch (instruction.opcode)
                {
                case BytecodeOpcode::Jump:
                case BytecodeOpcode::JumpIfFalse:
                {
                    const auto found = runtime::lowerBoundVerificationValue(std::span{leaders},
                                                                            instruction.target,
                                                                            [&](auto left, auto right)
                                                                            {
                                                                                graph.spend(1);
                                                                                return left < right;
                                                                            });
                    branch = function.firstBlock + GlobalBorrowGraph::index(found);
                    break;
                }
                case BytecodeOpcode::Call:
                case BytecodeOpcode::SpawnOperation:
                    callee = instruction.callee;
                    break;
                case BytecodeOpcode::AwaitOperation:
                case BytecodeOpcode::GeneratorNext:
                    callee = source.concurrency->callees[instruction.operation];
                    if (instruction.opcode == BytecodeOpcode::AwaitOperation)
                    {
                        const auto& creation = source.instructions[creations[instruction.operation]];
                        loanOffset = creation.argumentOffset;
                        loanCount = creation.argumentCount;
                    }
                    break;
                case BytecodeOpcode::AwaitAll:
                    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                    {
                        graph.spend(1);
                        const auto operation = source.concurrency->arguments[instruction.argumentOffset + index];
                        runtime::appendGlobalBorrowInstruction(graph,
                                                               instruction,
                                                               reference,
                                                               argument,
                                                               kNoBorrowNode,
                                                               source.concurrency->callees[operation]);
                    }
                    continue;
                default:
                    break;
                }
                const bool matrix = instruction.opcode == BytecodeOpcode::ReferenceContainerElement &&
                                    instruction.immediate == static_cast<std::int64_t>(ContainerProjection::Matrix);
                const bool indexed = instruction.opcode == BytecodeOpcode::ReferenceArrayElement || matrix ||
                                     (instruction.opcode == BytecodeOpcode::ReferenceContainerElement &&
                                      instruction.immediate == static_cast<std::int64_t>(ContainerProjection::Index));
                const auto index = indexed && instruction.second != kInvalidIrRegister
                                       ? indices[instruction.second - source.firstRegister]
                                       : std::numeric_limits<std::uint64_t>::max();
                const auto secondIndex = matrix && instruction.third != kInvalidIrRegister
                                             ? indices[instruction.third - source.firstRegister]
                                             : std::numeric_limits<std::uint64_t>::max();
                runtime::appendGlobalBorrowInstruction(graph,
                                                       instruction,
                                                       reference,
                                                       argument,
                                                       branch,
                                                       callee,
                                                       loanOffset,
                                                       loanCount,
                                                       index,
                                                       secondIndex,
                                                       instruction.opcode == BytecodeOpcode::Move &&
                                                           program.registerTypes[instruction.result] ==
                                                               ValueType::Reference);
            }
            target.instructionCount = GlobalBorrowGraph::index(graph.instructions.size()) - target.firstInstruction;
            graph.blocks.push_back(target);
        }
        graph.functions.push_back(function);
    }
}

template <class Cancellation>
std::expected<void, TypedIRVerificationError> verifyTypedGlobalBorrowReferences(
    const TypedProgram& program, const runtime::HostOwnershipTypes& ownership, Cancellation& cancellation)
{
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (program.globalCount() == 0 || (program.referenceTypeCount() == 0 && !ownership.hasUnique()))
    {
        return {};
    }
    bool borrowed = false;
    for (IrInstructionId id = 0; id < program.instructionCount(); ++id)
    {
        if (cancellation.poll())
        {
            return verificationCancelled();
        }
        const auto& instruction = program.instruction(id);
        if ((instruction.opcode == IrOpcode::MakeReference && instruction.global != kInvalidIrGlobalId) ||
            (instruction.opcode == IrOpcode::LoadGlobal &&
             ownership.containsUnique({.type = program.globalType(instruction.global),
                                       .structType = program.globalStructType(instruction.global),
                                       .arrayType = program.globalArrayType(instruction.global),
                                       .containerType = program.globalContainerType(instruction.global)})))
        {
            borrowed = true;
            break;
        }
    }
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (!borrowed)
    {
        return {};
    }
    GlobalBorrowGraph graph(std::pmr::get_default_resource(), 64ULL * 1024 * 1024, 64ULL * 1024 * 1024);
    if (!buildGraph(program, ownership, graph, cancellation))
    {
        return verificationCancelled();
    }
    const auto conflict = graph.verify(cancellation);
    if (!conflict || cancellation.requested())
    {
        return verificationCancelled();
    }
    if (*conflict)
    {
        auto code = DiagnosticCode::InternalFailure;
        // The graph also sees implicit receiver locators that have no public
        // reference binding. A conflicting source call is still a user borrow
        // diagnostic, rather than an invalid-IR report from the compiler.
        for (IrInstructionId id = 0; id < program.instructionCount(); ++id)
        {
            if (cancellation.poll())
            {
                return verificationCancelled();
            }
            const auto& instruction = program.instruction(id);
            const bool invokes =
                instruction.opcode == IrOpcode::Call || instruction.opcode == IrOpcode::SpawnOperation ||
                instruction.opcode == IrOpcode::AwaitOperation || instruction.opcode == IrOpcode::AwaitAll ||
                instruction.opcode == IrOpcode::GeneratorNext;
            if (invokes && instruction.range.sourceId == (**conflict).sourceId &&
                instruction.range.beginOffset == (**conflict).beginOffset &&
                instruction.range.endOffset == (**conflict).endOffset)
            {
                code = DiagnosticCode::CallConflictsWithGlobalBorrow;
                break;
            }
        }
        std::expected<void, TypedIRVerificationError> result = std::unexpected(
            TypedIRVerificationError{**conflict,
                                     "global access conflicts with a live reference or borrowed host object",
                                     TypedIRVerificationErrorKind::HostOwnership,
                                     code});
        if (cancellation.requested())
        {
            return verificationCancelled();
        }
        return result;
    }
    return {};
}
}

std::expected<void, TypedIRVerificationError> verifyGlobalBorrowReferences(const TypedProgram& program,
                                                                           const runtime::HostOwnershipTypes& ownership,
                                                                           const std::stop_token& stop)
{
    if (stop.stop_requested())
    {
        return verificationCancelled();
    }
    if (!stop.stop_possible())
    {
        UncancelledVerification cancellation;
        return verifyTypedGlobalBorrowReferences(program, ownership, cancellation);
    }
    VerificationCancellation cancellation(stop);
    return verifyTypedGlobalBorrowReferences(program, ownership, cancellation);
}

std::expected<void, BytecodeVerificationError>
verifyGlobalBorrowReferences(const BytecodeProgram& program,
                             const runtime::HostOwnershipTypes& ownership,
                             VerificationBudget& budget,
                             std::uint64_t persistentScratchBytes)
{
    if (program.globalTypes.empty() || (program.referenceTypes.empty() && !ownership.hasUnique()))
    {
        return {};
    }
    bool borrowed = false;
    for (const auto& function : program.functions)
    {
        if (auto work = consumeWork(budget, function.instructions.size()); !work)
        {
            return work;
        }
        for (const auto& instruction : function.instructions)
        {
            if ((instruction.opcode == BytecodeOpcode::MakeReference && instruction.global != kInvalidIrGlobalId) ||
                (instruction.opcode == BytecodeOpcode::LoadGlobal &&
                 ownership.containsUnique({.type = program.globalTypes[instruction.global],
                                           .structType = program.globalStructTypes[instruction.global],
                                           .arrayType = program.globalArrayTypes[instruction.global],
                                           .containerType = program.globalContainerTypes[instruction.global]})))
            {
                borrowed = true;
                break;
            }
        }
        if (borrowed)
        {
            break;
        }
    }
    if (!borrowed)
    {
        return {};
    }
    if (auto memory = requireScratch(budget, persistentScratchBytes); !memory)
    {
        return memory;
    }
    GlobalBorrowGraph graph(
        budget.resource(), budget.maximumScratchBytes() - persistentScratchBytes, budget.remainingWork());
    buildGraph(program, ownership, graph);
    const auto conflict = graph.verify();
    if (auto work = consumeWork(budget, graph.workUnits()); !work)
    {
        return work;
    }
    if (conflict)
    {
        return fail(*conflict, "global access conflicts with a live reference or borrowed host object");
    }
    return {};
}
}
