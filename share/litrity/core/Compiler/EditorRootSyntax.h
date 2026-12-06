#pragma once

#include "Compiler/Ast.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <stop_token>
#include <tuple>
#include <type_traits>

namespace litrity
{

// An in-process copy of the first parsed module, before semantic annotation or
// import resolution. Its token text is owned by the containing lexical entry.
// No IDs need relocation because the destination AST is still empty.
class EditorRootSyntax
{
    template <typename Syntax> static auto tables(Syntax& ast)
    {
        return std::tie(ast.expressions_,
                        ast.statements_,
                        ast.blocks_,
                        ast.functions_,
                        ast.parameters_,
                        ast.arguments_,
                        ast.switchCases_,
                        ast.globals_,
                        ast.types_,
                        ast.enums_,
                        ast.enumMembers_,
                        ast.structs_,
                        ast.structFields_,
                        ast.structInitItems_,
                        ast.mapInitItems_,
                        ast.includes_,
                        ast.modulePathComponents_,
                        ast.nativeIncludes_,
                        ast.contextualFunctions_,
                        ast.functionAlternatives_);
    }

public:
    [[nodiscard]] explicit operator bool() const noexcept
    {
        return rows_ != nullptr;
    }

    [[nodiscard]] bool capture(const Ast& ast, std::size_t available, std::stop_token stop) noexcept
    {
        if (!ast.contextualYields_.empty() || stop.stop_requested())
        {
            // Yield alternatives own nested diagnostic strings.
            return false;
        }
        std::size_t size = 0;
        const auto fits = [&](const auto& table)
        {
            using Row = typename std::decay_t<decltype(table)>::value_type;
            static_assert(std::is_trivially_copyable_v<Row>);
            if (available - size < sizeof(std::uint32_t) ||
                table.size() > (available - size - sizeof(std::uint32_t)) / sizeof(Row))
            {
                return false;
            }
            size += sizeof(std::uint32_t) + table.size() * sizeof(Row);
            return true;
        };
        if (!std::apply(
                [&](const auto&... table)
                {
                    return (fits(table) && ...);
                },
                tables(ast)))
        {
            return false;
        }
        auto rows = std::unique_ptr<std::byte[]>(new (std::nothrow) std::byte[size]);
        if (!rows)
        {
            return false;
        }
        auto* cursor = rows.get();
        const auto save = [&](const auto& table)
        {
            const auto count = static_cast<std::uint32_t>(table.size());
            std::memcpy(cursor, &count, sizeof(count));
            cursor += sizeof(count);
            return chunks(table,
                          count,
                          stop,
                          [&](auto first, auto n)
                          {
                              const auto bytes = n * sizeof(table[first]);
                              std::memcpy(cursor, table.data() + first, bytes);
                              cursor += bytes;
                          });
        };
        if (!std::apply(
                [&](const auto&... table)
                {
                    return (save(table) && ...);
                },
                tables(ast)))
        {
            return false;
        }
        rows_ = std::move(rows);
        contextualWork_ = ast.contextualParseWork_;
        return true;
    }

    void restore(Ast& ast, std::stop_token stop) const
    {
        const auto* cursor = rows_.get();
        const auto load = [&](auto& table)
        {
            std::uint32_t count;
            std::memcpy(&count, cursor, sizeof(count));
            cursor += sizeof(count);
            table.reserve(count);
            return chunks(table,
                          count,
                          stop,
                          [&](auto first, auto n)
                          {
                              table.resize(first + n);
                              const auto bytes = n * sizeof(table[first]);
                              std::memcpy(table.data() + first, cursor, bytes);
                              cursor += bytes;
                          });
        };
        std::apply(
            [&](auto&... table)
            {
                return (load(table) && ...);
            },
            tables(ast));
        ast.contextualParseWork_ = contextualWork_;
    }

private:
    template <typename Table, typename Copy>
    static bool chunks(const Table&, std::size_t count, std::stop_token stop, Copy copy)
    {
        constexpr auto batch = std::max<std::size_t>(1, 4096 / sizeof(typename Table::value_type));
        for (std::size_t first = 0; first < count; first += batch)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            copy(first, std::min(batch, count - first));
        }
        return !stop.stop_requested();
    }

    std::unique_ptr<std::byte[]> rows_;
    std::uint64_t contextualWork_ = 0;
};

}
