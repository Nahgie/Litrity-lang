#pragma once

#include <cstdint>
#include "Cpp/ReadOnlyAggregateLoopPlan.h"

namespace litrity::cpp_detail
{

template <typename Writer> class ReadOnlyAggregateLoopEmitter
{
public:
    explicit ReadOnlyAggregateLoopEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emit(IrBlockId header)
    {
        if (writer_.hasForeign_ || writer_.hasScheduled_ || writer_.frameBody_)
        {
            return;
        }
        const auto& program = writer_.program_;
        const auto loop =
            ReadOnlyAggregateLoopPlan::select(program, writer_.function_, header, writer_.scalarAggregates_);
        if (loop.load == kInvalidIrInstructionId)
        {
            return;
        }
        const auto& load = program.instruction(loop.load);
        writer_.append("    if constexpr (!Metered)\n    {\n");
        writer_.append("        // Guarded readonly aggregate loop: keep snapshot ownership and original fallback.\n");
        writer_.append("        if (");
        writer_.reg(loop.index);
        writer_.append(" == 0U && ");
        writer_.reg(loop.index);
        writer_.append(" < ");
        writer_.reg(loop.limit);
        writer_.append(" && ");
        writer_.reg(loop.step);
        writer_.append(" == 1U)\n        {\n            const auto readonlyElements = ");
        const auto localCapacity = writer_.localInlineArrays_.capacity(program, load.first);
        if (const auto* snapshot = writer_.scalarReferenceLoops_.snapshot(load.first); localCapacity == 0 && snapshot)
        {
            writer_.append("loopOwner");
            writer_.number(snapshot->reference);
            writer_.append(" == &");
            writer_.reg(snapshot->preservesSourceOwner ? snapshot->owner : snapshot->destination);
            writer_.append(" && !loopSpan");
            writer_.number(snapshot->reference);
            writer_.append(".empty() &&\n                                          ");
            writer_.reg(snapshot->destination);
            writer_.append(".storageIdentity() == ");
            writer_.reg(snapshot->owner);
            writer_.append(".storageIdentity()\n                                              ? std::span<const ");
            writer_.registerType(load.result);
            writer_.append(">(loopSpan");
            writer_.number(snapshot->reference);
            writer_.append(")\n                                              : ");
        }
        if (localCapacity != 0)
        {
            writer_.append(writer_.exclusiveInlineBody_ ? "cpp_runtime::localSnapshotElements<Exclusive>("
                                                        : "cpp_runtime::localSnapshotElements<false>(");
            writer_.reg(load.first);
            writer_.append(", state.memory, ");
        }
        else
        {
            writer_.reg(load.first);
            writer_.append(".guardedElements(state.memory, ");
        }
        writer_.reg(loop.limit);
        writer_.append(");\n            if (");
        writer_.reg(loop.limit);
        if (localCapacity != 0)
        {
            writer_.append(" == ");
            writer_.localArrayLoopBound(loop.limit, localCapacity);
            writer_.append(" && ");
            writer_.reg(loop.limit);
        }
        writer_.append(" <= readonlyElements.size())\n            {\n");
        writer_.append("                auto* readonlyElement = readonlyElements.data();\n");
        writer_.append("                auto* const readonlyEnd = readonlyElement + ");
        writer_.localArrayLoopBound(loop.limit, localCapacity);
        writer_.append(";\n                do\n                {\n                    ");
        writer_.reg(loop.condition);
        writer_.append(" = true;\n");
        for (auto id = load.next; id != loop.end; id = program.instruction(id).next)
        {
            const auto& value = program.instruction(id);
            if (value.opcode == IrOpcode::LoadStructField)
            {
                writer_.append("                    ");
                writer_.reg(value.result);
                writer_.append(" = readonlyElement->template provenInitializedField<");
                writer_.number(value.fieldIndex);
                writer_.append("U>();\n");
            }
            else
            {
                scalar(id);
            }
        }
        // The scalar projection's physical scratch was already omitted. The
        // guard and complete effect-free body prove its End cannot newly poison
        // this exclusive domain. Snapshot/owner retirement remains outside.
        auto id = program.block(loop.latch).firstInstruction;
        scalar(id);
        id = program.instruction(id).next;
        scalar(id);
        writer_.append("                    ++readonlyElement;\n");
        writer_.append("                } while (readonlyElement != readonlyEnd);\n                ");
        writer_.reg(loop.condition);
        writer_.append(" = false;\n                goto b");
        writer_.number(loop.exit);
        writer_.append(";\n            }\n        }\n    }\n");
    }

private:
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
