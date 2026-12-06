#pragma once

#include "Compiler/NativeTypes.h"
#include "Compiler/TypedIR.h"
#include "Cpp/CppEmitter.h"

#include <array>

namespace litrity::cpp_detail
{

template <typename Writer> class NativeBufferEmitter
{
public:
    explicit NativeBufferEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void materialize(const IrInstruction& instruction, const interop::NativeBinding& binding)
    {
        for (std::size_t index = 0; index < binding.parameters.size(); ++index)
        {
            const auto type = binding.parameters[index];
            if (!interop::nativeBorrowedType(type) || interop::nativeBorrowedReadOnly(type) ||
                (!interop::nativeBufferType(type) && !writer_.projectedReference(argumentRegister(instruction, index))))
            {
                continue;
            }
            append("        {\n        const auto pointer = ");
            pointer(instruction, index, true);
            append(";\n");
            checked("pointer");
            if (interop::nativeBufferType(type))
            {
                append("        const auto prepared = cpp_runtime::NativeArrayAccess<");
                arrayType(instruction, index);
                append(">::prepare(**pointer, state.memory);\n");
                checked("prepared");
            }
            append("        }\n");
        }
    }

    void prepare(const IrInstruction& instruction,
                 const interop::NativeBinding& binding,
                 std::size_t count,
                 std::size_t references)
    {
        append("        struct NativeBuffers\n        {\n");
        std::uint16_t kinds = 0;
        // Verified signatures bound this small compiler scratch. Only buffer
        // slots are written/read; no allocation or repeated spelling lookup.
        std::array<std::uint8_t, interop::kMaximumNativeParameters> parameterKinds;
        std::array<std::uint16_t, kNativeTypes.size()> kindCounts;
        if (count > 1)
        {
            kindCounts.fill(0);
            for (std::size_t index = 0; index < binding.parameters.size(); ++index)
            {
                if (!interop::nativeBufferType(binding.parameters[index]))
                {
                    continue;
                }
                const auto typeKind = static_cast<std::uint8_t>(kind(binding, index));
                parameterKinds[index] = typeKind;
                if (++kindCounts[typeKind] == 2)
                {
                    kinds |= static_cast<std::uint16_t>(std::uint16_t{1} << typeKind);
                }
            }
        }
        for (std::size_t index = 0; index < binding.parameters.size(); ++index)
        {
            if (!interop::nativeBufferType(binding.parameters[index]))
            {
                continue;
            }
            append("            cpp_runtime::NativeBufferCell<");
            nativeType(binding, index);
            append(", ");
            if (interop::nativeBorrowedReadOnly(binding.parameters[index]))
            {
                append("const ");
            }
            arrayType(instruction, index);
            append(count > 1 && kindCounts[parameterKinds[index]] > 1 ? ", false> b" : "> b");
            writer_.number(index);
            append(";\n");
        }
        if (count > 1)
        {
            for (std::size_t index = 0; index < kNativeTypes.size(); ++index)
            {
                if ((kinds & (std::uint16_t{1} << index)) == 0)
                {
                    continue;
                }
                append("            cpp_runtime::NativeBufferArena<");
                append(kNativeTypes[index]);
                append("> a");
                writer_.number(index);
                append(";\n");
            }
        }
        append("            std::array<cpp_runtime::NativeBufferDescriptor, ");
        writer_.number(count);
        append("> descriptors;\n");
        if (count > 1)
        {
            append("            std::array<std::uint16_t, ");
            writer_.number(count);
            append("> order;\n");
        }
        append("        };\n");
        if (count > 8)
        {
            append("        auto bufferStorage = cpp_runtime::FrameStorage<NativeBuffers>::create(state.memory);\n");
            checked("bufferStorage");
            append("        auto& nativeBuffers = bufferStorage->value();\n");
        }
        else
        {
            append("        NativeBuffers nativeBuffers;\n");
        }
        std::size_t position = 0;
        for (std::size_t index = 0; index < binding.parameters.size(); ++index)
        {
            const auto type = binding.parameters[index];
            if (!interop::nativeBufferType(type))
            {
                continue;
            }
            append("        {\n        const auto pointer = ");
            pointer(instruction, index, !interop::nativeBorrowedReadOnly(type));
            append(";\n");
            checked("pointer");
            append("        if (!");
            cell(index);
            append(".describe(");
            descriptor(position);
            append(", *pointer, ");
            writer_.number(position++);
            append("))\n        {\n");
            failure("DiagnosticCode::InvalidReferenceAccess");
            append("        }\n        }\n");
        }
        if (count > 1)
        {
            append("        if (!cpp_runtime::resolveNativeBuffers(nativeBuffers.descriptors, nativeBuffers.order))\n");
            append("        {\n");
            failure("DiagnosticCode::InvalidReferenceAccess");
            append("        }\n");
        }
        if (references != 0)
        {
            append("        const cpp_runtime::NativeReferenceLookup nativeLookup(nativeRefs.descriptors, ");
            append(references > 2 ? "nativeRefs.order);\n" : "{});\n");
        }
        if (count > 1)
        {
            position = 0;
            for (std::size_t index = 0; index < binding.parameters.size(); ++index)
            {
                if (!interop::nativeBufferType(binding.parameters[index]))
                {
                    continue;
                }
                if (kindCounts[parameterKinds[index]] == 1)
                {
                    ++position;
                    continue;
                }
                append("        if (");
                descriptor(position);
                append(".representative == ");
                writer_.number(position);
                append(" && !");
                arena(parameterKinds[index]);
                append(".add(");
                descriptor(position++);
                append(".length))\n        {\n");
                failure("DiagnosticCode::ResourceLimitExceeded");
                append("        }\n");
            }
            for (std::size_t index = 0; index < kNativeTypes.size(); ++index)
            {
                if ((kinds & (std::uint16_t{1} << index)) == 0)
                {
                    continue;
                }
                append("        {\n        const auto allocated = ");
                arena(index);
                append(".allocate(state.memory);\n");
                checked("allocated");
                append("        }\n");
            }
        }
        position = 0;
        for (std::size_t index = 0; index < binding.parameters.size(); ++index)
        {
            if (!interop::nativeBufferType(binding.parameters[index]))
            {
                continue;
            }
            if (count > 1)
            {
                append("        if (");
                descriptor(position);
                append(".representative == ");
                writer_.number(position);
                append(")\n");
            }
            append("        {\n        const auto prepared = ");
            cell(index);
            append(".prepare(");
            if (count > 1 && kindCounts[parameterKinds[index]] > 1)
            {
                arena(parameterKinds[index]);
            }
            else
            {
                append("state.memory");
            }
            append(references != 0 ? ", nativeLookup);\n" : ");\n");
            checked("prepared");
            append("        ");
            descriptor(position);
            append(".address = ");
            cell(index);
            append(".address();\n");
            append("        }\n");
            if (count > 1)
            {
                append("        else\n        {\n            ");
                descriptor(position);
                append(".address = nativeBuffers.descriptors[");
                descriptor(position);
                append(".representative].address;\n        }\n");
            }
            ++position;
        }
    }

    void argument(const interop::NativeBinding& binding, std::size_t index, std::size_t position)
    {
        if (interop::nativeBorrowedReadOnly(binding.parameters[index]))
        {
            append("static_cast<const ");
            nativeType(binding, index);
            append("*>(");
            descriptor(position);
            append(".address)");
        }
        else
        {
            cell(index);
            append(".address()");
        }
    }

    void length(std::size_t index)
    {
        cell(index);
        append(".size()");
    }

    void commit(const IrInstruction& instruction, const interop::NativeBinding& binding)
    {
        for (std::size_t index = 0; index < binding.parameters.size(); ++index)
        {
            const auto type = binding.parameters[index];
            if (interop::nativeBufferType(type) && !interop::nativeBorrowedReadOnly(type))
            {
                append("        ");
                cell(index);
                append(".commit();\n");
                if (writer_.options_.publishManagedReferences)
                {
                    append("        {\n            const auto published = ");
                    writer_.reg(
                        writer_.program_.callArgument(instruction.argumentOffset + static_cast<std::uint32_t>(index)));
                    append(".publishCurrentBuffer();\n");
                    append("            if (!published && publicWriteFailure == DiagnosticCode::None)\n");
                    append(
                        "            {\n                publicWriteFailure = published.error();\n            }\n        }\n");
                }
            }
        }
    }

private:
    static constexpr std::array<std::string_view, 13> kNativeTypes{"bool",
                                                                   "signed char",
                                                                   "unsigned char",
                                                                   "short",
                                                                   "unsigned short",
                                                                   "int",
                                                                   "unsigned int",
                                                                   "long",
                                                                   "unsigned long",
                                                                   "long long",
                                                                   "unsigned long long",
                                                                   "float",
                                                                   "double"};
    Writer& writer_;

    std::size_t kind(const interop::NativeBinding& binding, std::size_t index)
    {
        auto spelling = interop::nativeReferenceElementSpelling(binding.nativeParameters[index]);
        if (spelling == "_Bool")
        {
            spelling = "bool";
        }
        for (std::size_t kind = 0; kind < kNativeTypes.size(); ++kind)
        {
            if (kNativeTypes[kind] == spelling)
            {
                return kind;
            }
        }
        writer_.fail(CppEmissionErrorKind::Unsupported, "Native buffer requires an exact scalar builtin type");
        return 0;
    }

    void arena(std::size_t index)
    {
        append("nativeBuffers.a");
        writer_.number(index);
    }

    void append(std::string_view text)
    {
        writer_.append(text);
    }

    void nativeType(const interop::NativeBinding& binding, std::size_t index)
    {
        const auto spelling = interop::nativeReferenceElementSpelling(binding.nativeParameters[index]);
        append(spelling == "_Bool" ? "bool" : spelling);
    }

    IrRegister argumentRegister(const IrInstruction& instruction, std::size_t index)
    {
        return writer_.program_.callArgument(instruction.argumentOffset + static_cast<std::uint32_t>(index));
    }

    void arrayType(const IrInstruction& instruction, std::size_t index)
    {
        const auto& target =
            writer_.program_.referenceType(writer_.program_.registerReferenceType(argumentRegister(instruction, index)))
                .target;
        writer_.type(target.type, target.arrayType, target.structType, target.containerType);
    }

    void pointer(const IrInstruction& instruction, std::size_t index, bool writable)
    {
        append(writable ? "cpp_runtime::nativeReferencePointer<true>(" : "cpp_runtime::nativeReferencePointer<false>(");
        writer_.reg(argumentRegister(instruction, index));
        append(writer_.projectedReference(argumentRegister(instruction, index)) ? ", state.memory)" : ")");
    }

    void cell(std::size_t index)
    {
        append("nativeBuffers.b");
        writer_.number(index);
    }

    void descriptor(std::size_t position)
    {
        append("nativeBuffers.descriptors[");
        writer_.number(position);
        append("]");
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
