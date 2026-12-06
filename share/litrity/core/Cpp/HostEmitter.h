#pragma once

#include "Compiler/TypedIR.h"

#include <algorithm>
#include <string_view>
#include <vector>

namespace litrity::cpp_detail
{

// Verified foreign imports become a cold, exact typed table. Connection owners
// outlive generated calls; these tables are private implementation details.
template <typename Writer> class HostEmitter
{
public:
    explicit HostEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    [[nodiscard]] bool supported(bool& stringArguments,
                                 bool& stringResults,
                                 bool& references,
                                 bool& stringReferences,
                                 bool& aggregates,
                                 bool& aggregateReferences) const noexcept
    {
        stringArguments = false;
        stringResults = false;
        references = false;
        stringReferences = false;
        aggregates = false;
        aggregateReferences = false;
        for (const auto& binding : writer_.program_.hostBindings())
        {
            writer_.hasHostObjects_ |= object(binding.result);
            if (!scalar(binding.result, true) && binding.result.type != ValueType::String &&
                !aggregate(binding.result.type))
            {
                return false;
            }
            stringResults |= binding.result.type == ValueType::String;
            aggregates |= aggregate(binding.result.type);
            writer_.hasHostAggregateConstruction_ |= aggregate(binding.result.type) && !object(binding.result);
            for (const auto& parameter : binding.parameters)
            {
                const bool objectArray = objectArrayElement(parameter) != kInvalidIrStructId;
                writer_.hasHostObjects_ |= object(parameter) || objectArray;
                // Array access reuses the checked object-reference helper.
                writer_.hasHostObjectReferences_ |= objectArray;
                if (parameter.type == ValueType::String)
                {
                    stringArguments = true;
                }
                else if (parameter.type == ValueType::Reference)
                {
                    const auto& reference = writer_.program_.referenceType(parameter.referenceType);
                    const auto& target = reference.target;
                    writer_.hasHostObjects_ |= object(target);
                    writer_.hasHostObjectReferences_ |= object(target);
                    writer_.hasHostObjectStores_ |= object(target) && !reference.readOnly;
                    if (!scalar(target, false) && target.type != ValueType::String && !aggregate(target.type))
                    {
                        return false;
                    }
                    references = true;
                    stringReferences |= target.type == ValueType::String;
                    aggregates |= aggregate(target.type);
                    aggregateReferences |= aggregate(target.type) && !object(target);
                    writer_.hasHostAggregateConstruction_ |=
                        !reference.readOnly && aggregate(target.type) && !object(target);
                }
                else if (aggregate(parameter.type))
                {
                    aggregates = true;
                }
                else if (!scalar(parameter, false))
                {
                    return false;
                }
            }
        }
        return true;
    }

    void requireObjectBindings()
    {
        if (!writer_.hasHostObjectTypes_)
        {
            return;
        }
        const auto require = [&](IrTypeMetadata type, bool input)
        {
            if (type.type == ValueType::Reference)
            {
                type = writer_.program_.referenceType(type.referenceType).target;
                input = false;
            }
            if (object(type))
            {
                writer_.objectKinds_[type.structType] |= kRequiredObjectBinding;
                return;
            }
            if (input)
            {
                const auto element = objectArrayElement(type);
                if (element != kInvalidIrStructId)
                {
                    writer_.objectKinds_[element] |= kRequiredObjectBinding;
                }
            }
        };
        for (const auto& binding : writer_.program_.hostBindings())
        {
            require(binding.result, false);
            for (const auto& parameter : binding.parameters)
            {
                require(parameter, true);
            }
        }
    }

    void emitBindings(bool references = false, bool aggregates = false)
    {
        append("using cpp_runtime::HostExecutionFailure;\n\n");
        if (writer_.hasHostObjectGraphs_)
        {
            append("struct HostBindings;\n\n");
        }
        if (references)
        {
            emitNominalValidators(true);
            for (std::size_t id = 0; id < writer_.program_.hostBindings().size(); ++id)
            {
                const auto& binding = writer_.program_.hostBindings()[id];
                const bool rehome = writer_.blockingBorrowDomain(binding);
                for (std::size_t parameter = 0; parameter < binding.parameters.size(); ++parameter)
                {
                    const auto& metadata = binding.parameters[parameter];
                    if (metadata.type != ValueType::Reference)
                    {
                        continue;
                    }
                    const auto& reference = writer_.program_.referenceType(metadata.referenceType);
                    append("using ");
                    referenceAlias(id, parameter);
                    if (reference.target.type == ValueType::String)
                    {
                        append(" = cpp_runtime::HostStringReference<\n    ");
                    }
                    else if (aggregate(reference.target.type))
                    {
                        append(object(reference.target) ? " = cpp_runtime::HostObjectReference<"
                               : writer_.containsHostObject(reference.target)
                                   ? " = cpp_runtime::HostObjectAggregateReference<"
                                   : " = cpp_runtime::HostAggregateReference<");
                        writer_.type(reference.target.type,
                                     reference.target.arrayType,
                                     reference.target.structType,
                                     reference.target.containerType);
                        append(",\n    ");
                    }
                    else
                    {
                        append(" = cpp_runtime::HostScalarReference<");
                        writer_.type(reference.target.type);
                        append(",\n    ");
                    }
                    emitBorrowType(reference);
                    append(reference.readOnly ? ", true" : ", false");
                    if (aggregate(reference.target.type) && !object(reference.target))
                    {
                        append(", ");
                        aggregateIdentity(reference.target);
                        if (writer_.containsHostObject(reference.target))
                        {
                            append(", ");
                            writer_.number(objectGraphNode(reference.target));
                            append("U, HostObjectGraph, HostBindings");
                        }
                        if (!writer_.containsHostObject(reference.target) && !reference.readOnly)
                        {
                            append(rehome ? ", true, HostAggregateValidator<" : ", false, HostAggregateValidator<");
                            writer_.number(objectGraphNode(reference.target));
                            append("U>");
                        }
                        else if (rehome)
                        {
                            append(", true");
                        }
                    }
                    else if (reference.target.enumType != kInvalidIrEnumId)
                    {
                        append(", hostEnum");
                        writer_.number(reference.target.enumType);
                    }
                    else if (reference.target.type == ValueType::Char)
                    {
                        append(", cpp_runtime::hostCharacterDomain");
                    }
                    append(">;\n");
                }
            }
            append("\n");
        }
        if (aggregates)
        {
            for (std::size_t id = 0; id < writer_.program_.hostBindings().size(); ++id)
            {
                const auto& binding = writer_.program_.hostBindings()[id];
                const bool rehome = writer_.blockingBorrowDomain(binding);
                if (aggregate(binding.result.type))
                {
                    append("using HostOutput");
                    writer_.number(id);
                    append(object(binding.result) ? " = cpp_runtime::HostObjectOutput<\n    "
                           : writer_.containsHostObject(binding.result)
                               ? " = cpp_runtime::HostObjectAggregateOutput<\n    "
                               : " = cpp_runtime::HostAggregateOutput<\n    ");
                    if (object(binding.result))
                    {
                        writer_.type(binding.result.type, binding.result.arrayType, binding.result.structType);
                    }
                    else
                    {
                        aggregateType(binding.result);
                        if (writer_.containsHostObject(binding.result))
                        {
                            append(", ");
                            writer_.number(objectGraphNode(binding.result));
                            append("U, HostObjectGraph, HostBindings");
                        }
                        if (!writer_.containsHostObject(binding.result))
                        {
                            append(rehome ? ", true, HostAggregateValidator<" : ", false, HostAggregateValidator<");
                            writer_.number(objectGraphNode(binding.result));
                            append("U>");
                        }
                        else if (rehome)
                        {
                            append(", true");
                        }
                    }
                    append(">;\n");
                }
                for (std::size_t parameter = 0; parameter < binding.parameters.size(); ++parameter)
                {
                    if (aggregate(binding.parameters[parameter].type))
                    {
                        append("using ");
                        argumentAlias(id, parameter);
                        const auto& type = binding.parameters[parameter];
                        const auto element =
                            graphArgument(binding, type) ? kInvalidIrStructId : objectArrayElement(type);
                        if (element != kInvalidIrStructId)
                        {
                            append(" = cpp_runtime::HostObjectArrayArgument<\n    ");
                            writer_.type(ValueType::Struct, kInvalidIrArrayId, element);
                            append(", ");
                            aggregateType(type);
                        }
                        else if (object(type))
                        {
                            append(" = cpp_runtime::HostObjectArgument<\n    ");
                            writer_.type(type.type, type.arrayType, type.structType);
                        }
                        else if (writer_.containsHostObject(type))
                        {
                            append(" = cpp_runtime::HostObjectAggregateArgument<\n    ");
                            aggregateType(type);
                            append(", ");
                            writer_.number(objectGraphNode(type));
                            append("U, HostObjectGraph, HostBindings");
                            if (rehome)
                            {
                                append(", true");
                            }
                        }
                        else
                        {
                            append(" = cpp_runtime::HostAggregateArgument<\n    ");
                            aggregateType(type);
                            if (rehome)
                            {
                                append(", true");
                            }
                        }
                        append(">;\n");
                    }
                }
            }
            append("\n");
        }
        append("struct HostBindings\n{\n    std::uint64_t mainThread = 0;\n");
        if (writer_.hasHostObjects_)
        {
            append("    runtime::HostObjectTable* objects = nullptr;\n");
            for (IrStructId id = 0; id < writer_.program_.structTypeCount(); ++id)
            {
                if ((writer_.objectKinds_[id] & kRequiredObjectBinding) != 0)
                {
                    append("    std::uint32_t objectType");
                    writer_.number(id);
                    append(" = 0;\n");
                }
            }
        }
        std::size_t index = 0;
        for (const auto& binding : writer_.program_.hostBindings())
        {
            append(binding.executor == interop::HostExecutor::Worker ||
                           binding.executor == interop::HostExecutor::Blocking
                       ? "    cpp_runtime::ConcurrentHostFunction<"
                       : "    cpp_runtime::HostFunction<");
            if (binding.result.type == ValueType::String)
            {
                append("void, cpp_runtime::HostStringOutput*");
            }
            else if (aggregate(binding.result.type))
            {
                append("void, HostOutput");
                writer_.number(index);
                append("*");
            }
            else
            {
                writer_.type(binding.result.type);
            }
            for (std::size_t parameterId = 0; parameterId < binding.parameters.size(); ++parameterId)
            {
                const auto& parameter = binding.parameters[parameterId];
                append(",\n        ");
                if (parameter.type == ValueType::String)
                {
                    append("std::string_view");
                }
                else if (parameter.type == ValueType::Reference)
                {
                    referenceAlias(index, parameterId);
                    append("*");
                }
                else if (aggregate(parameter.type))
                {
                    argumentAlias(index, parameterId);
                    append("*");
                }
                else
                {
                    writer_.type(parameter.type);
                }
            }
            append("> h");
            writer_.number(index++);
            append(";\n");
        }
        append("\n    [[nodiscard]] bool valid() const noexcept\n    {\n        return ");
        if (writer_.hasHostObjects_)
        {
            append("objects != nullptr && mainThread != 0 &&\n               ");
            for (IrStructId id = 0; id < writer_.program_.structTypeCount(); ++id)
            {
                if ((writer_.objectKinds_[id] & kRequiredObjectBinding) != 0)
                {
                    append("objectType");
                    writer_.number(id);
                    append(" != 0 &&\n               ");
                }
            }
        }
        for (std::size_t id = 0; id < index; ++id)
        {
            if (id != 0)
            {
                append(" &&\n               ");
            }
            append("h");
            writer_.number(id);
            append(".valid()");
        }
        append(";\n    }\n");
        if (!writer_.options_.staticHostFactory.empty())
        {
            append("\n    template <cpp_runtime::StaticHostKey Signature>\n");
            append("    [[nodiscard]] static consteval bool contains() noexcept\n    {\n        return ");
            for (std::size_t id = 0; id < index; ++id)
            {
                if (id != 0)
                {
                    append(" ||\n               ");
                }
                append("Signature.view() == ");
                writer_.stringViewLiteral(writer_.program_.hostBindings()[id].signature);
            }
            append(";\n    }\n\n    template <cpp_runtime::StaticHostKey Signature>\n");
            append("    [[nodiscard]] auto& function() noexcept\n    {\n");
            for (std::size_t id = 0; id < index; ++id)
            {
                append(id == 0 ? "        if constexpr (Signature.view() == "
                               : "        else if constexpr (Signature.view() == ");
                writer_.stringViewLiteral(writer_.program_.hostBindings()[id].signature);
                append(")\n        {\n            return h");
                writer_.number(id);
                append(";\n        }\n");
            }
            append("        else\n        {\n            static_assert(sizeof(Signature) == 0,\n");
            append("                          \"Host signature is not selected by this generated program\");\n");
            append("        }\n    }\n");
            if (writer_.hasHostObjects_)
            {
                append("\n    template <cpp_runtime::StaticHostKey Provider, cpp_runtime::StaticHostKey Module,\n");
                append("              cpp_runtime::StaticHostKey Name>\n");
                append("    [[nodiscard]] std::uint32_t& object() noexcept\n    {\n");
                bool first = true;
                for (std::size_t link = 0; link < writer_.program_.linkStructCount(); ++link)
                {
                    const auto& named = writer_.program_.linkStruct(link);
                    if ((writer_.objectKinds_[named.type] & kRequiredObjectBinding) == 0)
                    {
                        continue;
                    }
                    append(first ? "        if constexpr (Provider.view() == "
                                 : "        else if constexpr (Provider.view() == ");
                    first = false;
                    writer_.stringViewLiteral(named.provider);
                    append(" &&\n                      Module.view() == ");
                    writer_.stringViewLiteral(writer_.program_.linkModule(named.module).name);
                    append(" &&\n                      Name.view() == ");
                    writer_.stringViewLiteral(named.name);
                    append(")\n        {\n            return objectType");
                    writer_.number(named.type);
                    append(";\n        }\n");
                }
                if (!first)
                {
                    append("        else\n        {\n");
                }
                append("            static_assert(sizeof(Name) == 0, \"Host object type is not selected\");\n");
                if (!first)
                {
                    append("        }\n");
                }
                append("    }\n");
            }
        }
        append("};\n\n");
        if (!references)
        {
            emitNominalValidators(false);
        }
    }

    void emitCall(const IrInstruction& instruction)
    {
        const auto& binding = writer_.program_.hostBindings()[instruction.callee];
        const bool stringResult = binding.result.type == ValueType::String;
        const bool aggregateResult = aggregate(binding.result.type);
        const bool borrowed = writer_.blockingBorrowDomain(binding);
        const auto executor = binding.executor == interop::HostExecutor::Worker     ? "Worker"
                              : binding.executor == interop::HostExecutor::Blocking ? "Blocking"
                              : binding.executor == interop::HostExecutor::Main     ? "Main"
                                                                                    : "Caller";
        writer_.emitWorkCharge();
        append("    {\n        const auto hostStatus = state.host.executionStatus<interop::HostExecutor::");
        append(executor);
        append(">(\n            state.bindings.mainThread");
        executionContext(instruction.callee);
        append(");\n        if (hostStatus != 0)\n        {\n");
        append(
            "            if (hostStatus == 9)\n            {\n                state.host.poison();\n            }\n");
        append("            return state.host.failure({hostStatus, hostInvocationDiagnosticCode(hostStatus)},\n");
        emitLocation();
        append(");\n        }\n");
        bool memoryDeclared = false;
        const auto requireMemory = [&]()
        {
            if (borrowed && !memoryDeclared)
            {
                // TaskSlot keeps the paused parent alive until the joined call
                // completes. Direct opaque helpers need only object authority.
                append("        auto& hostMemory = *suspended.borrowedMemory;\n");
                memoryDeclared = true;
            }
        };
        // Immutable argument registers stay owned by this generated frame for
        // the complete synchronous call. Views require no extra RC or byte copy;
        // public adapters must still enforce non-retention and by-value slots.
        bool stringArguments = false;
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (binding.parameters[index].type == ValueType::String)
            {
                stringArguments = true;
                append("        const auto hostArgument");
                writer_.number(index);
                append(" = ");
                writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
                append(".view();\n");
            }
            else if (binding.parameters[index].type == ValueType::Reference)
            {
                const auto& target = writer_.program_.referenceType(binding.parameters[index].referenceType).target;
                if (!object(target) && (writer_.hasManaged_ || writer_.containsHostObject(target)))
                {
                    requireMemory();
                }
                append("        ");
                referenceAlias(instruction.callee, index);
                append(" hostArgument");
                writer_.number(index);
                if (object(target))
                {
                    append("({state.objects, state.bindings.objectType");
                    writer_.number(target.structType);
                    objectAccess(instruction.callee);
                    append("}, ");
                }
                else if (writer_.containsHostObject(target))
                {
                    append(borrowed ? "(state.objects, hostMemory, state.bindings"
                                    : "(state.objects, state.memory, state.bindings");
                    objectAccess(instruction.callee, true);
                    append(", ");
                }
                else
                {
                    append("(state.host, ");
                }
                writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
                append(writer_.hasManaged_ && !writer_.containsHostObject(target)
                           ? (borrowed ? ", &hostMemory);\n" : ", &state.memory);\n")
                           : ");\n");
            }
            else if (aggregate(binding.parameters[index].type))
            {
                const auto element = graphArgument(binding, binding.parameters[index])
                                         ? kInvalidIrStructId
                                         : objectArrayElement(binding.parameters[index]);
                if (!object(binding.parameters[index]) && element == kInvalidIrStructId)
                {
                    requireMemory();
                }
                append("        ");
                argumentAlias(instruction.callee, index);
                append(" hostArgument");
                writer_.number(index);
                if (object(binding.parameters[index]) || element != kInvalidIrStructId)
                {
                    append("({state.objects, state.bindings.objectType");
                    writer_.number(element != kInvalidIrStructId ? element : binding.parameters[index].structType);
                    objectAccess(instruction.callee);
                    append("}, ");
                }
                else if (writer_.containsHostObject(binding.parameters[index]))
                {
                    append(borrowed ? "(state.objects, hostMemory, state.bindings"
                                    : "(state.objects, state.memory, state.bindings");
                    objectAccess(instruction.callee, true);
                    append(", ");
                }
                else
                {
                    append(borrowed ? "(state.host, hostMemory, " : "(state.host, state.memory, ");
                }
                writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
                append(");\n");
            }
        }
        if (stringResult)
        {
            requireMemory();
            if (stringArguments)
            {
                append("        const std::array<const cpp_runtime::String*, ");
                writer_.number(instruction.argumentCount);
                append("> hostStrings{\n");
                for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                {
                    append("            ");
                    if (binding.parameters[index].type == ValueType::String)
                    {
                        append("&");
                        writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
                    }
                    else
                    {
                        append("nullptr");
                    }
                    append(",\n");
                }
                append("        };\n");
            }
            append(borrowed ? "        cpp_runtime::HostStringOutput hostOutput(hostMemory, state.host"
                            : "        cpp_runtime::HostStringOutput hostOutput(state.memory, state.host");
            append(stringArguments ? ", hostStrings);\n" : ");\n");
        }
        else if (aggregateResult)
        {
            if (!object(binding.result))
            {
                requireMemory();
            }
            append("        HostOutput");
            writer_.number(instruction.callee);
            if (object(binding.result))
            {
                append(" hostOutput({state.objects, state.bindings.objectType");
                writer_.number(binding.result.structType);
                objectAccess(instruction.callee);
                append("});\n");
            }
            else if (writer_.containsHostObject(binding.result))
            {
                append(borrowed ? " hostOutput(state.objects, hostMemory, state.bindings"
                                : " hostOutput(state.objects, state.memory, state.bindings");
                objectAccess(instruction.callee, true);
                append(");\n");
            }
            else
            {
                append(borrowed ? " hostOutput(state.host, hostMemory);\n"
                                : " hostOutput(state.host, state.memory);\n");
            }
        }
        append("        const auto value = state.host.invoke<interop::HostExecutor::");
        append(executor);
        append(
            ">(\n            state.bindings.mainThread, [&]() noexcept\n            {\n                return state.bindings.h");
        writer_.number(instruction.callee);
        append("(");
        if (stringResult || aggregateResult)
        {
            append("&hostOutput");
        }
        // Only prepared scalar/view reads remain here; no allocation, ref access or
        // conversion executes in the foreign floating environment.
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            if (index != 0 || stringResult || aggregateResult)
            {
                append(",\n                    ");
            }
            if (binding.parameters[index].type == ValueType::String)
            {
                append("hostArgument");
                writer_.number(index);
            }
            else if (binding.parameters[index].type == ValueType::Reference ||
                     aggregate(binding.parameters[index].type))
            {
                append("&hostArgument");
                writer_.number(index);
            }
            else
            {
                writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
            }
        }
        append(");\n            }");
        executionContext(instruction.callee);
        append(");\n");
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            const bool reference = binding.parameters[index].type == ValueType::Reference;
            const bool checkedClose =
                aggregate(binding.parameters[index].type) ||
                (reference &&
                 (writer_.program_.referenceType(binding.parameters[index].referenceType).target.type ==
                      ValueType::String ||
                  aggregate(writer_.program_.referenceType(binding.parameters[index].referenceType).target.type)));
            if (checkedClose)
            {
                append("        const auto hostClosed");
                writer_.number(index);
                append(" = hostArgument");
                writer_.number(index);
                append(".close();\n        if (!hostClosed");
                writer_.number(index);
                append(")\n        {\n            return state.host.failure(hostClosed");
                writer_.number(index);
                append(".error(),\n");
                emitLocation();
                append(");\n        }\n");
            }
            else if (reference)
            {
                append("        hostArgument");
                writer_.number(index);
                append(".close();\n");
            }
        }
        if (stringResult || aggregateResult)
        {
            append("        const auto published = hostOutput.finish(value, ");
            writer_.reg(instruction.result);
            append(");\n        if (!published)\n        {\n");
            append("            return state.host.failure(published.error(),\n");
            emitLocation();
            append(");\n        }\n    }\n");
            return;
        }
        append("        if (!value)\n        {\n");
        append("            return state.host.failure(value.error(),\n");
        emitLocation();
        append(");\n        }\n");
        if (binding.result.type == ValueType::Char)
        {
            // The typed callback fixes the width, but only this validation
            // establishes the Unicode scalar domain before result publication.
            append("        if (!cpp_runtime::character(*value))\n        {\n");
            append("            state.host.poison();\n");
            append("            return state.host.failure({9, DiagnosticCode::InternalFailure},\n");
            emitLocation();
            append(");\n        }\n");
        }
        else if (binding.result.enumType != kInvalidIrEnumId)
        {
            append("        if (!hostEnum");
            writer_.number(binding.result.enumType);
            append("(*value))\n        {\n            state.host.poison();\n");
            append("            return state.host.failure({9, DiagnosticCode::InternalFailure},\n");
            emitLocation();
            append(");\n        }\n");
        }
        if (instruction.result != kInvalidIrRegister)
        {
            append("        ");
            writer_.reg(instruction.result);
            append(" = *value;\n");
        }
        append("    }\n");
    }

    void emitRun()
    {
        append("\ntemplate <bool Metered>\n[[nodiscard]] std::expected<std::int32_t, Failure> execute(\n");
        append("    cpp_runtime::HostExecution& host, ");
        if (writer_.hasHosts_)
        {
            append("const HostBindings& bindings, ");
        }
        append("runtime::CallLimits limits,\n");
        if (writer_.hasManaged_)
        {
            if (writer_.hasScheduled_)
            {
                append("    cpp_runtime::TaskMemory& taskMemory,\n");
            }
            append("    cpp_runtime::MemoryDomain& memory,\n");
        }
        append("    std::uint64_t maximumWork, std::span<const std::string_view> arguments) noexcept\n{\n");
        if (writer_.hasHosts_)
        {
            append("    if (!bindings.valid())\n    {\n");
            append(
                "        return std::unexpected(Failure{DiagnosticCode::InvalidRuntimeInvocationArgument, {}, 0});\n");
            append("    }\n");
        }
        if (writer_.hasHostObjects_)
        {
            append(
                "    cpp_runtime::HostObjectDomain objects(memory, host, *bindings.objects, bindings.mainThread);\n");
            append("    const auto started = objects.begin();\n    if (!started)\n    {\n");
            append("        return std::unexpected(Failure{started.error(), {}, 0});\n    }\n");
        }
        if (writer_.hasFixedGlobals_)
        {
            append("    auto globals = cpp_runtime::FrameStorage<GlobalValues>::create(memory);\n");
            append("    if (!globals)\n    {\n");
            append("        return std::unexpected(Failure{globals.error(), {}, 0});\n    }\n");
        }
        if (writer_.hasScheduled_)
        {
            writer_.taskRuntime("tasks", "memory", "taskMemory");
        }
        if (writer_.hasMonotonicClock_)
        {
            append("    runtime::stdlib::MonotonicClock clock;\n");
        }
        append("    State state{");
        if (writer_.hasMonotonicClock_)
        {
            append("clock, ");
        }
        if (writer_.hasManaged_)
        {
            append("memory, ");
        }
        if (writer_.hasFixedGlobals_)
        {
            append("globals->value(), ");
        }
        append("host, ");
        if (writer_.hasHosts_)
        {
            append("bindings, ");
        }
        if (writer_.hasHostObjects_)
        {
            append("objects, ");
        }
        if (writer_.hasScheduled_)
        {
            append("tasks, ");
        }
        append("limits, maximumWork};\n");
        append("    const auto initialized = initializeState<Metered>(state);\n");
        append("    if (!initialized)\n    {\n        return std::unexpected(initialized.error());\n    }\n");
        append("    if constexpr (Metered)\n    {\n        state.invocation.resetWork();\n    }\n");
        append("    return executeEntry<Metered>(state, arguments);\n}\n\n");
        append("[[nodiscard]] std::expected<std::int32_t, HostExecutionFailure> run(\n");
        append("    ");
        if (writer_.hasHosts_)
        {
            append("const HostBindings& bindings, ");
        }
        append("runtime::CallLimits limits = {},\n");
        if (writer_.hasManaged_)
        {
            append("    std::pmr::memory_resource* resource = std::pmr::get_default_resource(),\n");
            append("    std::size_t maximumBytes = std::numeric_limits<std::size_t>::max(),\n");
        }
        append("    std::uint64_t maximumWork = 0, std::span<const std::string_view> arguments = {}) noexcept\n{\n");
        append("    cpp_runtime::HostExecution execution;\n");
        if (writer_.options_.executable && writer_.integerNativeRoots_)
        {
            append("    return cpp_runtime::withIntegerNativeExecution<kAllNativeLeavesProven>(execution,\n");
            append("        [&]() noexcept\n        {\n");
            append("            return maximumWork == 0 ? execute<false>(execution, limits, 0, arguments)\n");
            append("                                    : execute<true>(execution, limits, maximumWork, arguments);\n");
            append("        });\n}\n");
            return;
        }
        if (writer_.hasManaged_)
        {
            append(writer_.hasScheduled_ ? "    return cpp_runtime::withTaskMemory(resource, maximumBytes,\n"
                                         : "    return cpp_runtime::withMemoryDomain(resource, maximumBytes,\n");
            append("        [&](");
            if (writer_.hasScheduled_)
            {
                append("cpp_runtime::TaskMemory& taskMemory, ");
            }
            append("cpp_runtime::MemoryDomain& memory) noexcept\n        {\n");
            append("            return cpp_runtime::withHostExecution(execution, memory.activeHost(),\n");
        }
        else
        {
            append("    return cpp_runtime::withFloatingEnvironment(\n");
            append("        [&](const runtime::FloatingEnvironment& host) noexcept\n        {\n");
            append("            return cpp_runtime::withHostExecution(execution, &host,\n");
        }
        append("                [&]() noexcept\n                {\n");
        append("                    return maximumWork == 0\n");
        append("                        ? execute<false>(execution, ");
        if (writer_.hasHosts_)
        {
            append("bindings, ");
        }
        append("limits, ");
        if (writer_.hasScheduled_)
        {
            append("taskMemory, ");
        }
        append(writer_.hasManaged_ ? "memory, 0, arguments)\n" : "0, arguments)\n");
        append("                        : execute<true>(execution, ");
        if (writer_.hasHosts_)
        {
            append("bindings, ");
        }
        append("limits, ");
        if (writer_.hasScheduled_)
        {
            append("taskMemory, ");
        }
        append(writer_.hasManaged_ ? "memory, maximumWork, arguments);\n" : "maximumWork, arguments);\n");
        append("                });\n        });\n}\n");
    }

