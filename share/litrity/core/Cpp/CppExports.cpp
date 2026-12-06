#include "Cpp/CppExports.h"

#include <algorithm>
#include <array>
#include <new>
#include <stdexcept>

namespace litrity::cpp_detail
{

bool isCppExportName(std::string_view name) noexcept
{
    const auto letter = [](char value)
    {
        return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
    };
    if (name.empty() || !letter(name.front()))
    {
        return false;
    }

    bool previousUnderscore = false;
    for (const char value : name.substr(1))
    {
        const bool underscore = value == '_';
        if (underscore ? previousUnderscore : !(letter(value) || (value >= '0' && value <= '9')))
        {
            return false;
        }
        previousUnderscore = underscore;
    }

    static constexpr auto kKeywords = []
    {
        std::array<std::string_view, 92> keywords{"alignas",
                                                  "alignof",
                                                  "and",
                                                  "and_eq",
                                                  "asm",
                                                  "auto",
                                                  "bitand",
                                                  "bitor",
                                                  "bool",
                                                  "break",
                                                  "case",
                                                  "catch",
                                                  "char",
                                                  "char8_t",
                                                  "char16_t",
                                                  "char32_t",
                                                  "class",
                                                  "compl",
                                                  "concept",
                                                  "const",
                                                  "consteval",
                                                  "constexpr",
                                                  "constinit",
                                                  "const_cast",
                                                  "continue",
                                                  "co_await",
                                                  "co_return",
                                                  "co_yield",
                                                  "decltype",
                                                  "default",
                                                  "delete",
                                                  "do",
                                                  "double",
                                                  "dynamic_cast",
                                                  "else",
                                                  "enum",
                                                  "explicit",
                                                  "export",
                                                  "extern",
                                                  "false",
                                                  "float",
                                                  "for",
                                                  "friend",
                                                  "goto",
                                                  "if",
                                                  "inline",
                                                  "int",
                                                  "long",
                                                  "mutable",
                                                  "namespace",
                                                  "new",
                                                  "noexcept",
                                                  "not",
                                                  "not_eq",
                                                  "nullptr",
                                                  "operator",
                                                  "or",
                                                  "or_eq",
                                                  "private",
                                                  "protected",
                                                  "public",
                                                  "register",
                                                  "reinterpret_cast",
                                                  "requires",
                                                  "return",
                                                  "short",
                                                  "signed",
                                                  "sizeof",
                                                  "static",
                                                  "static_assert",
                                                  "static_cast",
                                                  "struct",
                                                  "switch",
                                                  "template",
                                                  "this",
                                                  "thread_local",
                                                  "throw",
                                                  "true",
                                                  "try",
                                                  "typedef",
                                                  "typeid",
                                                  "typename",
                                                  "union",
                                                  "unsigned",
                                                  "using",
                                                  "virtual",
                                                  "void",
                                                  "volatile",
                                                  "wchar_t",
                                                  "while",
                                                  "xor",
                                                  "xor_eq"};
        std::ranges::sort(keywords);
        return keywords;
    }();
    return !std::ranges::binary_search(kKeywords, name);
}

std::expected<std::pmr::vector<SelectedCppExport>, PublicInterfaceError>
selectCppExports(const PublicInterface& interface,
                 std::span<const ProjectCppExport> selection,
                 std::pmr::memory_resource* resource) noexcept
{
    using Kind = PublicInterfaceErrorKind;
    if (!resource || selection.size() > 65536)
    {
        return std::unexpected(PublicInterfaceError{Kind::ResourceLimit, "C++ export selection exceeds its limit"});
    }
    try
    {
        std::pmr::vector<SelectedCppExport> result(resource);
        result.reserve(selection.size());
        for (const auto& item : selection)
        {
            const auto found = std::ranges::lower_bound(interface.functions,
                                                        std::string_view(item.signature),
                                                        {},
                                                        [](const auto& function)
                                                        {
                                                            return std::string_view(function.canonicalSignature);
                                                        });
            if (found == interface.functions.end() || std::string_view(found->canonicalSignature) != item.signature ||
                !isCppExportName(item.name))
            {
                return std::unexpected(PublicInterfaceError{
                    Kind::InvalidMetadata, "C++ export must select one root-global signature and a valid C++ name"});
            }
            result.push_back({&*found, item.name, {}, item.name});
        }
        // Reuse final storage for both uniqueness passes; no copied signatures or
        // per-entry nodes. Name order also makes emission independent of manifest order.
        std::ranges::sort(result, {}, &SelectedCppExport::function);
        for (std::size_t index = 1; index < result.size(); ++index)
        {
            if (result[index - 1].function == result[index].function)
            {
                return std::unexpected(PublicInterfaceError{Kind::InvalidMetadata, "duplicate C++ export signature"});
            }
        }
        std::ranges::sort(result, {}, &SelectedCppExport::name);
        for (std::size_t index = 1; index < result.size(); ++index)
        {
            if (result[index - 1].name == result[index].name)
            {
                return std::unexpected(PublicInterfaceError{Kind::InvalidMetadata, "duplicate C++ export name"});
            }
        }
        return result;
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(PublicInterfaceError{Kind::OutOfMemory, "C++ export selection allocation failed"});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(
            PublicInterfaceError{Kind::ResourceLimit, "C++ export selection exceeds storage limits"});
    }
    catch (const runtime::OperationFailure& failure)
    {
        return std::unexpected(publicInterfaceFailure(failure));
    }
    catch (...)
    {
        return std::unexpected(PublicInterfaceError{Kind::InternalFailure, "C++ export selection failed"});
    }
}

namespace
{
char pathByte(std::string_view& path) noexcept
{
    const auto value = path.front();
    path.remove_prefix(1);
    if (value == '.' || value == ':')
    {
        if (value == ':' && !path.empty() && path.front() == ':')
        {
            path.remove_prefix(1);
        }
        return '\0';
    }
    return value;
}
}

std::int32_t compareCppExportPaths(std::string_view left, std::string_view right) noexcept
{
    while (!left.empty() && !right.empty())
    {
        const auto a = pathByte(left);
        const auto b = pathByte(right);
        if (a != b)
        {
            return a < b ? -1 : 1;
        }
    }
    return left.empty() ? (right.empty() ? 0 : -1) : 1;
}

std::expected<std::pmr::vector<SelectedCppExport>, PublicInterfaceError>
selectGlobalCppExports(const PublicInterface& interface, std::pmr::memory_resource* resource) noexcept
{
    using Kind = PublicInterfaceErrorKind;
    if (!resource || interface.functions.size() > 65536)
    {
        return std::unexpected(PublicInterfaceError{Kind::ResourceLimit, "C++ global interface exceeds its limit"});
    }
    try
    {
        std::pmr::vector<SelectedCppExport> result(resource);
        result.reserve(interface.functions.size());
        for (const auto& function : interface.functions)
        {
            if (function.kind != PublicFunctionKind::Free && function.kind != PublicFunctionKind::StaticMethod)
            {
                return std::unexpected(PublicInterfaceError{Kind::InvalidMetadata,
                                                            "global C++ interface does not support instance methods",
                                                            function.function});
            }
            const std::string_view signature(function.canonicalSignature);
            const auto opening = signature.find('(');
            const auto path = signature.substr(0, opening);
            const auto separator = path.find_last_of(".:");
            if (opening == signature.npos || separator == path.npos)
            {
                return std::unexpected(PublicInterfaceError{
                    Kind::InvalidMetadata, "global C++ function identity is invalid", function.function});
            }
            auto remaining = path;
            while (!remaining.empty())
            {
                const auto end = remaining.find_first_of(".:");
                if (!isCppExportName(remaining.substr(0, end)))
                {
                    return std::unexpected(PublicInterfaceError{
                        Kind::InvalidMetadata,
                        "global C++ interface requires nonreserved C++ module, owner and function names",
                        function.function});
                }
                if (end == remaining.npos)
                {
                    break;
                }
                remaining.remove_prefix(end);
                static_cast<void>(pathByte(remaining));
                if (remaining.empty())
                {
                    return std::unexpected(PublicInterfaceError{
                        Kind::InvalidMetadata, "global C++ function identity is invalid", function.function});
                }
            }
            const auto scopeEnd = path[separator] == ':' ? separator - 1 : separator;
            result.push_back({&function, path.substr(separator + 1), path.substr(0, scopeEnd), path});
        }
        std::ranges::sort(result,
                          [](const auto& a, const auto& b)
                          {
                              const auto order = compareCppExportPaths(a.path, b.path);
                              return order != 0 ? order < 0
                                                : a.function->canonicalSignature < b.function->canonicalSignature;
                          });
        for (std::size_t index = 1; index < result.size(); ++index)
        {
            auto previous = result[index - 1].path;
            auto current = result[index].path;
            bool prefix = true;
            while (!previous.empty() && !current.empty())
            {
                if (pathByte(previous) != pathByte(current))
                {
                    prefix = false;
                    break;
                }
            }
            if (prefix && previous.empty() && !current.empty() && (current.front() == '.' || current.front() == ':'))
            {
                return std::unexpected(
                    PublicInterfaceError{Kind::InvalidMetadata,
                                         "global C++ function conflicts with a module or static-owner namespace",
                                         result[index].function->function});
            }
        }
        return result;
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(PublicInterfaceError{Kind::OutOfMemory, "C++ global interface allocation failed"});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(
            PublicInterfaceError{Kind::ResourceLimit, "C++ global interface exceeds storage limits"});
    }
    catch (const runtime::OperationFailure& failure)
    {
        return std::unexpected(publicInterfaceFailure(failure));
    }
    catch (...)
    {
        return std::unexpected(PublicInterfaceError{Kind::InternalFailure, "C++ global interface selection failed"});
    }
}

}
