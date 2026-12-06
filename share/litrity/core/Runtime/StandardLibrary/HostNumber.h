#pragma once

#include "Runtime/StandardLibrary/HostLocale.h"
#include "Runtime/StandardLibrary/NumericText.h"

#include <array>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <iterator>
#include <limits>
#include <sstream>

namespace litrity::runtime::stdlib
{
namespace host_number_detail
{
[[nodiscard]] inline bool appendWide(std::wstring_view value, std::pmr::string& output)
{
    try
    {
        const auto utf8 = std::filesystem::path(value).string<char8_t, std::char_traits<char8_t>>(
            std::pmr::polymorphic_allocator<char8_t>(output.get_allocator().resource()));
        output.append(utf8.begin(), utf8.end());
        return true;
    }
    catch (const std::filesystem::filesystem_error&)
    {
        return false;
    }
}
}

template <class Checkpoint>
[[nodiscard]] bool tryFormatNumberLocale(
    double value, std::uint32_t precision, std::string_view localeName, std::pmr::string& output, Checkpoint checkpoint)
{
    auto* memory = output.get_allocator().resource();
    checkpoint(localeName.size());
    if (!std::isfinite(value))
    {
        return false;
    }
    const auto locale = tryHostLocale(localeName, memory);
    if (!locale)
    {
        return false;
    }
    const auto plan = decimalText(value, precision, false);
    auto numeric = text_detail::create(decimalTextSize(plan),
                                       memory,
                                       [&](std::span<char> target)
                                       {
                                           decimalTextTo(target, plan, checkpoint);
                                       });
    if (*locale == std::locale::classic())
    {
        output = std::move(numeric);
        return true;
    }
    const auto& punctuation = std::use_facet<std::numpunct<wchar_t>>(*locale);
    const auto grouping = punctuation.grouping();
    const std::size_t first = numeric.front() == '-' ? 1 : 0;
    const auto end = numeric.size() - (precision == 0 ? 0 : static_cast<std::size_t>(precision) + 1);
    // A finite binary64 magnitude has at most 309 integer digits. Mark boundaries from the right.
    std::array<bool, 310> boundary{};
    auto position = end - first;
    std::size_t group = 0;
    bool separated = false;
    while (!grouping.empty())
    {
        const auto count = static_cast<unsigned char>(grouping[group]);
        if (count == 0 || count >= static_cast<unsigned char>(std::numeric_limits<char>::max()) || position <= count)
        {
            break;
        }
        position -= count;
        boundary[position] = true;
        separated = true;
        if (group + 1 < grouping.size())
        {
            ++group;
        }
    }
    const auto point = punctuation.decimal_point();
    if (!separated && (precision == 0 || (point > 0 && point <= 127)))
    {
        if (precision != 0)
        {
            numeric[end] = static_cast<char>(point);
        }
        output = std::move(numeric);
        return true;
    }
    std::pmr::string separator(memory);
    const auto thousands = punctuation.thousands_sep();
    if (separated && !host_number_detail::appendWide({&thousands, 1}, separator))
    {
        return false;
    }
    std::pmr::string prepared(memory);
    prepared.reserve(numeric.size());
    prepared.append(numeric.data(), first);
    for (auto index = first; index < end; ++index)
    {
        if (boundary[index - first])
        {
            prepared.append(separator);
        }
        prepared.push_back(numeric[index]);
    }
    if (precision != 0)
    {
        if (!host_number_detail::appendWide({&point, 1}, prepared))
        {
            return false;
        }
        checkpoint(precision);
        prepared.append(numeric, end + 1, precision);
    }
    checkpoint(prepared.size());
    output = std::move(prepared);
    return true;
}

template <class Checkpoint>
[[nodiscard]] bool tryFormatMoneyLocale(std::int64_t minorUnits,
                                        bool international,
                                        std::string_view localeName,
                                        std::pmr::string& output,
                                        Checkpoint checkpoint)
{
    auto* memory = output.get_allocator().resource();
    checkpoint(localeName.size());
    const auto locale = tryHostLocale(localeName, memory);
    if (!locale || *locale == std::locale::classic())
    {
        return false;
    }
    const auto symbol = international ? std::use_facet<std::moneypunct<wchar_t, true>>(*locale).curr_symbol()
                                      : std::use_facet<std::moneypunct<wchar_t, false>>(*locale).curr_symbol();
    if (symbol.empty())
    {
        return false;
    }
    std::array<char, 21> ascii{};
    const auto encoded = std::to_chars(ascii.data(), ascii.data() + ascii.size(), minorUnits);
    const std::wstring digits(ascii.data(), encoded.ptr);
    using NameStream =
        std::basic_ostringstream<wchar_t, std::char_traits<wchar_t>, std::pmr::polymorphic_allocator<wchar_t>>;
    NameStream stream(std::ios::out, std::pmr::polymorphic_allocator<wchar_t>(memory));
    stream.exceptions(std::ios::badbit);
    stream.imbue(*locale);
    stream.setf(std::ios::showbase);
    const auto& facet = std::use_facet<std::money_put<wchar_t>>(*locale);
    if (facet.put(std::ostreambuf_iterator<wchar_t>(stream), international, stream, L' ', digits).failed() ||
        stream.view().empty())
    {
        return false;
    }
    std::pmr::string prepared(memory);
    if (!host_number_detail::appendWide(stream.view(), prepared))
    {
        return false;
    }
    checkpoint(prepared.size());
    output = std::move(prepared);
    return true;
}
}
