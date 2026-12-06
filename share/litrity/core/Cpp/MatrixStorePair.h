#pragma once

#include "Compiler/TypedIR.h"

#include <array>
#include <limits>

namespace litrity::cpp_detail
{
// Two scalar assignments with no intervening computations, callbacks or work
// boundaries. A dynamic guard still checks the live row, extent and ownership.
struct MatrixStorePair
{
    struct Store
    {
        const IrInstruction* root = nullptr;
        const IrInstruction* column = nullptr;
        const IrInstruction* element = nullptr;
        const IrInstruction* write = nullptr;
        const IrInstruction* endElement = nullptr;
        const IrInstruction* endRoot = nullptr;
        IrInstructionId last = kInvalidIrInstructionId;
    };

    Store first;
    Store second;

    [[nodiscard]] static MatrixStorePair select(const TypedProgram& program, IrInstructionId id)
    {
        const auto a = store(program, id);
        if (a.root == nullptr)
        {
            return {};
        }
        const auto b = store(program, a.endRoot->next);
        if (b.root == nullptr || a.root->first != b.root->first || a.element->second != b.element->second ||
            b.column->immediate - a.column->immediate != 1)
        {
            return {};
        }
        // Both RHSs and the row are read before either literal register is
        // assigned on the combined path. Reject aliases with those assignments.
        for (const auto value : {a.write->second, b.write->second, a.element->second})
        {
            if (value == a.column->result || value == b.column->result)
            {
                return {};
            }
        }
        return {a, b};
    }

private:
    [[nodiscard]] static Store store(const TypedProgram& program, IrInstructionId id)
    {
        constexpr std::array pattern{IrOpcode::MakeReference,
                                     IrOpcode::LoadI32,
                                     IrOpcode::ReferenceContainerElement,
                                     IrOpcode::StoreReference,
                                     IrOpcode::EndValueLifetime,
                                     IrOpcode::EndValueLifetime};
        std::array<const IrInstruction*, pattern.size()> ops{};
        auto last = kInvalidIrInstructionId;
        for (std::size_t index = 0; index < pattern.size(); ++index)
        {
            if (id == kInvalidIrInstructionId || program.instruction(id).opcode != pattern[index])
            {
                return {};
            }
            ops[index] = &program.instruction(id);
            last = id;
            id = ops[index]->next;
        }
        const auto [root, column, element, write, endElement, endRoot] = ops;
        if (root->global != kInvalidIrGlobalId || program.registerType(root->first) != ValueType::Container ||
            program.registerType(column->result) != ValueType::I32 || column->immediate < 0 ||
            column->immediate > std::numeric_limits<std::int32_t>::max() ||
            element->immediate != static_cast<std::int64_t>(ContainerProjection::Matrix) ||
            element->first != root->result || element->third != column->result || write->first != element->result ||
            endElement->first != element->result || endRoot->first != root->result)
        {
            return {};
        }
        return {root, column, element, write, endElement, endRoot, last};
    }
};
}
