#include "Interop/NativePreparation.h"
#include "Runtime/PhysicalSize.h"
#include "Support/Json.h"
#include "Support/PathEncoding.h"
#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>
#include <tuple>
#include <utility>

namespace litrity::interop
{
namespace
{
constexpr std::uint32_t kMaximumAstBytes = 128U * 1024U * 1024U;
constexpr std::uint32_t kMaximumAstNodes = 2U * 1024U * 1024U;
constexpr std::size_t kMaximumGeneratedBytes = runtime::physicalSizeLimit(std::uint64_t{64} * 1024 * 1024);

[[noreturn]] void invalid(std::string detail)
{
    throw NativeHeaderError{.kind = NativeHeaderErrorKind::HeaderRejected, .detail = std::move(detail)};
}

void require(bool condition, std::string_view detail)
{
    if (!condition)
    {
        invalid(std::string(detail));
    }
}

void limit(bool condition)
{
    if (!condition)
    {
        throw NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded,
                                .detail = "native preparation resource limit exceeded"};
    }
}

template <class Result, class Operation>
std::expected<Result, NativeHeaderError> contain(Operation&& operation) noexcept
{
    try
    {
        return operation();
    }
    catch (NativeHeaderError& error)
    {
        return std::unexpected(std::move(error));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::OutOfMemory, .detail = {}});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded, .detail = {}});
    }
    catch (...)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InternalFailure, .detail = {}});
    }
}

bool space(char value) noexcept
{
    return value == ' ' || value == '\t' || value == '\n' || value == '\r' || value == '\f' || value == '\v';
}

std::string_view trim(std::string_view text) noexcept
{
    while (!text.empty() && space(text.front()))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && space(text.back()))
    {
        text.remove_suffix(1);
    }
    return text;
}

bool nameStart(char value) noexcept
{
    return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') || value == '_';
}

bool identifier(std::string_view text) noexcept
{
    if (text.empty() || !nameStart(text.front()))
    {
        return false;
    }
    return std::ranges::all_of(text,
                               [](char value)
                               {
                                   return nameStart(value) || (value >= '0' && value <= '9');
                               });
}

bool qualifiedName(std::string_view text) noexcept
{
    while (true)
    {
        const auto separator = text.find("::");
        if (!identifier(text.substr(0, separator)))
        {
            return false;
        }
        if (separator == std::string_view::npos)
        {
            return true;
        }
        text.remove_prefix(separator + 2);
    }
}

std::string qualify(std::string_view scope, std::string_view name)
{
    return scope.empty() ? std::string(name) : std::string(scope) + "::" + std::string(name);
}

std::string normalize(std::string_view text)
{
    std::string result;
    bool separated = false;
    for (const auto byte : text)
    {
        if (space(byte))
        {
            separated = true;
            continue;
        }
        if (byte == '*' || byte == '&')
        {
            if (!result.empty() && result.back() != ' ')
            {
                result += ' ';
            }
            result += byte;
            separated = true;
            continue;
        }
        if (separated && !result.empty())
        {
            result += ' ';
        }
        separated = false;
        result += byte;
    }
    return result == "_Bool" ? "bool" : result;
}

bool scalar(std::string_view text) noexcept
{
    constexpr std::array<std::string_view, 14> values{"bool",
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
                                                      "double",
                                                      "_Bool"};
    return std::ranges::find(values, text) != values.end();
}

bool admitted(std::string_view text, bool result) noexcept
{
    if (scalar(text) || (result && text == "void"))
    {
        return true;
    }
    if (result || !text.ends_with(" &"))
    {
        return false;
    }
    text.remove_suffix(2);
    if (text.starts_with("const "))
    {
        text.remove_prefix(6);
    }
    return scalar(text);
}

std::string prototype(const NativePreparationFunction& function)
{
    std::string result = function.result + " (";
    for (std::size_t index = 0; index < function.parameters.size(); ++index)
    {
        if (index != 0)
        {
            result += ", ";
        }
        result += function.parameters[index];
    }
    result += ')';
    if (function.nothrow)
    {
        result += " noexcept";
    }
    return result;
}

class AstReader
{
public:
    AstReader(const JsonDocument& json, const std::filesystem::path& header, const std::filesystem::path& inspection)
        : json_(json)
        , header_(header)
        , inspection_(inspection)
        , currentFile_(pathToUtf8(header))
    {
    }

    NativePreparationDeclarations read()
    {
        require(text(0, "kind") == "TranslationUnitDecl", "expected a Clang TranslationUnitDecl AST");
        visit(0, {}, NativeLanguageLinkage::Cpp, {});
        return std::move(output_);
    }

private:
    std::string_view text(JsonId node, std::string_view key) const noexcept
    {
        return json_.string(json_.member(node, key));
    }

    bool flag(JsonId node, std::string_view key) const noexcept
    {
        return json_.raw(json_.member(node, key)) == "true";
    }

