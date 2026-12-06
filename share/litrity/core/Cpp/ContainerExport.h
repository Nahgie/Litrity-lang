#pragma once

#include "Cpp/CppEmitter.h"

#include <array>
#include <charconv>
#include <cstddef>
#include <limits>

namespace litrity::cpp_detail
{

// Walk only an actually selected boundary surface. A scalar surface returns
// without allocation, even when its body uses every container family.
[[nodiscard]] inline std::optional<CppEmissionError> unsupportedContainerSurface(const TypedProgram& program,
                                                                                 IrTypeMetadata root,
                                                                                 std::string_view signature,
                                                                                 std::optional<std::size_t> argument,
                                                                                 std::pmr::memory_resource* resource,
                                                                                 bool existingHostMap = false)
{
    if (root.type == ValueType::Reference)
    {
        root = program.referenceType(root.referenceType).target;
    }
    if (root.type != ValueType::Struct && root.type != ValueType::FixedArray && root.type != ValueType::DynamicArray &&
        root.type != ValueType::Container)
    {
        return std::nullopt;
    }
    enum class Edge : std::uint8_t
    {
        Root,
        Field,
        Array,
        Mapped,
    };

    struct Pending
    {
        IrTypeMetadata type;
        std::uint32_t next = 0;
        IrStructId parent = kInvalidIrStructId;
        std::uint32_t field = 0;
        Edge edge = Edge::Root;
        bool entered = false;
    };

    const auto structures = program.structTypeCount();
    const auto arrays = program.arrayTypeCount();
    if (arrays > std::numeric_limits<std::size_t>::max() - structures ||
        program.containerTypeCount() > std::numeric_limits<std::size_t>::max() - structures - arrays)
    {
        return CppEmissionError{CppEmissionErrorKind::ResourceLimit, {}, "container boundary type graph is too large"};
    }
    std::pmr::vector<bool> visited(structures + arrays + program.containerTypeCount(), false, resource);
    std::pmr::vector<Pending> pending(resource);
    pending.push_back({root});
    const auto number = [](std::pmr::string& output, std::size_t value)
    {
        std::array<char, 32> digits{};
        const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), value).ptr;
        output.append(digits.data(), end);
    };
    while (!pending.empty())
    {
        auto& current = pending.back();
        const auto type = current.type;
        if (type.type == ValueType::Container &&
            !(existingHostMap && program.containerType(type.containerType).kind == ContainerKind::FlatMap))
        {
            CppEmissionError error{CppEmissionErrorKind::Unsupported,
                                   {},
                                   "selected boundary contains a container without an external view/owner mapping"};
            error.detail.emplace(resource);
            auto& text = *error.detail;
            text.append("selected signature '").append(signature).append("': ");
            if (argument)
            {
                text.append("argument[");
                number(text, *argument);
                text.append("]");
            }
            else
            {
                text.append("result");
            }
            for (const auto& step : pending)
            {
                if (step.edge == Edge::Array)
                {
                    text.append("[]");
                }
                else if (step.edge == Edge::Mapped)
                {
                    text.append(".mapped");
                }
                else if (step.edge == Edge::Field)
                {
                    std::string_view name;
                    for (std::size_t index = 0; index < program.linkStructCount(); ++index)
                    {
                        const auto& structure = program.linkStruct(index);
                        if (structure.type == step.parent && step.field < structure.fieldCount)
                        {
                            name = program.linkStructField(structure.fieldOffset + step.field).name;
                            break;
                        }
                    }
                    text.append(".");
                    if (name.empty())
                    {
                        text.append(program.structType(step.parent).name).append(".field[");
                        number(text, step.field);
                        text.append("]");
                    }
                    else
                    {
                        text.append(name);
                    }
                }
            }
            text.append(" uses '").append(containerKindName(program.containerType(type.containerType).kind));
            text.append("', whose external view/owner mapping is not defined");
            return error;
        }
        if (!current.entered)
        {
            std::size_t node = visited.size();
            if (type.type == ValueType::Struct)
            {
                node = type.structType;
            }
            else if (type.type == ValueType::FixedArray || type.type == ValueType::DynamicArray)
            {
                node = structures + type.arrayType;
            }
            else if (type.type == ValueType::Container)
            {
                node = structures + arrays + type.containerType;
            }
            if (node == visited.size() || visited[node])
            {
                pending.pop_back();
                continue;
            }
            visited[node] = true;
            current.entered = true;
        }
        if (type.type == ValueType::Struct)
        {
            const auto& structure = program.structType(type.structType);
            if (current.next < structure.fieldCount)
            {
                const auto field = current.next++;
                pending.push_back(
                    {program.structFieldType(structure.fieldOffset + field), 0, type.structType, field, Edge::Field});
                continue;
            }
        }
        else if (current.next++ == 0)
        {
            if (type.type == ValueType::Container)
            {
                pending.push_back(
                    {program.containerType(type.containerType).value, 0, kInvalidIrStructId, 0, Edge::Mapped});
            }
            else
            {
                pending.push_back({program.arrayType(type.arrayType).element, 0, kInvalidIrStructId, 0, Edge::Array});
            }
            continue;
        }
        pending.pop_back();
    }
    return std::nullopt;
}

} // namespace litrity::cpp_detail
