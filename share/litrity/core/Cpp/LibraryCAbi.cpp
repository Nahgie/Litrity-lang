#include "Cpp/LibraryCAbi.h"
#include "Cpp/LibraryCAbiShapes.h"
#include "Cpp/LibraryCApiTable.h"
#include "Compiler/ProjectName.h"
#include "Diagnostics/DiagnosticCatalog.h"

#include <algorithm>
#include <array>
#include <charconv>

namespace litrity::cpp_detail
{
namespace
{
using String = std::pmr::string;
using Memory = std::pmr::memory_resource;

void hex(String& output, std::string_view text)
{
    constexpr std::string_view digits = "0123456789abcdef";
    for (const unsigned char c : text)
    {
        output += digits[c >> 4];
        output += digits[c & 15];
    }
}

bool letterOrDigit(char c) noexcept
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

void component(String& output, std::string_view part, bool escape = false)
{
    if (escape || part.empty() || part.front() == 'Z' || !std::ranges::all_of(part, letterOrDigit))
    {
        output += "Zx";
        hex(output, part);
        return;
    }
    output += part;
}

// Scope components never contain an unescaped underscore. Reserving the first
// component also separates all generated type/lifecycle/table symbols.
bool reserved(std::string_view part)
{
    constexpr std::array<std::string_view, 26> names{"object",
                                                     "create",
                                                     "destroy",
                                                     "diagnostic",
                                                     "status",
                                                     "success",
                                                     "boundary",
                                                     "fatal",
                                                     "busy",
                                                     "disabled",
                                                     "invalid",
                                                     "string",
                                                     "bool",
                                                     "i8",
                                                     "i16",
                                                     "i32",
                                                     "i64",
                                                     "u8",
                                                     "u16",
                                                     "u32",
                                                     "u64",
                                                     "f32",
                                                     "f64",
                                                     "char",
                                                     "shape",
                                                     "short"};
    return std::ranges::find(names, part) != names.end();
}

std::string_view scalar(ValueType type)
{
    switch (type)
    {
    case ValueType::Bool:
        return "bool";
    case ValueType::I8:
        return "int8_t";
    case ValueType::I16:
        return "int16_t";
    case ValueType::I32:
        return "int32_t";
    case ValueType::I64:
        return "int64_t";
    case ValueType::U8:
        return "uint8_t";
    case ValueType::U16:
        return "uint16_t";
    case ValueType::U32:
    case ValueType::Char:
        return "uint32_t";
    case ValueType::U64:
        return "uint64_t";
    case ValueType::F32:
        return "float";
    case ValueType::F64:
        return "double";
    case ValueType::String:
        return "char";
    default:
        throw std::logic_error("missing scalar C interface type");
    }
}

String basicName(std::string_view prefix, const LibraryType& type, Memory* memory)
{
    String name(prefix, memory);
    name += '_';
    for (char ch : type.name)
    {
        if (ch >= 'A' && ch <= 'Z')
        {
            if (ch == 'A' && type.array)
            {
                name += '_';
            }
            ch = static_cast<char>(ch - 'A' + 'a');
        }
        name += ch;
    }
    return name;
}

void number(String& output, std::size_t value)
{
    char buffer[32];
    const auto end = std::to_chars(std::begin(buffer), std::end(buffer), value).ptr;
    output.append(buffer, end);
}

void substitute(LibraryText& output, std::string_view text, std::string_view replacement)
{
    while (true)
    {
        const auto next = text.find('$');
        output.append(text.substr(0, next));
        if (next == std::string_view::npos)
        {
            return;
        }
        output.append(replacement);
        text.remove_prefix(next + 1);
    }
}

constexpr std::string_view kInterface = R"C(#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct $_object $_object;
typedef struct $_status
{
    uint32_t kind;
    uint32_t code;
    uint32_t source;
    size_t begin;
    size_t end;
    uint32_t function;
    int32_t foreign_status;
} $_status;

enum
{
    $_success = 0, $_boundary_failure = 1, $_fatal = 2,
    $_disabled = 3, $_busy = 4, $_invalid_lifecycle = 5
};

/* Initialize owning pointer slots to NULL before creation. Destroy each
   successful handle exactly once. A NULL destroy argument is permitted. */
$_status $_create($_object** output);
void $_destroy($_object* object);
$_status $_diagnostic(const $_object* object);

)C";

void emitObjectContract(LibraryText& source, const LibrarySources& result, std::string_view prefix, Memory* memory)
{
    source.append("#include \"").append(result.namespaceName).append(".h\"\n");
    source.append("extern \"C\"\n{\n#include \"").append(result.cHeaderName).append("\"\n}\n");
    source.append("namespace c_api = ::").append(result.namespaceName).append(";\n");
    substitute(source,
               R"CPP(
namespace
{
using CStatus = $_status;

[[nodiscard]] constexpr CStatus translateStatus(const c_api::Status& status) noexcept
{
    const auto& d = status.diagnostic;
    return {static_cast<std::uint32_t>(status.kind), d.code, d.source, d.begin, d.end, d.function, d.foreignStatus};
}

[[nodiscard]] CStatus boundary(std::uint32_t code) noexcept
{
    c_api::Status status;
    status.kind = c_api::StatusKind::BoundaryFailure;
    status.diagnostic.code = code;
    return translateStatus(status);
}
)CPP",
               prefix);
    String arg(memory);
    number(arg, static_cast<std::uint32_t>(DiagnosticCode::ApiInvalidArgument));
    source.append("CStatus invalidArgument() noexcept { return boundary(").append(arg).append("U); }\n");
    source.append("}\n");
    substitute(source, "struct $_object { c_api::Object value; };\n", prefix);
}

void emitLifecycle(LibraryText& source, std::string_view prefix, Memory* memory)
{
    source.append("namespace\n{\n");
    String arg(memory);
    number(arg, static_cast<std::uint32_t>(DiagnosticCode::OutOfMemory));
    source.append("CStatus outOfMemory() noexcept { return boundary(").append(arg).append("U); }\n");
    substitute(source,
               R"CPP(
template <typename T>
CStatus createHandle(T** output) noexcept
{
    if (!output || *output)
    {
        return invalidArgument();
    }
    auto* fresh = new (std::nothrow) T{};
    if (!fresh)
    {
        return outOfMemory();
    }
    *output = fresh;
    return translateStatus({});
}
}

extern "C" $_status $_create($_object** output)
{
    if (!output || *output)
    {
        return invalidArgument();
    }
    auto* fresh = new (std::nothrow) $_object{};
    if (!fresh)
    {
        return outOfMemory();
    }
    const auto status = c_api::Object::create(fresh->value);
    if (!status.succeeded())
    {
        delete fresh;
        return translateStatus(status);
    }
    *output = fresh;
    return translateStatus(status);
}

extern "C" void $_destroy($_object* object) { delete object; }

extern "C" $_status $_diagnostic(const $_object* object)
{
    return object ? translateStatus(object->value.diagnostic()) : translateStatus(c_api::Object{}.diagnostic());
}

)CPP",
               prefix);
}

