#pragma once

#include "Runtime/StandardLibrary/NumericText.h"

namespace litrity::runtime::stdlib
{
enum class TextAlignment : std::uint32_t
{
    Left,
    Right,
    Center,
};

enum class TextSign : std::uint32_t
{
    NegativeOnly,
    Always,
    Space,
};

enum class DecimalFormat : std::uint32_t
{
    Fixed,
    Scientific,
    General,
};

struct NumberStyle
{
    std::uint64_t width = 0;
    TextAlignment alignment = TextAlignment::Right;
    std::uint32_t fill = 0x20;
    TextSign sign = TextSign::NegativeOnly;
    bool alternate = false;
    bool zeroPad = false;
};

struct TextFormatLayout
{
    std::array<char, 4> fill{};
    std::size_t fillBytes = 0;
    std::size_t leftBytes = 0;
    std::size_t rightBytes = 0;
    std::size_t zeros = 0;
    std::size_t bodyBytes = 0;
    std::size_t bytes = 0;
    char sign = 0;
    std::string_view prefix;
};

struct ShortFormatPlan
{
    NumericText text;
    TextFormatLayout layout;
    std::size_t offset = 0;
    std::size_t point = 0;
    bool insertPoint = false;
};

struct DecimalFormatPlan
{
    DecimalText text;
    TextFormatLayout layout;
    std::uint64_t fractional = 0;
    bool point = false;
};

struct StringFormatPlan
{
    TextFormatLayout layout;
    std::size_t inputBytes = 0;
};

namespace text_format_detail
{
[[nodiscard]] inline bool validStyle(const NumberStyle& style) noexcept
{
    return style.alignment <= TextAlignment::Center && style.sign <= TextSign::Space && unicode::isScalar(style.fill) &&
           (!style.zeroPad || (style.alignment == TextAlignment::Right && style.fill == 0x20));
}

// The standard library has no fixed-buffer Unicode-scalar encoder. This small
// boundary writes only the 1..4 initialized UTF-8 bytes of a checked scalar.
inline void encodeFill(TextFormatLayout& layout, std::uint32_t value) noexcept
{
    if (value <= 0x7F)
    {
        layout.fill[0] = static_cast<char>(value);
        layout.fillBytes = 1;
    }
    else if (value <= 0x7FF)
    {
        layout.fill[0] = static_cast<char>(0xC0U | (value >> 6U));
        layout.fill[1] = static_cast<char>(0x80U | (value & 0x3FU));
        layout.fillBytes = 2;
    }
    else if (value <= 0xFFFF)
    {
        layout.fill[0] = static_cast<char>(0xE0U | (value >> 12U));
        layout.fill[1] = static_cast<char>(0x80U | ((value >> 6U) & 0x3FU));
        layout.fill[2] = static_cast<char>(0x80U | (value & 0x3FU));
        layout.fillBytes = 3;
    }
    else
    {
        layout.fill[0] = static_cast<char>(0xF0U | (value >> 18U));
        layout.fill[1] = static_cast<char>(0x80U | ((value >> 12U) & 0x3FU));
        layout.fill[2] = static_cast<char>(0x80U | ((value >> 6U) & 0x3FU));
        layout.fill[3] = static_cast<char>(0x80U | (value & 0x3FU));
        layout.fillBytes = 4;
    }
}

[[nodiscard]] inline TextFormatLayout layout(std::size_t bodyBytes,
                                             std::uint64_t bodyScalars,
                                             const NumberStyle& style,
                                             char sign = 0,
                                             std::string_view prefix = {},
                                             bool special = false)
{
    TextFormatLayout result;
    result.bodyBytes = bodyBytes;
    result.sign = sign;
    result.prefix = prefix;
    encodeFill(result, style.fill);
    const auto signBytes = sign == 0 ? std::size_t{0} : std::size_t{1};
    const auto head = text_detail::addSize(signBytes, prefix.size());
    const auto content = text_detail::addSize(head, bodyBytes);
    const auto scalars = text_detail::addSize(head, static_cast<std::size_t>(bodyScalars));
    const auto padding = style.width > scalars ? style.width - scalars : 0;
    if (style.zeroPad && !special)
    {
        result.zeros = repeatedTextSize(1, padding);
    }
    else
    {
        const auto left = style.alignment == TextAlignment::Left    ? 0
                          : style.alignment == TextAlignment::Right ? padding
                                                                    : padding / 2;
        result.leftBytes = repeatedTextSize(result.fillBytes, left);
        result.rightBytes = repeatedTextSize(result.fillBytes, padding - left);
    }
    result.bytes = text_detail::addSize(text_detail::addSize(content, result.zeros),
                                        text_detail::addSize(result.leftBytes, result.rightBytes));
    return result;
}

[[nodiscard]] inline char sign(bool negative, TextSign style) noexcept
{
    return negative ? '-' : style == TextSign::Always ? '+' : style == TextSign::Space ? ' ' : '\0';
}

template <class Checkpoint> void zeros(std::span<char> destination, Checkpoint checkpoint)
{
    std::size_t position = 0;
    while (position < destination.size())
    {
        const auto count = std::min(text_detail::kWorkChunk, destination.size() - position);
        checkpoint(static_cast<std::uint64_t>(count));
        std::fill_n(destination.data() + position, count, '0');
        position += count;
    }
}

template <class Writer, class Checkpoint>
void write(std::span<char> destination, const TextFormatLayout& plan, Writer writer, Checkpoint checkpoint)
{
    const auto fill = std::string_view(plan.fill.data(), plan.fillBytes);
    repeatTextTo(destination.first(plan.leftBytes), fill, checkpoint);
    std::size_t position = plan.leftBytes;
    if (plan.sign != 0)
    {
        checkpoint(1);
        destination[position++] = plan.sign;
    }
    text_detail::copy(destination.subspan(position, plan.prefix.size()), plan.prefix, checkpoint);
    position += plan.prefix.size();
    zeros(destination.subspan(position, plan.zeros), checkpoint);
    position += plan.zeros;
    writer(destination.subspan(position, plan.bodyBytes));
    position += plan.bodyBytes;
    repeatTextTo(destination.subspan(position, plan.rightBytes), fill, checkpoint);
}
} // namespace text_format_detail

[[nodiscard]] inline std::size_t zeroPaddedIntegerSize(const NumericText& number, std::uint64_t width)
{
    return repeatedTextSize(1, std::max<std::uint64_t>(width, number.length));
}

// The conversion supplies the sign and at least one digit. Padding belongs between them.
template <class Checkpoint>
void writeZeroPaddedInteger(std::span<char> target, const NumericText& number, Checkpoint checkpoint)
{
    auto digits = number.view();
    const auto padding = target.size() - digits.size();
    if (digits.front() == '-')
    {
        checkpoint(1);
        target.front() = '-';
        target = target.subspan(1);
        digits.remove_prefix(1);
    }
    text_format_detail::zeros(target.first(padding), checkpoint);
    text_detail::copy(target.subspan(padding), digits, checkpoint);
}

template <class Integer>
[[nodiscard]] std::expected<ShortFormatPlan, ParseError>
planIntegerFormat(Integer value, std::uint32_t radix, const NumberStyle& style)
{
    if (!text_format_detail::validStyle(style) || (style.alternate && radix != 2 && radix != 8 && radix != 16))
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    const auto converted = integerText(value, radix);
    if (!converted)
    {
        return std::unexpected(converted.error());
    }
    ShortFormatPlan result;
    result.text = *converted;
    const bool negative = result.text.bytes[0] == '-';
    result.offset = negative ? 1 : 0;
    const auto prefix = !style.alternate ? std::string_view{}
                        : radix == 2     ? std::string_view{"0b"}
                        : radix == 8     ? std::string_view{"0o"}
                                         : std::string_view{"0x"};
    const auto body = result.text.length - result.offset;
    result.layout =
        text_format_detail::layout(body, body, style, text_format_detail::sign(negative, style.sign), prefix);
    return result;
}

template <class Float>
[[nodiscard]] std::expected<ShortFormatPlan, ParseError> planHexFormat(Float value, const NumberStyle& style)
{
    if (!text_format_detail::validStyle(style))
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    ShortFormatPlan result;
    result.text = hexadecimalText(value);
    const bool negative = result.text.bytes[0] == '-';
    result.offset = negative ? 1 : 0;
    const auto raw = result.text.view().substr(result.offset);
    const bool special = raw == "nan" || raw == "inf";
    if (!special)
    {
        result.offset += 2;
        result.point = result.text.view().find('p') - result.offset;
        result.insertPoint = style.alternate && raw.find('.') == std::string_view::npos;
    }
    const auto body = text_detail::addSize(result.text.length - result.offset, result.insertPoint ? 1 : 0);
    result.layout = text_format_detail::layout(body,
                                               body,
                                               style,
                                               text_format_detail::sign(negative, style.sign),
                                               special ? std::string_view{} : std::string_view{"0x"},
                                               special);
    return result;
}

template <class Float>
[[nodiscard]] std::expected<DecimalFormatPlan, ParseError>
planDecimalFormat(Float value, std::uint32_t precision, DecimalFormat format, const NumberStyle& style)
{
    if (!text_format_detail::validStyle(style) || format > DecimalFormat::General)
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    DecimalFormatPlan result;
    if (format == DecimalFormat::General)
    {
        result.text = generalText(value, precision);
        if (style.alternate)
        {
            const auto significant = std::max(precision, std::uint32_t{1});
            result.fractional =
                result.text.scientific
                    ? static_cast<std::uint64_t>(significant) - 1
                    : static_cast<std::uint64_t>(
                          std::max(static_cast<std::int64_t>(significant) - result.text.exponent - 1, std::int64_t{0}));
        }
        else
        {
            result.fractional = result.text.precision;
        }
    }
    else
    {
        result.text = decimalText(value, precision, format == DecimalFormat::Scientific);
        result.fractional = precision;
    }
    const bool special = !result.text.special.empty();
    bool negative = result.text.negative;
    std::size_t body = 0;
    if (special)
    {
        negative = result.text.special.front() == '-';
        if (negative)
        {
            result.text.special.remove_prefix(1);
        }
        body = result.text.special.size();
    }
    else
    {
        result.point = style.alternate || result.fractional != 0;
        body = result.text.scientific ? 1 : static_cast<std::size_t>(std::max(result.text.exponent + 1, 1));
        body = text_detail::addSize(body, result.point ? 1 : 0);
        body = text_detail::addSize(body, repeatedTextSize(1, result.fractional));
        if (result.text.scientific)
        {
            const auto exponent = result.text.exponent < 0 ? -result.text.exponent : result.text.exponent;
            body = text_detail::addSize(body, exponent >= 100 ? 5 : 4);
        }
    }
    result.layout =
        text_format_detail::layout(body, body, style, text_format_detail::sign(negative, style.sign), {}, special);
    return result;
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<StringFormatPlan, ParseError> planStringFormat(std::string_view input,
                                                                           std::uint64_t maximumScalars,
                                                                           std::uint64_t width,
                                                                           TextAlignment alignment,
                                                                           std::uint32_t fill,
                                                                           Checkpoint checkpoint = {},
                                                                           bool validatedInput = false)
{
    const NumberStyle style{.width = width, .alignment = alignment, .fill = fill};
    if (!text_format_detail::validStyle(style))
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    StringFormatPlan result;
    // Every scalar consumes at least one byte; this proves the already-valid
    // language string is unchanged without a redundant Unicode traversal.
    if (validatedInput && width == 0 && maximumScalars >= input.size())
    {
        result.inputBytes = input.size();
        result.layout = text_format_detail::layout(input.size(), 0, style);
        return result;
    }
    std::uint64_t count = 0;
    std::size_t charged = 0;
    while (result.inputBytes < input.size() && count < maximumScalars)
    {
        const auto scalar = unicode::decodeUtf8(input, result.inputBytes);
        if (!scalar)
        {
            return std::unexpected(ParseError::InvalidText);
        }
        result.inputBytes += scalar->width;
        ++count;
        if (result.inputBytes - charged >= 256)
        {
            checkpoint(static_cast<std::uint64_t>(result.inputBytes - charged));
            charged = result.inputBytes;
        }
    }
    checkpoint(static_cast<std::uint64_t>(result.inputBytes - charged));
    result.layout = text_format_detail::layout(result.inputBytes, count, style);
    return result;
}

template <class Checkpoint = UnmeteredWork>
void formattedTextTo(std::span<char> destination, const ShortFormatPlan& plan, Checkpoint checkpoint = {})
{
    text_format_detail::write(
        destination,
        plan.layout,
        [&](std::span<char> target)
        {
            const auto input = plan.text.view().substr(plan.offset);
            if (!plan.insertPoint)
            {
                text_detail::copy(target, input, checkpoint);
                return;
            }
            text_detail::copy(target.first(plan.point), input.substr(0, plan.point), checkpoint);
            checkpoint(1);
            target[plan.point] = '.';
            text_detail::copy(target.subspan(plan.point + 1), input.substr(plan.point), checkpoint);
        },
        checkpoint);
}

template <class Checkpoint = UnmeteredWork>
void formattedTextTo(std::span<char> destination, const DecimalFormatPlan& plan, Checkpoint checkpoint = {})
{
    text_format_detail::write(
        destination,
        plan.layout,
        [&](std::span<char> target)
        {
            const auto& value = plan.text;
            if (!value.special.empty())
            {
                text_detail::copy(target, value.special, checkpoint);
                return;
            }
            std::size_t position = 0;
            const auto zeros = [&](std::size_t count)
            {
                text_format_detail::zeros(target.subspan(position, count), checkpoint);
                position += count;
            };
            const auto digits = [&](std::int64_t first, std::size_t count)
            {
                if (first < 0)
                {
                    const auto leading = std::min(count, static_cast<std::size_t>(-first));
                    zeros(leading);
                    count -= leading;
                    first += static_cast<std::int64_t>(leading);
                }
                if (first >= 0 && static_cast<std::uint64_t>(first) < value.length)
                {
                    const auto start = static_cast<std::size_t>(first);
                    const auto available = std::min(count, value.length - start);
                    text_detail::copy(target.subspan(position, available),
                                      std::string_view(value.digits.data() + start, available),
                                      checkpoint);
                    position += available;
                    count -= available;
                }
                zeros(count);
            };
            if (!value.scientific && value.exponent < 0)
            {
                zeros(1);
            }
            else
            {
                digits(0, value.scientific ? 1 : static_cast<std::size_t>(std::max(value.exponent + 1, 1)));
            }
            if (plan.point)
            {
                checkpoint(1);
                target[position++] = '.';
                digits(value.scientific ? 1 : value.exponent + 1, static_cast<std::size_t>(plan.fractional));
            }
            if (value.scientific)
            {
                const auto exponent = static_cast<std::uint32_t>(value.exponent < 0 ? -value.exponent : value.exponent);
                checkpoint(exponent >= 100 ? 5 : 4);
                target[position++] = 'e';
                target[position++] = value.exponent < 0 ? '-' : '+';
                if (exponent >= 100)
                {
                    target[position++] = static_cast<char>('0' + exponent / 100);
                }
                target[position++] = static_cast<char>('0' + exponent / 10 % 10);
                target[position] = static_cast<char>('0' + exponent % 10);
            }
        },
        checkpoint);
}

template <class Checkpoint = UnmeteredWork>
void formattedTextTo(std::span<char> destination,
                     const StringFormatPlan& plan,
                     std::string_view input,
                     Checkpoint checkpoint = {})
{
    text_format_detail::write(
        destination,
        plan.layout,
        [&](std::span<char> target)
        {
            text_detail::copy(target, input.substr(0, plan.inputBytes), checkpoint);
        },
        checkpoint);
}
} // namespace litrity::runtime::stdlib
