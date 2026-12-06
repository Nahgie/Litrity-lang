#pragma once

#include <cstdint>
#include <filesystem>
#include <locale>
#include <memory_resource>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace litrity::runtime::stdlib
{
[[nodiscard]] inline std::optional<std::locale> tryHostLocale(std::string_view name, std::pmr::memory_resource* memory)
{
    if (name == "C")
    {
        return std::locale::classic();
    }
    if (name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.@") != name.npos)
    {
        return std::nullopt;
    }
    const std::pmr::string terminated(name, memory);
    try
    {
        return std::locale(terminated.c_str());
    }
    catch (const std::runtime_error&)
    {
        return std::nullopt;
    }
}

template <class Checkpoint>
[[nodiscard]] bool tryCompareLocale(std::string_view left,
                                    std::string_view right,
                                    std::string_view localeName,
                                    std::int32_t& output,
                                    std::pmr::memory_resource* memory,
                                    Checkpoint checkpoint)
{
    checkpoint(localeName.size());
    checkpoint(left.size());
    checkpoint(right.size());
    if (left.find('\0') != left.npos || right.find('\0') != right.npos)
    {
        return false;
    }
    const auto selected = tryHostLocale(localeName, memory);
    if (!selected)
    {
        return false;
    }
    int comparison = 0;
    if (*selected == std::locale::classic())
    {
        comparison = left.compare(right);
    }
    else
    {
        const auto toWide = [&](std::string_view text)
        {
            const std::pmr::u8string bytes(text.begin(), text.end(), memory);
            return std::filesystem::path(bytes).string<wchar_t, std::char_traits<wchar_t>>(
                std::pmr::polymorphic_allocator<wchar_t>(memory));
        };
        try
        {
            const auto first = toWide(left);
            const auto second = toWide(right);
            comparison = std::use_facet<std::collate<wchar_t>>(*selected).compare(
                first.data(), first.data() + first.size(), second.data(), second.data() + second.size());
        }
        catch (const std::filesystem::filesystem_error&)
        {
            return false;
        }
    }
    checkpoint(1);
    output = comparison < 0 ? -1 : comparison > 0 ? 1 : 0;
    return true;
}
}