    bool samePath(std::string_view path, const std::filesystem::path& expected)
    {
        const auto candidate = pathFromUtf8(path);
        if (candidate == expected)
        {
            return true;
        }
        std::error_code error;
        return std::filesystem::equivalent(candidate, expected, error) && !error;
    }

    bool direct(JsonId location)
    {
        if (location == kNoJson)
        {
            return false;
        }
        const auto from = text(json_.member(location, "includedFrom"), "file");
        if (!inspection_.empty() && !from.empty())
        {
            const auto found = inspectionPaths_.find(from);
            if (found != inspectionPaths_.end())
            {
                return found->second;
            }
            return inspectionPaths_.emplace(from, samePath(from, inspection_)).first->second;
        }
        const auto found = headerPaths_.find(currentFile_);
        if (found != headerPaths_.end())
        {
            return found->second;
        }
        return headerPaths_.emplace(currentFile_, samePath(currentFile_, header_)).first->second;
    }

    const std::string* alias(std::string_view scope, std::string_view name) const
    {
        if (const auto found = aliases_.find(qualify(scope, name)); found != aliases_.end())
        {
            return &found->second;
        }
        if (const auto separator = name.find("::"); separator != std::string_view::npos)
        {
            const auto child = qualify(scope, name.substr(0, separator));
            if (namespaces_.contains(child))
            {
                if (const auto* found = alias(child, name.substr(separator + 2)))
                {
                    return found;
                }
            }
        }
        // Traverse inline namespace edges instead of materializing every possible
        // spelling with omitted inline qualifiers. Explicit qualifications retain
        // their original declaration identity.
        if (const auto children = inlineNamespaces_.find(scope); children != inlineNamespaces_.end())
        {
            for (const auto& child : children->second)
            {
                if (const auto* found = alias(child, name))
                {
                    return found;
                }
            }
        }
        return nullptr;
    }

    std::string resolve(std::string_view spelling, std::string_view scope)
    {
        auto value = normalize(spelling);
        for (std::uint32_t depth = 0; depth < 32; ++depth)
        {
            std::string_view base = value;
            const bool constant = base.starts_with("const ");
            if (constant)
            {
                base.remove_prefix(6);
            }
            std::string_view suffix;
            if (base.ends_with(" *") || base.ends_with(" &"))
            {
                suffix = base.substr(base.size() - 2);
                base.remove_suffix(2);
            }
            if (!qualifiedName(base) || scalar(base) || base == "void")
            {
                return value;
            }
            auto parent = scope;
            const std::string* found = nullptr;
            while (true)
            {
                found = alias(parent, base);
                if (found || parent.empty())
                {
                    break;
                }
                const auto separator = parent.rfind("::");
                parent = separator == std::string_view::npos ? std::string_view{} : parent.substr(0, separator);
            }
            if (!found || *found == value)
            {
                return value;
            }
            std::string expanded = *found;
            if (constant)
            {
                expanded = expanded.find('*') == std::string::npos ? "const " + expanded : expanded + " const";
            }
            expanded += suffix;
            value = normalize(expanded);
        }
        invalid("type alias expansion exceeds the native preparation limit");
    }

