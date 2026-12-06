#pragma once

#include <cstddef>
#include <memory_resource>
#include <string>
#include <string_view>
#include <vector>

namespace litrity::cpp_detail
{
class LibraryText;
struct SelectedCppExport;

class LibraryCApiTable
{
public:
    LibraryCApiTable(std::string_view prefix, std::pmr::memory_resource* resource)
        : prefix_(prefix)
        , entries_(resource)
    {
    }

    void add(const SelectedCppExport& item,
             std::string_view symbol,
             std::string_view localLeaf,
             std::string_view parameters);
    void emit(LibraryText& header);

private:
    struct Entry
    {
        Entry(std::string_view symbol,
              std::string_view parameters,
              std::size_t scopeSize,
              std::pmr::memory_resource* resource)
            : symbol(symbol, resource)
            , parameters(parameters, resource)
            , scopeSize(scopeSize)
        {
        }

        std::pmr::string symbol;
        std::pmr::string parameters;
        std::size_t scopeSize;

        [[nodiscard]] std::string_view scope() const noexcept
        {
            return std::string_view(symbol).substr(0, scopeSize);
        }

        [[nodiscard]] std::string_view leaf() const noexcept
        {
            return std::string_view(symbol).substr(scopeSize + 1);
        }
    };

    // The prefix belongs to the enclosing emitter. Symbols and parameter lists
    // are temporary there, so this plan owns them until all prototypes exist.
    std::string_view prefix_;
    std::pmr::vector<Entry> entries_;
};
}
