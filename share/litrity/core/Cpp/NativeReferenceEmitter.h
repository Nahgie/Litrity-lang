#pragma once

#include "Compiler/NativeTypes.h"
#include "Compiler/TypedIR.h"

namespace litrity::cpp_detail
{

template <typename Writer> class NativeReferenceEmitter
{
public:
    explicit NativeReferenceEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void prepare(const IrInstruction& instruction,
                 const interop::NativeBinding& binding,
                 std::size_t count,
                 bool withBuffers = false)
    {
        append("        struct NativeReferences\n        {\n");
        for (std::size_t index = 0; index < binding.parameters.size(); ++index)
        {
            const auto type = binding.parameters[index];
            if (!interop::nativeReferenceType(type))
            {
                continue;
            }
            append("            cpp_runtime::NativeReferenceCell<");
            nativeType(binding, index);
            append(", ");
            if (interop::nativeReferenceReadOnly(type))
            {
                append("const ");
            }
            writer_.type(nativeValueType(interop::nativeReferenceValueType(type)));
            append("> r");
            writer_.number(index);
            append(";\n");
        }
        if (count > 1 || withBuffers)
        {
            append("            std::array<cpp_runtime::NativeReferenceDescriptor, ");
            writer_.number(count);
            append("> descriptors;\n");
            if (count > 2)
            {
                append("            std::array<std::uint16_t, ");
                writer_.number(count);
                append("> order;\n");
            }
        }
        append("        };\n");
        // Only a bounded small frame uses native stack storage. Larger call
        // signatures use one charged allocation, released on every exit path.
        if (count > 8)
        {
            append("        auto nativeStorage = cpp_runtime::FrameStorage<NativeReferences>::create(state.memory);\n");
            checked("nativeStorage");
            append("        auto& nativeRefs = nativeStorage->value();\n");
        }
        else
        {
            append("        NativeReferences nativeRefs;\n");
        }
        // A single reference cannot be relocated by a later writable argument.
        // Multiple references materialize every writable path before resolving any.
        if (count > 1 && !withBuffers)
        {
            for (std::size_t index = 0; index < binding.parameters.size(); ++index)
            {
                const auto type = binding.parameters[index];
                if (interop::nativeReferenceType(type) && !interop::nativeReferenceReadOnly(type) &&
                    writer_.projectedReference(argumentRegister(instruction, index)))
                {
                    append("        {\n        const auto prepared = ");
                    pointer(instruction, index, true);
                    append(";\n");
                    checked("prepared");
                    append("        }\n");
                }
            }
        }
        std::size_t position = 0;
        for (std::size_t index = 0; index < binding.parameters.size(); ++index)
        {
            const auto type = binding.parameters[index];
            if (!interop::nativeReferenceType(type))
            {
                continue;
            }
            append("        {\n        const auto pointer = ");
            pointer(instruction, index, !interop::nativeReferenceReadOnly(type));
            append(";\n");
            checked("pointer");
            append("        ");
            cell(index);
            append(".prepare(*pointer);\n");
            if (count > 1 || withBuffers)
            {
                append("        ");
                cell(index);
                append(".describe(nativeRefs.descriptors[");
                writer_.number(position);
                append("], *pointer);\n");
                ++position;
            }
            append("        }\n");
        }
        if (count > 1)
        {
            append("        if (!cpp_runtime::finishNativeReferences(nativeRefs.descriptors");
            append(count > 2 ? ", nativeRefs.order))\n" : "))\n");
            append("        {\n");
            failure("DiagnosticCode::InvalidReferenceAccess");
            append("        }\n");
        }
    }

    void argument(const interop::NativeBinding& binding, std::size_t index, std::size_t position, bool multiple)
    {
        const bool lvalue = binding.nativeParameters[index].ends_with(" &");
        if (lvalue)
        {
            append("*");
        }
        if (multiple && interop::nativeReferenceReadOnly(binding.parameters[index]))
        {
            append("static_cast<const ");
            nativeType(binding, index);
            append("*>(nativeRefs.descriptors[");
            writer_.number(position);
            append("].address)");
        }
        else
        {
            cell(index);
            append(".address()");
        }
    }

    void commit(const IrInstruction& instruction, const interop::NativeBinding& binding)
    {
        for (std::size_t index = 0; index < binding.parameters.size(); ++index)
        {
            const auto type = binding.parameters[index];
            if (interop::nativeReferenceType(type) && !interop::nativeReferenceReadOnly(type))
            {
                append("        ");
                cell(index);
                append(".commit();\n");
                if (writer_.options_.publishManagedReferences)
                {
                    append("        {\n            const auto published = ");
                    writer_.reg(argumentRegister(instruction, index));
                    append(".publishCurrentScalar();\n");
                    append("            if (!published && publicWriteFailure == DiagnosticCode::None)\n");
                    append(
                        "            {\n                publicWriteFailure = published.error();\n            }\n        }\n");
                }
            }
        }
    }

private:
    Writer& writer_;

    void append(std::string_view text)
    {
        writer_.append(text);
    }

    void nativeType(const interop::NativeBinding& binding, std::size_t index)
    {
        const auto type = interop::nativeReferenceElementSpelling(binding.nativeParameters[index]);
        append(type == "_Bool" ? "bool" : type);
    }

    void cell(std::size_t index)
    {
        append("nativeRefs.r");
        writer_.number(index);
    }

    IrRegister argumentRegister(const IrInstruction& instruction, std::size_t index)
    {
        return writer_.program_.callArgument(instruction.argumentOffset + static_cast<std::uint32_t>(index));
    }

    void pointer(const IrInstruction& instruction, std::size_t index, bool writable)
    {
        append(writable ? "cpp_runtime::nativeReferencePointer<true>(" : "cpp_runtime::nativeReferencePointer<false>(");
        writer_.reg(argumentRegister(instruction, index));
        append(writer_.projectedReference(argumentRegister(instruction, index)) ? ", state.memory)" : ")");
    }

    void failure(std::string_view error)
    {
        append("            return std::unexpected(Failure{");
        append(error);
        append(", ");
        writer_.location(writer_.range_);
        append(", ");
        writer_.number(writer_.function_);
        append("U});\n");
    }

    void checked(std::string_view name)
    {
        append("        if (!");
        append(name);
        append(")\n        {\n            return std::unexpected(Failure{");
        append(name);
        append(".error(), ");
        writer_.location(writer_.range_);
        append(", ");
        writer_.number(writer_.function_);
        append("U});\n        }\n");
    }
};

}