    void visit(JsonId node, std::string scope, NativeLanguageLinkage linkage, std::string disallowed)
    {
        const auto kind = text(node, "kind");
        auto location = json_.member(node, "loc");
        if (const auto expanded = json_.member(location, "expansionLoc"); expanded != kNoJson)
        {
            location = expanded;
        }
        else if (const auto spelled = json_.member(location, "spellingLoc"); spelled != kNoJson)
        {
            location = spelled;
        }
        if (const auto file = text(location, "file"); !file.empty())
        {
            currentFile_ = file;
        }
        const bool local = direct(location) && !flag(node, "isImplicit");
        const auto lineValue = json_.integer(json_.member(location, "line"));
        const auto line = lineValue && *lineValue > 0 ? static_cast<std::uint32_t>(*lineValue) : 0U;
        const auto byteOffset = json_.integer(json_.member(location, "offset")).value_or(-1);
        const auto name = text(node, "name");
        auto qualified = qualify(scope, name);
        const auto id = text(node, "id");
        const auto previous = text(node, "previousDecl");
        if (kind == "FunctionDecl")
        {
            if (const auto parent = scopes_.find(text(node, "parentDeclContextId")); parent != scopes_.end())
            {
                scope = parent->second;
                qualified = qualify(scope, name);
            }
            if (const auto inherited = names_.find(previous); inherited != names_.end())
            {
                qualified = inherited->second;
            }
            if (!id.empty())
            {
                names_[std::string(id)] = qualified;
            }
        }
        if ((kind == "TypeAliasDecl" || kind == "TypedefDecl") && !name.empty())
        {
            const auto type = json_.member(node, "type");
            auto spelling = text(type, "desugaredQualType");
            if (spelling.empty())
            {
                spelling = text(type, "qualType");
            }
            auto resolved = resolve(spelling, scope);
            if (!id.empty())
            {
                aliasIds_[std::string(id)] = resolved;
            }
            aliases_[qualified] = std::move(resolved);
        }
        else if (kind == "UsingShadowDecl")
        {
            const auto target = json_.member(node, "target");
            const auto targetName = text(target, "name");
            if (const auto found = aliasIds_.find(text(target, "id")); found != aliasIds_.end() && !targetName.empty())
            {
                // The target ID identifies the declared type, even when another
                // namespace has an alias with the same unqualified spelling.
                aliases_[qualify(scope, targetName)] = found->second;
                if (!id.empty())
                {
                    aliasIds_[std::string(id)] = found->second;
                }
            }
        }
        if (kind == "NamespaceDecl")
        {
            if (!name.empty())
            {
                namespaces_.insert(qualified);
                if (flag(node, "isInline"))
                {
                    auto& children = inlineNamespaces_[scope];
                    if (std::ranges::find(children, qualified) == children.end())
                    {
                        children.push_back(qualified);
                    }
                }
                scope = qualified;
            }
            else
            {
                disallowed = "anonymous namespaces are unsupported";
            }
            if (!id.empty())
            {
                scopes_[std::string(id)] = scope;
            }
        }
        else if (kind == "LinkageSpecDecl")
        {
            linkage = text(node, "language") == "C" ? NativeLanguageLinkage::C : NativeLanguageLinkage::Cpp;
        }
        else if (kind == "FunctionTemplateDecl" || kind == "ClassTemplateDecl" ||
                 kind == "ClassTemplateSpecializationDecl")
        {
            disallowed = "templates are unsupported";
        }
        else if (kind == "RecordDecl" || kind == "CXXRecordDecl")
        {
            disallowed = "member functions are unsupported";
        }
        const auto children = json_.member(node, "inner");
        if (kind == "FunctionDecl")
        {
            if (const auto inherited = linkages_.find(previous); inherited != linkages_.end())
            {
                linkage = inherited->second;
            }
            if (!id.empty())
            {
                linkages_[std::string(id)] = linkage;
            }
            if (local)
            {
                function(node, children, std::move(qualified), scope, linkage, line, byteOffset, std::move(disallowed));
            }
            return;
        }
        if (local && (kind == "CXXMethodDecl" || kind == "CXXConstructorDecl" || kind == "CXXDestructorDecl" ||
                      kind == "CXXConversionDecl"))
        {
            output_.unsupported.emplace_back(std::move(qualified),
                                             std::string(text(json_.member(node, "type"), "qualType")),
                                             "member functions are unsupported",
                                             line,
                                             byteOffset);
        }
        else if (local && !name.empty() &&
                 (kind == "VarDecl" || kind == "EnumDecl" || kind == "RecordDecl" || kind == "CXXRecordDecl" ||
                  kind == "TypeAliasDecl" || kind == "TypedefDecl"))
        {
            output_.nonCallable.emplace_back(std::move(qualified), std::string(kind), "not a free function", line);
        }
        limit(output_.unsupported.size() + output_.nonCallable.size() <= kMaximumNativeDeclarations);
        for (auto child = json_.first(children); child != kNoJson; child = json_.next(children, child))
        {
            visit(child, scope, linkage, disallowed);
        }
    }

