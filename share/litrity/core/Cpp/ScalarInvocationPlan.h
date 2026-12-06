#pragma once

#include "Compiler/TypedIR.h"
#include "Cpp/ExecutionPlan.h"
#include "Cpp/ScalarTailCallPlan.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <span>
#include <stop_token>
#include <vector>

namespace litrity::cpp_detail
{

// A second invocation arm only: the ordinary continuation graph is unchanged.
// A closed scalar body cannot allocate, publish, suspend or change its domain.
// Certified self edges reuse local scratch; every other physical edge is bounded.
class ScalarInvocationPlan
{
public:
    static constexpr std::uint8_t kMaximumDepth = ExecutionPlan::kMaximumDirectDepth;

    explicit ScalarInvocationPlan(std::pmr::memory_resource* resource)
        : functions_(resource)
    {
    }

    [[nodiscard]] bool prepare(const TypedProgram& program,
                               const ExecutionPlan& execution,
                               const std::stop_token& stop,
                               bool enabled,
                               std::span<const IrFunctionId> publicRoots = {})
    {
        ready_ = false;
        functions_.clear();
        if (!enabled || stop.stop_requested())
        {
            return !stop.stop_requested();
        }
        auto* resource = functions_.get_allocator().resource();
        std::pmr::vector<std::size_t> offsets(resource);
        std::pmr::vector<IrFunctionId> callees(resource);
        functions_.resize(program.functionCount());
        for (IrFunctionId id = 0; id < program.functionCount(); ++id)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            offsets.push_back(callees.size());
            const auto& body = program.function(id);
            auto& result = functions_[id];
            result.localRegisters = body.registerCount;
            result.allowed = body.kind == FunctionKind::Ordinary && !body.isInitializer &&
                             body.registerCount <= ExecutionPlan::kMaximumDirectRegisters && body.blockCount != 0 &&
                             body.blockCount <= 128 && body.entryBlock >= body.firstBlock &&
                             body.entryBlock - body.firstBlock < body.blockCount && scalar(body.returnType) &&
                             body.returnEnumType == kInvalidIrEnumId && body.returnStructType == kInvalidIrStructId &&
                             body.returnArrayType == kInvalidIrArrayId &&
                             body.returnContainerType == kInvalidIrContainerId;
            if (!result.allowed)
            {
                continue;
            }
            for (std::uint32_t index = 0; index < body.registerCount; ++index)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto value = body.firstRegister + index;
                const IrTypeMetadata type = program.registerMetadata(value);
                result.allowed &= scalar(type.type) && type == IrTypeMetadata{.type = type.type};
            }
            std::size_t visited = 0;
            // Include dead blocks conservatively; no hidden effect or call edge
            // can acquire an exclusive certificate through unreachable metadata.
            for (std::uint32_t block = 0; block < body.blockCount && result.allowed; ++block)
            {
                for (auto cursor = program.block(body.firstBlock + block).firstInstruction;
                     cursor != kInvalidIrInstructionId;
                     cursor = program.instruction(cursor).next)
                {
                    if (stop.stop_requested())
                    {
                        return false;
                    }
                    if (++visited > 1024)
                    {
                        result.allowed = false;
                        break;
                    }
                    const auto& instruction = program.instruction(cursor);
                    if (instruction.global != kInvalidIrGlobalId)
                    {
                        result.allowed = false;
                        break;
                    }
                    if (instruction.opcode == IrOpcode::Call)
                    {
                        result.leaf = false;
                        if (instruction.callee == id)
                        {
                            result.tail = true;
                            result.allowed &= ScalarTailCallPlan::tailCall(program, instruction);
                        }
                        else
                        {
                            result.callsOther = true;
                            callees.push_back(instruction.callee);
                        }
                    }
                    else if (!ScalarTailCallPlan::scalarOperation(instruction.opcode))
                    {
                        result.allowed = false;
                        break;
                    }
                }
            }
        }
        offsets.push_back(callees.size());
        // Preserve the old tail body's leaf-only rule. Acyclic callers may
        // surround that body, but a recursive body gains no new nested effects.
        for (IrFunctionId id = 0; id < program.functionCount(); ++id)
        {
            auto& result = functions_[id];
            if (!result.allowed || !result.tail)
            {
                continue;
            }
            for (auto index = offsets[id]; index < offsets[id + 1]; ++index)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto callee = callees[index];
                result.allowed &= functions_[callee].allowed && functions_[callee].leaf && !execution.framed(callee);
            }
        }
        for (std::uint8_t pass = 0; pass < kMaximumDepth; ++pass)
        {
            bool changed = false;
            for (IrFunctionId id = 0; id < program.functionCount(); ++id)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                auto& result = functions_[id];
                if (!result.allowed || result.depth != 0)
                {
                    continue;
                }
                std::uint8_t depth = 0;
                std::uint32_t registers = 0;
                bool bounded = true;
                for (auto index = offsets[id]; index < offsets[id + 1]; ++index)
                {
                    const auto& callee = functions_[callees[index]];
                    if (callee.depth == 0)
                    {
                        bounded = false;
                        break;
                    }
                    depth = std::max(depth, callee.depth);
                    registers = std::max(registers, callee.registers);
                }
                if (bounded && depth < kMaximumDepth &&
                    result.localRegisters <= ExecutionPlan::kMaximumDirectRegisters - registers)
                {
                    result.depth = static_cast<std::uint8_t>(depth + 1);
                    result.registers = registers + result.localRegisters;
                    changed = true;
                }
            }
            if (!changed)
            {
                break;
            }
        }
        // A public closed call graph can reuse the same scalar definitions with
        // factory-local logical counters. Mark only its bounded transitive callees.
        for (const auto id : publicRoots)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            if (id < functions_.size() && functions_[id].depth != 0 && functions_[id].callsOther)
            {
                functions_[id].localRoot = true;
                functions_[id].localBody = true;
            }
        }
        for (std::uint8_t depth = kMaximumDepth; !publicRoots.empty() && depth != 0; --depth)
        {
            for (IrFunctionId id = 0; id < program.functionCount(); ++id)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                if (functions_[id].localBody && functions_[id].depth == depth)
                {
                    for (auto index = offsets[id]; index < offsets[id + 1]; ++index)
                    {
                        functions_[callees[index]].localBody = true;
                    }
                }
            }
        }
        ready_ = !stop.stop_requested();
        return ready_;
    }

    [[nodiscard]] bool selected(IrFunctionId id) const noexcept
    {
        return ready_ && id < functions_.size() && functions_[id].depth != 0;
    }

    [[nodiscard]] bool tailRecursive(IrFunctionId id) const noexcept
    {
        return selected(id) && functions_[id].tail;
    }

    [[nodiscard]] bool localRoot(IrFunctionId id) const noexcept
    {
        return selected(id) && functions_[id].localRoot;
    }

    [[nodiscard]] bool localBody(IrFunctionId id) const noexcept
    {
        return selected(id) && functions_[id].localBody;
    }

    [[nodiscard]] bool selfOnlyTail(IrFunctionId id) const noexcept
    {
        return tailRecursive(id) && !functions_[id].callsOther;
    }

private:
    struct Function
    {
        std::uint32_t localRegisters = 0;
        std::uint32_t registers = 0;
        std::uint8_t depth = 0;
        bool allowed = false;
        bool leaf = true;
        bool tail = false;
        bool callsOther = false;
        bool localRoot = false;
        bool localBody = false;
    };

    [[nodiscard]] static bool scalar(ValueType value) noexcept
    {
        return isIntegerType(value) || value == ValueType::Bool;
    }

    std::pmr::vector<Function> functions_;
    bool ready_ = false;
};

} // namespace litrity::cpp_detail