void basicOwner(LibraryText& header,
                LibraryText& source,
                std::string_view prefix,
                const LibraryType& type,
                bool mutableInput,
                Memory* memory)
{
    const auto name = basicName(prefix, type, memory);
    header.append("typedef struct ").append(name).append(" ").append(name).append(";\n");
    header.append("typedef struct ").append(name).append("_view { const ").append(scalar(type.element));
    header.append("* data; size_t size; } ").append(name).append("_view;\n");
    header.append(prefix).append("_status ").append(name).append("_create(").append(name).append("** output);\n");
    header.append("void ").append(name).append("_destroy(").append(name).append("* owner);\n");
    header.append(name).append("_view ").append(name).append("_get_view(const ").append(name).append("* owner);\n");
    source.append("struct ").append(name).append(" { c_api::").append(type.name).append(" value; };\n");
    source.append("extern \"C\" CStatus ").append(name).append("_create(").append(name);
    source.append("** output) { return createHandle(output); }\nextern \"C\" void ").append(name);
    source.append("_destroy(").append(name).append("* owner) { delete owner; }\nextern \"C\" ");
    source.append(name).append("_view ").append(name).append("_get_view(const ").append(name);
    source.append("* owner)\n{\n    if (!owner) { return {}; }\n    const auto view = owner->value.view();\n");
    source.append("    return {view.data, view.size};\n}\n");
    if (mutableInput)
    {
        header.append(prefix).append("_status ").append(name).append("_set(").append(name).append("* owner, ");
        header.append(name).append("_view input);\n");
        source.append("extern \"C\" CStatus ").append(name).append("_set(").append(name).append("* owner, ");
        source.append(name).append("_view input)\n{\n    if (!owner) { return invalidArgument(); }\n");
        source.append("    return translateStatus(c_api::").append(type.name);
        source.append("::copyFrom({input.data, input.size}, owner->value));\n}\n");
    }
    header.append("\n");
    source.append("\n");
}

