#pragma once

#include "Runtime/StandardLibrary/TextFormat.h"
#include "Runtime/UnicodeCore.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

namespace litrity
{
struct PrintFieldSpec
{
    std::optional<runtime::stdlib::TextAlignment> alignment;
    std::uint32_t fill = ' ';
    runtime::stdlib::TextSign sign = runtime::stdlib::TextSign::NegativeOnly;
    bool signSpecified = false;
    bool alternate = false;
    bool zeroPad = false;
    std::uint64_t width = 0;
    std::optional<std::uint32_t> precision;
    char presentation = 0;
};

[[nodiscard]] inline std::optional<PrintFieldSpec> parsePrintFieldSpec(std::string_view text) noexcept
{
    PrintFieldSpec spec;
    if (text.empty())
    {
        return spec;
    }
    using runtime::stdlib::TextAlignment;
    using runtime::stdlib::TextSign;
    const auto alignment = [](char ch) -> std::optional<TextAlignment>
    {
        switch (ch)
        {
        case '<':
            return TextAlignment::Left;
        case '>':
            return TextAlignment::Right;
        case '^':
            return TextAlignment::Center;
        default:
            return std::nullopt;
        }
    };
    const auto fill = unicode::decodeUtf8(text, 0);
    if (!fill || fill->scalar == '{' || fill->scalar == '}')
    {
        return std::nullopt;
    }
    if (fill->width < text.size())
    {
        spec.alignment = alignment(text[fill->width]);
    }
    if (spec.alignment)
    {
        spec.fill = fill->scalar;
        text.remove_prefix(fill->width + 1);
    }
    else if ((spec.alignment = alignment(text.front())))
    {
        text.remove_prefix(1);
    }
    if (!text.empty() && (text.front() == '+' || text.front() == '-' || text.front() == ' '))
    {
        spec.signSpecified = true;
        switch (text.front())
        {
        case '+':
            spec.sign = TextSign::Always;
            break;
        case ' ':
            spec.sign = TextSign::Space;
            break;
        default:
            break;
        }
        text.remove_prefix(1);
    }
    if (text.starts_with('#'))
    {
        spec.alternate = true;
        text.remove_prefix(1);
    }
    if (text.starts_with('0'))
    {
        spec.zeroPad = true;
        text.remove_prefix(1);
    }
    const auto number = [&](auto& output)
    {
        if (text.empty())
        {
            return false;
        }
        const auto result = std::from_chars(text.data(), text.data() + text.size(), output);
        if (result.ec != std::errc{})
        {
            return false;
        }
        text.remove_prefix(static_cast<std::size_t>(result.ptr - text.data()));
        return true;
    };
    if (!text.empty() && text.front() >= '1' && text.front() <= '9' && !number(spec.width))
    {
        return std::nullopt;
    }
    if (text.starts_with('.'))
    {
        text.remove_prefix(1);
        if (!number(spec.precision.emplace()))
        {
            return std::nullopt;
        }
    }
    if (!text.empty())
    {
        if (text.size() != 1 || std::string_view("bdoxfegs").find(text.front()) == std::string_view::npos)
        {
            return std::nullopt;
        }
        spec.presentation = text.front();
    }
    return spec;
}
} // namespace litrity
