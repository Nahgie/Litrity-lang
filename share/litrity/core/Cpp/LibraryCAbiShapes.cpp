#include "Cpp/LibraryCAbiShapes.h"

#include "Cpp/CppExports.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <limits>
#include <vector>

namespace litrity::cpp_detail
{
namespace
{
bool arrayType(ValueType type) noexcept
{
    return type == ValueType::FixedArray || type == ValueType::DynamicArray;
}

std::string_view scalarName(ValueType type)
{
    switch (type)
    {
    case ValueType::Bool:
    case ValueType::U8:
        return "uint8_t";
    case ValueType::I8:
        return "int8_t";
    case ValueType::I16:
        return "int16_t";
    case ValueType::U16:
        return "uint16_t";
    case ValueType::I32:
        return "int32_t";
    case ValueType::U32:
    case ValueType::Char:
        return "uint32_t";
    case ValueType::I64:
        return "int64_t";
    case ValueType::U64:
        return "uint64_t";
    case ValueType::F32:
        return "float";
    case ValueType::F64:
        return "double";
    default:
        throw std::logic_error("unsupported C scalar in a public graph");
    }
}

void number(LibraryText& text, std::uint64_t value)
{
    char digits[32];
    const auto result = std::to_chars(std::begin(digits), std::end(digits), value);
    text.append(std::string_view(digits, result.ptr));
}

void member(LibraryText& out, std::string_view name)
{
    if (isCppExportName(name) && !name.starts_with("litrityEncoded"))
    {
        out.append(name);
        return;
    }
    constexpr std::string_view kDigits = "0123456789abcdef";
    out.append("litrityEncoded");
    for (const unsigned char byte : name)
    {
        out += kDigits[byte >> 4];
        out += kDigits[byte & 15];
    }
}

void operation(LibraryText& output, bool importing, std::size_t id)
{
    output.append(importing ? "cShapeImport" : "cShapeExport");
    number(output, id);
}

void prototype(
    LibraryText& output, bool header, std::string_view type, std::string_view basename, std::string_view suffix)
{
    if (!header)
    {
        output.append("extern \"C\" ");
    }
    output.append(type).append(" ").append(basename).append(suffix);
}

constexpr std::string_view kWalker = R"CPP(
namespace
{
struct CShapeInvalid {};
struct CShapeNode
{
    CShapeNode (*step)(std::pmr::memory_resource&, CShapeNode&);
    const void* source;
    void* destination;
    std::size_t position = 0;
    void* elements = nullptr;
};

template<class T> void cShapeCheckSpan(const T* data, std::size_t size)
{
    if (size > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(T) ||
        (size != 0 && (!data || reinterpret_cast<std::uintptr_t>(data) % alignof(T) != 0)))
    {
        throw CShapeInvalid{};
    }
}

template<class T> T* cShapeCells(std::pmr::memory_resource& arena, std::size_t count)
{
    static_assert(std::is_trivially_destructible_v<T>);
    if (count == 0) return nullptr;
    if (count > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(T))
        throw CShapeInvalid{};
    auto* cells = std::pmr::polymorphic_allocator<T>(&arena).allocate(count);
    std::uninitialized_default_construct_n(cells, count);
    return cells;
}

void cShapeConvert(std::pmr::memory_resource& arena, CShapeNode root)
{
    // One frame per active type level, independent of array length.
    std::pmr::vector<CShapeNode> pending(&arena);
    pending.push_back(root);
    while (!pending.empty())
    {
        auto child = pending.back().step(arena, pending.back());
        if (child.step) pending.push_back(child);
        else pending.pop_back();
    }
}
)CPP";

// This source text follows functions that allocate. A C caller always receives
// a regular status and keeps its preceding output on failure.
constexpr std::string_view kCatch = R"CPP(
    catch (const CShapeInvalid&) { return invalidArgument(); }
    catch (const std::bad_alloc&) { return outOfMemory(); }
    catch (const std::length_error&) { return outOfMemory(); }
}
)CPP";
}

LibraryCAbiShapes::LibraryCAbiShapes(std::string_view prefix,
                                     std::string_view,
                                     const LibraryAggregates& aggregates,
                                     const LibraryNominals& nominals,
                                     const PublicInterface&,
                                     std::pmr::memory_resource* memory)
    : prefix_(prefix)
    , aggregates_(aggregates)
    , nominals_(nominals)
    , roots_(memory)
{
}