String cppType(const LibraryType& type, bool input, Memory* memory)
{
    if (!type.managed())
    {
        return String(type.name, memory);
    }
    if (input && type.aggregate != std::numeric_limits<std::size_t>::max())
    {
        return String(type.viewName, memory);
    }
    String name("c_api::", memory);
    name += type.name;
    if (input)
    {
        name += "View";
    }
    return name;
}

class FunctionWriter
{
public:
    FunctionWriter(std::string_view prefix, const LibraryCAbiShapes& shapes, Memory* memory)
        : prefix_(prefix)
        , shapes_(shapes)
        , memory_(memory)
        , parameters_(prefix, memory)
        , standardTypeOffsets_(memory)
        , cppParameters_("c_api::Object&", memory)
        , arguments_("object->value", memory)
        , checks_("!object", memory)
    {
        parameters_ += "_object* object";
    }

    void argument(const LibraryType& type, PublicArgumentMode mode, std::size_t index, bool output = false)
    {
        const bool writable = mode == PublicArgumentMode::MutableReference;
        const bool advanced = shapes_.contains(type);
        const bool scalarValue = !advanced && !type.managed();
        const bool viewValue = !advanced && type.managed() && !writable;
        const bool pointer = advanced || writable || (!viewValue && mode == PublicArgumentMode::ConstReference);
        String name(output ? "output" : "a", memory_);
        if (!output)
        {
            number(name, index);
        }
        parameters_ += ", ";
        if (pointer && !writable)
        {
            parameters_ += "const ";
        }
        if (advanced)
        {
            parameters_ += shapes_.name(type);
        }
        else if (scalarValue)
        {
            if (isIntegerType(type.element) || type.element == ValueType::Char)
            {
                standardTypeOffsets_.push_back(parameters_.size());
            }
            parameters_ += scalar(type.element);
        }
        else
        {
            parameters_ += basicName(prefix_, type, memory_);
            if (viewValue)
            {
                parameters_ += "_view";
            }
        }
        parameters_ += pointer ? "* " : " ";
        parameters_ += name;
        if (pointer)
        {
            checks_ += " || !";
            checks_ += name;
        }
        const bool aggregate = type.aggregate != std::numeric_limits<std::size_t>::max();
        cppParameters_ += ", ";
        if (mode == PublicArgumentMode::ConstReference || (aggregate && !writable))
        {
            cppParameters_ += "const ";
        }
        cppParameters_ += cppType(type, !writable, memory_);
        if (mode != PublicArgumentMode::Value || aggregate)
        {
            cppParameters_ += '&';
        }
        arguments_ += ", ";
        if (scalarValue && pointer)
        {
            arguments_ += '*';
        }
        if (viewValue)
        {
            arguments_ += '{';
            arguments_ += name;
            arguments_ += ".data, ";
            arguments_ += name;
            arguments_ += ".size}";
        }
        else
        {
            arguments_ += name;
            if (!scalarValue)
            {
                arguments_ += "->value";
                if (type.managed() && !writable)
                {
                    arguments_ += ".view()";
                }
            }
        }
    }

