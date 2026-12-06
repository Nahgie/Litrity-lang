#pragma once

#include "Cpp/CppEmitter.h"

#include <array>
#include <limits>
#include <vector>

namespace litrity::cpp_detail
{

// Writes directly into the owning emitter's checked output buffer. This private
// specialization uses no type-erased callbacks, intermediate source strings or
// recursive compiler stack for nested aggregate type dependencies.
template <typename Writer> class TypeEmitter
{
public:
    explicit TypeEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emitArrayAliases()
    {
        for (IrArrayId id = 0; id < writer_.program_.arrayTypeCount() && !writer_.failed_; ++id)
        {
            if (writer_.stop_.stop_requested())
            {
                writer_.fail(CppEmissionErrorKind::Cancelled, "array alias emission cancelled");
                return;
            }
            emitArray(id);
        }
    }

    void emit(bool trackObjects)
    {
        const auto& program = writer_.program_;
        const bool trackMetadata = trackObjects || writer_.hasHostAggregateConstruction_;
        const auto structures = program.structTypeCount();
        if (program.arrayTypeCount() > std::numeric_limits<std::size_t>::max() - structures)
        {
            writer_.fail(CppEmissionErrorKind::ResourceLimit, "aggregate type table is too large");
            return;
        }
        const auto maps = structures + program.arrayTypeCount();
        if (program.containerTypeCount() > std::numeric_limits<std::size_t>::max() - maps)
        {
            writer_.fail(CppEmissionErrorKind::ResourceLimit, "aggregate type table is too large");
            return;
        }
        const auto count = maps + program.containerTypeCount();
        auto* resource = writer_.output_.get_allocator().resource();
        std::pmr::vector<std::uint8_t> colors(count, std::uint8_t{0}, resource);
        if (trackMetadata)
        {
            writer_.objectKinds_.resize(count);
            for (IrStructId id = 0; id < structures; ++id)
            {
                const auto kind = program.structType(id).hostObject.kind;
                writer_.objectKinds_[id] = kind == interop::HostObjectKind::Unique      ? 21U
                                           : kind == interop::HostObjectKind::Immutable ? 17U
                                                                                        : 16U;
            }
            for (IrArrayId id = 0; id < program.arrayTypeCount(); ++id)
            {
                writer_.objectKinds_[structures + id] = program.arrayType(id).dynamic ? 32U : 16U;
            }
            for (IrContainerId id = 0; id < program.containerTypeCount(); ++id)
            {
                writer_.objectKinds_[maps + id] = 32U;
            }
        }
        std::pmr::vector<std::uint32_t> depths(resource);
        if (writer_.hasPathReferences_)
        {
            depths.resize(count);
        }

        struct Pending
        {
            std::size_t node;
            std::uint32_t next;
            std::uint32_t depth;
        };

        std::pmr::vector<Pending> pending(resource);
        // Each verified type enters the stack at most once. This exact upper
        // bound avoids geometric reallocations/copies on deep type graphs;
        // unused capacity starts no Pending lifetimes and dies after emission.
        pending.reserve(count);
        for (std::size_t root = 0; root < count && !writer_.failed_; ++root)
        {
            if (colors[root] != 0)
            {
                continue;
            }
            colors[root] = 1;
            pending.push_back({root, 0, 0});
            while (!pending.empty() && !writer_.failed_)
            {
                if (writer_.stop_.stop_requested())
                {
                    writer_.fail(CppEmissionErrorKind::Cancelled, "aggregate type emission cancelled");
                    return;
                }
                auto& current = pending.back();
                const std::uint32_t children =
                    current.node < structures ? program.structType(static_cast<IrStructId>(current.node)).fieldCount
                    : current.node < maps     ? 1U
                                              : 2U;
                if (current.next == children)
                {
                    const auto node = current.node;
                    if (writer_.hasPathReferences_)
                    {
                        // Matrix keeps a row and column step; other borrowable
                        // containers add one edge. Associative entry borrows are
                        // private-only and still need the full mapped field path.
                        const std::uint32_t depth =
                            current.node >= maps &&
                                    program.containerType(static_cast<IrContainerId>(current.node - maps)).kind ==
                                        ContainerKind::Matrix
                                ? current.depth + 1U
                                : current.depth;
                        depths[node] = depth;
                        writer_.referenceDepth_ = std::max(writer_.referenceDepth_, depth);
                        if (pending.size() > 1)
                        {
                            if (depth == std::numeric_limits<std::uint32_t>::max())
                            {
                                writer_.fail(CppEmissionErrorKind::ResourceLimit, "reference path is too deep");
                                return;
                            }
                            auto& parent = pending[pending.size() - 2];
                            parent.depth = std::max<std::uint32_t>(parent.depth, depth + 1);
                        }
                    }
                    pending.pop_back();
                    colors[node] = 2;
                    if (trackMetadata && !pending.empty())
                    {
                        writer_.objectKinds_[pending.back().node] |= writer_.objectKinds_[node];
                    }
                    if (node < structures)
                    {
                        emitStruct(static_cast<IrStructId>(node));
                    }
                    else if (node < maps)
                    {
                        emitArray(static_cast<IrArrayId>(node - structures));
                    }
                    else
                    {
                        emitContainer(static_cast<IrContainerId>(node - maps));
                    }
                    continue;
                }
                const auto childIndex = current.next++;
                const auto& child =
                    current.node < structures
                        ? program.structFieldType(
                              program.structType(static_cast<IrStructId>(current.node)).fieldOffset + childIndex)
                    : current.node < maps ? program.arrayType(static_cast<IrArrayId>(current.node - structures)).element
                    : childIndex == 0 ? program.containerType(static_cast<IrContainerId>(current.node - maps)).key
                                      : program.containerType(static_cast<IrContainerId>(current.node - maps)).value;
                std::size_t dependency = count;
                switch (child.type)
                {
                case ValueType::Struct:
                    dependency = child.structType;
                    break;
                case ValueType::FixedArray:
                case ValueType::DynamicArray:
                    dependency = structures + child.arrayType;
                    break;
                case ValueType::Container:
                    dependency = maps + child.containerType;
                    break;
                default:
                    break;
                }
                if (dependency == count)
                {
                    if (trackMetadata && (child.type == ValueType::Char || child.enumType != kInvalidIrEnumId))
                    {
                        writer_.objectKinds_[current.node] |= 8U;
                    }
                    if (trackMetadata && child.type == ValueType::String)
                    {
                        writer_.objectKinds_[current.node] |= 32U;
                    }
                    current.depth = std::max<std::uint32_t>(current.depth, 1U);
                    continue;
                }
                if (dependency > count || colors[dependency] == 1)
                {
                    writer_.fail(CppEmissionErrorKind::InvalidIr, "invalid aggregate dependency graph");
                    return;
                }
                if (colors[dependency] == 0)
                {
                    colors[dependency] = 1;
                    pending.push_back({dependency, 0, 0});
                }
                else
                {
                    if (trackMetadata)
                    {
                        writer_.objectKinds_[current.node] |= writer_.objectKinds_[dependency];
                    }
                    if (writer_.hasPathReferences_)
                    {
                        if (depths[dependency] == std::numeric_limits<std::uint32_t>::max())
                        {
                            writer_.fail(CppEmissionErrorKind::ResourceLimit, "reference path is too deep");
                            return;
                        }
                        current.depth = std::max<std::uint32_t>(current.depth, depths[dependency] + 1);
                    }
                }
            }
        }
        if (writer_.hasPathReferences_)
        {
            writer_.append("constexpr std::size_t kReferenceDepth = ");
            writer_.number(writer_.referenceDepth_);
            writer_.append("U;\n\n");
        }
        if (trackObjects)
        {
            emitObjectGraph(count);
        }
        if (trackMetadata)
        {
            emitConstructionGraph(count, true);
        }
    }

    void emitDefinitions(IrStructId first, IrStructId last)
    {
        for (structure_ = first; structure_ < last && !writer_.failed_; ++structure_)
        {
            const auto& structure = writer_.program_.structType(structure_);
            if (structure.hostObject.kind != interop::HostObjectKind::None ||
                runtime::opaqueLibraryStruct(structure.libraryKind))
            {
                continue;
            }
            name();
            writer_.append("::~");
            name();
            writer_.append("()\n{\n    reset();\n}\n\n");
            emitTransfer(structure.fieldCount, false, true);
            emitTransfer(structure.fieldCount, true, true);
            emitReset(structure.fieldCount, true);
        }
    }

private:
    Writer& writer_;
    IrStructId structure_ = kInvalidIrStructId;

    [[nodiscard]] std::size_t objectNode(IrTypeMetadata type) const noexcept
    {
        const auto structures = writer_.program_.structTypeCount();
        switch (type.type)
        {
        case ValueType::Struct:
            return type.structType;
        case ValueType::FixedArray:
        case ValueType::DynamicArray:
            return structures + static_cast<std::size_t>(type.arrayType);
        case ValueType::Container:
            return structures + static_cast<std::size_t>(writer_.program_.arrayTypeCount()) + type.containerType;
        default:
            return writer_.objectKinds_.size();
        }
    }

    void objectNodeType(std::size_t node)
    {
        const auto structures = writer_.program_.structTypeCount();
        const auto maps = structures + writer_.program_.arrayTypeCount();
        writer_.append(node < structures ? "S" : node < maps ? "A" : "M");
        writer_.number(node < structures ? node : node < maps ? node - structures : node - maps);
    }

    void emitObjectGraph(std::size_t count)
    {
        const auto& program = writer_.program_;
        const auto structures = program.structTypeCount();
        const auto maps = structures + program.arrayTypeCount();
        auto* resource = writer_.output_.get_allocator().resource();
        std::pmr::vector<std::uint8_t> selected(resource);
        std::pmr::vector<std::size_t> pending(resource);
        const auto include = [&](IrTypeMetadata type, bool input)
        {
            if (type.type == ValueType::Reference)
            {
                type = program.referenceType(type.referenceType).target;
                input = false;
            }
            if (!writer_.containsHostObject(type) || writer_.hostObject(type.type, type.structType))
            {
                return;
            }
            if (input && (type.type == ValueType::FixedArray || type.type == ValueType::DynamicArray))
            {
                const auto& element = program.arrayType(type.arrayType).element;
                if (writer_.hostObject(element.type, element.structType))
                {
                    return;
                }
            }
            if (selected.empty())
            {
                selected.resize(count);
            }
            const auto node = objectNode(type);
            if (selected[node] == 0)
            {
                selected[node] = 1;
                pending.push_back(node);
            }
        };
        for (const auto& binding : program.hostBindings())
        {
            include(binding.result, false);
            for (const auto& parameter : binding.parameters)
            {
                include(parameter, true);
            }
        }
        if (pending.empty())
        {
            return;
        }
        writer_.hasHostObjectGraphs_ = true;
        const auto child = [&](std::size_t node, std::size_t index) -> IrTypeMetadata
        {
            if (node < structures)
            {
                return program.structFieldType(program.structType(static_cast<IrStructId>(node)).fieldOffset +
                                               static_cast<std::uint32_t>(index));
            }
            return node < maps ? program.arrayType(static_cast<IrArrayId>(node - structures)).element
                               : program.containerType(static_cast<IrContainerId>(node - maps)).value;
        };
        for (std::size_t index = 0; index < pending.size(); ++index)
        {
            const auto node = pending[index];
            const std::uint32_t children =
                node < structures ? program.structType(static_cast<IrStructId>(node)).fieldCount : 1U;
            for (std::size_t entry = 0; entry < children; ++entry)
            {
                const auto type = child(node, entry);
                if (!writer_.containsHostObject(type))
                {
                    continue;
                }
                const auto dependency = objectNode(type);
                if (selected[dependency] == 0)
                {
                    selected[dependency] = 1;
                    pending.push_back(dependency);
                }
            }
        }
        writer_.append("class HostObjectGraph\n{\npublic:\n");
        writer_.append("    using Node = cpp_runtime::HostObjectGraphNode;\n");
        writer_.append("    static constexpr std::size_t kMaximumDepth = ");
        // Verified type dependencies are acyclic. Construction may traverse
        // additional plain enum/character fields; storage follows actual depth.
        writer_.number(count);
        writer_.append("U;\n\n");
        writer_.append("    [[nodiscard]] static constexpr bool kCopyable(std::size_t type) noexcept\n");
        writer_.append("    {\n        switch (type)\n        {\n");
        for (const auto node : pending)
        {
            writer_.append("        case ");
            writer_.number(node);
            writer_.append((writer_.objectKinds_[node] & 4U) == 0 ? "U: return true;\n" : "U: return false;\n");
        }
        writer_.append("        default: return false;\n        }\n    }\n\n");
        for (const bool registration : {false, true})
        {
            writer_.append(
                registration
                    ? "    template <std::size_t Nominal, typename Bindings>\n    [[nodiscard]] static std::uint32_t registeredType(const Bindings& bindings) noexcept\n"
                    : "    template <std::size_t Nominal>\n    [[nodiscard]] static auto objectType() noexcept\n");
            writer_.append("    {\n");
            bool first = true;
            for (const auto node : pending)
            {
                if (node >= structures ||
                    program.structType(static_cast<IrStructId>(node)).hostObject.kind == interop::HostObjectKind::None)
                {
                    continue;
                }
                writer_.objectKinds_[node] |= 2U;
                writer_.append(first ? "        if constexpr (Nominal == " : "        else if constexpr (Nominal == ");
                first = false;
                writer_.number(node);
                writer_.append("U)\n        {\n            return ");
                writer_.append(registration ? "bindings.objectType" : "std::type_identity<S");
                writer_.number(node);
                writer_.append(registration ? ";\n        }\n" : ">{};\n        }\n");
            }
            writer_.append(
                "        else\n        {\n            static_assert(false, \"unknown opaque nominal\");\n        }\n    }\n\n");
        }
        writer_.append(
            "    [[nodiscard]] static std::expected<std::uint64_t, DiagnosticCode> size(Node node) noexcept\n");
        writer_.append(
            "    {\n        if (!node.value)\n        {\n            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n        }\n        switch (node.type)\n        {\n");
        for (const auto node : pending)
        {
            writer_.append("        case ");
            writer_.number(node);
            if (node < structures)
            {
                writer_.append("U: return ");
                writer_.number(program.structType(static_cast<IrStructId>(node)).fieldCount);
                writer_.append("ULL;\n");
            }
            else
            {
                writer_.append("U:\n        {\n            const auto length = static_cast<const ");
                objectNodeType(node);
                writer_.append(
                    "*>(node.value)->size();\n            if (!std::in_range<std::uint64_t>(length))\n            {\n                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);\n            }\n            return static_cast<std::uint64_t>(length);\n        }\n");
            }
        }
        writer_.append(
            "        default: return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n        }\n    }\n\n");
        writer_.append(
            "    [[nodiscard]] static std::expected<Node, DiagnosticCode> select(Node node, std::uint64_t index) noexcept\n");
        writer_.append(
            "    {\n        if (!node.value)\n        {\n            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n        }\n        switch (node.type)\n        {\n");
        for (const auto node : pending)
        {
            if (node < structures &&
                program.structType(static_cast<IrStructId>(node)).hostObject.kind != interop::HostObjectKind::None)
            {
                continue;
            }
            writer_.append("        case ");
            writer_.number(node);
            writer_.append("U:\n        {\n            const auto& value = *static_cast<const ");
            objectNodeType(node);
            writer_.append("*>(node.value);\n");
            const std::uint32_t children =
                node < structures ? program.structType(static_cast<IrStructId>(node)).fieldCount : 1U;
            if (node < structures)
            {
                writer_.append("            switch (index)\n            {\n");
            }
            for (std::size_t index = 0; index < children; ++index)
            {
                const auto type = child(node, index);
                if (!writer_.containsHostObject(type))
                {
                    continue;
                }
                if (node < structures)
                {
                    writer_.append("            case ");
                    writer_.number(index);
                    writer_.append("U:\n            {\n");
                }
                writer_.append("                const auto selected = value.");
                if (node < structures)
                {
                    writer_.append("template field<");
                    writer_.number(index);
                    writer_.append(">();\n");
                }
                else
                {
                    writer_.append(node < maps ? "element(index);\n" : "valuePointerAt(index);\n");
                }
                writer_.append(
                    "                if (!selected)\n                {\n                    return std::unexpected(selected.error());\n                }\n                return Node{*selected, ");
                writer_.number(objectNode(type));
                writer_.append("U, 0};\n");
                if (node < structures)
                {
                    writer_.append("            }\n");
                }
            }
            if (node < structures)
            {
                writer_.append(
                    "            default: return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n            }\n");
            }
            writer_.append("        }\n");
        }
        writer_.append(
            "        default: return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n        }\n    }\n\n");
        writer_.append(
            "    [[nodiscard]] static std::expected<Node, DiagnosticCode>\n    resolve(Node node, std::span<const std::uint64_t> path) noexcept\n");
        writer_.append(
            "    {\n        if (!node.value || path.size() >= kMaximumDepth)\n        {\n            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n        }\n        for (const auto index : path)\n        {\n            const auto selected = select(node, index);\n            if (!selected)\n            {\n                return std::unexpected(selected.error());\n            }\n            node = *selected;\n        }\n        return node;\n    }\n\n");
        writer_.append(
            "    [[nodiscard]] static std::expected<bool, DiagnosticCode>\n    releases(runtime::ValueReleasePlan& plan, const void* identity, std::size_t references) noexcept\n");
        writer_.append(
            "    {\n        return cpp_runtime::containAllocation([&]() -> std::expected<bool, DiagnosticCode>\n        {\n            return plan.releases(identity, references);\n        });\n    }\n\n");
        writer_.append(
            "    [[nodiscard]] static std::expected<std::optional<Node>, DiagnosticCode>\n    next(Node& node, const cpp_runtime::HostObjectDomain& domain,\n         runtime::ValueReleasePlan* replacement = nullptr,\n         [[maybe_unused]] cpp_runtime::HostObjectValidationMemo* memo = nullptr) noexcept\n");
        writer_.append("    {\n        switch (node.type)\n        {\n");
        for (const auto node : pending)
        {
            writer_.append("        case ");
            writer_.number(node);
            writer_.append("U:\n        {\n");
            if (node < structures &&
                program.structType(static_cast<IrStructId>(node)).hostObject.kind != interop::HostObjectKind::None)
            {
                writer_.append("            const auto& value = *static_cast<const ");
                objectNodeType(node);
                writer_.append(
                    "*>(node.value);\n            if (!value.belongsTo(domain))\n            {\n                return std::unexpected(DiagnosticCode::InternalFailure);\n            }\n            if (replacement)\n            {\n                const auto released = releases(*replacement, value.storageIdentity(), value.referenceCount());\n                if (!released)\n                {\n                    return std::unexpected(released.error());\n                }\n                if (*released)\n                {\n                    const auto checked = value.checkReplacement(true);\n                    if (!checked)\n                    {\n                        return std::unexpected(checked.error());\n                    }\n                }\n            }\n            return std::nullopt;\n");
            }
            else if (node < structures)
            {
                const auto& structure = program.structType(static_cast<IrStructId>(node));
                writer_.append("            while (node.next < ");
                writer_.number(structure.fieldCount);
                writer_.append("U)\n            {\n                switch (node.next++)\n                {\n");
                for (std::size_t index = 0; index < structure.fieldCount; ++index)
                {
                    if (writer_.containsHostObject(child(node, index)))
                    {
                        writer_.append("                case ");
                        writer_.number(index);
                        writer_.append("U: return select(node, node.next - 1);\n");
                    }
                }
                writer_.append(
                    "                default: break;\n                }\n            }\n            return std::nullopt;\n");
            }
            else
            {
                if (node >= maps || program.arrayType(static_cast<IrArrayId>(node - structures)).dynamic)
                {
                    writer_.append("            const auto& value = *static_cast<const ");
                    objectNodeType(node);
                    writer_.append(
                        "*>(node.value);\n            if (replacement && node.next == 0 && value.size() != 0)\n            {\n                const auto released = releases(*replacement, value.storageIdentity(), value.referenceCount());\n                if (!released)\n                {\n                    return std::unexpected(released.error());\n                }\n                if (!*released)\n                {\n                    return std::nullopt;\n                }\n            }\n");
                    writer_.append(
                        "            if (memo && !replacement && node.next == 0 && value.size() != 0)\n            {\n                const auto first = memo->visit(node.type, value.storageIdentity(), value.referenceCount());\n                if (!first)\n                {\n                    return std::unexpected(first.error());\n                }\n                if (!*first)\n                {\n                    return std::nullopt;\n                }\n            }\n");
                }
                writer_.append(
                    "            const auto length = size(node);\n            if (!length)\n            {\n                return std::unexpected(length.error());\n            }\n            if (node.next == *length)\n            {\n                return std::nullopt;\n            }\n            return select(node, node.next++);\n");
            }
            writer_.append("        }\n");
        }
        writer_.append("        default: return std::unexpected(DiagnosticCode::InternalFailure);\n        }\n    }\n");
        writer_.append(
            "    [[nodiscard]] static std::expected<std::optional<Node>, DiagnosticCode>\n    next(Node& node, const cpp_runtime::HostObjectDomain& domain,\n         cpp_runtime::HostObjectValidationMemo& memo) noexcept\n    {\n        return next(node, domain, nullptr, &memo);\n    }\n");
        emitConstructionGraph(count);
        writer_.append("};\n\n");
    }

    [[nodiscard]] bool constructionCheck(IrTypeMetadata type) const noexcept
    {
        const auto node = objectNode(type);
        return type.type == ValueType::Char || type.type == ValueType::String || type.enumType != kInvalidIrEnumId ||
               (node < writer_.objectKinds_.size() && (writer_.objectKinds_[node] & 57U) != 0);
    }

    void constructionScalar(IrTypeMetadata type, std::string_view value)
    {
        if (type.type == ValueType::String)
        {
            writer_.append("                    if (!(");
            writer_.append(value);
            writer_.append(").ownsStorage(domain.memory) || !unicode::isValidUtf8((");
            writer_.append(value);
            writer_.append(
                ").view()))\n                    {\n                        return std::unexpected(DiagnosticCode::ApiInvalidArgument);\n                    }\n");
        }
        if (type.type == ValueType::Char)
        {
            writer_.append("                    if (!cpp_runtime::character(");
            writer_.append(value);
            writer_.append(
                "))\n                    {\n                        return std::unexpected(DiagnosticCode::ApiInvalidArgument);\n                    }\n");
        }
        if (type.enumType == kInvalidIrEnumId)
        {
            return;
        }
        const auto& enumeration = writer_.program_.enumType(type.enumType);
        if (enumeration.isFlags)
        {
            writer_.append("                    if ((static_cast<std::uint64_t>(");
            writer_.append(value);
            writer_.append(") & ~std::uint64_t{");
            writer_.number(enumeration.knownBits);
            writer_.append(
                "ULL}) != 0)\n                    {\n                        return std::unexpected(DiagnosticCode::ApiInvalidArgument);\n                    }\n");
            return;
        }
        writer_.append("                    switch (");
        writer_.append(value);
        writer_.append(")\n                    {\n");
        for (std::uint32_t index = 0; index < enumeration.valueCount; ++index)
        {
            writer_.append("                    case static_cast<");
            writer_.type(enumeration.underlyingType);
            writer_.append(">(");
            writer_.number(writer_.program_.enumValue(enumeration.valueOffset + index));
            writer_.append("ULL):\n");
        }
        if (enumeration.valueCount != 0)
        {
            writer_.append("                        break;\n");
        }
        writer_.append(
            "                    default: return std::unexpected(DiagnosticCode::ApiInvalidArgument);\n                    }\n");
    }

    void emitConstructionGraph(std::size_t count, bool plain = false)
    {
        const auto& program = writer_.program_;
        const auto structures = program.structTypeCount();
        const auto maps = structures + program.arrayTypeCount();
        auto* resource = writer_.output_.get_allocator().resource();
        std::pmr::vector<std::uint8_t> selected(resource);
        std::pmr::vector<std::size_t> pending(resource);
        const auto include = [&](IrTypeMetadata type, bool root = false)
        {
            const auto node = objectNode(type);
            if (node >= count || (!root && !constructionCheck(type)))
            {
                return;
            }
            if (selected.empty())
            {
                selected.resize(count);
            }
            if (selected[node] == 0)
            {
                selected[node] = 1;
                pending.push_back(node);
            }
        };
        for (const auto& binding : program.hostBindings())
        {
            if (writer_.containsHostObject(binding.result) != plain &&
                !writer_.hostObject(binding.result.type, binding.result.structType))
            {
                include(binding.result, true);
            }
            for (const auto parameter : binding.parameters)
            {
                if (parameter.type == ValueType::Reference)
                {
                    const auto& reference = program.referenceType(parameter.referenceType);
                    if (!reference.readOnly && writer_.containsHostObject(reference.target) != plain &&
                        !writer_.hostObject(reference.target.type, reference.target.structType))
                    {
                        include(reference.target, true);
                    }
                }
            }
        }
        if (pending.empty())
        {
            return;
        }
        const auto child = [&](std::size_t node, std::size_t index) -> IrTypeMetadata
        {
            return node < structures
                       ? program.structFieldType(program.structType(static_cast<IrStructId>(node)).fieldOffset +
                                                 static_cast<std::uint32_t>(index))
                   : node < maps ? program.arrayType(static_cast<IrArrayId>(node - structures)).element
                                 : program.containerType(static_cast<IrContainerId>(node - maps)).value;
        };
        for (std::size_t index = 0; index < pending.size(); ++index)
        {
            const auto node = pending[index];
            const std::uint32_t fields =
                node < structures ? program.structType(static_cast<IrStructId>(node)).fieldCount : 1U;
            for (std::size_t field = 0; field < fields; ++field)
            {
                include(child(node, field));
            }
        }
        if (plain)
        {
            writer_.append(
                "class AggregateConstructionGraph\n{\npublic:\n    using Node = cpp_runtime::HostObjectGraphNode;\n"
                "    struct Context\n    {\n        cpp_runtime::MemoryDomain& memory;\n    };\n"
                "    static constexpr std::size_t kMaximumDepth = ");
            writer_.number(count);
            writer_.append("U;\n");
        }
        writer_.append("    struct Construction\n    {\n");
        writer_.append(
            plain
                ? "        static constexpr std::size_t kMaximumDepth = AggregateConstructionGraph::kMaximumDepth;\n"
                : "        static constexpr std::size_t kMaximumDepth = HostObjectGraph::kMaximumDepth;\n        cpp_runtime::HostObjectConstructionTracker& tracker;\n");
        writer_.append(
            "        [[nodiscard]] std::expected<std::optional<Node>, DiagnosticCode>\n        next(Node& node, ");
        writer_.append(plain ? "[[maybe_unused]] const Context& domain,\n"
                             : "const cpp_runtime::HostObjectDomain& domain,\n");
        writer_.append(
            "             [[maybe_unused]] cpp_runtime::HostObjectValidationMemo* memo = nullptr) const noexcept\n        {\n            switch (node.type)\n            {\n");
        for (const auto node : pending)
        {
            writer_.append("            case ");
            writer_.number(node);
            writer_.append("U:\n            {\n");
            if (node < structures &&
                runtime::opaqueLibraryStruct(program.structType(static_cast<IrStructId>(node)).libraryKind))
            {
                writer_.append("                const auto& value = *static_cast<const ");
                objectNodeType(node);
                writer_.append("*>(node.value);\n");
                writer_.append("                if (!value.initialized() || !value.ownsStorage(domain.memory))\n");
                writer_.append(
                    "                {\n                    return std::unexpected(DiagnosticCode::ApiInvalidArgument);\n                }\n");
                writer_.append("                return std::nullopt;\n            }\n");
                continue;
            }
            if (node < structures &&
                program.structType(static_cast<IrStructId>(node)).hostObject.kind == interop::HostObjectKind::Immutable)
            {
                writer_.append("                return HostObjectGraph::next(node, domain);\n            }\n");
                continue;
            }
            if ((node < structures && program.structType(static_cast<IrStructId>(node)).fieldCount == 0 &&
                 program.structType(static_cast<IrStructId>(node)).hostObject.kind == interop::HostObjectKind::None) ||
                (node >= structures && node < maps &&
                 !program.arrayType(static_cast<IrArrayId>(node - structures)).dynamic &&
                 program.arrayType(static_cast<IrArrayId>(node - structures)).length == 0))
            {
                writer_.append("                return std::nullopt;\n            }\n");
                continue;
            }
            writer_.append("                const auto& value = *static_cast<const ");
            objectNodeType(node);
            writer_.append("*>(node.value);\n");
            if (node < structures &&
                program.structType(static_cast<IrStructId>(node)).hostObject.kind != interop::HostObjectKind::None)
            {
                if ((writer_.objectKinds_[node] & 4U) != 0)
                {
                    writer_.append(
                        "                const auto unique = tracker.unique(value.storageIdentity());\n                if (!unique)\n                {\n                    return std::unexpected(unique.error());\n                }\n");
                }
                writer_.append("                return HostObjectGraph::next(node, domain);\n");
            }
            else
            {
                const std::uint32_t fields =
                    node < structures ? program.structType(static_cast<IrStructId>(node)).fieldCount : 1U;
                if (node >= structures &&
                    (node >= maps || program.arrayType(static_cast<IrArrayId>(node - structures)).dynamic))
                {
                    writer_.append(
                        "                if (!value.ownsStorage(domain.memory))\n                {\n                    return std::unexpected(DiagnosticCode::ApiInvalidArgument);\n                }\n");
                }
                if ((writer_.objectKinds_[node] & 4U) == 0 && node >= structures &&
                    (node >= maps || program.arrayType(static_cast<IrArrayId>(node - structures)).dynamic))
                {
                    writer_.append(
                        "                if (memo && node.next == 0 && value.size() != 0)\n                {\n                    const auto first = memo->visit(node.type, value.storageIdentity(), value.referenceCount());\n                    if (!first)\n                    {\n                        return std::unexpected(first.error());\n                    }\n                    if (!*first)\n                    {\n                        return std::nullopt;\n                    }\n                }\n");
                }
                const std::uint64_t inlineCount =
                    node < structures ? static_cast<std::uint64_t>(fields)
                    : node < maps && !program.arrayType(static_cast<IrArrayId>(node - structures)).dynamic
                        ? program.arrayType(static_cast<IrArrayId>(node - structures)).length
                        : 0;
                if (inlineCount != 0)
                {
                    writer_.append("                const auto complete = value.");
                    writer_.append(node < structures ? "template field<" : "element(");
                    writer_.number(inlineCount - 1);
                    writer_.append(node < structures ? "U>();\n" : "ULL);\n");
                    writer_.append(
                        "                if (!complete)\n                {\n                    return std::unexpected(DiagnosticCode::ApiInvalidArgument);\n                }\n");
                }
                bool needsChildren = false;
                for (std::size_t field = 0; field < fields; ++field)
                {
                    needsChildren |= constructionCheck(child(node, field));
                }
                if (node >= maps)
                {
                    needsChildren |=
                        constructionCheck(program.containerType(static_cast<IrContainerId>(node - maps)).key);
                }
                if (!needsChildren)
                {
                    // The live-prefix check proves a plain fixed scalar array;
                    // there is no scalar domain or nested shape to walk.
                    writer_.append("                return std::nullopt;\n            }\n");
                    continue;
                }
                writer_.append("                while (node.next < ");
                if (node < structures)
                {
                    writer_.number(fields);
                    writer_.append("U");
                }
                else
                {
                    writer_.append("value.size()");
                }
                writer_.append(")\n                {\n");
                if (node < structures)
                {
                    writer_.append("                    switch (node.next++)\n                    {\n");
                }
                else
                {
                    writer_.append("                    const auto index = node.next++;\n");
                    if (node >= maps)
                    {
                        const auto key = program.containerType(static_cast<IrContainerId>(node - maps)).key;
                        if (constructionCheck(key))
                        {
                            writer_.append(
                                "                    const auto key = value.keyPointerAt(index);\n                    if (!key)\n                    {\n                        return std::unexpected(key.error());\n                    }\n");
                            constructionScalar(key, "**key");
                        }
                    }
                }
                for (std::size_t field = 0; field < fields; ++field)
                {
                    const auto type = child(node, field);
                    if (!constructionCheck(type))
                    {
                        continue;
                    }
                    if (node < structures)
                    {
                        writer_.append("                    case ");
                        writer_.number(field);
                        writer_.append("U:\n                    {\n");
                    }
                    writer_.append("                    const auto selected = value.");
                    if (node < structures)
                    {
                        writer_.append("template field<");
                        writer_.number(field);
                        writer_.append(">();\n");
                    }
                    else
                    {
                        writer_.append(node < maps ? "element(index);\n" : "valuePointerAt(index);\n");
                    }
                    writer_.append(
                        "                    if (!selected)\n                    {\n                        return std::unexpected(selected.error());\n                    }\n");
                    if (objectNode(type) < count)
                    {
                        writer_.append("                    return Node{*selected, ");
                        writer_.number(objectNode(type));
                        writer_.append("U, 0};\n");
                    }
                    else
                    {
                        constructionScalar(type, "**selected");
                        if (node < structures)
                        {
                            writer_.append("                    break;\n");
                        }
                    }
                    if (node < structures)
                    {
                        writer_.append("                    }\n");
                    }
                }
                if (node < structures)
                {
                    writer_.append("                    default: break;\n                    }\n");
                }
                writer_.append("                }\n                return std::nullopt;\n");
            }
            writer_.append("            }\n");
        }
        writer_.append(
            "            default: return std::unexpected(DiagnosticCode::InternalFailure);\n            }\n        }\n");
        writer_.append(
            "        [[nodiscard]] std::expected<std::optional<Node>, DiagnosticCode>\n        next(Node& node, ");
        writer_.append(plain ? "const Context& domain,\n" : "const cpp_runtime::HostObjectDomain& domain,\n");
        writer_.append(
            "             cpp_runtime::HostObjectValidationMemo& memo) const noexcept\n        {\n            return next(node, domain, &memo);\n        }\n    };\n");
        if (plain)
        {
            writer_.append(
                "};\n\ntemplate <std::size_t Root>\nstruct HostAggregateValidator\n{\n"
                "    template <typename T>\n    [[nodiscard]] static std::expected<void, DiagnosticCode>\n"
                "    validate(cpp_runtime::MemoryDomain& memory, const T& value) noexcept\n    {\n"
                "        AggregateConstructionGraph::Context domain{memory};\n"
                "        cpp_runtime::HostObjectGraphWorkspace<AggregateConstructionGraph::kMaximumDepth> workspace(memory);\n"
                "        return workspace.template validate<AggregateConstructionGraph::Construction>(\n"
                "            domain, {&value, Root, 0});\n    }\n};\n\n");
        }
    }

    void name()
    {
        writer_.append("S");
        writer_.number(structure_);
    }

    void field(std::uint32_t index)
    {
        writer_.append("f");
        writer_.number(index);
        writer_.append("_");
    }

    void emitArray(IrArrayId id)
    {
        const auto& array = writer_.program_.arrayType(id);
        writer_.append("using A");
        writer_.number(id);
        writer_.append(array.dynamic
                           ? (array.element.type == ValueType::Struct || array.element.type == ValueType::FixedArray
                                  ? " = cpp_runtime::InlineArray<"
                                  : " = cpp_runtime::DynamicArray<")
                           : " = cpp_runtime::FixedArray<");
        writer_.type(
            array.element.type, array.element.arrayType, array.element.structType, array.element.containerType);
        if (!array.dynamic)
        {
            writer_.append(", ");
            writer_.number(array.length);
            writer_.append("ULL");
        }
        writer_.append(">;\n\n");
    }

    void emitContainer(IrContainerId id)
    {
        const auto& container = writer_.program_.containerType(id);
        writer_.append("using M");
        writer_.number(id);
        if (container.kind == ContainerKind::FlatMap)
        {
            writer_.append(" = cpp_runtime::Map<");
            writer_.type(container.key.type);
            writer_.append(", ");
        }
        else if (isMapContainerKind(container.kind))
        {
            writer_.append(" = cpp_runtime::Associative<");
            writer_.type(container.key.type);
            writer_.append(", ");
        }
        else
        {
            writer_.append(container.kind == ContainerKind::Matrix   ? " = cpp_runtime::Matrix<"
                           : isSequenceContainerKind(container.kind) ? " = cpp_runtime::Sequence<"
                                                                     : " = cpp_runtime::Set<");
        }
        writer_.type(
            container.value.type, container.value.arrayType, container.value.structType, container.value.containerType);
        if (container.kind != ContainerKind::FlatMap && container.kind != ContainerKind::Matrix)
        {
            writer_.append(", litrity::ContainerKind::");
            constexpr std::array names{"Invalid",
                                       "List",
                                       "Queue",
                                       "Deque",
                                       "FlatMap",
                                       "FlatMultimap",
                                       "FlatSet",
                                       "FlatMultiset",
                                       "TreeMap",
                                       "TreeMultimap",
                                       "TreeSet",
                                       "TreeMultiset",
                                       "HashMap",
                                       "HashMultimap",
                                       "HashSet",
                                       "HashMultiset",
                                       "Matrix"};
            writer_.append(names[static_cast<std::size_t>(container.kind)]);
        }
        writer_.append(">;\n\n");
    }

    void emitScalarInitialization(const IrStructType& structure)
    {
        if (structure.fieldCount == 0 || structure.fieldCount > 32 ||
            structure.hostObject.kind != interop::HostObjectKind::None)
        {
            return;
        }
        for (std::uint32_t index = 0; index < structure.fieldCount; ++index)
        {
            const auto& value = writer_.program_.structFieldType(structure.fieldOffset + index);
            switch (value.type)
            {
            case ValueType::I8:
            case ValueType::I16:
            case ValueType::I32:
            case ValueType::I64:
            case ValueType::U8:
            case ValueType::U16:
            case ValueType::U32:
            case ValueType::U64:
            case ValueType::F32:
            case ValueType::F64:
            case ValueType::Bool:
            case ValueType::Char:
                break;
            default:
                return;
            }
        }
        writer_.append("    [[nodiscard]] std::expected<void, DiagnosticCode> initializeScalars(\n");
        for (std::uint32_t index = 0; index < structure.fieldCount; ++index)
        {
            writer_.append("        ");
            writer_.type(writer_.program_.structFieldType(structure.fieldOffset + index).type);
            writer_.append(" v");
            writer_.number(index);
            writer_.append(index + 1 == structure.fieldCount ? ") noexcept\n    {\n" : ",\n");
        }
        writer_.append("        if (initialized_ != 0)\n        {\n");
        writer_.append("            return std::unexpected(DiagnosticCode::InternalFailure);\n        }\n");
        // Exact scalar metadata proves these lifetime starts and assignments
        // are total and cannot call observers. Adopt the whole prefix once.
        for (std::uint32_t index = 0; index < structure.fieldCount; ++index)
        {
            writer_.append("        ");
            field(index);
            writer_.append(".constructDefault() = v");
            writer_.number(index);
            writer_.append(";\n");
        }
        writer_.append("        initialized_ = kFieldCount;\n        return {};\n    }\n\n");
    }

    void emitStruct(IrStructId id)
    {
        structure_ = id;
        const auto& structure = writer_.program_.structType(id);
        if (runtime::opaqueLibraryStruct(structure.libraryKind))
        {
            writer_.append("using ");
            name();
            writer_.append(" = cpp_runtime::");
            writer_.append(structure.libraryKind == runtime::LibraryStructKind::RandomState    ? "RandomState"
                           : structure.libraryKind == runtime::LibraryStructKind::RegexPattern ? "RegexPattern"
                           : structure.libraryKind == runtime::LibraryStructKind::FileStream   ? "FileStream"
                           : structure.libraryKind == runtime::LibraryStructKind::IoInput      ? "Input"
                           : structure.libraryKind == runtime::LibraryStructKind::TimeZone     ? "TimeZone"
                                                                                               : "JsonValue");
            writer_.append(";\n\n");
            return;
        }
        if (structure.hostObject.kind != interop::HostObjectKind::None)
        {
            writer_.append("class HostObjectTag");
            writer_.number(id);
            writer_.append("\n{\n};\nusing ");
            name();
            writer_.append(" = cpp_runtime::HostObject<HostObjectTag");
            writer_.number(id);
            writer_.append(", interop::HostObjectKind::");
            writer_.append(structure.hostObject.kind == interop::HostObjectKind::Unique ? "Unique" : "Immutable");
            writer_.append(",\n    interop::HostExecutor::");
            switch (structure.hostObject.executor)
            {
            case interop::HostExecutor::Caller:
                writer_.append("Caller");
                break;
            case interop::HostExecutor::Main:
                writer_.append("Main");
                break;
            case interop::HostExecutor::Worker:
                writer_.append("Worker");
                break;
            case interop::HostExecutor::Blocking:
                writer_.append("Blocking");
                break;
            }
            writer_.append(">;\n\n");
            return;
        }
        writer_.append("class ");
        name();
        writer_.append("\n{\npublic:\n    ");
        name();
        writer_.append("() noexcept\n        : initialized_(0)\n    {\n    }\n\n    ");
        name();
        writer_.append("(const ");
        name();
        writer_.append("&) = delete;\n    ");
        name();
        writer_.append("& operator=(const ");
        name();
        writer_.append("&) = delete;\n    ");
        name();
        writer_.append("(");
        name();
        writer_.append("&&) = delete;\n    ");
        name();
        writer_.append("& operator=(");
        name();
        writer_.append("&&) = delete;\n\n    ~");
        name();
        writer_.append(writer_.partitioned_ ? "();\n\n" : "()\n    {\n        reset();\n    }\n\n");
        emitWorkerSnapshot(structure);
        emitTransfer(structure.fieldCount, false);
        emitTransfer(structure.fieldCount, true);
        writer_.append("    [[nodiscard]] bool initialized() const noexcept\n    {\n");
        writer_.append("        return initialized_ == kFieldCount;\n    }\n\n");
        writer_.append("    template <typename Fill>\n");
        writer_.append(
            "    [[nodiscard]] std::expected<void, DiagnosticCode> initialize(Fill&& fill) noexcept\n    {\n");
        writer_.append("        static_assert(std::is_nothrow_invocable_r_v<std::expected<void, DiagnosticCode>,\n");
        writer_.append("                                                     Fill&, ");
        name();
        writer_.append("&>);\n        reset();\n        const auto status = fill(*this);\n");
        writer_.append("        if (!status)\n        {\n            return status;\n        }\n");
        writer_.append("        if (initialized_ != kFieldCount)\n        {\n");
        writer_.append("            return std::unexpected(DiagnosticCode::InternalFailure);\n        }\n");
        writer_.append("        return {};\n    }\n\n");
        emitScalarInitialization(structure);
        if (structure.fieldCount != 0)
        {
            writer_.append("    template <std::size_t Index, typename Value>\n");
            writer_.append(
                "    [[nodiscard]] std::expected<void, DiagnosticCode> appendField(const Value& value) noexcept\n");
            writer_.append("    {\n        static_assert(std::same_as<Value,\n");
            writer_.append(
                "                                   std::remove_cvref_t<decltype(slot<Index>().get())>>);\n");
            writer_.append("        if (initialized_ != Index)\n        {\n");
            writer_.append("            return std::unexpected(DiagnosticCode::InternalFailure);\n        }\n");
            writer_.append("        const auto status = slot<Index>().copyConstruct(value);\n");
            writer_.append("        if (status)\n        {\n            ++initialized_;\n        }\n");
            writer_.append("        return status;\n    }\n\n");
            writer_.append("    template <std::size_t Index, typename Value>\n");
            writer_.append(
                "    [[nodiscard]] std::expected<void, DiagnosticCode> appendFieldMove(Value& value) noexcept\n");
            writer_.append("    {\n        static_assert(std::same_as<Value,\n");
            writer_.append(
                "                                   std::remove_cvref_t<decltype(slot<Index>().get())>>);\n");
            writer_.append("        if (initialized_ != Index)\n        {\n");
            writer_.append("            return std::unexpected(DiagnosticCode::InternalFailure);\n        }\n");
            writer_.append("        const auto status = slot<Index>().moveConstruct(value);\n");
            writer_.append("        if (status)\n        {\n            ++initialized_;\n        }\n");
            writer_.append("        return status;\n    }\n\n");
            writer_.append(
                "    template <std::size_t Index>\n    [[nodiscard]] auto appendFieldConstruct() noexcept\n    {\n"
                "        using Value = std::remove_reference_t<decltype(slot<Index>().get())>;\n"
                "        using Result = std::expected<Value*, DiagnosticCode>;\n"
                "        if (initialized_ != Index)\n        {\n"
                "            return Result(std::unexpected(DiagnosticCode::InternalFailure));\n        }\n"
                "        auto& value = slot<Index>().constructDefault();\n        ++initialized_;\n"
                "        return Result(&value);\n    }\n\n");
            emitFieldAccessor(false);
            emitFieldAccessor(true);
            writer_.append("    // Private generated-code contract: the caller has proved this slot initialized.\n");
            writer_.append("    template <std::size_t Index>\n");
            writer_.append("    [[nodiscard]] decltype(auto) provenInitializedField() noexcept\n    {\n");
            writer_.append(
                "        static_assert(std::is_integral_v<std::remove_reference_t<decltype(slot<Index>().get())>>);\n");
            writer_.append("        return slot<Index>().get();\n    }\n\n");
            writer_.append("    template <std::size_t Index>\n");
            writer_.append("    [[nodiscard]] decltype(auto) provenInitializedField() const noexcept\n    {\n");
            writer_.append(
                "        static_assert(std::is_integral_v<std::remove_reference_t<decltype(slot<Index>().get())>>);\n");
            writer_.append("        return slot<Index>().get();\n    }\n\n");
        }
        writer_.append("private:\n    static constexpr std::uint32_t kFieldCount = ");
        writer_.number(structure.fieldCount);
        writer_.append("U;\n");
        for (std::uint32_t index = 0; index < structure.fieldCount && !writer_.failed_; ++index)
        {
            const auto& value = writer_.program_.structFieldType(structure.fieldOffset + index);
            writer_.append("    cpp_runtime::RawValueSlot<");
            writer_.type(value.type, value.arrayType, value.structType, value.containerType);
            writer_.append("> ");
            field(index);
            writer_.append(";\n");
        }
        writer_.append("    std::uint32_t initialized_;\n\n");
        emitReset(structure.fieldCount, false);
        if (structure.fieldCount != 0)
        {
            emitSlotAccessor(structure.fieldCount, false);
            emitSlotAccessor(structure.fieldCount, true);
        }
        writer_.append("};\n\n");
    }

    void emitReset(std::uint32_t count, bool definition)
    {
        writer_.append(definition ? "void " : "    void ");
        if (definition)
        {
            name();
            writer_.append("::");
        }
        writer_.append("reset() noexcept");
        if (writer_.partitioned_ && !definition)
        {
            writer_.append(";\n");
            return;
        }
        writer_.append(definition ? "\n{\n" : "\n    {\n");
        for (auto index = count; index != 0 && !writer_.failed_; --index)
        {
            writer_.append(definition ? "    if (initialized_ > " : "        if (initialized_ > ");
            writer_.number(index - 1);
            writer_.append(definition ? "U)\n    {\n        " : "U)\n        {\n            ");
            field(index - 1);
            writer_.append(definition ? ".destroy();\n    }\n" : ".destroy();\n        }\n");
        }
        writer_.append(definition ? "    initialized_ = 0;\n}\n" : "        initialized_ = 0;\n    }\n");
    }

    void emitWorkerSnapshot(const IrStructType& structure)
    {
        if (!writer_.hasScheduled_)
        {
            return;
        }
        writer_.append("    [[maybe_unused]] static constexpr bool kContainsHostObjects = ");
        writer_.append(writer_.containsHostObject({.type = ValueType::Struct, .structType = structure_}) ? "true"
                                                                                                         : "false");
        writer_.append(";\n    template <typename Snapshot>\n");
        writer_.append("    [[nodiscard]] std::expected<void, DiagnosticCode>\n");
        writer_.append("    snapshotWorker(Snapshot& snapshot) noexcept\n    {\n");
        writer_.append("        if (initialized_ != kFieldCount)\n        {\n");
        writer_.append("            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n        }\n");
        writer_.append("        const auto children = snapshot.children(kFieldCount);\n");
        writer_.append("        if (!children)\n        {\n            return std::unexpected(children.error());\n");
        writer_.append("        }\n");
        for (auto index = structure.fieldCount; index != 0; --index)
        {
            const auto& type = writer_.program_.structFieldType(structure.fieldOffset + index - 1);
            if (type.type != ValueType::Struct && type.type != ValueType::FixedArray &&
                type.type != ValueType::DynamicArray && type.type != ValueType::Container &&
                type.type != ValueType::String && !isStringViewType(type.type))
            {
                continue;
            }
            writer_.append("        if (const auto prepared = snapshot.visit(");
            field(index - 1);
            writer_.append(".get()); !prepared)\n        {\n            return prepared;\n        }\n");
        }
        writer_.append("        return {};\n    }\n\n");
    }

    void emitTransfer(std::uint32_t count, bool move, bool definition = false)
    {
        writer_.append(definition ? "std::expected<void, DiagnosticCode> "
                                  : "    [[nodiscard]] std::expected<void, DiagnosticCode> ");
        if (definition)
        {
            name();
            writer_.append("::");
        }
        writer_.append(move ? "moveFrom(" : "copyFrom(const ");
        name();
        writer_.append("& source) noexcept");
        if (writer_.partitioned_ && !definition)
        {
            writer_.append(";\n\n");
            return;
        }
        writer_.append(definition ? "\n{\n    if (source.initialized_ != kFieldCount)\n    {\n"
                                  : "\n    {\n        if (source.initialized_ != kFieldCount)\n        {\n");
        writer_.append(
            definition ? "        return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n    }\n"
                       : "            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n        }\n");
        writer_.append(definition ? "    if (this == &source)\n    {\n        return {};\n    }\n    reset();\n"
                                  : "        if (this == &source)\n        {\n            return {};\n        }\n"
                                    "        reset();\n");
        for (std::uint32_t index = 0; index < count && !writer_.failed_; ++index)
        {
            writer_.append(definition ? "    {\n        const auto status = "
                                      : "        {\n            const auto status = ");
            field(index);
            writer_.append(move ? ".moveConstruct(source." : ".copyConstruct(source.");
            field(index);
            writer_.append(definition
                               ? ".get());\n        if (!status)\n        {\n            return status;\n"
                               : ".get());\n            if (!status)\n            {\n                return status;\n");
            writer_.append(definition ? "        }\n        ++initialized_;\n    }\n"
                                      : "            }\n            ++initialized_;\n        }\n");
        }
        if (move)
        {
            writer_.append(definition ? "    source.reset();\n" : "        source.reset();\n");
        }
        writer_.append(definition ? "    return {};\n}\n\n" : "        return {};\n    }\n\n");
    }

    void emitFieldAccessor(bool readOnly)
    {
        writer_.append("    template <std::size_t Index> [[nodiscard]] auto field()");
        writer_.append(readOnly ? " const noexcept\n    {\n" : " noexcept\n    {\n");
        writer_.append("        using Result = std::expected<decltype(&slot<Index>().get()), DiagnosticCode>;\n");
        writer_.append("        if (Index >= initialized_)\n        {\n");
        writer_.append(
            "            return Result(std::unexpected(DiagnosticCode::InvalidReferenceAccess));\n        }\n");
        writer_.append("        return Result(&slot<Index>().get());\n    }\n\n");
    }

    void emitSlotAccessor(std::uint32_t count, bool readOnly)
    {
        writer_.append("\n    template <std::size_t Index> [[nodiscard]] ");
        writer_.append(readOnly ? "const auto& slot() const noexcept\n    {\n" : "auto& slot() noexcept\n    {\n");
        writer_.append("        static_assert(Index < kFieldCount);\n");
        for (std::uint32_t index = 0; index < count && !writer_.failed_; ++index)
        {
            if (count == 1)
            {
                writer_.append("        return ");
                field(index);
                writer_.append(";\n");
            }
            else
            {
                writer_.append(index == 0 ? "        if constexpr (Index == " : "        else if constexpr (Index == ");
                writer_.number(index);
                writer_.append("U)\n        {\n            return ");
                field(index);
                writer_.append(";\n        }\n");
            }
        }
        writer_.append("    }\n");
    }
};

}
