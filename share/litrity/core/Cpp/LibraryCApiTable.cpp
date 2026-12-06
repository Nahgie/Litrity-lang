#include "Cpp/LibraryCApiTable.h"
#include "Cpp/CppExports.h"
#include "Cpp/LibraryTypes.h"

#include <algorithm>
#include <array>
#include <span>

namespace litrity::cpp_detail
{
namespace
{
void emitMember(LibraryText& header, std::string_view name)
{
    // The direct symbol encoder already escapes underscores and a leading Z.
    // These unqualified names additionally coincide with a C keyword or common
    // C header macros, including those from stddef.h in the generated header.
    constexpr std::array<std::string_view, 11> reserved{"restrict",
                                                        "offsetof",
                                                        "assert",
                                                        "errno",
                                                        "stdin",
                                                        "stdout",
                                                        "stderr",
                                                        "setjmp",
                                                        "complex",
                                                        "imaginary",
                                                        "noreturn"};
    const bool upper = std::ranges::all_of(name,
                                           [](char ch)
                                           {
                                               return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
                                           });
    if (upper || std::ranges::find(reserved, name) != reserved.end())
    {
        header.append("Zmember");
    }
    header.append(name);
}
}

void LibraryCApiTable::add(const SelectedCppExport& item,
                           std::string_view symbol,
                           std::string_view localLeaf,
                           std::string_view parameters)
{
    const auto scopeSize = item.scope.empty() ? prefix_.size() : symbol.size() - localLeaf.size() - 1;
    entries_.emplace_back(symbol, parameters, scopeSize, entries_.get_allocator().resource());
}

void LibraryCApiTable::emit(LibraryText& header)
{
    std::ranges::sort(entries_,
                      [](const Entry& left, const Entry& right)
                      {
                          return left.scope() == right.scope() ? left.leaf() < right.leaf()
                                                               : left.scope() < right.scope();
                      });
    std::span<const Entry> remaining(entries_);
    while (!remaining.empty())
    {
        const auto scope = remaining.front().scope();
        const auto end = std::ranges::find_if(remaining,
                                              [scope](const Entry& entry)
                                              {
                                                  return entry.scope() != scope;
                                              });
        const std::span<const Entry> group(remaining.begin(), end);
        // A component never contains an unescaped path separator. Only a
        // direct leaf in this scope can own either preferred table name.
        std::pmr::string stem(scope, entries_.get_allocator().resource());
        if (scope == prefix_ || std::ranges::any_of(group,
                                                    [](const Entry& entry)
                                                    {
                                                        return entry.leaf() == "calls" || entry.leaf() == "functions";
                                                    }))
        {
            stem.insert(prefix_.size(), "_short");
        }
        header.append("typedef struct ").append(stem).append("_functions\n{\n");
        for (const auto& entry : group)
        {
            header.append("    ").append(prefix_).append("_status (*");
            emitMember(header, entry.leaf());
            header.append(")(").append(entry.parameters).append(");\n");
        }
        header.append("} ")
            .append(stem)
            .append("_functions;\n\nstatic inline const ")
            .append(stem)
            .append("_functions* ")
            .append(stem)
            .append("_calls(void)\n{\n    static const ")
            .append(stem)
            .append("_functions table =\n    {\n");
        for (const auto& entry : group)
        {
            header.append("        &").append(entry.symbol).append(",\n");
        }
        header.append("    };\n    return &table;\n}\n\n");
        remaining = remaining.subspan(group.size());
    }
}
}