    void function(JsonId node,
                  JsonId children,
                  std::string name,
                  std::string_view scope,
                  NativeLanguageLinkage linkage,
                  std::uint32_t line,
                  std::int32_t byteOffset,
                  std::string reason)
    {
        NativePreparationFunction value;
        value.name = std::move(name);
        value.type = text(json_.member(node, "type"), "qualType");
        value.linkage = linkage;
        value.line = line;
        const auto open = value.type.find('(');
        const auto close = value.type.rfind(')');
        bool syntax = open != std::string::npos && close != std::string::npos && open < close;
        if (syntax)
        {
            const auto suffix = trim(std::string_view(value.type).substr(close + 1));
            value.nothrow = suffix == "noexcept";
            syntax = (suffix.empty() || value.nothrow) && value.type.find('(', open + 1) == std::string::npos &&
                     value.type.find(')') == close;
            value.result = resolve(trim(std::string_view(value.type).substr(0, open)), scope);
        }
        if (text(node, "storageClass") == "static")
        {
            reason = "internal linkage is unsupported";
        }
        if (!qualifiedName(value.name))
        {
            reason = "unsupported C++ function name";
        }
        if (flag(node, "variadic") || value.type.find("...") != std::string::npos)
        {
            reason = "variadic functions are unsupported";
        }
        if (flag(node, "immediate") || flag(node, "isDeleted"))
        {
            reason = "immediate or deleted functions cannot provide an address";
        }
        for (auto child = json_.first(children); child != kNoJson; child = json_.next(children, child))
        {
            const auto kind = text(child, "kind");
            if (kind == "ParmVarDecl")
            {
                const auto type = json_.member(child, "type");
                auto spelling = text(type, "desugaredQualType");
                if (spelling.empty())
                {
                    spelling = text(type, "qualType");
                }
                auto parameter = resolve(spelling, scope);
                if (parameter.find_first_of("*&") == std::string::npos && parameter.starts_with("const "))
                {
                    parameter.erase(0, 6);
                }
                else if (parameter.ends_with(" * const"))
                {
                    parameter.resize(parameter.size() - 6);
                }
                if (!admitted(parameter, false) && reason.empty())
                {
                    reason = parameter.find('*') != std::string::npos
                                 ? "ambiguous pointer parameter extent, encoding or ownership: " + parameter
                                 : "unsupported parameter type: " + parameter;
                }
                value.parameters.push_back(std::move(parameter));
                limit(value.parameters.size() <= kMaximumNativeParameters);
            }
            else if (kind == "AsmLabelAttr" || kind == "AliasAttr" || kind == "IFuncAttr")
            {
                reason = "symbol alias attributes are unsupported";
            }
        }
        if (!syntax)
        {
            reason = "unsupported function or calling-convention type: " + value.type;
        }
        else if (!admitted(value.result, true) && reason.empty())
        {
            reason = value.result.find_first_of("*&") != std::string::npos
                         ? "returned indirection has no type-determined lifetime or ownership: " + value.result
                         : "unsupported result type: " + value.result;
        }
        if (!reason.empty())
        {
            output_.unsupported.emplace_back(
                std::move(value.name), std::move(value.type), std::move(reason), line, byteOffset);
        }
        else
        {
            auto key = value.name + ':' + prototype(value);
            const auto found = functions_.find(key);
            if (found != functions_.end())
            {
                require(output_.functions[found->second].linkage == value.linkage, "conflicting declaration linkage");
                output_.functions[found->second] = std::move(value);
            }
            else
            {
                functions_.emplace(std::move(key), output_.functions.size());
                output_.functions.push_back(std::move(value));
            }
        }
        limit(output_.functions.size() + output_.unsupported.size() <= kMaximumNativeDeclarations);
    }

    const JsonDocument& json_;
    const std::filesystem::path& header_;
    const std::filesystem::path& inspection_;
    std::string currentFile_;
    NativePreparationDeclarations output_;
    std::map<std::string, bool, std::less<>> headerPaths_;
    std::map<std::string, bool, std::less<>> inspectionPaths_;
    std::map<std::string, std::string, std::less<>> names_;
    std::map<std::string, std::string, std::less<>> scopes_;
    std::map<std::string, std::string, std::less<>> aliases_;
    std::map<std::string, std::string, std::less<>> aliasIds_;
    std::set<std::string, std::less<>> namespaces_;
    std::map<std::string, std::vector<std::string>, std::less<>> inlineNamespaces_;
    std::map<std::string, NativeLanguageLinkage, std::less<>> linkages_;
    std::map<std::string, std::size_t, std::less<>> functions_;
};

std::string literal(std::string_view value)
{
    require(std::ranges::none_of(value,
                                 [](char codeUnit)
                                 {
                                     return static_cast<unsigned char>(codeUnit) < 0x20 && codeUnit != '\t';
                                 }) &&
                unicode::isValidUtf8(value),
            "invalid native preparation text");
    std::string result;
    appendJsonString(result, value);
    return result;
}

void sourceValue(std::string& output, std::string_view prefix, std::string_view value, std::string_view suffix)
{
    const auto quoted = literal(value);
    output += prefix;
    if (prefix.size() + quoted.size() + suffix.size() > 120)
    {
        if (output.back() == ' ')
        {
            output.pop_back();
        }
        output += "\n        ";
    }
    output += quoted;
    output += suffix;
    output += '\n';
}

std::string sourceType(std::string_view type)
{
    std::string result;
    result.reserve(type.size());
    for (const auto byte : type)
    {
        if ((byte == '*' || byte == '&') && !result.empty() && result.back() == ' ')
        {
            result.pop_back();
        }
        result += byte;
    }
    return result;
}

void pointerAlias(std::string& output,
                  std::string_view name,
                  std::string_view result,
                  std::span<const std::string> parameters,
                  bool nothrow,
                  std::string_view indent = {})
{
    output += indent;
    output += "using " + std::string(name) + " = " + sourceType(result) + " (*)(";
    for (std::size_t index = 0; index < parameters.size(); ++index)
    {
        if (index != 0)
        {
            output += ", ";
        }
        output += sourceType(parameters[index]);
    }
    output += ')';
    if (nothrow)
    {
        output += " noexcept";
    }
    output += ";\n";
}
}

std::expected<NativePreparationDeclarations, NativeHeaderError>
inspectNativeAst(std::string_view input,
                 const std::filesystem::path& originalHeaderPath,
                 const std::filesystem::path& inspectionPath) noexcept
{
    return contain<NativePreparationDeclarations>(
        [&]
        {
            require(!originalHeaderPath.empty(), "original header path is required");

            auto json = JsonDocument::parse(input, {kMaximumAstBytes, kMaximumAstNodes, 128});
            if (!json)
            {
                throw NativeHeaderError{
                    .kind = json.error() == JsonError::OutOfMemory     ? NativeHeaderErrorKind::OutOfMemory
                            : json.error() == JsonError::ResourceLimit ? NativeHeaderErrorKind::ResourceLimitExceeded
                                                                       : NativeHeaderErrorKind::HeaderRejected,
                    .detail = "invalid or over-limit Clang AST JSON"};
            }

            return AstReader(*json, originalHeaderPath, inspectionPath).read();
        });
}