bool LibraryCAbiShapes::contains(const LibraryType& type) const noexcept
{
    return type.enumeration != kInvalidIrEnumId || type.aggregate != std::numeric_limits<std::size_t>::max() ||
           (type.array && type.element == ValueType::String);
}

void LibraryCAbiShapes::collect(const TypedProgram& program, IrTypeMetadata metadata, const LibraryType& type, bool)
{
    if (contains(type))
    {
        program_ = &program;
        roots_.try_emplace(type.name, Root{metadata, type});
    }
}

std::pmr::string LibraryCAbiShapes::name(const LibraryType& type) const
{
    std::pmr::string result(prefix_, roots_.get_allocator().resource());
    result += "_shape_";
    const auto last = type.name.rfind("::");
    result.append(last == std::string_view::npos ? type.name : type.name.substr(last + 2));
    return result;
}

std::pmr::string LibraryCAbiShapes::viewName(IrTypeMetadata type) const
{
    auto* memory = roots_.get_allocator().resource();
    if (type.type != ValueType::Struct && !arrayType(type.type) && type.type != ValueType::String)
    {
        return std::pmr::string(scalarName(type.type), memory);
    }
    const auto cpp = aggregates_.viewType(type);
    std::pmr::string result(prefix_, memory);
    result += "_shape_view_";
    result += cpp.substr(cpp.rfind("::") + 2);
    return result;
}

void LibraryCAbiShapes::emitView(std::size_t id, LibraryText& header) const
{
    const auto metadata = aggregates_.graphMetadata(id);
    const auto type = metadata.type;
    if (type != ValueType::Struct && !arrayType(type) && type != ValueType::String)
    {
        return;
    }
    const auto view = viewName(metadata);
    header.append("typedef struct ").append(view).append(" {\n");
    if (type == ValueType::Struct)
    {
        const auto& structure = program_->structType(metadata.structType);
        const auto fields = aggregates_.fieldNames(id);
        if (fields.empty())
        {
            header.append("    unsigned char reserved;\n");
        }
        for (std::uint32_t i = 0; i < fields.size(); ++i)
        {
            header.append("    ")
                .append(viewName(program_->structFieldType(structure.fieldOffset + i)))
                .append(" field_");
            member(header, fields[i]);
            header.append(";\n");
        }
    }
    else if (type == ValueType::String)
    {
        header.append("    const char* data;\n    size_t size;\n");
    }
    else
    {
        header.append("    const ")
            .append(viewName(program_->arrayType(metadata.arrayType).element))
            .append("* data;\n    size_t size;\n");
    }
    header.append("} ").append(view).append(";\n");
}

