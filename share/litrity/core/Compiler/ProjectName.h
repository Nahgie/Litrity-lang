#pragma once

#include <algorithm>
#include <string_view>

namespace litrity
{
[[nodiscard]] inline bool validProjectName(std::string_view name) noexcept
{
    const auto alphanumeric = [](char ch)
    {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
    };
    return !name.empty() && alphanumeric(name.front()) &&
           std::ranges::all_of(name.substr(1),
                               [&](char ch)
                               {
                                   return alphanumeric(ch) || ch == '_' || ch == '-';
                               });
}
}
