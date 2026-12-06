#include "Compiler/LocalBorrowVerification.h"
#include "Compiler/VerificationCancellation.h"
#include "Bytecode/VerificationBudget.h"
#include "Runtime/ContainerOperation.h"
#include "Runtime/LocalBorrowGraph.h"
#include <cstdint>
#include <limits>

namespace litrity::detail
{
namespace
{
using Graph = runtime::LocalBorrowGraph;
using runtime::StorageProjectionKind;
constexpr auto kConflict = "local access conflicts with a live loan or uses an invalid internal locator";

template <class Type, class Cancellation>
bool needsProof(Graph& graph, std::uint32_t first, std::uint32_t count, Type&& type, Cancellation& cancellation)
{
    // The preceding structural/type verifier has already validated roles and
    // register ranges. A function without reference-bearing registers cannot
    // have local loans; do not allocate its register/constant/CFG tables.
    for (std::uint32_t local = 0; local < count; ++local)
    {
        if (cancellation.poll())
        {
            return false;
        }
        graph.spend(1);
        const auto value = type(first + local);
        if (value == ValueType::Reference || value == ValueType::ContainerCursor)
        {
            return true;
        }
    }
    return false;
}

template <class Instruction, class Type, class Unique, class Argument, class Field>
void append(Graph& graph,
            const Instruction& source,
            Type&& type,
            Unique&& unique,
            Argument&& argument,
            Field&& field,
            std::uint32_t branch)
{
    using Opcode = decltype(source.opcode);
    graph.spend(1);
    Graph::Instruction target{.range = source.range,
                              .firstAccess = Graph::index(graph.accesses.size()),
                              .branch = branch,
                              .endsFlow = source.opcode == Opcode::Jump || source.opcode == Opcode::Return};
    const auto result = graph.node(source.result);
    const auto parent = graph.node(source.first);
    if (isReferenceDefinition(source.opcode) || (source.opcode == Opcode::Move && result != Graph::kNone) ||
        source.opcode == Opcode::ContainerCursorBegin)
    {
        Graph::Node value{.range = source.range, .parent = parent, .role = source.referenceRole};
        if (source.opcode == Opcode::MakeReference)
        {
            value.parent = Graph::kNone;
            value.root = source.global == Graph::kNone ? source.first : Graph::kGlobalRoot | source.global;
        }
        else if (source.opcode == Opcode::Move)
        {
            value.copy = true;
            target.copyDefinition = true;
            graph.copies.push_back({source.range, parent});
        }
        else if (source.opcode == Opcode::ContainerCursorBegin)
        {
            if (source.immediate == static_cast<std::int64_t>(ContainerIterationMode::Snapshot))
            {
                value.parent = Graph::kNone;
                value.root = source.result;
            }
        }
        else if (source.opcode == Opcode::ReferenceStructField)
        {
            value.steps = 1;
            value.first = {StorageProjectionKind::Field, source.fieldIndex};
        }
        else
        {
            value.steps = 1;
            value.first = {StorageProjectionKind::Element, graph.constant(source.second)};
            if (source.opcode == Opcode::ReferenceContainerElement)
            {
                if (source.immediate == static_cast<std::int64_t>(ContainerProjection::Matrix))
                {
                    value.steps = 2;
                    value.first.kind = StorageProjectionKind::MatrixRow;
                    value.second = {StorageProjectionKind::MatrixColumn, graph.constant(source.third)};
                }
                else if (source.immediate != static_cast<std::int64_t>(ContainerProjection::Index))
                {
                    value.first.index = std::numeric_limits<std::uint64_t>::max();
                }
            }
        }
        graph.define(result, value);
        target.definition = result;
    }
    const auto access = [&](std::uint32_t reg, bool write = false, bool call = false)
    {
        graph.access(reg, write, call);
    };
    const auto referenceAccess = [&](std::uint32_t reg, bool call = false)
    {
        const auto id = graph.node(reg);
        access(reg, graph.contains(reg) && (id != Graph::kNone ? !graph.nodes[id].readOnly : unique(reg)), call);
    };
    bool ordinaryResult = result == Graph::kNone;
    switch (source.opcode)
    {
    case Opcode::Jump:
    case Opcode::YieldTask:
    case Opcode::GeneratorClose:
    case Opcode::OperationScopeEnd:
        ordinaryResult = false;
        break;
    case Opcode::Return:
    case Opcode::JumpIfFalse:
    case Opcode::Assert:
    case Opcode::GeneratorYield:
        access(source.first, graph.contains(source.first) && unique(source.first));
        ordinaryResult = false;
        break;
    case Opcode::LoadI32:
    case Opcode::LoadBool:
    case Opcode::LoadFloat:
    case Opcode::LoadChar:
    case Opcode::LoadString:
    case Opcode::Call:
    case Opcode::NativeCall:
    case Opcode::HostCall:
    case Opcode::CreateOperation:
    case Opcode::SpawnOperation:
    case Opcode::GeneratorCreate:
    case Opcode::AwaitOperation:
    case Opcode::AwaitAll:
    case Opcode::MakeStruct:
    case Opcode::MakeArray:
    case Opcode::MakeMap:
    case Opcode::MakeContainer:
    case Opcode::ConcatStrings:
    case Opcode::LibraryCall:
    case Opcode::FloatApproxEqual:
        break;
    case Opcode::MakeReference:
        break;
    case Opcode::ReferenceStructField:
        break;
    case Opcode::ReferenceArrayElement:
        access(source.second);
        break;
    case Opcode::ReferenceContainerElement:
        if (source.immediate == static_cast<std::int64_t>(ContainerProjection::Index) ||
            source.immediate == static_cast<std::int64_t>(ContainerProjection::Matrix))
        {
            access(source.second);
        }
        if (source.immediate == static_cast<std::int64_t>(ContainerProjection::Matrix))
        {
            access(source.third);
        }
        break;
    case Opcode::ContainerCursorReference:
        break;
    case Opcode::Move:
        if (result == Graph::kNone)
        {
            referenceAccess(source.first);
        }
        break;
    case Opcode::EndValueLifetime:
    case Opcode::ContainerCursorEnd:
        ordinaryResult = false;
        target.retirement = parent;
        if (source.opcode == Opcode::ContainerCursorEnd)
        {
            target.cursorAdvance = parent;
        }
        if (parent == Graph::kNone)
        {
            access(source.first, true);
        }
        break;
    case Opcode::LoadReference:
    case Opcode::ArrayLength:
    case Opcode::ArrayCapacity:
        access(source.first);
        break;
    case Opcode::StoreReference:
        ordinaryResult = false;
        access(source.first, true);
        referenceAccess(source.second);
        break;
    case Opcode::LoadReferenceFieldPath:
        access(source.first);
        graph.spend(source.argumentCount);
        for (std::uint32_t index = 0; index < source.argumentCount; ++index)
        {
            graph.projectLast({StorageProjectionKind::Field, field(source.argumentOffset + index)});
        }
        break;
    case Opcode::LoadStructField:
    case Opcode::StoreStructField:
        access(source.first, source.opcode == Opcode::StoreStructField);
        graph.projectLast({StorageProjectionKind::Field, source.fieldIndex});
        if (source.opcode == Opcode::StoreStructField)
        {
            ordinaryResult = false;
            referenceAccess(source.second);
        }
        break;
    case Opcode::LoadArrayElement:
    case Opcode::StoreArrayElement:
        access(source.first, source.opcode == Opcode::StoreArrayElement);
        graph.projectLast({StorageProjectionKind::Element, graph.constant(source.second)});
        access(source.second);
        if (source.opcode == Opcode::StoreArrayElement)
        {
            referenceAccess(source.result);
            ordinaryResult = false;
        }
        break;
    case Opcode::ArrayPush:
    case Opcode::ArrayReserve:
    case Opcode::ArrayResize:
    case Opcode::ArrayClear:
    case Opcode::MapRemove:
    case Opcode::MapClear:
        ordinaryResult = false;
        [[fallthrough]];
    case Opcode::ArrayPop:
    case Opcode::ArrayRemove:
    case Opcode::StoreMapValue:
        access(source.first, true);
        if (source.opcode != Opcode::ArrayPop && source.opcode != Opcode::ArrayClear &&
            source.opcode != Opcode::MapClear)
        {
            access(source.second, source.opcode == Opcode::ArrayPush && unique(source.second));
        }
        if (source.opcode == Opcode::ArrayResize)
        {
            access(source.third);
        }
        if (source.opcode == Opcode::StoreMapValue)
        {
            referenceAccess(source.result);
            ordinaryResult = false;
        }
        break;
    case Opcode::ContainerCall:
    {
        const auto operation = static_cast<ContainerOperation>(source.unsignedImmediate);
        const bool write = operation != ContainerOperation::Length && operation != ContainerOperation::Rows &&
                           operation != ContainerOperation::Columns && operation != ContainerOperation::Read &&
                           operation != ContainerOperation::TryFront && operation != ContainerOperation::TryBack &&
                           operation != ContainerOperation::Peek && operation != ContainerOperation::TryPeek &&
                           operation != ContainerOperation::Contains && operation != ContainerOperation::TryGet &&
                           operation != ContainerOperation::Count && operation != ContainerOperation::GetFirst &&
                           operation != ContainerOperation::TryGetFirst && operation != ContainerOperation::GetAll;
        // Read/Write are the two terminal halves of an internal compound
        // assignment; other calls consume one ephemeral receiver capability.
        access(source.first, write, operation != ContainerOperation::Read && operation != ContainerOperation::Write);
        break;
    }
    case Opcode::ContainerCursorBegin:
        if (source.immediate == static_cast<std::int64_t>(ContainerIterationMode::Snapshot))
        {
            access(source.first);
        }
        break;
    case Opcode::ContainerCursorNext:
        target.cursorAdvance = parent;
        access(source.first);
        break;
    case Opcode::ContainerCursorRead:
        access(source.first);
        break;
    case Opcode::StringCodepointNext:
    case Opcode::StringGraphemeNext:
        access(source.first);
        access(source.second, true);
        access(source.third, true);
        break;
    case Opcode::GeneratorNext:
        access(source.first, true);
        break;
    case Opcode::LoadGlobal:
    case Opcode::StoreGlobal:
        graph.accesses.push_back(
            {.root = Graph::kGlobalRoot | source.global, .write = source.opcode == Opcode::StoreGlobal});
        if (source.opcode == Opcode::StoreGlobal)
        {
            referenceAccess(source.first);
        }
        ordinaryResult = source.opcode == Opcode::LoadGlobal;
        break;
    case Opcode::ConvertArray:
    case Opcode::ConvertIntegerChecked:
    case Opcode::ConvertNumericChecked:
    case Opcode::ConvertCharChecked:
    case Opcode::ScalarToString:
    case Opcode::ValidateEnum:
    case Opcode::NegateI32Checked:
    case Opcode::BitwiseNotI32:
    case Opcode::MapLength:
    case Opcode::NegateFloat:
    case Opcode::FloatFloor:
    case Opcode::FloatCeil:
    case Opcode::FloatTruncate:
    case Opcode::FloatRoundTiesToEven:
    case Opcode::FloatRoundTiesAwayFromZero:
    case Opcode::FloatIsNaN:
    case Opcode::FloatIsFinite:
    case Opcode::FloatIsInfinity:
    case Opcode::StringTrim:
    case Opcode::StringTrimStart:
    case Opcode::StringTrimEnd:
    case Opcode::StringToUpper:
    case Opcode::StringToLower:
    case Opcode::UnicodeNormalizeNfc:
    case Opcode::UnicodeNormalizeNfd:
    case Opcode::UnicodeIsNormalizedNfc:
    case Opcode::UnicodeIsNormalizedNfd:
    case Opcode::MakeStringBytesView:
    case Opcode::MakeStringCodepointsView:
    case Opcode::MakeStringGraphemesView:
    case Opcode::StringViewLength:
    case Opcode::NotBool:
        referenceAccess(source.first);
        break;
    case Opcode::StringViewSubstring:
    case Opcode::StringViewFind:
    case Opcode::StringViewFindLast:
    case Opcode::StringReplace:
    case Opcode::StringReplaceFirst:
    case Opcode::MapTryGet:
        referenceAccess(source.third);
        [[fallthrough]];
    default:
        referenceAccess(source.first);
        referenceAccess(source.second);
        break;
    }
    switch (source.opcode)
    {
    case Opcode::Call:
    case Opcode::NativeCall:
    case Opcode::HostCall:
    case Opcode::CreateOperation:
    case Opcode::SpawnOperation:
    case Opcode::GeneratorCreate:
    case Opcode::ContainerCall:
    case Opcode::MakeStruct:
    case Opcode::MakeArray:
    case Opcode::MakeMap:
    case Opcode::MakeContainer:
    case Opcode::ConcatStrings:
    case Opcode::LibraryCall:
    case Opcode::FloatApproxEqual:
        graph.spend(source.argumentCount);
        for (std::uint32_t index = 0; index < source.argumentCount; ++index)
        {
            referenceAccess(argument(source.argumentOffset + index), true);
        }
        break;
    default:
        break;
    }
    if (ordinaryResult && graph.contains(source.result) && type(source.result) != ValueType::Void)
    {
        access(source.result, true);
    }
    target.accessCount = Graph::index(graph.accesses.size()) - target.firstAccess;
    graph.instructions.push_back(target);
}

template <class Visit,
          class Parameter,
          class Type,
          class ReadOnly,
          class Unique,
          class Argument,
          class Field,
          class Cancellation>
Graph::Result buildAndVerify(Graph& graph,
                             std::uint32_t firstRegister,
                             std::uint32_t registerCount,
                             std::uint32_t parameterCount,
                             std::uint32_t blockCount,
                             std::uint32_t entry,
                             Visit&& visit,
                             Parameter&& parameter,
                             Type&& type,
                             ReadOnly&& readOnly,
                             Unique&& unique,
                             Argument&& argument,
                             Field&& field,
                             Cancellation& cancellation)
{
    bool createsReference = false;
    visit(
        [&](auto, const auto& instruction, auto)
        {
            if (cancellation.poll())
            {
                return false;
            }
            graph.spend(1);
            createsReference |= isReferenceDefinition(instruction.opcode) ||
                                instruction.opcode == decltype(instruction.opcode)::ContainerCursorBegin;
            return !createsReference;
        });
    if (cancellation.requested())
    {
        return std::unexpected(Graph::Cancelled{});
    }
    if (!createsReference)
    {
        // Parameter capabilities and their copies introduce no local loan.
        // Existing lifetime, argument-origin and global-effect proofs retain
        // responsibility for those accesses, including reference Move cycles.
        return {};
    }
    graph.reset(firstRegister, registerCount);
    for (std::uint32_t local = 0; local < registerCount; ++local)
    {
        if (cancellation.poll())
        {
            return std::unexpected(Graph::Cancelled{});
        }
        const std::uint32_t reg = firstRegister + local;
        if (type(reg) == ValueType::Reference || type(reg) == ValueType::ContainerCursor)
        {
            graph.registers[local] = Graph::index(graph.nodes.size());
            graph.nodes.push_back({.readOnly = type(reg) != ValueType::Reference || readOnly(reg),
                                   .cursor = type(reg) == ValueType::ContainerCursor});
        }
    }
    if (graph.nodes.empty())
    {
        return {};
    }
    for (std::uint32_t index = 0; index < parameterCount; ++index)
    {
        if (cancellation.poll())
        {
            return std::unexpected(Graph::Cancelled{});
        }
        graph.spend(1);
        const auto reg = parameter(index);
        graph.definitions[reg - firstRegister] = 2;
        const auto id = graph.node(reg);
        if (id != Graph::kNone)
        {
            graph.nodes[id].root = reg;
            graph.nodes[id].parameterRoot = reg;
            graph.nodes[id].parameter = graph.nodes[id].defined = true;
        }
    }
    visit(
        [&](auto, const auto& source, auto)
        {
            if (cancellation.poll())
            {
                return false;
            }
            using Opcode = decltype(source.opcode);
            graph.spend(1);
            if (graph.contains(source.result))
            {
                const std::uint32_t local = source.result - firstRegister;
                if (graph.definitions[local] < 2)
                {
                    ++graph.definitions[local];
                }
                if (source.opcode == Opcode::LoadI32 && isIntegerType(type(source.result)))
                {
                    graph.constants[local] = isUnsignedIntegerType(type(source.result)) ? source.unsignedImmediate
                                             : source.immediate >= 0 ? static_cast<std::uint64_t>(source.immediate)
                                                                     : std::numeric_limits<std::uint64_t>::max();
                }
            }
            if (source.opcode == Opcode::MakeReference && graph.contains(source.first))
            {
                graph.definitions[source.first - firstRegister] = 2;
            }
            // Some opcodes update output/in-out operands outside result. Such a
            // slot is not an immutable index even when its only result definition
            // is a literal. Reference writes are covered by the address escape above.
            const auto invalidateConstant = [&](std::uint32_t reg)
            {
                if (graph.contains(reg))
                {
                    graph.definitions[reg - firstRegister] = 2;
                }
            };
            if (source.opcode == Opcode::StringCodepointNext || source.opcode == Opcode::StringGraphemeNext)
            {
                invalidateConstant(source.second);
                invalidateConstant(source.third);
            }
            else if (source.opcode == Opcode::GeneratorNext)
            {
                invalidateConstant(source.first);
            }
            return true;
        });
    if (cancellation.requested())
    {
        return std::unexpected(Graph::Cancelled{});
    }
    graph.blocks.resize(blockCount);
    graph.entry = entry;
    std::uint32_t previous = Graph::kNone;
    visit(
        [&](std::uint32_t block, const auto& source, std::uint32_t branch)
        {
            if (cancellation.poll())
            {
                return false;
            }
            if (block != previous)
            {
                graph.blocks[block].first = Graph::index(graph.instructions.size());
                previous = block;
            }
            append(graph, source, type, unique, argument, field, branch);
            ++graph.blocks[block].count;
            return true;
        });
    for (std::uint32_t block = 0; block < blockCount; ++block)
    {
        graph.spend(1);
        auto& value = graph.blocks[block];
        if (block + 1 < blockCount && (value.count == 0 || !graph.instructions[value.first + value.count - 1].endsFlow))
        {
            value.fallthrough = block + 1;
        }
    }
    return graph.verify(cancellation);
}

template <class Cancellation>
std::expected<void, TypedIRVerificationError>
verifyTyped(const TypedProgram& program, const runtime::HostOwnershipTypes& ownership, Cancellation& cancellation)
{
    if (cancellation.requested())
    {
        return verificationCancelled();
    }
    if (program.referenceTypeCount() == 0)
    {
        return {};
    }
    Graph graph(std::pmr::get_default_resource(), 64ULL * 1024 * 1024, 64ULL * 1024 * 1024);
    for (IrFunctionId owner = 0; owner < program.functionCount(); ++owner)
    {
        const auto& function = program.function(owner);
        if (!needsProof(
                graph,
                function.firstRegister,
                function.registerCount,
                [&](auto reg)
                {
                    return program.registerType(reg);
                },
                cancellation))
        {
            if (cancellation.requested())
            {
                return verificationCancelled();
            }
            continue;
        }
        const auto visit = [&](auto&& visitor)
        {
            for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
            {
                if (cancellation.poll())
                {
                    return;
                }
                for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                     id = program.instruction(id).next)
                {
                    const auto& source = program.instruction(id);
                    const std::uint32_t branch =
                        source.opcode == IrOpcode::Jump || source.opcode == IrOpcode::JumpIfFalse
                            ? source.target - function.firstBlock
                            : Graph::kNone;
                    if (!visitor(block - function.firstBlock, source, branch))
                    {
                        return;
                    }
                }
            }
        };
        const auto result = buildAndVerify(
            graph,
            function.firstRegister,
            function.registerCount,
            function.parameterCount,
            function.blockCount,
            function.entryBlock - function.firstBlock,
            visit,
            [&](auto index)
            {
                return program.parameterRegister(function.parameterOffset + index);
            },
            [&](auto reg)
            {
                return program.registerType(reg);
            },
            [&](auto reg)
            {
                return program.referenceType(program.registerReferenceType(reg)).readOnly;
            },
            [&](auto reg)
            {
                return ownership.containsUnique({.type = program.registerType(reg),
                                                 .structType = program.registerStructType(reg),
                                                 .arrayType = program.registerArrayType(reg),
                                                 .containerType = program.registerContainerType(reg)});
            },
            [&](auto index)
            {
                return program.callArgument(index);
            },
            [&](auto index)
            {
                return program.fieldPathStep(index).fieldIndex;
            },
            cancellation);
        if (!result || cancellation.requested())
        {
            return verificationCancelled();
        }
        if (*result)
        {
            return std::unexpected(TypedIRVerificationError{**result, kConflict});
        }
    }
    return {};
}
}