void LibraryCAbiShapes::emitStep(std::size_t id, bool importing, LibraryText& source) const
{
    const auto metadata = aggregates_.graphMetadata(id);
    const auto type = metadata.type;
    const auto cpp = aggregates_.viewType(metadata);
    auto c = viewName(metadata);
    if (isIntegerType(type) || type == ValueType::Bool || type == ValueType::Char)
    {
        c.insert(0, "std::");
    }
    source.append("[[maybe_unused]] static CShapeNode ");
    operation(source, importing, id);
    source.append("([[maybe_unused]] std::pmr::memory_resource& arena, CShapeNode& node)\n{\n    ")
        .append("const auto& in = *static_cast<const ")
        .append(importing ? std::string_view(c) : cpp)
        .append("*>(node.source);\n    auto& out = *static_cast<")
        .append(importing ? cpp : std::string_view(c))
        .append("*>(node.destination);\n");
    if (type == ValueType::Struct)
    {
        const auto fields = aggregates_.fieldNames(id);
        const auto& structure = program_->structType(metadata.structType);
        if (fields.empty())
        {
            source.append("    (void)in; out = {};\n");
        }
        else
        {
            source.append("    switch (node.position++)\n    {\n");
            for (std::uint32_t i = 0; i < fields.size(); ++i)
            {
                source.append("    case ");
                number(source, i);
                source.append(": return {");
                operation(
                    source, importing, aggregates_.graphType(program_->structFieldType(structure.fieldOffset + i)));
                source.append(importing ? ", &in.field_" : ", &in.");
                member(source, fields[i]);
                source.append(importing ? ", &out." : ", &out.field_");
                member(source, fields[i]);
                source.append("};\n");
            }
            source.append("    }\n");
        }
    }
    else if (arrayType(type))
    {
        const auto& array = program_->arrayType(metadata.arrayType);
        source.append("    using Element = std::remove_cv_t<std::remove_pointer_t<decltype(out.data)>>;\n");
        source.append("    if (node.position == 0)\n    {\n");
        if (!array.dynamic)
        {
            source.append("        if (in.size != ");
            number(source, array.length);
            source.append("ULL) throw CShapeInvalid{};\n");
        }
        source.append("        cShapeCheckSpan(in.data, in.size);\n");
        const bool plain = !arrayType(array.element.type) && array.element.type != ValueType::Struct &&
                           array.element.type != ValueType::String && array.element.type != ValueType::Bool &&
                           array.element.enumType == kInvalidIrEnumId;
        if (plain && importing)
        {
            source.append("        out = {in.data, in.size};\n    }\n");
        }
        else
        {
            source.append(
                "        auto* cells = cShapeCells<Element>(arena, in.size);\n        out = {cells, in.size};\n");
            if (plain)
            {
                source.append("        if (in.size) std::memcpy(cells, in.data, in.size * sizeof(Element));\n    }\n");
            }
            else
            {
                source.append("        node.elements = cells;\n    }\n    if (node.position < in.size)\n    {\n")
                    .append("        const auto i = node.position++;\n        return {");
                operation(source, importing, aggregates_.graphType(array.element));
                source.append(", in.data + i, static_cast<Element*>(node.elements) + i};\n    }\n");
            }
        }
    }
    else if (type == ValueType::String)
    {
        source.append("    cShapeCheckSpan(in.data, in.size);\n");
        if (importing)
        {
            source.append("    out = {in.data, in.size};\n");
        }
        else
        {
            source.append(
                "    auto* data = cShapeCells<char>(arena, in.size);\n    if (in.size) std::memcpy(data, in.data, in.size);\n    out = {data, in.size};\n");
        }
    }
    else
    {
        if (importing && type == ValueType::Bool)
        {
            source.append("    if (in > 1) throw CShapeInvalid{};\n");
        }
        source.append("    out = static_cast<").append(importing ? cpp : std::string_view(c)).append(">(in);\n");
    }
    source.append("    return {};\n}\n");
}

void LibraryCAbiShapes::emitConstants(IrTypeMetadata metadata, LibraryText& header) const
{
    const auto& enumeration = program_->enumType(metadata.enumType);
    auto members = nominals_.memberNames(metadata.enumType);
    const auto basename = name(nominals_.type(*program_, metadata));
    for (std::uint32_t i = 0; i < enumeration.valueCount; ++i)
    {
        const auto end = members.find('\0');
        if (end == std::string_view::npos)
        {
            throw std::logic_error("missing public C enum member");
        }
        header.append("#define ").append(basename).append("_member_");
        member(header, members.substr(0, end));
        members.remove_prefix(end + 1);
        header.append(" ((").append(scalarName(metadata.type)).append(")(");
        const auto bits = program_->enumValue(enumeration.valueOffset + i);
        // A C11 enumerator only represents int. An integer constant expression
        // retains all signed/unsigned 64 bits and can initialize static C data.
        std::int64_t signedValue = 0;
        bool signedType = true;
        switch (metadata.type)
        {
        case ValueType::I8:
            signedValue = static_cast<std::int8_t>(bits);
            break;
        case ValueType::I16:
            signedValue = static_cast<std::int16_t>(bits);
            break;
        case ValueType::I32:
            signedValue = static_cast<std::int32_t>(bits);
            break;
        case ValueType::I64:
            signedValue = std::bit_cast<std::int64_t>(bits);
            break;
        default:
            signedType = false;
            break;
        }
        if (!signedType)
        {
            number(header, bits);
            header.append("ULL");
        }
        else if (signedValue == std::numeric_limits<std::int64_t>::min())
        {
            header.append("-9223372036854775807LL - 1LL");
        }
        else
        {
            if (signedValue < 0)
            {
                header.append("-");
            }
            number(header, static_cast<std::uint64_t>(signedValue < 0 ? -signedValue : signedValue));
            header.append("LL");
        }
        header.append("))\n");
    }
}