std::expected<std::string, NativeHeaderError>
emitNativeProbe(const NativeHeaderConfiguration& configuration,
                const std::filesystem::path& originalHeaderPath,
                std::string_view target,
                std::span<const NativePreparationFunction> functions) noexcept
{
    return contain<std::string>(
        [&]
        {
            require(!originalHeaderPath.empty() && !target.empty(),
                    "probe requires an original header path and target");
            require(!functions.empty(), "probe requires at least one selected supported function");
            limit(functions.size() <= kMaximumNativeDeclarations);

            std::string output = "#include " + literal(pathToUtf8(originalHeaderPath)) + R"cpp(

#include "Interop/NativeStaticCall.h"
#include "Interop/PreparedNativeHeader.h"
#include "Support/PathEncoding.h"

#include <algorithm>
#include <exception>
#include <fstream>
#include <iostream>

int main(int count, char** arguments)
try
{
    using namespace litrity::interop;
    if (count != 2)
    {
        return 2;
    }
    NativeHeaderConfiguration configuration;
)cpp";
            for (const auto& [key, value] :
                 std::array<std::pair<std::string_view, std::string_view>, 4>{{{"id", configuration.id},
                                                                               {"include", configuration.include},
                                                                               {"path", configuration.path},
                                                                               {"provider", configuration.provider}}})
            {
                sourceValue(output, "    configuration." + std::string(key) + " = ", value, ";");
            }
            for (const auto& value : configuration.includeDirectories)
            {
                sourceValue(output, "    configuration.includeDirectories.emplace_back(", value, ");");
            }
            for (const auto& value : configuration.systemIncludeDirectories)
            {
                sourceValue(output, "    configuration.systemIncludeDirectories.emplace_back(", value, ");");
            }
            for (const auto& definition : configuration.definitions)
            {
                output += "    configuration.definitions.emplace_back(" + literal(definition.name) + ", " +
                          literal(definition.value) + ");\n";
            }
            output += "    PreparedNativeHeader prepared;\n    prepared.target = " + literal(target) + ";\n";
            sourceValue(output,
                        "    const auto hash = nativeHeaderHash(litrity::pathFromUtf8(",
                        pathToUtf8(originalHeaderPath),
                        "));");
            output += R"cpp(    if (!hash)
    {
        std::cerr << "cannot hash original header: " << hash.error().detail << '\n';
        return 1;
    }
    prepared.headerHash = *hash;
    prepared.configurationHash = nativeConfigurationHash(configuration);
)cpp";
            for (std::size_t index = 0; index < functions.size(); ++index)
            {
                const auto& function = functions[index];
                require(qualifiedName(function.name) && admitted(function.result, true), "invalid selected function");
                require(function.linkage == NativeLanguageLinkage::C || function.linkage == NativeLanguageLinkage::Cpp,
                        "selected function must have verified C/C++ language linkage");
                limit(function.parameters.size() <= kMaximumNativeParameters);
                for (const auto& parameter : function.parameters)
                {
                    require(admitted(parameter, false), "invalid selected function parameter");
                }
                const auto name = "Function" + std::to_string(index);
                pointerAlias(output, name, function.result, function.parameters, function.nothrow, "    ");
                output += "    if (!describeNativeFunction<static_cast<" + name + ">(&::" + function.name + ")>(\n";
                output += "            " + literal(function.name) + ", prepared.declarations, NativeLanguageLinkage::" +
                          (function.linkage == NativeLanguageLinkage::C ? "C" : "Cpp") + "))\n";
                output +=
                    "    {\n        std::cerr << \"typed declaration producer failed\\n\";\n        return 1;\n    }\n";
                limit(output.size() <= kMaximumGeneratedBytes);
            }
            output +=
                R"cpp(    std::ranges::sort(prepared.declarations.declarations, {}, &NativeDeclaration::canonicalIdentity);
    const auto inferred = inferNativeTypeContracts(prepared);
    if (!inferred)
    {
        std::cerr << "native type contract inference failed: " << inferred.error().detail << '\n';
        return 1;
    }
    const auto bytes = writePreparedNativeHeader(prepared);
    if (!bytes)
    {
        std::cerr << "unsupported declaration or invalid inferred type contract: " << bytes.error().detail << '\n';
        return 1;
    }
    std::ofstream output(litrity::pathFromUtf8(arguments[1]), std::ios::binary);
    output << *bytes;
    output.close();
    return output ? 0 : 1;
}
catch (const std::exception& error)
{
    std::cerr << "native declaration probe failed: " << error.what() << '\n';
    return 1;
}
catch (...)
{
    std::cerr << "native declaration probe failed\n";
    return 1;
}
)cpp";
            limit(output.size() <= kMaximumGeneratedBytes);
            return output;
        });
}