private:
    static constexpr std::uint8_t kRequiredObjectBinding = 2;
    Writer& writer_;

    void objectAccess(std::size_t binding, bool required = false)
    {
        const auto executor = writer_.program_.hostBindings()[binding].executor;
        if (executor != interop::HostExecutor::Worker && executor != interop::HostExecutor::Blocking)
        {
            if (required)
            {
                append(", runtime::HostObjectAccess{}");
            }
            return;
        }
        append(writer_.hasScheduled_ ? ",\n            {cpp_runtime::TaskRuntime::hostExecutor(state.job), "
                                     : ",\n            {interop::HostExecutor::Caller, ");
        append("state.bindings.h");
        writer_.number(binding);
        append(".concurrentSafe()}");
    }

    void executionContext(std::size_t binding)
    {
        const auto executor = writer_.program_.hostBindings()[binding].executor;
        const bool worker = executor == interop::HostExecutor::Worker || executor == interop::HostExecutor::Blocking;
        if (!worker)
        {
            // emitCpp independently verifies transitive spawn/all call graphs.
            // They cannot invoke Caller/Main imports, including through direct
            // awaits or generators. Their default Caller context is therefore
            // proven; retain dynamic Main-thread, poison and reentry checks.
            return;
        }
        if (writer_.hasScheduled_)
        {
            append(",\n            cpp_runtime::TaskRuntime::hostExecutor(state.job)");
        }
        else
        {
            append(",\n            interop::HostExecutor::Caller");
        }
        append(",\n            state.bindings.h");
        writer_.number(binding);
        append(".concurrentSafe()");
    }

    [[nodiscard]] bool object(const IrTypeMetadata& type) const noexcept
    {
        return writer_.hostObject(type.type, type.structType);
    }

    [[nodiscard]] IrStructId objectArrayElement(const IrTypeMetadata& type) const noexcept
    {
        if (type.type != ValueType::DynamicArray && type.type != ValueType::FixedArray)
        {
            return kInvalidIrStructId;
        }
        const auto& element = writer_.program_.arrayType(type.arrayType).element;
        return object(element) ? element.structType : kInvalidIrStructId;
    }

    [[nodiscard]] std::size_t objectGraphNode(const IrTypeMetadata& type) const noexcept
    {
        if (type.type == ValueType::Struct)
        {
            return type.structType;
        }
        const auto arrays = writer_.program_.structTypeCount();
        return type.type == ValueType::Container
                   ? arrays + static_cast<std::size_t>(writer_.program_.arrayTypeCount()) + type.containerType
                   : arrays + static_cast<std::size_t>(type.arrayType);
    }

    [[nodiscard]] bool graphArgument(const IrHostBinding& binding, const IrTypeMetadata& type) const noexcept
    {
        if (!writer_.containsHostObject(type) || object(type))
        {
            return false;
        }
        if (objectArrayElement(type) == kInvalidIrStructId || binding.result == type)
        {
            return true;
        }
        return std::ranges::any_of(binding.parameters,
                                   [&](const auto& parameter)
                                   {
                                       return parameter.type == ValueType::Reference &&
                                              writer_.program_.referenceType(parameter.referenceType).target == type;
                                   });
    }

    void append(std::string_view value)
    {
        writer_.append(value);
    }

    void emitLocation()
    {
        append("                ");
        writer_.location(writer_.range_);
        append(", ");
        writer_.number(writer_.function_);
        append("U");
    }

    void referenceAlias(std::size_t binding, std::size_t parameter)
    {
        append("HostReference");
        writer_.number(binding);
        append("_");
        writer_.number(parameter);
    }

    void argumentAlias(std::size_t binding, std::size_t parameter)
    {
        append("HostArgument");
        writer_.number(binding);
        append("_");
        writer_.number(parameter);
    }

    void aggregateType(const IrTypeMetadata& metadata)
    {
        writer_.type(metadata.type, metadata.arrayType, metadata.structType, metadata.containerType);
        append(", ");
        aggregateIdentity(metadata);
    }

    void aggregateIdentity(const IrTypeMetadata& metadata)
    {
        const auto index = metadata.type == ValueType::Struct      ? metadata.structType
                           : metadata.type == ValueType::Container ? metadata.containerType
                                                                   : metadata.arrayType;
        // Private exact IR identity prevents representation-equal nominal arrays
        // from becoming interchangeable in typed callback helpers.
        writer_.number((static_cast<std::uint64_t>(metadata.type) << 32) | index);
        append("ULL");
    }

    void emitBorrowType(const IrReferenceType& reference)
    {
        const bool projected = writer_.hasProjectedReferences_ && !aggregate(reference.target.type);
        if (writer_.hasPathReferences_)
        {
            append("cpp_runtime::PathReference<");
        }
        else if (projected)
        {
            append("cpp_runtime::Reference<");
        }
        if (reference.readOnly)
        {
            append("const ");
        }
        writer_.type(reference.target.type,
                     reference.target.arrayType,
                     reference.target.structType,
                     reference.target.containerType);
        if (writer_.options_.publishManagedReferences && writer_.hasPathReferences_)
        {
            append(", kReferenceDepth, true, true>");
            return;
        }
        append(writer_.hasPathReferences_
                   ? (writer_.hasHostAggregateReferences_ || writer_.hasHostObjectStores_ ? ", kReferenceDepth, true>"
                                                                                          : ", kReferenceDepth>")
               : projected ? ">"
                           : "*");
    }

    template <typename Visitor> void visitNominalResults(bool references, Visitor&& visitor)
    {
        for (const auto& binding : writer_.program_.hostBindings())
        {
            visitor(binding.result.enumType);
            if (references)
            {
                for (const auto& parameter : binding.parameters)
                {
                    if (parameter.type == ValueType::Reference)
                    {
                        visitor(writer_.program_.referenceType(parameter.referenceType).target.enumType);
                    }
                }
            }
        }
    }

    void emitNominalValidators(bool references)
    {
        std::size_t count = 0;
        IrEnumId first = kInvalidIrEnumId;
        bool multiple = false;
        visitNominalResults(references,
                            [&](IrEnumId id)
                            {
                                if (id != kInvalidIrEnumId)
                                {
                                    if (first == kInvalidIrEnumId)
                                    {
                                        first = id;
                                    }
                                    else
                                    {
                                        multiple |= first != id;
                                    }
                                    ++count;
                                }
                            });
        if (count == 0)
        {
            return;
        }
        if (!multiple)
        {
            emitNominalValidator(first);
            return;
        }
        // Cold, bounded metadata storage only for nominal results. Sorting IDs
        // emits each domain once without scanning every enum for every import.
        std::pmr::vector<IrEnumId> ids(writer_.output_.get_allocator().resource());
        ids.reserve(static_cast<std::size_t>(count));
        visitNominalResults(references,
                            [&](IrEnumId id)
                            {
                                if (id != kInvalidIrEnumId)
                                {
                                    ids.push_back(id);
                                }
                            });
        std::ranges::sort(ids);
        const auto duplicates = std::ranges::unique(ids);
        ids.erase(duplicates.begin(), duplicates.end());
        for (const auto id : ids)
        {
            if (writer_.failed_ || writer_.stop_.stop_requested())
            {
                return;
            }
            emitNominalValidator(id);
        }
    }

    void emitNominalValidator(IrEnumId id)
    {
        const auto& enumeration = writer_.program_.enumType(id);
        append("[[nodiscard]] constexpr bool hostEnum");
        writer_.number(id);
        append("(");
        writer_.type(enumeration.underlyingType);
        append(" value) noexcept\n{\n");
        if (enumeration.isFlags)
        {
            append("    return (static_cast<std::uint64_t>(value) & ~std::uint64_t{");
            writer_.number(enumeration.knownBits);
            append("ULL}) == 0;\n");
        }
        else
        {
            append("    switch (value)\n    {\n");
            for (std::uint32_t index = 0; index < enumeration.valueCount && !writer_.failed_; ++index)
            {
                append("    case static_cast<");
                writer_.type(enumeration.underlyingType);
                append(">(");
                writer_.number(writer_.program_.enumValue(enumeration.valueOffset + index));
                append("ULL):\n");
            }
            if (enumeration.valueCount != 0)
            {
                append("        return true;\n");
            }
            append("    default:\n        return false;\n    }\n");
        }
        append("}\n\n");
    }

    [[nodiscard]] static bool scalar(const IrTypeMetadata& type, bool allowVoid) noexcept
    {
        return isIntegerType(type.type) || isFloatingType(type.type) || type.type == ValueType::Bool ||
               type.type == ValueType::Char || (allowVoid && type.type == ValueType::Void);
    }

    [[nodiscard]] static bool aggregate(ValueType type) noexcept
    {
        return type == ValueType::DynamicArray || type == ValueType::FixedArray || type == ValueType::Struct ||
               type == ValueType::Container;
    }
};

}