void LibraryCAbiShapes::emitEnumeration(const Root& root, LibraryText& header, LibraryText& source) const
{
    const auto basename = name(root.type);
    const auto cScalar = scalarName(root.metadata.type);
    std::pmr::string cppScalar("std::", roots_.get_allocator().resource());
    cppScalar += cScalar;
    const auto& enumeration = program_->enumType(root.metadata.enumType);
    for (const bool declaration : {true, false})
    {
        auto& output = declaration ? header : source;
        const auto scalar = declaration ? cScalar : std::string_view(cppScalar);
        if (!declaration)
        {
            output.append("extern \"C\" ");
        }
        output.append(prefix_)
            .append("_status ")
            .append(basename)
            .append("_get(const ")
            .append(basename)
            .append("* self, ")
            .append(scalar)
            .append("* out)");
        if (declaration)
        {
            output.append(";\n");
        }
        else
        {
            output.append("\n{\n    if (!self || !out) return invalidArgument();\n    *out = static_cast<")
                .append(scalar)
                .append(">(self->value);\n    return translateStatus({});\n}\n");
        }
        if (!declaration)
        {
            output.append("extern \"C\" ");
        }
        output.append(prefix_)
            .append("_status ")
            .append(basename)
            .append("_set(")
            .append(basename)
            .append("* self, ")
            .append(scalar)
            .append(" input)");
        if (declaration)
        {
            output.append(";\n");
            continue;
        }
        output.append("\n{\n    if (!self) return invalidArgument();\n");
        if (enumeration.isFlags)
        {
            output.append("    if ((static_cast<std::uint64_t>(input) & ~std::uint64_t{");
            number(output, enumeration.knownBits);
            output.append("ULL}) != 0) return invalidArgument();\n");
        }
        else
        {
            output.append("    switch (input)\n    {\n");
            for (std::uint32_t i = 0; i < enumeration.valueCount; ++i)
            {
                output.append("    case static_cast<").append(scalar).append(">(");
                number(output, program_->enumValue(enumeration.valueOffset + i));
                output.append("ULL):\n");
            }
            if (enumeration.valueCount)
            {
                output.append("        break;\n");
            }
            output.append("    default: return invalidArgument();\n    }\n");
        }
        output.append("    self->value = static_cast<")
            .append(root.type.name)
            .append(">(input);\n    return translateStatus({});\n}\n");
    }
}

void LibraryCAbiShapes::emitRoot(const Root& root, LibraryText& header, LibraryText& source) const
{
    const auto basename = name(root.type);
    const auto status = std::pmr::string(prefix_, roots_.get_allocator().resource()) + "_status";
    auto cpp = std::pmr::string(roots_.get_allocator().resource());
    if (root.type.managed())
    {
        cpp += "c_api::";
    }
    cpp += root.type.name;
    header.append("\ntypedef struct ").append(basename).append(" ").append(basename).append(";\n");
    source.append("\nstruct ").append(basename).append(" { ").append(cpp).append(" value{}; };\n");
    for (const bool declaration : {true, false})
    {
        auto& output = declaration ? header : source;
        prototype(output, declaration, status, basename, "_create(");
        output.append(basename).append("** out)");
        if (declaration)
        {
            output.append(";\n");
        }
        else
        {
            output.append("\n{ return createHandle(out); }\n");
        }
        prototype(output, declaration, "void", basename, "_destroy(");
        output.append(basename).append("* self)").append(declaration ? ";\n" : "\n{ delete self; }\n");
    }
    if (!root.type.managed())
    {
        emitEnumeration(root, header, source);
        return;
    }

    const auto canonical = aggregates_.viewType(root.metadata);
    const auto id = aggregates_.graphType(root.metadata);
    const bool alternateView = root.type.aggregate == std::numeric_limits<std::size_t>::max();
    header.append("typedef ")
        .append(viewName(root.metadata))
        .append(" ")
        .append(basename)
        .append("_view;\n")
        .append("typedef struct ")
        .append(basename)
        .append("_snapshot ")
        .append(basename)
        .append("_snapshot;\n");
    source.append("struct ")
        .append(basename)
        .append("_snapshot\n{\n    std::pmr::monotonic_buffer_resource arena{std::pmr::new_delete_resource()};\n    ")
        .append(basename)
        .append("_view view{};\n};\n");
    for (const bool declaration : {true, false})
    {
        auto& output = declaration ? header : source;
        prototype(output, declaration, status, basename, "_assign(");
        output.append(basename).append("* self, const ").append(basename).append("_view* input)");
        if (declaration)
        {
            output.append(";\n");
        }
        else
        {
            output.append("\n{\n    if (!self || !input) return invalidArgument();\n    try\n    {\n")
                .append(
                    "        std::pmr::monotonic_buffer_resource scratch{std::pmr::new_delete_resource()};\n        ")
                .append(canonical)
                .append(" view{};\n        cShapeConvert(scratch, {");
            operation(output, true, id);
            output.append(", input, &view});\n        return translateStatus(")
                .append(cpp)
                .append("::copyFrom(")
                .append(alternateView ? "{view.data, view.size}" : "view")
                .append(", self->value));\n    }")
                .append(kCatch);
        }
        prototype(output, declaration, status, basename, "_read(const ");
        output.append(basename).append("* self, ").append(basename).append("_snapshot** out)");
        if (declaration)
        {
            output.append(";\n");
        }
        else
        {
            output.append("\n{\n    if (!self || !out || *out) return invalidArgument();\n    try\n    {\n")
                .append("        auto snapshot = std::make_unique<")
                .append(basename)
                .append("_snapshot>();\n");
            if (alternateView)
            {
                output.append("        const auto original = self->value.view();\n        const ")
                    .append(canonical)
                    .append(" view{original.data, original.size};\n");
            }
            else
            {
                output.append("        const auto& view = self->value.view();\n");
            }
            output.append("        cShapeConvert(snapshot->arena, {");
            operation(output, false, id);
            output
                .append(
                    ", &view, &snapshot->view});\n        *out = snapshot.release();\n        return translateStatus({});\n    }")
                .append(kCatch);
        }
        if (!declaration)
        {
            output.append("extern \"C\" ");
        }
        output.append("const ")
            .append(basename)
            .append("_view* ")
            .append(basename)
            .append("_snapshot_view(const ")
            .append(basename)
            .append("_snapshot* self)")
            .append(declaration ? ";\n" : "\n{ return self ? &self->view : nullptr; }\n");
        prototype(output, declaration, "void", basename, "_snapshot_destroy(");
        output.append(basename).append("_snapshot* self)").append(declaration ? ";\n" : "\n{ delete self; }\n");
    }
}