    void emit(const SelectedCppExport& item,
              bool overload,
              LibraryText& header,
              LibraryText& source,
              LibraryCApiTable& table,
              std::string_view constantEngine)
    {
        String symbol(prefix_, memory_);
        String target("c_api::exports::", memory_);
        auto scope = item.scope;
        bool first = true;
        while (!scope.empty())
        {
            const auto next = scope.find_first_of(".:");
            const auto part = scope.substr(0, next);
            symbol += '_';
            component(symbol, part, first && reserved(part));
            target += part;
            target += "::";
            first = false;
            if (next == std::string_view::npos)
            {
                break;
            }
            scope.remove_prefix(next + (scope[next] == '.' ? 1 : 2));
        }
        target += item.name;
        String leaf(memory_);
        component(leaf, item.name, first && reserved(item.name));
        if (overload)
        {
            leaf += "_Zsig";
            hex(leaf, item.function->canonicalSignature);
        }
        symbol += '_';
        symbol += leaf;
        table.add(item, symbol, leaf, parameters_);
        header.append(prefix_).append("_status ").append(symbol).append("(").append(parameters_).append(");\n");
        source.append("extern \"C\" CStatus ").append(symbol).append("(");
        const std::string_view parameters = parameters_;
        std::size_t start = 0;
        for (const auto offset : standardTypeOffsets_)
        {
            source.append(parameters.substr(start, offset - start)).append("std::");
            start = offset;
        }
        source.append(parameters.substr(start)).append(")\n{\n");
        source.append("    if (").append(checks_).append(") { return invalidArgument(); }\n");
        if (!constantEngine.empty())
        {
            String id(memory_);
            number(id, item.function->function);
            source
                .append("    using Access = c_api::detail::Access;\n"
                        "    if constexpr (Access::kMaximumWork == 0 && !::")
                .append(constantEngine);
            source.append("::kRequiresFloatingEnvironment<")
                .append(id)
                .append("U>)\n    {\n"
                        "        if (Access::view(object->value).tryCompleteLocalInvocation()) [[likely]]\n"
                        "        {\n            *output = ::")
                .append(constantEngine);
            source.append("::projectedLocalResult").append(id);
            source.append(item.function->arguments.empty() ? "();\n" : "(a0);\n");
            source
                .append("            return translateStatus({});\n        }\n    }\n"
                        "    return c_api::detail::finishCInvocation")
                .append(id);
            source.append("(").append(arguments_).append(");\n}\n\n");
            return;
        }
        if (overload)
        {
            source.append("    using Call = c_api::Status (*)(").append(cppParameters_).append(") noexcept;\n");
            source.append("    constexpr auto call = static_cast<Call>(&").append(target).append(");\n");
            target = "call";
        }
        source.append("    return translateStatus(").append(target).append("(").append(arguments_).append("));\n}\n\n");
    }

private:
    std::string_view prefix_;
    const LibraryCAbiShapes& shapes_;
    Memory* memory_;
    String parameters_;
    std::pmr::vector<std::size_t> standardTypeOffsets_;
    String cppParameters_;
    String arguments_;
    String checks_;
};
}

