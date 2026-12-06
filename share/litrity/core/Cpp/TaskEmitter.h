#pragma once

#include "Cpp/ExecutionEmitter.h"
#include "Cpp/ExecutionPlan.h"

namespace litrity::cpp_detail
{

template <typename Writer> class TaskEmitter
{
public:
    explicit TaskEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void wrapper(IrFunctionId function)
    {
        const auto& body = writer_.program_.function(function);
        writer_.signature(function);
        writer_.append("\n{\n    cpp_runtime::TaskSlot<State> task;\n    auto storage = task.create<CompiledFrame");
        writer_.number(function);
        writer_.append(", ");
        writer_.type(body.returnType, body.returnArrayType, body.returnStructType, body.returnContainerType);
        writer_.append(">(\n        state, dispatchFrame<Metered>, callSite, caller);\n");
        writer_.append(
            "    if (!storage)\n    {\n        return std::unexpected(Failure{storage.error(), callSite, caller});\n");
        writer_.append("    }\n    [[maybe_unused]] auto& captured = **storage;\n");
        ExecutionEmitter<Writer>(writer_).capture(function, nullptr);
        writer_.append("    const auto ran = task.runRoot(callSite, caller);\n    if (!ran)\n    {\n");
        if (writer_.hasForeign_)
        {
            writer_.append("        state.host.retainFailureStatus(state.tasks.failureHostStatus());\n");
        }
        writer_.append("        return std::unexpected(ran.error());\n    }\n");
        if (body.returnType == ValueType::Void)
        {
            writer_.append("    return {};\n}\n");
            return;
        }
        writer_.append("    const auto result = task.result<");
        writer_.type(body.returnType, body.returnArrayType, body.returnStructType, body.returnContainerType);
        writer_.append(">(state);\n    if (!result)\n    {\n");
        writer_.append("        return std::unexpected(Failure{result.error(), callSite, caller});\n    }\n");
        if (writer_.isInline(body.returnType))
        {
            writer_.append("    const auto moved = output.moveFrom(**result);\n    if (!moved)\n    {\n");
            writer_.append("        return std::unexpected(Failure{moved.error(), callSite, caller});\n    }\n");
            writer_.append("    return {};\n}\n");
        }
        else
        {
            writer_.append(writer_.isManaged(body.returnType) ? "    return std::move(**result);\n}\n"
                                                              : "    return **result;\n}\n");
        }
    }

    void create(const IrInstruction& instruction)
    {
        context();
        if (instruction.opcode == IrOpcode::SpawnOperation)
        {
            cancellation();
        }
        writer_.append("    {\n        auto storage = ");
        slot(instruction.operation);
        writer_.append(".create<CompiledFrame");
        writer_.number(instruction.callee);
        writer_.append(", ");
        resultType(instruction.operation);
        switch (writer_.executionPlan_.taskState(instruction.operation))
        {
        case ExecutionPlan::TaskStateKind::Independent:
            writer_.append(writer_.blockingBorrowDomain(instruction.callee) ? ", BlockingReferenceState"
                                                                            : ", WorkerState");
            break;
        case ExecutionPlan::TaskStateKind::Adaptive:
            writer_.append(", cpp_runtime::AdaptiveTaskState<State, WorkerState>");
            break;
        default:
            break;
        }
        writer_.append(">(\n            state, dispatchFrame<Metered>, ");
        writer_.location(writer_.range_);
        writer_.append(", ");
        writer_.number(writer_.function_);
        writer_.append(writer_.options_.executable ? "U, &control);\n" : "U);\n");
        writer_.append("        if (!storage)\n        {\n            return ");
        writer_.failure("storage.error()");
        writer_.append(";\n        }\n        [[maybe_unused]] auto& captured = **storage;\n");
        ExecutionEmitter<Writer>(writer_).capture(instruction.callee, &instruction);
        if (instruction.opcode == IrOpcode::SpawnOperation)
        {
            writer_.append("        const auto started = ");
            slot(instruction.operation);
            start(true);
            schedulerStatus("started");
        }
        writer_.append("    }\n");
    }

    void await(const IrInstruction& instruction, IrInstructionId id)
    {
        const bool all = instruction.opcode == IrOpcode::AwaitAll;
        writer_.append("a");
        writer_.number(id);
        writer_.append(":;\n");
        context();
        cancellation();
        writer_.append("    {\n");
        const std::uint32_t count = all ? instruction.argumentCount : 1U;
        for (std::uint32_t index = 0; index < count; ++index)
        {
            if (all)
            {
                writer_.append("        {\n");
            }
            writer_.append("        const auto started = ");
            const auto operation =
                all ? writer_.program_.operationArgument(instruction.argumentOffset + index) : instruction.operation;
            slot(operation);
            start(false, all);
            schedulerStatus("started");
            if (all)
            {
                writer_.append("        suspended.awaited");
                writer_.number(id);
                writer_.append("[");
                writer_.number(index);
                writer_.append("] = *started;\n        }\n");
            }
        }
        writer_.append("        const auto ready = state.job->waitFor(");
        if (all)
        {
            writer_.append("suspended.awaited");
            writer_.number(id);
        }
        else
        {
            writer_.append("std::span(std::addressof(*started), 1)");
        }
        writer_.append(");\n");
        schedulerStatus("ready");
        writer_.append("        if (!*ready)\n        {\n            suspended.next = ");
        ExecutionEmitter<Writer>(writer_).resumeValue(id, true);
        writer_.append("U;\n");
        ExecutionEmitter<Writer>(writer_).cleanup(id);
        writer_.append("            return cpp_runtime::FrameStep::Suspended;\n        }\n");
        if (instruction.result != kInvalidIrRegister)
        {
            if (all)
            {
                collect(instruction);
            }
            else
            {
                extract(instruction);
            }
        }
        for (std::uint32_t index = 0; index < count; ++index)
        {
            writer_.append("        {\n            const auto joined = ");
            slot(all ? writer_.program_.operationArgument(instruction.argumentOffset + index) : instruction.operation);
            writer_.append(".join(*state.job);\n");
            schedulerStatus("joined");
            writer_.append("        }\n");
        }
        writer_.append("    }\n");
    }

    void yield(const IrInstruction& instruction, IrInstructionId id)
    {
        context();
        cancellation();
        writer_.append("    suspended.next = ");
        ExecutionEmitter<Writer>(writer_).resumeValue(instruction.next);
        writer_.append("U;\n");
        ExecutionEmitter<Writer>(writer_).cleanup(id);
        writer_.append("    return cpp_runtime::FrameStep::Reschedule;\ns");
        writer_.number(instruction.next);
        writer_.append(":;\n");
    }

    void endScope(IrOperationId operation)
    {
        context();
        cancellation();
        if (writer_.program_.function(writer_.program_.operation(operation).callee).kind == FunctionKind::Generator)
        {
            return;
        }
        // This boundary belongs to one declaration. An enclosing scope may
        // still own another pending child which it will join later.
        writer_.append("    if (!");
        slot(operation);
        writer_.append(".empty())\n    {\n        return ");
        writer_.failure("DiagnosticCode::InternalFailure");
        writer_.append(";\n    }\n");
    }

private:
    Writer& writer_;

    void start(bool spawned, bool aggregate = false)
    {
        writer_.append(spawned ? ".start(state, true, " : ".start(state, false, ");
        writer_.location(writer_.range_);
        writer_.append(", ");
        writer_.number(writer_.function_);
        writer_.append(aggregate ? "U, true);\n" : "U);\n");
    }

    void slot(IrOperationId operation)
    {
        writer_.append("suspended.o");
        writer_.number(operation);
    }

    void resultType(IrOperationId operation)
    {
        const auto& callee = writer_.program_.function(writer_.program_.operation(operation).callee);
        writer_.type(callee.returnType, callee.returnArrayType, callee.returnStructType, callee.returnContainerType);
    }

    void context()
    {
        writer_.append("    if (state.job == nullptr)\n    {\n        return ");
        writer_.failure("DiagnosticCode::InternalFailure");
        writer_.append(";\n    }\n");
    }

    void cancellation()
    {
        writer_.append("    if (state.tasks.failed() || state.job->cancellationPoint())\n    {\n");
        writer_.append("        return cpp_runtime::FrameStep::Suspended;\n    }\n");
    }

    void schedulerStatus(std::string_view variable)
    {
        writer_.append("        if (!");
        writer_.append(variable);
        writer_.append(")\n        {\n            if (");
        writer_.append(variable);
        writer_.append(".error() == concurrency::SchedulerError::Cancelled)\n            {\n");
        writer_.append("                return cpp_runtime::FrameStep::Suspended;\n            }\n");
        writer_.append("            return std::unexpected(cpp_runtime::TaskRuntime::translate(\n                ");
        writer_.append(variable);
        writer_.append(".error(), ");
        writer_.location(writer_.range_);
        writer_.append(", ");
        writer_.number(writer_.function_);
        writer_.append("U));\n        }\n");
    }

    void extract(const IrInstruction& instruction)
    {
        writer_.append("        {\n            const auto result = ");
        slot(instruction.operation);
        writer_.append(".result<");
        resultType(instruction.operation);
        writer_.append(">(state);\n            if (!result)\n            {\n                return ");
        writer_.failure("result.error()");
        writer_.append(";\n            }\n");
        const auto type = writer_.program_.registerType(instruction.result);
        if (writer_.isInline(type))
        {
            writer_.append("            const auto moved = ");
            writer_.reg(instruction.result);
            writer_.append(".moveFrom(**result);\n            if (!moved)\n            {\n                return ");
            writer_.failure("moved.error()");
            writer_.append(";\n            }\n");
        }
        else
        {
            writer_.append("            ");
            writer_.reg(instruction.result);
            writer_.append(writer_.isManaged(type) ? " = std::move(**result);\n" : " = **result;\n");
        }
        writer_.append("        }\n");
    }

    void collect(const IrInstruction& instruction)
    {
        writer_.append("        {\n            auto value = ");
        writer_.registerType(instruction.result);
        writer_.append("::create(state.memory, ");
        writer_.number(instruction.argumentCount);
        writer_.append("U,\n                [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>\n");
        writer_.append("                {\n");
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            const auto operation = writer_.program_.operationArgument(instruction.argumentOffset + index);
            writer_.append("                    {\n                        const auto result = ");
            slot(operation);
            writer_.append(".result<");
            resultType(operation);
            writer_.append(">(state);\n                        if (!result)\n                        {\n");
            writer_.append(
                "                            return std::unexpected(result.error());\n                        }\n");
            writer_.append(
                "                        const auto added = cpp_runtime::appendTaskResult(elements, **result);\n");
            writer_.append(
                "                        if (!added)\n                        {\n                            return added;\n");
            writer_.append("                        }\n                    }\n");
        }
        writer_.append("                    return {};\n                });\n            if (!value)\n            {\n");
        writer_.append("                return ");
        writer_.failure("value.error()");
        writer_.append(";\n            }\n            ");
        writer_.reg(instruction.result);
        writer_.append(" = std::move(*value);\n        }\n");
    }
};

}