std::expected<void, TypedIRVerificationError> verifyLocalBorrows(const TypedProgram& program,
                                                                 const runtime::HostOwnershipTypes& ownership,
                                                                 const std::stop_token& stop)
{
    if (!stop.stop_possible())
    {
        UncancelledVerification cancellation;
        return verifyTyped(program, ownership, cancellation);
    }
    VerificationCancellation cancellation(stop);
    return verifyTyped(program, ownership, cancellation);
}

std::expected<void, BytecodeVerificationError> verifyLocalBorrows(const BytecodeProgram& program,
                                                                  const runtime::HostOwnershipTypes& ownership,
                                                                  VerificationBudget& budget,
                                                                  std::uint64_t persistentScratchBytes)
{
    if (program.referenceTypes.empty())
    {
        return {};
    }
    if (auto memory = requireScratch(budget, persistentScratchBytes); !memory)
    {
        return memory;
    }
    Graph graph(budget.resource(), budget.maximumScratchBytes() - persistentScratchBytes, budget.remainingWork());
    runtime::VerificationBuffer<std::uint32_t> leaders(graph.memory());
    UncancelledVerification cancellation;
    std::optional<SourceRange> conflict;
    for (const auto& function : program.functions)
    {
        if (!needsProof(
                graph,
                function.firstRegister,
                function.registerCount,
                [&](auto reg)
                {
                    return program.registerTypes[reg];
                },
                cancellation))
        {
            continue;
        }
        leaders.clear();
        leaders.push_back(0);
        leaders.push_back(Graph::index(function.entryOffset));
        graph.spend(function.instructions.size());
        for (std::uint32_t at = 0; at < function.instructions.size(); ++at)
        {
            const auto& source = function.instructions[at];
            if (source.opcode == BytecodeOpcode::Jump || source.opcode == BytecodeOpcode::JumpIfFalse)
            {
                leaders.push_back(Graph::index(source.target));
            }
            if ((source.opcode == BytecodeOpcode::Jump || source.opcode == BytecodeOpcode::JumpIfFalse ||
                 source.opcode == BytecodeOpcode::Return) &&
                at + 1 < function.instructions.size())
            {
                leaders.push_back(at + 1);
            }
        }
        graph.spend(leaders.size() * std::bit_width(leaders.size()));
        std::sort(leaders.begin(), leaders.end());
        leaders.resize(static_cast<std::size_t>(std::unique(leaders.begin(), leaders.end()) - leaders.begin()));
        const auto blockOf = [&](std::size_t offset)
        {
            graph.spend(std::bit_width(leaders.size()));
            return static_cast<std::uint32_t>(std::lower_bound(leaders.begin(), leaders.end(), offset) -
                                              leaders.begin());
        };
        const auto visit = [&](auto&& visitor)
        {
            for (std::uint32_t block = 0; block < leaders.size(); ++block)
            {
                const auto end = block + 1 < leaders.size() ? leaders[block + 1] : function.instructions.size();
                for (auto at = leaders[block]; at < end; ++at)
                {
                    const auto& source = function.instructions[at];
                    const auto branch =
                        source.opcode == BytecodeOpcode::Jump || source.opcode == BytecodeOpcode::JumpIfFalse
                            ? blockOf(source.target)
                            : Graph::kNone;
                    if (!visitor(block, source, branch))
                    {
                        return;
                    }
                }
            }
        };
        const auto result = buildAndVerify(
            graph,
            function.firstRegister,
            function.registerCount,
            Graph::index(function.parameterRegisters.size()),
            Graph::index(leaders.size()),
            blockOf(function.entryOffset),
            visit,
            [&](auto index)
            {
                return function.parameterRegisters[index];
            },
            [&](auto reg)
            {
                return program.registerTypes[reg];
            },
            [&](auto reg)
            {
                return program.referenceTypes[program.registerReferenceTypes[reg]].readOnly;
            },
            [&](auto reg)
            {
                return ownership.containsUnique({.type = program.registerTypes[reg],
                                                 .structType = program.registerStructTypes[reg],
                                                 .arrayType = program.registerArrayTypes[reg],
                                                 .containerType = program.registerContainerTypes[reg]});
            },
            [&](auto index)
            {
                return program.callArguments[index];
            },
            [&](auto index)
            {
                return program.fieldPathSteps[index].fieldIndex;
            },
            cancellation);
        if (!result)
        {
            return fail({}, "unexpected local borrow proof cancellation");
        }
        conflict = *result;
        if (conflict)
        {
            break;
        }
    }
    if (auto work = consumeWork(budget, graph.workUnits()); !work)
    {
        return work;
    }
    return conflict ? fail(*conflict, kConflict) : VerificationResult{};
}
}