void LibraryCAbiShapes::emit(LibraryText& header, LibraryText& source) const
{
    if (roots_.empty())
    {
        return;
    }
    auto* memory = roots_.get_allocator().resource();
    const auto order = aggregates_.graphOrder();
    std::pmr::vector<std::uint8_t> selected(order.size(), 0, memory);
    std::pmr::vector<IrTypeMetadata> enums(memory);
    for (const auto& [key, root] : roots_)
    {
        if (root.type.managed())
        {
            selected.at(aggregates_.graphType(root.metadata)) = 1;
        }
        else
        {
            enums.push_back(root.metadata);
        }
    }
    // A dependency precedes its parent in this verified topological order.
    // Only build projections reachable from the advanced C surface.
    for (auto it = order.rbegin(); it != order.rend(); ++it)
    {
        if (!selected[*it])
        {
            continue;
        }
        const auto m = aggregates_.graphMetadata(*it);
        if (m.type == ValueType::Struct)
        {
            const auto& structure = program_->structType(m.structType);
            for (std::uint32_t i = 0; i < structure.fieldCount; ++i)
            {
                selected.at(aggregates_.graphType(program_->structFieldType(structure.fieldOffset + i))) = 1;
            }
        }
        else if (arrayType(m.type))
        {
            selected.at(aggregates_.graphType(program_->arrayType(m.arrayType).element)) = 1;
        }
        else if (m.enumType != kInvalidIrEnumId)
        {
            enums.push_back(m);
        }
    }
    std::ranges::sort(enums, {}, &IrTypeMetadata::enumType);
    const auto unique = std::ranges::unique(enums, {}, &IrTypeMetadata::enumType);
    enums.erase(unique.begin(), unique.end());
    for (const auto m : enums)
    {
        emitConstants(m, header);
    }
    if (std::ranges::any_of(selected,
                            [](auto value)
                            {
                                return value != 0;
                            }))
    {
        source.append(kWalker);
        for (const auto id : order)
        {
            if (!selected[id])
            {
                continue;
            }
            emitView(id, header);
            emitStep(id, true, source);
            emitStep(id, false, source);
        }
        source.append("}\n");
    }
    for (const auto& [key, root] : roots_)
    {
        emitRoot(root, header, source);
    }
}
}