namespace
{
std::span<const NativeConnectionParameter> parameters(const NativePreparedInput& input,
                                                      const NativeConnectionFunction* function)
{
    return function ? std::span(input.prepared.connection->parameters)
                          .subspan(function->parameterOffset, function->parameterCount)
                    : std::span<const NativeConnectionParameter>{};
}

const NativeConnectionFunction* policy(const PreparedNativeHeader& prepared, const NativeDeclaration& declaration)
{
    if (!prepared.connection)
    {
        return nullptr;
    }
    const auto& functions = prepared.connection->functions;
    const auto key = [](const NativeConnectionFunction& function)
    {
        return std::tie(function.name, function.prototype);
    };
    const auto desired = std::tie(declaration.qualifiedName, declaration.type.spelling);
    const auto found = std::ranges::lower_bound(functions, desired, {}, key);
    return found != functions.end() && key(*found) == desired ? &*found : nullptr;
}

const NativeConnectionResult* resultPolicy(const PreparedNativeHeader& prepared,
                                           const NativeConnectionFunction* function)
{
    return function && function->result != std::numeric_limits<std::uint32_t>::max()
               ? &prepared.connection->results[function->result]
               : nullptr;
}

bool sameType(const NativeTypeDescription& left,
              const NativeDeclarationSet& leftSet,
              const NativeTypeDescription& right,
              const NativeDeclarationSet& rightSet)
{
    if (std::tie(left.kind,
                 left.isConst,
                 left.isVolatile,
                 left.isPlainData,
                 left.size,
                 left.alignment,
                 left.spelling,
                 left.declarationIdentity,
                 left.pointeeSpelling) != std::tie(right.kind,
                                                   right.isConst,
                                                   right.isVolatile,
                                                   right.isPlainData,
                                                   right.size,
                                                   right.alignment,
                                                   right.spelling,
                                                   right.declarationIdentity,
                                                   right.pointeeSpelling))
    {
        return false;
    }
    if (left.shape == kInvalidNativeTypeShape || right.shape == kInvalidNativeTypeShape)
    {
        return left.shape == right.shape;
    }
    const auto& first = leftSet.shapes[left.shape];
    const auto& second = rightSet.shapes[right.shape];
    if (std::tie(first.kind, first.arrayExtent, first.callingConvention, first.variadic) !=
            std::tie(second.kind, second.arrayExtent, second.callingConvention, second.variadic) ||
        first.parameters.size() != second.parameters.size() ||
        !sameType(first.element, leftSet, second.element, rightSet))
    {
        return false;
    }
    for (std::size_t index = 0; index < first.parameters.size(); ++index)
    {
        if (!sameType(first.parameters[index], leftSet, second.parameters[index], rightSet))
        {
            return false;
        }
    }
    return true;
}

bool sameEnvironment(const NativePreparedInput& first, const NativePreparedInput& second)
{
    const auto& left = first.configuration;
    const auto& right = second.configuration;
    return left.threading == right.threading && left.includeDirectories == right.includeDirectories &&
           left.systemIncludeDirectories == right.systemIncludeDirectories &&
           std::ranges::equal(first.compilerArguments, second.compilerArguments) &&
           std::ranges::equal(left.definitions,
                              right.definitions,
                              [](const auto& a, const auto& b)
                              {
                                  return a.name == b.name && a.value == b.value;
                              });
}

bool sameDeclaration(const NativePreparedInput& first,
                     const NativeDeclaration& left,
                     const NativePreparedInput& second,
                     const NativeDeclaration& right)
{
    if (first.prepared.target != second.prepared.target || left.languageLinkage != right.languageLinkage ||
        left.parameters.size() != right.parameters.size() || !sameEnvironment(first, second) ||
        !sameType(left.result, first.prepared.declarations, right.result, second.prepared.declarations))
    {
        return false;
    }
    for (std::size_t index = 0; index < left.parameters.size(); ++index)
    {
        if (!sameType(left.parameters[index],
                      first.prepared.declarations,
                      right.parameters[index],
                      second.prepared.declarations))
        {
            return false;
        }
    }
    const auto a = policy(first.prepared, left);
    const auto b = policy(second.prepared, right);
    if ((a == nullptr) != (b == nullptr) || !std::ranges::equal(parameters(first, a), parameters(second, b)))
    {
        return false;
    }
    const auto resultA = resultPolicy(first.prepared, a);
    const auto resultB = resultPolicy(second.prepared, b);
    return (resultA == nullptr) == (resultB == nullptr) && (!resultA || *resultA == *resultB);
}

void parameterSource(std::string& output, const NativeConnectionParameter& parameter)
{
    constexpr std::array<std::string_view, 5> kinds{"Scalar", "Reference", "Text", "Buffer", "Length"};
    constexpr std::array<std::string_view, 3> access{"Read", "ReadWrite", "Write"};
    output += "    NativeConnectionParameter{.kind = NativeConnectionKind::";
    output += kinds[static_cast<std::size_t>(parameter.kind)];
    if (parameter.kind == NativeConnectionKind::Reference || parameter.kind == NativeConnectionKind::Buffer)
    {
        output += ", .access = NativeConnectionAccess::";
        output += access[static_cast<std::size_t>(parameter.access)];
    }
    if (parameter.kind == NativeConnectionKind::Text)
    {
        output += ", .encoding = NativeConnectionEncoding::";
        output += parameter.encoding == NativeConnectionEncoding::Utf8 ? "Utf8" : "Utf16";
        if (parameter.terminated)
        {
            output += ", .terminated = true";
        }
    }
    if (parameter.kind == NativeConnectionKind::Length)
    {
        output += ", .source = std::uint32_t{" + std::to_string(parameter.source) + '}';
    }
    output += "},\n";
}

void declarationAlias(std::string& output, std::string_view name, const NativeDeclaration& declaration)
{
    output += "using " + std::string(name) + " = " + sourceType(declaration.result.spelling) + " (*)(";
    for (std::size_t index = 0; index < declaration.parameters.size(); ++index)
    {
        if (index != 0)
        {
            output += ", ";
        }
        output += sourceType(declaration.parameters[index].spelling);
    }
    output += ");\n";
}

void providerEntry(std::string& contracts,
                   std::string& entries,
                   const NativePreparedInput& input,
                   const NativeDeclaration& declaration,
                   std::string_view provider,
                   std::uint32_t index)
{
    const auto number = std::to_string(index);
    declarationAlias(contracts, "Function" + number, declaration);
    contracts += "inline constexpr auto kFunction" + number + " = static_cast<Function" + number +
                 ">(&::" + declaration.qualifiedName + ");\n";
    const auto function = policy(input.prepared, declaration);
    const auto arguments = parameters(input, function);
    contracts += "inline constexpr std::array<NativeConnectionParameter, " + std::to_string(arguments.size()) +
                 "> kParameters" + number + "{{";
    if (!arguments.empty())
    {
        contracts += '\n';
    }
    for (const auto& argument : arguments)
    {
        parameterSource(contracts, argument);
    }
    contracts += "}};\n";
    std::string releaseLinkage = "Unspecified";
    std::string connector;
    if (const auto result = resultPolicy(input.prepared, function))
    {
        const auto prefix = "inline constexpr NativeStaticTextContract kResult" + number + '{';
        const auto values = std::string("NativeReturnOwnership::") +
                            (result->ownership == NativeReturnOwnership::Owned ? "Owned" : "Borrowed") +
                            ", std::uint32_t{" + std::to_string(result->maximumCodeUnits) + "}, std::uint16_t{" +
                            std::to_string(result->lengthParameter) + "}};";
        contracts += prefix;
        if (prefix.size() + values.size() > 120)
        {
            contracts += "\n    ";
        }
        contracts += values + '\n';
        std::string releaseArgument;
        std::string releaseName;
        if (result->ownership == NativeReturnOwnership::Owned)
        {
            const auto identity = result->releaseName + ':' + result->releasePrototype;
            const auto release = std::ranges::find(
                input.prepared.declarations.declarations, identity, &NativeDeclaration::canonicalIdentity);
            require(release != input.prepared.declarations.declarations.end(), "missing exact release declaration");
            declarationAlias(contracts, "Release" + number, *release);
            contracts += "inline constexpr auto kRelease" + number + " = static_cast<Release" + number +
                         ">(&::" + release->qualifiedName + ");\n";
            releaseArgument = ", kRelease" + number;
            releaseName = ", " + literal(result->releaseName);
            releaseLinkage = release->languageLinkage == NativeLanguageLinkage::C ? "C" : "Cpp";
        }
        connector = "connectNativeTextFunction<kFunction" + number + ", kResult" + number + ", kParameters" + number +
                    releaseArgument + ">(";
        if (45 + connector.size() + std::string_view("binding").size() + releaseName.size() + 2 > 120)
        {
            connector += "\n                                          ";
        }
        connector += "binding" + releaseName + ')';
    }
    else
    {
        connector = "connectNativeFunction<kFunction" + number + ", kParameters" + number + ">(binding)";
    }
    entries += "        StaticNativeProviderEntry{" + literal(provider) + ",\n                                  " +
               literal(declaration.canonicalIdentity) +
               ",\n                                  [](const NativeBinding& binding) noexcept\n";
    entries += "                                  {\n                                      return " + connector +
               ";\n                                  },\n                                  " +
               literal(input.prepared.target) + ",\n                                  NativeLanguageLinkage::";
    entries += declaration.languageLinkage == NativeLanguageLinkage::C ? "C" : "Cpp";
    entries += ",\n                                  NativeLanguageLinkage::" + releaseLinkage +
               ",\n                                  NativeThreading::";
    entries += input.configuration.threading == NativeThreading::Concurrent ? "Concurrent" : "Caller";
    entries += "},\n";
}
}

