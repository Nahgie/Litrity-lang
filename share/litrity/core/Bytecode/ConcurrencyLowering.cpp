#include "Bytecode/ConcurrencyLowering.h"

#include <limits>
#include <memory>
#include <vector>
#include <cstdint>

namespace litrity::detail
{
namespace
{
using Result = std::expected<void, BytecodeGenerationError>;

Result fail(SourceRange range, const char* message)
{
    return std::unexpected(BytecodeGenerationError{range, message});
}

bool fits(std::uint32_t offset, std::uint32_t count, std::size_t size) noexcept
{
    return static_cast<std::uint64_t>(offset) + count <= size;
}
}

Result lowerBytecodeConcurrency(const TypedProgram& source,
                                BytecodeProgram& destination,
                                std::span<const BytecodeOffset> instructionOffsets)
{
    if (!source.requiresConcurrency())
    {
        return {};
    }
    if (destination.functions.size() < source.functionCount() || instructionOffsets.size() != source.instructionCount())
    {
        return fail({}, "concurrency instruction projection has inconsistent dimensions");
    }

    struct Patch
    {
        IrFunctionId owner;
        BytecodeOffset offset;
        IrOperationId operation;
        std::uint32_t arguments;
    };

    std::vector<Patch> patches;
    std::vector<std::shared_ptr<BytecodeConcurrency>> records(source.functionCount());
    std::vector<IrOperationId> localIds(source.operationCount(), kInvalidIrOperationId);
    const auto record = [&](IrFunctionId owner) -> BytecodeConcurrency&
    {
        auto& value = records[owner];
        if (!value)
        {
            auto* resource = destination.functions[owner].instructions.get_allocator().resource();
            value = std::allocate_shared<BytecodeConcurrency>(
                std::pmr::polymorphic_allocator<BytecodeConcurrency>(resource), resource);
            value->kind = source.function(owner).kind;
        }
        return *value;
    };
    // First pass assigns only creation sites that survive reachable-code
    // emission. Dead descriptors cannot inflate a live function's frame.
    for (IrFunctionId owner = 0; owner < source.functionCount(); ++owner)
    {
        const auto& function = source.function(owner);
        if (destination.functions[owner].concurrency)
        {
            return fail(function.range, "concurrency metadata was already projected");
        }
        if (function.kind != FunctionKind::Ordinary)
        {
            static_cast<void>(record(owner));
        }
        for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
        {
            if (!source.block(block).reachable)
            {
                continue;
            }
            for (auto id = source.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = source.instruction(id).next)
            {
                const auto& instruction = source.instruction(id);
                if (instructionOffsets[id] >= destination.functions[owner].instructions.size())
                {
                    return fail(instruction.range, "emitted concurrency instruction has no code offset");
                }
                switch (instruction.opcode)
                {
                case IrOpcode::CreateOperation:
                case IrOpcode::SpawnOperation:
                case IrOpcode::GeneratorCreate:
                {
                    if (instruction.operation >= localIds.size() ||
                        localIds[instruction.operation] != kInvalidIrOperationId ||
                        source.operation(instruction.operation).owner != owner ||
                        source.operation(instruction.operation).callee != instruction.callee)
                    {
                        return fail(instruction.range, "invalid operation creation projection");
                    }
                    auto& metadata = record(owner);
                    if (metadata.callees.size() >= kInvalidIrOperationId)
                    {
                        return fail(instruction.range, "too many function-local operations");
                    }
                    localIds[instruction.operation] = static_cast<IrOperationId>(metadata.callees.size());
                    metadata.callees.push_back(instruction.callee);
                    break;
                }
                default:
                    break;
                }
            }
        }
    }
    for (IrFunctionId owner = 0; owner < source.functionCount(); ++owner)
    {
        const auto& function = source.function(owner);
        for (auto block = function.firstBlock; block < function.firstBlock + function.blockCount; ++block)
        {
            if (!source.block(block).reachable)
            {
                continue;
            }
            for (auto id = source.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = source.instruction(id).next)
            {
                const auto& instruction = source.instruction(id);
                if (instruction.opcode < IrOpcode::CreateOperation || instruction.opcode > IrOpcode::OperationScopeEnd)
                {
                    continue;
                }
                auto& metadata = record(owner);
                IrOperationId local = kInvalidIrOperationId;
                if (instruction.operation != kInvalidIrOperationId)
                {
                    if (instruction.operation >= localIds.size() ||
                        source.operation(instruction.operation).owner != owner ||
                        localIds[instruction.operation] == kInvalidIrOperationId)
                    {
                        return fail(instruction.range, "operation operand has no emitted local owner");
                    }
                    local = localIds[instruction.operation];
                }
                auto arguments = destination.functions[owner].instructions[instructionOffsets[id]].argumentOffset;
                if (instruction.opcode == IrOpcode::AwaitAll)
                {
                    if (!fits(instruction.argumentOffset, instruction.argumentCount, source.operationArgumentCount()) ||
                        metadata.arguments.size() >
                            std::numeric_limits<std::uint32_t>::max() - instruction.argumentCount)
                    {
                        return fail(instruction.range, "aggregate operation arguments exceed their projection bounds");
                    }
                    arguments = static_cast<std::uint32_t>(metadata.arguments.size());
                    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                    {
                        const auto operation = source.operationArgument(instruction.argumentOffset + index);
                        if (operation >= localIds.size() || source.operation(operation).owner != owner ||
                            localIds[operation] == kInvalidIrOperationId)
                        {
                            return fail(instruction.range, "aggregate argument has no emitted local owner");
                        }
                        metadata.arguments.push_back(localIds[operation]);
                    }
                }
                patches.push_back({owner, instructionOffsets[id], local, arguments});
            }
        }
    }
    for (std::size_t index = 0; index < source.suspensionCount(); ++index)
    {
        const auto& point = source.suspension(index);
        if (point.owner >= source.functionCount() || point.instruction >= instructionOffsets.size() ||
            point.resume >= instructionOffsets.size())
        {
            return fail({}, "suspension projection has an invalid owner or instruction");
        }
        if (instructionOffsets[point.instruction] == kInvalidBytecodeOffset)
        {
            continue;
        }
        const auto& function = destination.functions[point.owner];
        if (instructionOffsets[point.resume] >= function.instructions.size() ||
            !fits(point.liveOffset, point.liveCount, source.suspensionRegisterCount()) ||
            !fits(point.cleanupOffset, point.cleanupCount, source.suspensionCleanupCount()))
        {
            return fail(function.range, "suspension projection exceeds its source or code bounds");
        }
        auto& metadata = record(point.owner);
        if (metadata.liveRegisters.size() > std::numeric_limits<std::uint32_t>::max() - point.liveCount ||
            metadata.cleanup.size() > std::numeric_limits<std::uint32_t>::max() - point.cleanupCount)
        {
            return fail(function.range, "suspension projection exceeds its local table limits");
        }
        BytecodeSuspension projected{.instruction = instructionOffsets[point.instruction],
                                     .resume = instructionOffsets[point.resume],
                                     .liveOffset = static_cast<std::uint32_t>(metadata.liveRegisters.size()),
                                     .liveCount = point.liveCount,
                                     .cleanupOffset = static_cast<std::uint32_t>(metadata.cleanup.size())};
        for (std::uint32_t item = 0; item < point.liveCount; ++item)
        {
            metadata.liveRegisters.push_back(source.suspensionRegister(point.liveOffset + item));
        }
        for (std::uint32_t item = 0; item < point.cleanupCount; ++item)
        {
            const auto operation = source.suspensionCleanup(point.cleanupOffset + item);
            if (operation >= localIds.size() || source.operation(operation).owner != point.owner)
            {
                return fail(function.range, "suspension cleanup crosses operation ownership");
            }
            if (localIds[operation] != kInvalidIrOperationId)
            {
                metadata.cleanup.push_back(localIds[operation]);
                ++projected.cleanupCount;
            }
        }
        metadata.suspensions.push_back(projected);
    }
    for (const auto& patch : patches)
    {
        auto& instruction = destination.functions[patch.owner].instructions[patch.offset];
        instruction.operation = patch.operation;
        instruction.argumentOffset = patch.arguments;
    }
    for (IrFunctionId owner = 0; owner < source.functionCount(); ++owner)
    {
        destination.functions[owner].concurrency = std::move(records[owner]);
    }
    return {};
}
}