void emitLibraryCAbi(LibrarySources& result,
                     const TypedProgram& program,
                     const ProjectManifest& project,
                     const PublicInterface& interface,
                     std::span<const SelectedCppExport> selection,
                     const LibraryNominals& nominals,
                     const LibraryAggregates& aggregates,
                     std::size_t implementationBytes,
                     std::string_view engineNamespace)
{
    auto* memory = result.cHeader.get_allocator().resource();
    String prefix("Litrity_", memory);
    component(prefix, project.name);
    if (validProjectName(project.name))
    {
        result.cHeaderName = "litrity_";
        result.cHeaderName += project.name;
    }
    else
    {
        result.cHeaderName = result.namespaceName;
    }
    result.cHeaderName += "_c.h";
    const auto isConstant = [&](const SelectedCppExport& item)
    {
        const auto* root = result.program.projection(item.function->function);
        return root && root->kind == CppProgramSources::ProjectionKind::Constant &&
               std::ranges::all_of(item.function->arguments,
                                   [](const auto& arg)
                                   {
                                       return arg.mode == PublicArgumentMode::Value;
                                   });
    };
    const bool sharedObject = std::ranges::any_of(selection, isConstant);
    auto fixed = implementationBytes + result.header.size();
    if (sharedObject)
    {
        LibraryText contract(result.cObjectHeader, result.source, fixed);
        contract.append("#pragma once\n\n");
        emitObjectContract(contract, result, prefix, memory);
        // Keep the large C++ status temporary in the failure translation unit. Both pointer checks and
        // the ready-state snapshot stay in the C entry alongside the proven scalar expression.
        for (const auto& item : selection)
        {
            if (!isConstant(item))
            {
                continue;
            }
            String id(memory);
            number(id, item.function->function);
            const bool input = !item.function->arguments.empty();
            const std::string_view parameters = input ? "(Object& object, std::int32_t input, std::int32_t& output)"
                                                      : "(Object& object, std::int32_t& output)";
            LibraryText declarations(result.cObjectHeader, result.source, fixed + result.cSource.size());
            declarations.append("namespace ")
                .append(result.namespaceName)
                .append("::detail\n{\nCStatus finishCInvocation")
                .append(id)
                .append(parameters)
                .append(" noexcept;\n}\n");
            LibraryText slow(result.cSource, result.cObjectHeader, fixed + result.source.size());
            if (result.cSource.empty())
            {
                slow.append("#include \"library-c-object.h\"\n");
            }
            slow.append("namespace ")
                .append(result.namespaceName)
                .append("::detail\n{\nStatus invokeExactFallback")
                .append(id)
                .append(parameters)
                .append(" noexcept;\nCStatus finishCInvocation")
                .append(id)
                .append(parameters)
                .append(" noexcept\n{\n    return translateStatus(invokeExactFallback")
                .append(id);
            slow.append(input ? "(object, input, output));\n}\n}\n" : "(object, output));\n}\n}\n");
        }
        fixed += result.cObjectHeader.size();
        LibraryText(result.source, result.cSource, fixed).append("}\n\n#include \"library-c-object.h\"\n");
    }
    const auto previous = fixed + result.source.size();
    LibraryText header(result.cHeader, result.cSource, previous);
    LibraryText source(result.cSource, result.cHeader, previous);
    substitute(header, kInterface, prefix);
    if (!sharedObject)
    {
        emitObjectContract(source, result, prefix, memory);
    }
    source.append("#include <cstddef>\n#include <cstdint>\n#include <cstring>\n#include <limits>\n#include <memory>\n"
                  "#include <memory_resource>\n#include <new>\n#include <stdexcept>\n#include <type_traits>\n"
                  "#include <utility>\n#include <vector>\n\n");
    emitLifecycle(source, prefix, memory);
    LibraryCApiTable table(prefix, memory);
    LibraryCAbiShapes shapes(prefix, result.namespaceName, aggregates, nominals, interface, memory);

    struct Basic
    {
        LibraryType type;
        bool mutableInput;
    };

    std::pmr::vector<Basic> basics(memory);
    const auto mapping = [&](IrTypeMetadata type)
    {
        return aggregates.type(program, nominals, type);
    };
    const auto collect = [&](IrTypeMetadata metadata, bool writable)
    {
        const auto type = mapping(metadata);
        if (shapes.contains(type))
        {
            shapes.collect(program, metadata, type, writable);
        }
        else if (type.managed())
        {
            const auto found = std::ranges::find_if(basics,
                                                    [&](const auto& basic)
                                                    {
                                                        return basic.type.bit == type.bit;
                                                    });
            if (found == basics.end())
            {
                basics.push_back({type, writable});
            }
            else
            {
                found->mutableInput |= writable;
            }
        }
    };
    for (const auto& item : selection)
    {
        for (const auto& arg : item.function->arguments)
        {
            collect(arg.type, arg.mode == PublicArgumentMode::MutableReference);
        }
        collect(item.function->returnType, false);
    }
    for (const auto& basic : basics)
    {
        basicOwner(header, source, prefix, basic.type, basic.mutableInput, memory);
    }
    shapes.emit(header, source);
    for (std::size_t first = 0; first < selection.size();)
    {
        std::size_t last = first + 1;
        while (last < selection.size() && compareCppExportPaths(selection[first].path, selection[last].path) == 0 &&
               selection[first].name == selection[last].name)
        {
            ++last;
        }
        for (const auto& item : selection.subspan(first, last - first))
        {
            FunctionWriter writer(prefix, shapes, memory);
            std::size_t index = 0;
            for (const auto& arg : item.function->arguments)
            {
                writer.argument(mapping(arg.type), arg.mode, index++);
            }
            if (item.function->returnType.type != ValueType::Void)
            {
                writer.argument(mapping(item.function->returnType), PublicArgumentMode::MutableReference, index, true);
            }
            const bool constant = isConstant(item);
            // Each writer accounts for all three growing outputs, including previously colocated exports.
            LibraryText declarations(result.cHeader, result.cSource, fixed + result.source.size());
            LibraryText definitions(constant ? result.source : result.cSource,
                                    result.cHeader,
                                    fixed + (constant ? result.cSource.size() : result.source.size()));
            writer.emit(item,
                        last - first > 1,
                        declarations,
                        definitions,
                        table,
                        constant ? engineNamespace : std::string_view{});
        }
        first = last;
    }
    LibraryText declarations(result.cHeader, result.cSource, fixed + result.source.size());
    table.emit(declarations);
    if (sharedObject)
    {
        LibraryText(result.source, result.cSource, fixed + result.cHeader.size())
            .append("\nnamespace ")
            .append(result.namespaceName)
            .append("\n{\n");
    }
}
}