std::expected<NativeProviderSources, NativeHeaderError>
emitNativeProviders(std::string_view project, std::span<const NativePreparedInput> inputs) noexcept
{
    return contain<NativeProviderSources>(
        [&]
        {
            limit(inputs.size() <= 1024);
            NativeProviderSources output;
            output.headers.reserve(inputs.size());
            struct Seen
            {
                const NativePreparedInput* input;
                const NativeDeclaration* declaration;
            };
            std::map<std::string, Seen, std::less<>> seen;
            std::size_t total = 0;
            std::size_t totalBytes = 0;
            for (std::size_t ordinal = 0; ordinal < inputs.size(); ++ordinal)
            {
                const auto& input = inputs[ordinal];
                require(!input.originalHeaderPath.empty(), "original provider header path is required");
                const auto validation = validatePreparedNativeHeader(input.prepared);
                if (!validation)
                {
                    throw validation.error();
                }
                const auto projectName = input.projectName.empty() ? project : input.projectName;
                require(!projectName.empty() && identifier(nativeHeaderProvider(input.configuration)),
                        "provider requires a project and valid header provider identity");
                require(input.configuration.threading == NativeThreading::Caller ||
                            input.configuration.threading == NativeThreading::Concurrent,
                        "invalid native provider threading policy");
                const auto provider =
                    std::string(projectName) + "::" + std::string(nativeHeaderProvider(input.configuration));
                std::set<std::string, std::less<>> releases;
                if (input.prepared.connection)
                {
                    for (const auto& result : input.prepared.connection->results)
                    {
                        if (result.ownership == NativeReturnOwnership::Owned)
                        {
                            releases.insert(result.releaseName + ':' + result.releasePrototype);
                        }
                    }
                }
                NativeProviderSource source;
                std::string contracts;
                std::string entries;
                for (const auto& declaration : input.prepared.declarations.declarations)
                {
                    const auto identity = provider + ':' + declaration.canonicalIdentity;
                    const auto found = seen.find(identity);
                    if (found != seen.end())
                    {
                        require(sameDeclaration(*found->second.input, *found->second.declaration, input, declaration),
                                "conflicting shared provider declaration, contract, threading or compiler environment");
                        source.deduplicatedDeclarations.push_back(declaration.canonicalIdentity);
                        continue;
                    }
                    seen.emplace(identity, Seen{&input, &declaration});
                    if (!releases.contains(declaration.canonicalIdentity))
                    {
                        providerEntry(contracts, entries, input, declaration, provider, source.callableCount++);
                    }
                    limit(contracts.size() + entries.size() <= kMaximumGeneratedBytes);
                }
                std::ranges::sort(source.deduplicatedDeclarations);
                const auto index = std::to_string(ordinal);
                source.source = "#include " + literal(pathToUtf8(input.originalHeaderPath)) + R"cpp(

#include "Interop/NativeStaticCall.h"
#include "Interop/StaticNativeProviders.h"
#include <array>
#include <cstdint>

namespace litrity::interop
{
namespace
{
)cpp";
                source.source += contracts + "}\n\nstd::span<const StaticNativeProviderEntry> preparedNativeHeader" +
                                 index + "() noexcept\n{\n    static constexpr std::array<StaticNativeProviderEntry, " +
                                 std::to_string(source.callableCount) + "> entries{{\n" + entries +
                                 "    }};\n    return entries;\n}\n}\n";
                limit(source.source.size() <= kMaximumGeneratedBytes - totalBytes);
                totalBytes += source.source.size();
                total += source.callableCount;
                limit(total <= kMaximumNativeDeclarations);
                output.headers.push_back(std::move(source));
            }
            output.table = "#include \"Interop/StaticNativeProviders.h\"\n#include <array>\n#include <cstddef>\n\n"
                           "namespace litrity::interop\n{\n";
            for (std::size_t index = 0; index < inputs.size(); ++index)
            {
                output.table += "std::span<const StaticNativeProviderEntry> preparedNativeHeader" +
                                std::to_string(index) + "() noexcept;\n";
            }
            output.table +=
                "\nstd::span<const StaticNativeProviderEntry> linkedNativeProviders() noexcept\n{\n"
                "    static const auto entries = []\n    {\n        std::array<StaticNativeProviderEntry, " +
                std::to_string(total) + "> result{};\n";
            if (!inputs.empty())
            {
                output.table += "        std::size_t offset = 0;\n";
            }
            for (std::size_t index = 0; index < inputs.size(); ++index)
            {
                output.table += "        for (const auto& entry : preparedNativeHeader" + std::to_string(index) +
                                "())\n        {\n            result[offset++] = entry;\n        }\n";
            }
            output.table += "        return result;\n    }();\n    return entries;\n}\n}\n";
            limit(output.table.size() <= kMaximumGeneratedBytes - totalBytes);
            return output;
        });
}
}
