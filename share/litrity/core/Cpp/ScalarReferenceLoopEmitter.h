#pragma once

#include "Cpp/ScalarReferenceLoopPlan.h"

#include <cstdint>
#include <string_view>

namespace litrity::cpp_detail
{

template <typename Writer> class ScalarReferenceLoopEmitter
{
public:
    explicit ScalarReferenceLoopEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void declareCaches()
    {
        for (const auto& cache : writer_.scalarReferenceLoops_.caches())
        {
            const auto& target =
                writer_.program_.referenceType(writer_.program_.registerReferenceType(cache.reference)).target;
            const auto& element = writer_.program_.arrayType(target.arrayType).element;
            writer_.append("    std::span<");
            writer_.type(element.type, element.arrayType, element.structType, element.containerType);
            writer_.append("> loopSpan");
            writer_.number(cache.reference);
            writer_.append("{};\n    ");
            writer_.registerType(cache.owner);
            writer_.append("* loopOwner");
            writer_.number(cache.reference);
            writer_.append(" = nullptr;\n");
        }
    }

    void invalidate(const IrInstruction& instruction)
    {
        if (writer_.scalarReferenceLoops_.preserves(writer_.program_, instruction))
        {
            return;
        }
        const auto* snapshot = writer_.scalarReferenceLoops_.snapshotClone(writer_.instruction_);
        const bool snapshotRead = writer_.scalarReferenceLoops_.snapshotRead(instruction);
        if (snapshot != nullptr || snapshotRead)
        {
            // Keep the checked/metered path's original cache invalidation. A
            // successful clone grants only a readonly certificate: moving its
            // owner tag to the snapshot forces a fresh uniqueness guard before
            // any later mutable loop on the original owner.
            writer_.append("    if constexpr (Metered)\n    {\n");
            const auto first = writer_.output_.size();
            clearCaches();
            writer_.indentOutput(first);
            writer_.append("    }\n");
            if (snapshot != nullptr &&
                (!snapshot->preservesSourceOwner || writer_.scalarReferenceLoops_.caches().size() > 1))
            {
                writer_.append("    else\n    {\n");
                const auto transition = writer_.output_.size();
                for (const auto& cache : writer_.scalarReferenceLoops_.caches())
                {
                    if (cache.reference != snapshot->reference)
                    {
                        clearCache(cache);
                        continue;
                    }
                    if (snapshot->preservesSourceOwner)
                    {
                        continue;
                    }
                    writer_.append(
                        "    // Transfer only an existing certificate; clone itself still executes below.\n");
                    writer_.append("    if (loopOwner");
                    writer_.number(cache.reference);
                    writer_.append(" != &");
                    writer_.reg(snapshot->owner);
                    writer_.append(")\n    {\n        loopSpan");
                    writer_.number(cache.reference);
                    writer_.append(" = {};\n    }\n    loopOwner");
                    writer_.number(cache.reference);
                    writer_.append(" = loopSpan");
                    writer_.number(cache.reference);
                    writer_.append(".empty() ? nullptr : &");
                    writer_.reg(snapshot->destination);
                    writer_.append(";\n");
                }
                writer_.indentOutput(transition);
                writer_.append("    }\n");
            }
            return;
        }
        // Clear before a possible callback, including the original slow region's
        // first projection. Unknown operations never inherit exclusivity or
        // initialization from a previous guarded loop, on any CFG path.
        clearCaches();
    }

    void emit(IrBlockId header)
    {
        const auto& program = writer_.program_;
        const auto loop = ScalarReferenceLoopPlan::select(program, header, writer_.scalarReferenceRegions_);
        if (loop.projection == kInvalidIrInstructionId)
        {
            return;
        }
        const auto& projection = program.instruction(loop.projection);
        const auto path = writer_.staticReferences_.path(program, projection.first);
        const bool cached = writer_.scalarReferenceLoops_.cache(projection.first) != nullptr;
        const auto* continuation = writer_.scalarReferenceLoops_.continuation(header);
        const bool interchange = continuation != nullptr && continuation->counter != kInvalidIrRegister;
        writer_.append("    if constexpr (!Metered)\n    {\n");
        writer_.append("        // Guarded scalar loop: any failed proof retains the original labels below.\n");
        writer_.append("        if (");
        writer_.reg(loop.index);
        writer_.append(" == 0U && ");
        writer_.reg(loop.index);
        writer_.append(" < ");
        writer_.reg(loop.limit);
        writer_.append(" && ");
        writer_.reg(loop.step);
        writer_.append(" == 1U &&\n            ");
        writer_.reg(projection.first);
        writer_.append(".view().root != nullptr)\n        {\n            auto* loopArray = static_cast<");
        writer_.registerType(path.root);
        writer_.append("*>(");
        writer_.reg(projection.first);
        writer_.append(".view().root);\n");
        const auto localCapacity = writer_.localInlineArrays_.capacity(program, path.root);
        const auto mutableSpan = localCapacity == 0 ? "loopArray->guardedMutableElements(state.memory, "
                                 : writer_.exclusiveInlineBody_
                                     ? "cpp_runtime::provenLocalMutableElements<Exclusive>(*loopArray, state.memory, "
                                     : "cpp_runtime::provenLocalMutableElements(*loopArray, state.memory, ";
        if (cached)
        {
            writer_.append("            if (loopOwner");
            writer_.number(projection.first);
            writer_.append(" != loopArray || loopSpan");
            writer_.number(projection.first);
            writer_.append(".empty() ||\n                ");
            writer_.reg(loop.limit);
            writer_.append(" > loopSpan");
            writer_.number(projection.first);
            writer_.append(".size())\n            {\n                loopSpan");
            writer_.number(projection.first);
            writer_.append(" = ");
            writer_.append(mutableSpan);
            writer_.reg(loop.limit);
            writer_.append(");\n                loopOwner");
            writer_.number(projection.first);
            writer_.append(" = loopArray;\n            }\n            const auto loopElements = loopSpan");
            writer_.number(projection.first);
            writer_.append(";\n");
        }
        else
        {
            writer_.append("            const auto loopElements = ");
            writer_.append(mutableSpan);
            writer_.reg(loop.limit);
            writer_.append(");\n");
        }
        writer_.append("            if (");
        writer_.reg(loop.limit);
        if (localCapacity != 0)
        {
            writer_.append(" == ");
            writer_.localArrayLoopBound(loop.limit, localCapacity);
            writer_.append(" && ");
            writer_.reg(loop.limit);
        }
        writer_.append(" <= loopElements.size()");
        if (continuation != nullptr)
        {
            writer_.append(" && loopArray == &");
            writer_.reg(continuation->owner);
            writer_.append(" &&\n                ");
            writer_.reg(loop.limit);
            writer_.append(" == loopArray->size()");
            if (interchange)
            {
                writer_.append(" &&\n                ");
                writer_.reg(continuation->counter);
                writer_.append(" < ");
                bound(*continuation);
                if (continuation->incrementConstant == kInvalidIrInstructionId)
                {
                    writer_.append(" && ");
                    writer_.reg(continuation->increment);
                    writer_.append(" == 1");
                }
            }
        }
        writer_.append(")\n            {\n");
        if (continuation != nullptr)
        {
            writer_.append(
                "                // The complete outer continuation cannot invalidate this admitted span.\n");
            writer_.append(localCapacity == 0 ? "                const auto loopCount = "
                                              : "                constexpr std::uint64_t loopCount = ");
            writer_.localArrayLoopBound(loop.limit, localCapacity);
            writer_.append(";\n");
            if (interchange)
            {
                writer_.append(
                    "                // Finite independent element replays retain fields until their final write.\n");
                writer_.append("                const auto outerInitial = ");
                writer_.reg(continuation->counter);
                writer_.append(";\n                const auto outerBound = ");
                bound(*continuation);
                writer_.append(";\n                std::uint64_t loopIndex = 0;\n");
            }
            else
            {
                writer_.append("                for (;;)\n                {\n");
            }
        }
        const auto innerOutput = writer_.output_.size();
        // The gate proves a nonempty prefix, index zero and an invariant unit
        // step. Preserve the original integer latch/liveouts, but expose typed
        // array induction without recomputing a byte-scaled index each time.
        writer_.append("                auto* loopElement = loopElements.data();\n");
        writer_.append("                auto* const loopEnd = loopElement + ");
        writer_.localArrayLoopBound(loop.limit, localCapacity);
        writer_.append(";\n                do\n                {\n");
        if (!interchange)
        {
            writer_.append("                    ");
            writer_.reg(loop.condition);
            writer_.append(" = true;\n");
        }

        struct Field
        {
            IrRegister reference;
            std::uint32_t index;
        };

        std::array<Field, ScalarReferenceRegionPlan::kMaximumReferences> fields{};
        std::array<bool, ScalarReferenceRegionPlan::kMaximumReferences> used{};
        std::array<bool, ScalarReferenceRegionPlan::kMaximumReferences> dirty{};
        std::array<bool, ScalarReferenceRegionPlan::kMaximumReferences> initial{};
        std::size_t count = 0;
        const auto fieldIndex = [&](const IrInstruction& value)
        {
            if (value.opcode == IrOpcode::LoadReferenceFieldPath)
            {
                return program.fieldPathStep(value.argumentOffset).fieldIndex;
            }
            for (std::size_t index = 0; index < count; ++index)
            {
                if (fields[index].reference == value.first)
                {
                    return fields[index].index;
                }
            }
            return std::uint32_t{0};
        };
        // Only actual integral accesses instantiate the private accessor. An
        // unused projection can name a floating field without being read here.
        for (auto id = projection.next;; id = program.instruction(id).next)
        {
            const auto& value = program.instruction(id);
            if (value.opcode == IrOpcode::ReferenceStructField)
            {
                fields[count++] = {value.result, value.fieldIndex};
            }
            else if (value.opcode == IrOpcode::LoadReference || value.opcode == IrOpcode::LoadReferenceFieldPath ||
                     value.opcode == IrOpcode::StoreReference)
            {
                const auto field = fieldIndex(value);
                used[field] = true;
                initial[field] |= value.opcode != IrOpcode::StoreReference && !dirty[field];
                dirty[field] |= value.opcode == IrOpcode::StoreReference;
            }
            if (id == loop.end)
            {
                break;
            }
        }
        for (std::size_t field = 0; field < used.size(); ++field)
        {
            if (used[field])
            {
                writer_.append("                    ");
                if (initial[field])
                {
                    writer_.append("auto loopField");
                    writer_.number(field);
                    writer_.append(" = loopElement->template provenInitializedField<");
                    writer_.number(field);
                    writer_.append("U>();\n");
                }
                else
                {
                    const auto& target = program.referenceType(program.registerReferenceType(projection.result)).target;
                    const auto& structure = program.structType(target.structType);
                    const auto& value =
                        program.structFieldType(structure.fieldOffset + static_cast<std::uint32_t>(field));
                    writer_.type(value.type, value.arrayType, value.structType, value.containerType);
                    writer_.append(" loopField");
                    writer_.number(field);
                    writer_.append(";\n");
                }
            }
        }
        if (interchange)
        {
            writer_.append("                    ");
            writer_.reg(continuation->counter);
            writer_.append(" = outerInitial;\n                    ");
            writer_.reg(loop.limit);
            writer_.append(" = loopCount;\n                    ");
            writer_.reg(loop.step);
            writer_.append(" = 1U;\n");
            // The explicit result cast also works when uint32_t promotes to
            // a wider signed int. The finite interval is modulo 2^32, never
            // a possibly negative auto-deduced promoted subtraction result.
            writer_.append("                    auto remaining = static_cast<std::uint32_t>(\n");
            writer_.append("                        static_cast<std::uint32_t>(outerBound) -\n");
            writer_.append("                        static_cast<std::uint32_t>(outerInitial));\n");
            writer_.append("                    for (;;)\n                    {\n");
        }
        const auto replayOutput = writer_.output_.size();
        if (interchange)
        {
            writer_.append("                    ");
            writer_.reg(loop.index);
            writer_.append(" = loopIndex;\n                    ");
            writer_.reg(loop.condition);
            writer_.append(" = true;\n");
        }
        for (auto id = projection.next;; id = program.instruction(id).next)
        {
            const auto& value = program.instruction(id);
            const auto field = fieldIndex(value);
            switch (value.opcode)
            {
            case IrOpcode::ReferenceStructField:
                break;
            case IrOpcode::LoadReferenceFieldPath:
                [[fallthrough]];
            case IrOpcode::LoadReference:
                writer_.append("                    ");
                writer_.reg(value.result);
                writer_.append(" = loopField");
                writer_.number(field);
                writer_.append(";\n");
                break;
            case IrOpcode::StoreReference:
                writer_.append("                    loopField");
                writer_.number(field);
                writer_.append(" = ");
                writer_.reg(value.second);
                writer_.append(";\n");
                break;
            case IrOpcode::EndValueLifetime:
                // The guard proves exclusive validity, and the selected body
                // cannot allocate, call, mutate domain state or retire storage.
                // All these scalar-only descriptors were already omitted.
                break;
            default:
                scalar(id);
                break;
            }
            if (id == loop.end)
            {
                break;
            }
        }
        // No admitted operation can fail, call, alias these fields or observe
        // their intermediate memory representation. Keep scalar register
        // assignments in order; publish each final dirty field exactly once.
        const auto commitFields = [&]()
        {
            for (std::size_t field = 0; field < dirty.size(); ++field)
            {
                if (dirty[field])
                {
                    writer_.append("                    loopElement->template provenInitializedField<");
                    writer_.number(field);
                    writer_.append("U>() = loopField");
                    writer_.number(field);
                    writer_.append(";\n");
                }
            }
        };
        auto id = program.block(loop.latch).firstInstruction;
        if (interchange)
        {
            writer_.append("                    ");
            writer_.reg(program.instruction(id).result);
            writer_.append(" = loopCount;\n                    ");
            writer_.reg(loop.index);
            writer_.append(" = loopCount;\n                    ");
            writer_.reg(loop.condition);
            writer_.append(" = false;\n");
        }
        else
        {
            commitFields();
            scalar(id);
            id = program.instruction(id).next;
            scalar(id);
            writer_.append("                    ++loopElement;\n");
            writer_.append("                } while (loopElement != loopEnd);\n                ");
            writer_.reg(loop.condition);
            writer_.append(" = false;\n");
        }
        if (continuation != nullptr)
        {
            if (!interchange)
            {
                writer_.indentOutput(innerOutput);
            }
            for (std::size_t index = 0; index < continuation->setup; ++index)
            {
                scalar(continuation->instructions[index]);
            }
            if (interchange)
            {
                writer_.append("                    --remaining;\n                    if (remaining == 0U)\n");
                writer_.append("                    {\n                        break;\n                    }\n");
            }
            else
            {
                writer_.append("                    if (!");
                writer_.reg(continuation->condition);
                writer_.append(")\n                    {\n");
                endContinuation(*continuation);
                writer_.append("                    }\n");
            }
            for (std::size_t index = continuation->setup; index < continuation->count; ++index)
            {
                const auto continuationId = continuation->instructions[index];
                const auto& instruction = program.instruction(continuationId);
                if (instruction.opcode == IrOpcode::ArrayLength)
                {
                    writer_.append("                    ");
                    writer_.reg(instruction.result);
                    writer_.append(" = loopCount;\n");
                }
                else if (instruction.opcode != IrOpcode::MakeReference)
                {
                    scalar(continuationId);
                }
            }
            if (interchange)
            {
                writer_.indentOutput(replayOutput);
                writer_.append("                    }\n");
                commitFields();
                writer_.append("                    ++loopElement;\n                    ++loopIndex;\n");
                writer_.append("                } while (loopElement != loopEnd);\n");
                endContinuation(*continuation, "                ");
            }
            else
            {
                writer_.append("                }\n");
            }
        }
        else
        {
            writer_.append("                goto b");
            writer_.number(loop.exit);
            writer_.append(";\n");
        }
        writer_.append("            }\n        }\n    }\n");
    }

private:
    void clearCache(const ScalarReferenceLoopPlan::Cache& cache)
    {
        writer_.append("    loopSpan");
        writer_.number(cache.reference);
        writer_.append(" = {};\n    loopOwner");
        writer_.number(cache.reference);
        writer_.append(" = nullptr;\n");
    }

    void clearCaches()
    {
        for (const auto& cache : writer_.scalarReferenceLoops_.caches())
        {
            clearCache(cache);
        }
    }

    void bound(const ScalarReferenceLoopPlan::Continuation& continuation)
    {
        if (continuation.boundConstant == kInvalidIrInstructionId)
        {
            writer_.reg(continuation.bound);
            return;
        }
        const auto& value = writer_.program_.instruction(continuation.boundConstant);
        writer_.append("static_cast<");
        writer_.registerType(continuation.bound);
        writer_.append(">(");
        if (isSignedIntegerType(writer_.program_.registerType(continuation.bound)) && value.immediate < 0)
        {
            writer_.append("-");
            writer_.number(static_cast<std::uint64_t>(-(value.immediate + 1)));
            writer_.append("LL - 1LL");
        }
        else
        {
            writer_.number(isSignedIntegerType(writer_.program_.registerType(continuation.bound))
                               ? static_cast<std::uint64_t>(value.immediate)
                               : value.unsignedImmediate);
            writer_.append("ULL");
        }
        writer_.append(")");
    }

    void endContinuation(const ScalarReferenceLoopPlan::Continuation& continuation,
                         std::string_view indent = "                        ")
    {
        writer_.append(indent);
        writer_.append("epochBase");
        writer_.number(continuation.reference);
        writer_.append(" = nullptr;\n");
        writer_.append(indent);
        writer_.append("epochExclusiveValid");
        writer_.number(continuation.reference);
        writer_.append(" = false;\n");
        writer_.append(indent);
        writer_.append("cpp_runtime::endValueLifetime(");
        writer_.reg(continuation.reference);
        writer_.append(");\n");
        writer_.append(indent);
        writer_.append("goto b");
        writer_.number(continuation.exit);
        writer_.append(";\n");
    }

    void scalar(IrInstructionId id)
    {
        writer_.instruction_ = id;
        const auto first = writer_.output_.size();
        writer_.emitInstruction(writer_.program_.instruction(id));
        writer_.indentOutput(first, true, 4);
    }

    Writer& writer_;
};

}
