#include "Compiler/StringLiteral.h"
#include "Runtime/UnicodeCore.h"

#include <array>
#include <cstring>

namespace litrity
{
namespace
{

constexpr char kInvalidEscape = static_cast<char>(0xff);
constexpr auto kSimpleEscapes = []
{
    std::array<char, 256> values;
    values.fill(kInvalidEscape);
    values['a'] = '\a';
    values['b'] = '\b';
    values['f'] = '\f';
    values['n'] = '\n';
    values['r'] = '\r';
    values['t'] = '\t';
    values['v'] = '\v';
    values['\\'] = '\\';
    values['\''] = '\'';
    values['"'] = '"';
    values['?'] = '?';
    values['0'] = '\0';
    return values;
}();

// The destination has room for the entire body. Each escape emits at least one byte
// and never more than it consumes, so zero can signal an invalid escaped body.
[[nodiscard]] std::size_t writeEscapedLiteral(std::string_view content, std::size_t firstEscape, char* output) noexcept
{
    std::size_t written = firstEscape;
    if (firstEscape != 0)
    {
        std::memcpy(output, content.data(), firstEscape);
    }
    auto index = firstEscape;
    while (index < content.size())
    {
        if (++index == content.size())
        {
            return 0;
        }

        const char escape = content[index];
        if (escape != 'u')
        {
            const char replacement = kSimpleEscapes[static_cast<unsigned char>(escape)];
            if (replacement == kInvalidEscape)
            {
                return 0;
            }
            output[written++] = replacement;
        }
        else
        {
            if (++index >= content.size() || content[index] != '{')
            {
                return 0;
            }

            constexpr std::uint32_t kMaximumScalar = 0x10FFFFU;
            std::uint32_t value = 0;
            const auto firstDigit = ++index;
            for (; index < content.size() && content[index] != '}'; ++index)
            {
                const char digit = content[index];
                std::uint32_t numeric = 0;
                if (digit >= '0' && digit <= '9')
                {
                    numeric = digit - '0';
                }
                else if (digit >= 'A' && digit <= 'F')
                {
                    numeric = digit - 'A' + 10U;
                }
                else if (digit >= 'a' && digit <= 'f')
                {
                    numeric = digit - 'a' + 10U;
                }
                else
                {
                    return 0;
                }

                if (value > kMaximumScalar / 16U)
                {
                    return 0;
                }
                value = value * 16U + numeric;
            }

            if (index == content.size() || index == firstDigit ||
                !unicode::emitUtf8Scalar(value, [&](char byte) noexcept { output[written++] = byte; }))
            {
                return 0;
            }
        }
        ++index;

        // Copy short spans inline. After four ordinary bytes, search the rest of
        // this span once and copy it as a block.
        for (unsigned plain = 0; index < content.size() && content[index] != '\\'; ++plain)
        {
            if (plain == 4)
            {
                const auto tail = content.substr(index);
                const auto span = tail.substr(0, tail.find('\\'));
                std::memcpy(output + written, span.data(), span.size());
                written += span.size();
                index += span.size();
                break;
            }
            output[written++] = content[index++];
        }
    }

    return written;
}

template <class Result>
std::optional<Result> readLiteral(std::string_view text, TokenKind kind)
{
    const auto body = stringLiteralContents(text, kind);
    if (!body)
    {
        return std::nullopt;
    }

    const std::string_view content = *body;
    const auto firstEscape = kind == TokenKind::RawStringLiteral ? content.npos : content.find('\\');
    if (firstEscape == std::string_view::npos)
    {
        return std::optional<Result>(std::in_place, content);
    }

    std::string decoded;
    decoded.resize_and_overwrite(content.size(),
                                 [content, firstEscape](char* output, std::size_t) noexcept
                                 {
                                     return writeEscapedLiteral(content, firstEscape, output);
                                 });
    if (decoded.empty())
    {
        return std::nullopt;
    }
    return std::optional<Result>(std::in_place, std::move(decoded));
}

} // namespace

std::string_view DecodedStringLiteral::view() const& noexcept
{
    if (const auto* decoded = std::get_if<std::string>(&bytes_))
    {
        return *decoded;
    }
    return std::get<std::string_view>(bytes_);
}

std::string DecodedStringLiteral::takeString() &&
{
    if (auto* decoded = std::get_if<std::string>(&bytes_))
    {
        return std::move(*decoded);
    }
    return std::string(std::get<std::string_view>(bytes_));
}

std::optional<std::string_view> stringLiteralContents(std::string_view text, TokenKind kind) noexcept
{
    if (kind == TokenKind::RawStringLiteral)
    {
        if (text.empty() || text.front() != 'r')
        {
            return std::nullopt;
        }
        const std::size_t quote = text.find('"');
        if (quote == std::string_view::npos)
        {
            return std::nullopt;
        }
        const std::size_t delimiterCount = quote - 1;
        if (text.size() - quote - 1 <= delimiterCount)
        {
            return std::nullopt;
        }
        const std::size_t closingQuote = text.size() - delimiterCount - 1;
        if (text[closingQuote] != '"')
        {
            return std::nullopt;
        }

        return text.substr(quote + 1, closingQuote - quote - 1);
    }

    if (text.size() < 2 || text.front() != '"' || text.back() != '"')
    {
        return std::nullopt;
    }

    return text.substr(1, text.size() - 2);
}

std::optional<DecodedStringLiteral> readStringLiteral(std::string_view text, TokenKind kind)
{
    return readLiteral<DecodedStringLiteral>(text, kind);
}

std::optional<std::string> decodeStringLiteral(std::string_view text, TokenKind kind)
{
    return readLiteral<std::string>(text, kind);
}

} // namespace litrity
