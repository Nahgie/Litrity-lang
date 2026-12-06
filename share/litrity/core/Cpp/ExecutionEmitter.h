#pragma once

#include <cstdint>

#include "Compiler/TypedIR.h"
#include "Compiler/HostExecution.h"
#include "Cpp/BranchedElementEmitter.h"

namespace litrity::cpp_detail
{

// Typed function bodies execute one bounded step. Explicit continuation records
// keep Litrity recursion and teardown independent of the host's native stack.
template <typename Writer> class ExecutionEmitter
{
    using LocalFrame = typename Writer::LocalFrameKind;

public:
    explicit ExecutionEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void declarations()
    {
        const auto& program = writer_.program_;
        for (IrFunctionId function = 0; function < program.functionCount() && !writer_.failed_; ++function)
        {
            if (!writer_.executionPlan_.framed(function))
            {
                continue;
            }
            const auto local = selectLocalFrame(function);
            if (local != LocalFrame::None)
            {
                if (writer_.localFrames_.empty())
                {
                    writer_.localFrames_.resize(program.functionCount());
                }
                writer_.localFrames_[function] = local;
            }
            const auto& body = program.function(function);
            writer_.append("struct CompiledFrame");
            writer_.number(function);
            writer_.append("\n{\n    [[maybe_unused]] static constexpr std::uint32_t kFunction = ");
            writer_.number(function);
            writer_.append(
                "U;\n    [[maybe_unused]] static constexpr auto kFrameBytes = runtime::logicalCallFrameBytes(");
            writer_.number(body.registerCount);
            writer_.append("U, ");
            writer_.number(writer_.executionPlan_.operations(function).size());
            writer_.append("U);\n    [[maybe_unused]] static constexpr auto kLocation = ");
            writer_.location(body.range);
            writer_.append(";\n    [[maybe_unused]] static constexpr bool kGenerator = ");
            writer_.append(body.kind == FunctionKind::Generator ? "true" : "false");
            if (writer_.options_.executable)
            {
                writer_.append(";\n    static constexpr bool kCaptureTrace = true");
            }
            writer_.append(";\n    [[maybe_unused]] static constexpr bool kBlocking = ");
            writer_.append(isBlockingHostFunction(program, function) ? "true" : "false");
            writer_.append(";\n");
            if (local == LocalFrame::None)
            {
                writer_.append("    std::uint32_t next = ");
                writer_.number(kInvalidIrInstructionId);
                writer_.append("U;\n");
            }
            if (writer_.blockingBorrowDomain(function))
            {
                writer_.append("    cpp_runtime::MemoryDomain* borrowedMemory = nullptr;\n");
            }
            for (std::uint32_t index = 0; index < body.registerCount && !writer_.failed_; ++index)
            {
                const std::uint32_t value = body.firstRegister + index;
                writer_.append("    ");
                writer_.registerType(value);
                writer_.append(" ");
                writer_.registerName(value);
                writer_.append(";\n");
            }
            const bool ownsCallFrame = writer_.executionPlan_.ownsCallFrame(function);
            if (ownsCallFrame)
            {
                writer_.append("    cpp_runtime::FrameSlot activeCall;\n");
            }
            const auto operations = writer_.executionPlan_.operations(function);
            bool generators = false;
            for (const auto operation : operations)
            {
                const bool generator =
                    program.function(program.operation(operation).callee).kind == FunctionKind::Generator;
                generators |= generator;
                writer_.append(generator ? "    cpp_runtime::FrameSlot " : "    cpp_runtime::TaskSlot<State> ");
                slotName(operation);
                writer_.append(";\n");
            }
            for (const auto resume : writer_.executionPlan_.resumes(function))
            {
                const auto instruction = static_cast<IrInstructionId>(resume / 2);
                if ((resume & 1) != 0 && program.instruction(instruction).opcode == IrOpcode::AwaitAll)
                {
                    writer_.append("    std::array<concurrency::JobHandle, ");
                    writer_.number(program.instruction(instruction).argumentCount);
                    writer_.append("> awaited");
                    writer_.number(instruction);
                    writer_.append(";\n");
                }
            }
            if (generators)
            {
                writer_.append("    std::uint32_t childIndex = ");
                writer_.number(operations.size());
                writer_.append("U;\n");
            }
            writer_.append("\n    [[nodiscard]] cpp_runtime::FrameControl* takeChild() noexcept\n    {\n");
            if (ownsCallFrame)
            {
                writer_.append(
                    "        if (auto* child = activeCall.take())\n        {\n            return child;\n        }\n");
            }
            if (generators)
            {
                // A retiring frame scans each child exactly once, including empty
                // lexical slots; repeated teardown visits do not rescan a prefix.
                writer_.append("        while (childIndex != 0)\n        {\n");
                writer_.append("            cpp_runtime::FrameControl* child = nullptr;\n");
                writer_.append("            switch (--childIndex)\n            {\n");
                for (auto index = operations.size(); index != 0; --index)
                {
                    if (program.function(program.operation(operations[index - 1]).callee).kind !=
                        FunctionKind::Generator)
                    {
                        continue;
                    }
                    writer_.append("            case ");
                    writer_.number(index - 1);
                    writer_.append("U:\n                child = ");
                    slotName(operations[index - 1]);
                    writer_.append(".take();\n                break;\n");
                }
                writer_.append("            }\n            if (child != nullptr)\n            {\n");
                writer_.append("                return child;\n            }\n        }\n");
            }
            writer_.append("        return nullptr;\n    }\n");
            if (writer_.executionPlan_.preparesWorker(function))
            {
                workerPreparation(body, isBlockingHostFunction(program, function));
            }
            writer_.append("};\n\n");
        }
    }

    void signature(IrFunctionId function, std::string_view mode = {}, bool external = false)
    {
        const auto& body = writer_.program_.function(function);
        writer_.append(mode.empty() ? "template <bool Metered>\n[[nodiscard]] "
                       : external   ? "extern template "
                                    : "template ");
        writer_.append("std::expected<cpp_runtime::FrameStep, Failure>\nh");
        writer_.number(function);
        if (!mode.empty())
        {
            writer_.append("<");
            writer_.append(mode);
            writer_.append(">");
        }
        writer_.append("(State& state, ");
        if (writer_.localFrame(function) == LocalFrame::None)
        {
            writer_.append("[[maybe_unused]] cpp_runtime::FrameControl& control,\n    ");
        }
        writer_.append("CompiledFrame");
        writer_.number(function);
        writer_.append("& suspended");
        if (body.returnType != ValueType::Void)
        {
            writer_.append(",\n    [[maybe_unused]] ");
            writer_.type(body.returnType, body.returnArrayType, body.returnStructType, body.returnContainerType);
            writer_.append("& output");
        }
        if (writer_.localMatrixFrame(function))
        {
            writer_.append(",\n    cpp_runtime::Matrix<std::int32_t>::LocalStorage* localMatrix");
        }
        writer_.append(") noexcept");
    }

    void dispatch()
    {
        writer_.append("\ntemplate <bool Metered>\n[[nodiscard]] std::expected<cpp_runtime::FrameStep, Failure>\n");
        writer_.append("dispatchFrame(State& state, cpp_runtime::FrameControl& control) noexcept\n{\n");
        writer_.append("    switch (control.function())\n    {\n");
        for (IrFunctionId function = 0; function < writer_.program_.functionCount(); ++function)
        {
            if (!writer_.executionPlan_.framed(function))
            {
                continue;
            }
            const auto& body = writer_.program_.function(function);
            writer_.append("    case ");
            writer_.number(function);
            writer_.append("U:\n        return h");
            writer_.number(function);
            writer_.append(writer_.localFrame(function) != LocalFrame::None
                               ? "<Metered>(state, control.values<CompiledFrame"
                               : "<Metered>(state, control, control.values<CompiledFrame");
            writer_.number(function);
            writer_.append(">()");
            if (body.returnType != ValueType::Void)
            {
                writer_.append(",\n            control.output<");
                writer_.type(body.returnType, body.returnArrayType, body.returnStructType, body.returnContainerType);
                writer_.append(">()");
            }
            writer_.append(writer_.localMatrixFrame(function) ? ", nullptr);\n" : ");\n");
        }
        writer_.append("    default:\n        return std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, ");
        writer_.append("control.function()});\n    }\n}\n");
    }

    void resumeSwitch(IrFunctionId function)
    {
        if (writer_.localFrame(function) != LocalFrame::None)
        {
            return;
        }
        writer_.append("    switch (suspended.next)\n    {\n    case ");
        writer_.number(kInvalidIrInstructionId);
        writer_.append("U:\n        break;\n");
        std::uint32_t index = 0;
        for (const auto resume : writer_.executionPlan_.resumes(function))
        {
            writer_.append("    case ");
            writer_.number(index++);
            writer_.append((resume & 1) != 0 ? "U:\n        goto a" : "U:\n        goto s");
            writer_.number(resume / 2);
            writer_.append(";\n");
        }
        writer_.append("    default:\n        return ");
        writer_.failure("DiagnosticCode::InternalFailure");
        writer_.append(";\n    }\n");
    }

    void wrapper(IrFunctionId function)
    {
        const auto& body = writer_.program_.function(function);
        writer_.emitExclusiveScalarFunction(function);
        const bool fixedRows = writer_.localFrame(function) == LocalFrame::Leaf &&
                               BranchedElementEmitter<Writer>(writer_).emitFixedResult();
        writer_.signature(function);
        writer_.append("\n{\n");
        writer_.emitExclusiveScalarCall(function);
        if (writer_.localFrame(function) != LocalFrame::None)
        {
            const bool matrix = writer_.localMatrixFrame(function);
            writer_.append("    using LeafFrame = CompiledFrame");
            writer_.number(function);
            // The matrix path reserves a second 1 KiB buffer. A scalar-result
            // leaf without that buffer may use the same total bounded space.
            writer_.append(matrix ? ";\n    if constexpr (sizeof(LeafFrame) <= 1024U)\n    {\n"
                                  : ";\n    if constexpr (sizeof(LeafFrame) <= 2048U)\n    {\n");
            writer_.append("        if (state.memory.permitsBoundedLocalReserve())\n        {\n"
                           "            constexpr auto bytes = CompiledFrame");
            writer_.number(function);
            writer_.append(
                "::kFrameBytes;\n            const auto admitted = state.invocation.enter(bytes);\n"
                "            if (admitted != DiagnosticCode::None)\n            {\n"
                "                return std::unexpected(Failure{admitted, callSite, caller});\n            }\n");
            if (fixedRows)
            {
                writer_.append("            if constexpr (!Metered && kReferenceDepth >= 2U && kFixedRowsFit");
                writer_.number(function);
                writer_.append(")\n            {\n"
                               "                const cpp_runtime::Frame charge(state.invocation, bytes);\n"
                               "                return fixedRowResult");
                writer_.number(function);
                writer_.append("(");
                for (std::uint32_t i = 0; i < body.parameterCount; ++i)
                {
                    writer_.append(i == 0 ? "p" : ",\n                    p");
                    writer_.number(i);
                }
                writer_.append(");\n            }\n");
            }
            if (matrix)
            {
                writer_.append("            cpp_runtime::Matrix<std::int32_t>::LocalStorage matrixCells;\n");
            }
            writer_.append("            LeafFrame captured;\n"
                           "            const cpp_runtime::Frame charge(state.invocation, bytes);\n");
            for (std::uint32_t i = 0; i < body.parameterCount; ++i)
            {
                writer_.append("            captured.");
                writer_.registerName(writer_.program_.parameterRegister(body.parameterOffset + i));
                writer_.append(" = p");
                writer_.number(i);
                writer_.append(";\n");
            }
            writer_.append("            ");
            writer_.type(body.returnType);
            writer_.append(" output;\n            const auto result = h");
            writer_.number(function);
            writer_.append(matrix ? "<Metered>(state, captured, output, &matrixCells);\n"
                                  : "<Metered>(state, captured, output);\n");
            writer_.append("            if (!result)\n            {\n"
                           "                return std::unexpected(result.error());\n            }\n"
                           "            if (*result != cpp_runtime::FrameStep::Completed)\n            {\n"
                           "                return std::unexpected(Failure{DiagnosticCode::InternalFailure, "
                           "callSite, caller});\n"
                           "            }\n"
                           "            return output;\n        }\n    }\n");
        }
        writer_.append("    cpp_runtime::FrameSlot root;\n    auto storage = root.create<CompiledFrame");
        writer_.number(function);
        writer_.append(">(state.memory, state.invocation, &state.frames);\n    if (!storage)\n    {\n");
        writer_.append("        return std::unexpected(Failure{storage.error(), callSite, caller});\n    }\n");
        writer_.append("    [[maybe_unused]] auto& captured = **storage;\n");
        capture(function, nullptr);
        const bool output = body.returnType != ValueType::Void;
        if (output && !writer_.isInline(body.returnType))
        {
            writer_.append("    ");
            writer_.type(body.returnType, body.returnArrayType, body.returnStructType, body.returnContainerType);
            writer_.append(" output;\n");
        }
        writer_.append("    const auto result = root.run(\n        [&](cpp_runtime::FrameControl& control) noexcept\n");
        writer_.append("        {\n            return dispatchFrame<Metered>(state, control);\n        },\n        ");
        writer_.append(output ? "std::addressof(output)" : "nullptr");
        writer_.append(
            ", callSite, caller);\n    if (!result)\n    {\n        return std::unexpected(result.error());\n    }\n");
        writer_.append(output && !writer_.isInline(body.returnType) ? "    return output;\n}\n"
                                                                    : "    return {};\n}\n");
    }

    void create(const IrInstruction& instruction)
    {
        writer_.append("    {\n        auto storage = ");
        slot(instruction.operation);
        writer_.append(".create<CompiledFrame");
        writer_.number(instruction.callee);
        writer_.append(
            ">(state.memory, state.invocation, &state.frames);\n        if (!storage)\n        {\n            return ");
        writer_.failure("storage.error()");
        writer_.append(";\n        }\n        [[maybe_unused]] auto& captured = **storage;\n");
        capture(instruction.callee, &instruction);
        writer_.append("    }\n");
    }

    void call(const IrInstruction& instruction)
    {
        writer_.append("    {\n        auto storage = suspended.activeCall.create<CompiledFrame");
        writer_.number(instruction.callee);
        writer_.append(
            ">(state.memory, state.invocation, &state.frames);\n        if (!storage)\n        {\n            return ");
        writer_.failure("storage.error()");
        writer_.append(";\n        }\n        [[maybe_unused]] auto& captured = **storage;\n");
        capture(instruction.callee, &instruction);
        writer_.append("    }\n");
        request(instruction, false);
    }

    void next(const IrInstruction& instruction)
    {
        request(instruction, true);
        if (writer_.isManaged(writer_.program_.registerType(instruction.first)))
        {
            writer_.append("    if (!");
            writer_.reg(instruction.result);
            writer_.append(")\n    {\n        cpp_runtime::endValueLifetime(");
            writer_.reg(instruction.first);
            writer_.append(");\n    }\n");
        }
    }

    void returned(const IrInstruction& instruction)
    {
        const auto& body = writer_.program_.function(writer_.function_);
        if (body.kind != FunctionKind::Generator && instruction.first != kInvalidIrRegister)
        {
            if (writer_.isInline(body.returnType))
            {
                writer_.append("    {\n        const auto value = output.moveFrom(");
                writer_.reg(instruction.first);
                writer_.append(")");
                writer_.finishStatus();
            }
            else
            {
                writer_.append(writer_.isManaged(body.returnType) ? "    output = std::move(" : "    output = ");
                writer_.reg(instruction.first);
                writer_.append(writer_.isManaged(body.returnType) ? ");\n" : ";\n");
            }
        }
        writer_.append("    return cpp_runtime::FrameStep::Completed;\n");
    }

    void yield(const IrInstruction& instruction, IrInstructionId id)
    {
        const auto& program = writer_.program_;
        const auto* suspension = writer_.executionPlan_.find(program, writer_.function_, id);
        if (suspension == nullptr)
        {
            writer_.fail(CppEmissionErrorKind::InvalidIr, "generator yield is missing verified suspension metadata");
            return;
        }
        const auto type = program.registerType(instruction.first);
        const bool retained = live(*suspension, instruction.first);
        if (writer_.isInline(type))
        {
            writer_.append(retained ? "    {\n        const auto value = output.copyFrom("
                                    : "    {\n        const auto value = output.moveFrom(");
            writer_.reg(instruction.first);
            writer_.append(")");
            writer_.finishStatus();
        }
        else if (writer_.isManaged(type) && retained)
        {
            writer_.append("    {\n        auto value = ");
            writer_.reg(instruction.first);
            writer_.append(".clone();\n        if (!value)\n        {\n            return ");
            writer_.failure("value.error()");
            writer_.append(";\n        }\n        output = std::move(*value);\n    }\n");
        }
        else
        {
            writer_.append(writer_.isManaged(type) ? "    output = std::move(" : "    output = ");
            writer_.reg(instruction.first);
            writer_.append(writer_.isManaged(type) ? ");\n" : ";\n");
        }
        for (const auto value : writer_.suspensionCleanup_)
        {
            if (!live(*suspension, value))
            {
                writer_.append("    cpp_runtime::endValueLifetime(");
                writer_.reg(value);
                writer_.append(");\n");
            }
        }
        writer_.append("    suspended.next = ");
        resumeValue(suspension->resume);
        writer_.append("U;\n    return cpp_runtime::FrameStep::Yielded;\ns");
        writer_.number(suspension->resume);
        writer_.append(":;\n");
    }

    void close(const IrInstruction& instruction)
    {
        writer_.append("    {\n        const auto value = ");
        slot(instruction.operation);
        writer_.append(".close()");
        writer_.finishStatus();
    }

private:
    // Scalar arguments and result, no globals, and no outward calls leave every
    // matrix owner, cursor and locator within this frame on success and failure.
    [[nodiscard]] LocalFrame selectLocalFrame(IrFunctionId function) const
    {
        const auto& program = writer_.program_;
        const auto& body = program.function(function);
        const auto scalar = [](ValueType type)
        {
            return isIntegerType(type) || isFloatingType(type) || type == ValueType::Bool;
        };
        if (program.globalCount() != 0 || body.kind != FunctionKind::Ordinary || body.isInitializer ||
            !scalar(body.returnType) || writer_.hasForeign_ || writer_.hasScheduled_ || writer_.hasHosts_ ||
            writer_.hasHostObjects_ || writer_.partitioned_ || writer_.options_.publishManagedReferences ||
            !writer_.executionPlan_.operations(function).empty() || !writer_.executionPlan_.resumes(function).empty())
        {
            return LocalFrame::None;
        }
        for (std::uint32_t i = 0; i < body.parameterCount; ++i)
        {
            const auto reg = program.parameterRegister(body.parameterOffset + i);
            if (!scalar(program.registerType(reg)))
            {
                return LocalFrame::None;
            }
        }
        bool resize = false;
        for (std::uint32_t i = 0; i < body.blockCount; ++i)
        {
            const auto& block = program.block(body.firstBlock + i);
            for (auto id = block.firstInstruction; id != kInvalidIrInstructionId; id = program.instruction(id).next)
            {
                const auto& instruction = program.instruction(id);
                const auto op = instruction.opcode;
                if (writer_.stop_.stop_requested() || op == IrOpcode::Call || op == IrOpcode::LibraryCall ||
                    op == IrOpcode::NativeCall || op == IrOpcode::HostCall ||
                    (op >= IrOpcode::CreateOperation && op <= IrOpcode::OperationScopeEnd))
                {
                    return LocalFrame::None;
                }
                if (op == IrOpcode::ContainerCall &&
                    instruction.unsignedImmediate == static_cast<std::uint64_t>(ContainerOperation::Resize))
                {
                    const auto& type = program.containerType(instruction.containerType);
                    resize |= type.kind == ContainerKind::Matrix && type.value.type == ValueType::I32 &&
                              type.value.enumType == kInvalidIrEnumId;
                }
            }
        }
        if (resize)
        {
            return LocalFrame::Matrix;
        }
        return program.integerOverflowMode() == IntegerOverflowMode::Wrapping ? LocalFrame::Leaf : LocalFrame::None;
    }

    Writer& writer_;

    void workerPreparation(const IrFunction& body, bool blocking)
    {
        std::uint32_t owners = 0;
        std::uint32_t unique = 0;
        bool managed = false;
        bool snapshot = false;
        for (std::uint32_t index = 0; index < body.parameterCount; ++index)
        {
            const auto value = writer_.program_.parameterRegister(body.parameterOffset + index);
            const auto type = writer_.registerMetadata(value);
            managed |= writer_.isManaged(type.type);
            if (writer_.hostObject(type.type, type.structType))
            {
                ++owners;
                unique +=
                    writer_.program_.structType(type.structType).hostObject.kind == interop::HostObjectKind::Unique;
            }
            else if (writer_.containsHostObject(type))
            {
                ++owners;
            }
            snapshot |= writer_.isManaged(type.type) && !writer_.hostObject(type.type, type.structType);
        }
        if (!managed)
        {
            return;
        }
        writer_.append("\n    [[nodiscard]] std::expected<void, DiagnosticCode>\n");
        writer_.append("    prepareWorker(State& parent, State& state) noexcept\n    {\n");
        if (owners != 0)
        {
            writer_.append("        cpp_runtime::HostObjectTransfers transfers(parent.objects, state.objects");
            if (blocking)
            {
                writer_.append(",\n            cpp_runtime::HostObjectTransfers::Purpose::BlockingCapture");
            }
            writer_.append(");\n");
        }
        if (snapshot)
        {
            writer_.append("        cpp_runtime::WorkerSnapshot snapshot(");
            writer_.append(owners != 0 ? "transfers, state.memory);\n" : "parent.memory, state.memory);\n");
        }
        if (unique != 0)
        {
            writer_.append("        if (const auto reserved = transfers.reserve(");
            writer_.number(unique);
            writer_.append("U); !reserved)\n        {\n            return reserved;\n        }\n");
        }
        for (std::uint32_t index = 0; index < body.parameterCount; ++index)
        {
            const auto value = writer_.program_.parameterRegister(body.parameterOffset + index);
            const auto type = writer_.registerMetadata(value);
            if (!writer_.isManaged(type.type))
            {
                continue;
            }
            writer_.append("        if (const auto prepared = ");
            if (writer_.hostObject(type.type, type.structType))
            {
                writer_.registerName(value);
                writer_.append(".prepareWorker(transfers)");
            }
            else
            {
                writer_.append("snapshot.prepare(");
                writer_.registerName(value);
                writer_.append(")");
            }
            writer_.append("; !prepared)\n        {\n            return prepared;\n        }\n");
        }
        writer_.append(owners != 0 ? "        return transfers.commit();\n    }\n" : "        return {};\n    }\n");
    }

    void slotName(IrOperationId operation)
    {
        writer_.append("o");
        writer_.number(operation);
    }

    void slot(IrOperationId operation)
    {
        writer_.append("suspended.");
        slotName(operation);
    }

    void request(const IrInstruction& instruction, bool generator)
    {
        writer_.append("    {\n        const auto requested = control.request(\n            ");
        if (generator)
        {
            slot(instruction.operation);
        }
        else
        {
            writer_.append("suspended.activeCall");
        }
        writer_.append(",\n            ");
        const auto destination = generator ? instruction.first : instruction.result;
        if (destination == kInvalidIrRegister)
        {
            writer_.append("nullptr");
        }
        else
        {
            writer_.append("std::addressof(");
            writer_.reg(destination);
            writer_.append(")");
        }
        writer_.append(",\n            ");
        if (generator)
        {
            writer_.append("std::addressof(");
            writer_.reg(instruction.result);
            writer_.append(")");
        }
        else
        {
            writer_.append("nullptr");
        }
        writer_.append(",\n            ");
        writer_.location(writer_.range_);
        writer_.append(",\n            ");
        writer_.number(writer_.function_);
        writer_.append("U);\n        if (!requested)\n        {\n            return ");
        writer_.failure("requested.error()");
        writer_.append(";\n        }\n        if (*requested)\n        {\n            suspended.next = ");
        resumeValue(instruction.next);
        writer_.append("U;\n            return cpp_runtime::FrameStep::Pull;\n        }\n    }\ns");
        writer_.number(instruction.next);
        writer_.append(":;\n");
    }

public:
    void resumeValue(IrInstructionId instruction, bool retry = false)
    {
        const auto index = writer_.executionPlan_.resumeIndex(writer_.function_, instruction, retry);
        if (index == kInvalidIrInstructionId)
        {
            writer_.fail(CppEmissionErrorKind::InvalidIr, "compiled continuation is missing a resume target");
            return;
        }
        writer_.number(index);
    }

    void cleanup(IrInstructionId instruction)
    {
        const auto* suspension = writer_.executionPlan_.find(writer_.program_, writer_.function_, instruction);
        if (suspension == nullptr)
        {
            writer_.fail(CppEmissionErrorKind::InvalidIr, "scheduled operation is missing suspension metadata");
            return;
        }
        for (const auto value : writer_.suspensionCleanup_)
        {
            if (!live(*suspension, value))
            {
                writer_.append("    cpp_runtime::endValueLifetime(");
                writer_.reg(value);
                writer_.append(");\n");
            }
        }
    }

    void capture(IrFunctionId function, const IrInstruction* instruction)
    {
        const auto& body = writer_.program_.function(function);
        if (writer_.blockingBorrowDomain(function))
        {
            writer_.append("        captured.borrowedMemory = &state.memory;\n");
        }
        for (std::uint32_t index = 0; index < body.parameterCount && !writer_.failed_; ++index)
        {
            const auto parameter = writer_.program_.parameterRegister(body.parameterOffset + index);
            const auto type = writer_.program_.registerType(parameter);
            const auto target = [&]()
            {
                writer_.append("captured.");
                writer_.registerName(parameter);
            };
            const auto source = [&]()
            {
                if (instruction != nullptr)
                {
                    const auto argument = writer_.program_.callArgument(instruction->argumentOffset + index);
                    writer_.reg(argument);
                    if (writer_.pathReference(argument))
                    {
                        writer_.append(".view()");
                    }
                }
                else
                {
                    writer_.append("p");
                    writer_.number(index);
                }
            };
            if (instruction == nullptr && function == writer_.entry_ && writer_.hasEntryArguments_)
            {
                writer_.append("        ");
                target();
                writer_.append(" = std::move(p0);\n");
            }
            else if (writer_.isManaged(type) || writer_.pathReference(parameter))
            {
                writer_.append("        {\n            auto value = ");
                if (writer_.pathReference(parameter) || writer_.isInline(type))
                {
                    target();
                    writer_.append(writer_.pathReference(parameter) ? ".assign(" : ".copyFrom(");
                    source();
                    writer_.append(")");
                }
                else
                {
                    source();
                    writer_.append(".clone()");
                }
                writer_.append(";\n            if (!value)\n            {\n                return ");
                writer_.failure("value.error()");
                writer_.append(";\n            }\n");
                if (!writer_.isInline(type) && !writer_.pathReference(parameter))
                {
                    writer_.append("            ");
                    target();
                    writer_.append(" = std::move(*value);\n");
                }
                writer_.append("        }\n");
            }
            else
            {
                writer_.append("        ");
                target();
                writer_.append(" = ");
                source();
                writer_.append(";\n");
            }
        }
    }

private:
    [[nodiscard]] bool live(const IrSuspension& suspension, IrRegister value) const noexcept
    {
        std::size_t first = suspension.liveOffset;
        const auto end = first + suspension.liveCount;
        std::size_t last = end;
        while (first < last)
        {
            const auto middle = first + (last - first) / 2;
            if (writer_.program_.suspensionRegister(middle) < value)
            {
                first = middle + 1;
            }
            else
            {
                last = middle;
            }
        }
        return first < end && writer_.program_.suspensionRegister(first) == value;
    }
};

}
