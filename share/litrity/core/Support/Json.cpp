#include "Support/Json.h"
#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <cstdint>
#include <charconv>
#include <limits>
#include <new>
#include <stdexcept>

namespace litrity
{
namespace
{
std::size_t plainTextEnd(std::string_view input, std::size_t offset) noexcept
{
    while (offset != input.size())
    {
        const auto count =
            std::min(input.size() - offset, static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()));
        const auto begin = input.data() + offset;
        const auto end = begin + count;

        const auto found = std::find_if(begin,
                                        end,
                                        [](char character)
                                        {
                                            return static_cast<std::uint8_t>(character) < 0x20 || character == '"' ||
                                                   character == '\\';
                                        });
        offset += static_cast<std::size_t>(found - begin);
        if (found != end)
        {
            return offset;
        }
    }

    return offset;
}
}

struct JsonParser
{
    JsonDocument document;
    JsonLimits limits;
    std::size_t offset = 0;
    JsonError error = JsonError::Invalid;

    void space() noexcept
    {
        while (offset < document.input_.size())
        {
            switch (document.input_[offset])
            {
            case ' ':
            case '\t':
            case '\r':
            case '\n':
                ++offset;
                break;
            default:
                return;
            }
        }
    }

    bool take(char value) noexcept
    {
        if (offset >= document.input_.size() || document.input_[offset] != value)
        {
            return false;
        }
        ++offset;
        return true;
    }

    bool hex(std::uint32_t& value) noexcept
    {
        value = 0;
        for (std::uint32_t index = 0; index != 4; ++index)
        {
            if (offset == document.input_.size())
            {
                return false;
            }
            const char digit = document.input_[offset++];
            value <<= 4;
            if (digit >= '0' && digit <= '9')
            {
                value |= static_cast<std::uint32_t>(digit - '0');
            }
            else if (digit >= 'a' && digit <= 'f')
            {
                value |= static_cast<std::uint32_t>(digit - 'a' + 10);
            }
            else if (digit >= 'A' && digit <= 'F')
            {
                value |= static_cast<std::uint32_t>(digit - 'A' + 10);
            }
            else
            {
                return false;
            }
        }
        return true;
    }

    bool text(JsonId id)
    {
        if (!take('"'))
        {
            return false;
        }
        const auto begin = offset;
        offset = plainTextEnd(document.input_, offset);
        if (offset == document.input_.size())
        {
            return false;
        }
        if (document.input_[offset] == '"')
        {
            auto& node = document.nodes_[id];
            node.borrowedString = true;
            node.textBegin = static_cast<std::uint32_t>(begin);
            node.textSize = static_cast<std::uint32_t>(offset - begin);
            ++offset;
            return true;
        }
        if (document.input_[offset] != '\\')
        {
            return false;
        }
        const auto decodedBegin = static_cast<std::uint32_t>(document.strings_.size());
        if (offset != begin)
        {
            // Include the first decoded escape in the initial allocation rather
            // than immediately growing again after an exactly full plain prefix.
            if (document.strings_.empty())
            {
                document.strings_.reserve(offset - begin + 1);
            }
            document.strings_.append(document.input_.substr(begin, offset - begin));
        }
        return decodedText(id, decodedBegin);
    }

    bool decodedText(JsonId id, std::uint32_t decodedBegin)
    {
        while (offset < document.input_.size())
        {
            const auto character = static_cast<std::uint8_t>(document.input_[offset++]);
            if (character == '"')
            {
                auto& node = document.nodes_[id];
                node.textBegin = decodedBegin;
                node.textSize = static_cast<std::uint32_t>(document.strings_.size()) - decodedBegin;
                return true;
            }
            if (character < 0x20)
            {
                return false;
            }
            if (character != '\\')
            {
                const auto spanBegin = offset - 1;
                offset = plainTextEnd(document.input_, offset);
                document.strings_.append(document.input_.substr(spanBegin, offset - spanBegin));
                continue;
            }
            if (offset == document.input_.size())
            {
                return false;
            }
            switch (document.input_[offset++])
            {
            case '"':
                document.strings_.push_back('"');
                break;
            case '\\':
                document.strings_.push_back('\\');
                break;
            case '/':
                document.strings_.push_back('/');
                break;
            case 'b':
                document.strings_.push_back('\b');
                break;
            case 'f':
                document.strings_.push_back('\f');
                break;
            case 'n':
                document.strings_.push_back('\n');
                break;
            case 'r':
                document.strings_.push_back('\r');
                break;
            case 't':
                document.strings_.push_back('\t');
                break;
            case 'u':
            {
                std::uint32_t scalar = 0;
                if (!hex(scalar))
                {
                    return false;
                }
                if (scalar >= 0xD800 && scalar <= 0xDBFF)
                {
                    std::uint32_t low = 0;
                    if (!take('\\') || !take('u') || !hex(low) || low < 0xDC00 || low > 0xDFFF)
                    {
                        return false;
                    }
                    scalar = 0x10000 + ((scalar - 0xD800) << 10) + low - 0xDC00;
                }
                if (!unicode::appendUtf8Scalar(document.strings_, scalar))
                {
                    return false;
                }
                break;
            }
            default:
                return false;
            }
        }
        return false;
    }

    bool number() noexcept
    {
        static_cast<void>(take('-'));
        if (!take('0'))
        {
            if (offset == document.input_.size() || document.input_[offset] < '1' || document.input_[offset] > '9')
            {
                return false;
            }
            while (offset < document.input_.size() && document.input_[offset] >= '0' && document.input_[offset] <= '9')
            {
                ++offset;
            }
        }
        const auto digits = [&]()
        {
            const auto start = offset;
            while (offset < document.input_.size() && document.input_[offset] >= '0' && document.input_[offset] <= '9')
            {
                ++offset;
            }
            return offset != start;
        };
        if (take('.') && !digits())
        {
            return false;
        }
        if (take('e') || take('E'))
        {
            if (!take('+'))
            {
                static_cast<void>(take('-'));
            }
            if (!digits())
            {
                return false;
            }
        }
        return true;
    }

    bool value(std::uint32_t depth)
    {
        space();
        if (depth > limits.maximumDepth || document.nodes_.size() >= limits.maximumNodes)
        {
            error = JsonError::ResourceLimit;
            return false;
        }
        if (offset == document.input_.size())
        {
            return false;
        }
        const auto id = static_cast<JsonId>(document.nodes_.size());
        document.nodes_.push_back({.begin = static_cast<std::uint32_t>(offset)});
        JsonKind kind{};
        switch (document.input_[offset])
        {
        case '{':
        case '[':
        {
            const bool object = document.input_[offset++] == '{';
            kind = object ? JsonKind::Object : JsonKind::Array;
            const char close = object ? '}' : ']';
            space();
            if (!take(close))
            {
                do
                {
                    space();
                    if (object)
                    {
                        if (offset == document.input_.size() || document.input_[offset] != '"' || !value(depth + 1))
                        {
                            return false;
                        }
                        space();
                        if (!take(':'))
                        {
                            return false;
                        }
                    }
                    if (!value(depth + 1))
                    {
                        return false;
                    }
                    space();
                    if (take(close))
                    {
                        break;
                    }
                    if (!take(','))
                    {
                        return false;
                    }
                } while (true);
            }
            break;
        }
        case '"':
            kind = JsonKind::String;
            if (!text(id))
            {
                return false;
            }
            break;
        case 'n':
        case 't':
        case 'f':
        {
            const auto literal = document.input_[offset] == 'n'   ? std::string_view("null")
                                 : document.input_[offset] == 't' ? std::string_view("true")
                                                                  : std::string_view("false");
            kind = literal == "null" ? JsonKind::Null : JsonKind::Boolean;
            if (!document.input_.substr(offset).starts_with(literal))
            {
                return false;
            }
            offset += literal.size();
            break;
        }
        default:
            kind = JsonKind::Number;
            if (!number())
            {
                return false;
            }
            break;
        }
        document.nodes_[id].kind = kind;
        document.nodes_[id].end = static_cast<std::uint32_t>(offset);
        document.nodes_[id].next = static_cast<JsonId>(document.nodes_.size());
        return true;
    }
};

std::expected<JsonDocument, JsonError> JsonDocument::parse(std::string_view input, JsonLimits limits) noexcept
{
    if (input.size() > limits.maximumBytes || limits.maximumNodes >= kAmbiguousJson || limits.maximumDepth > 128)
    {
        return std::unexpected(JsonError::ResourceLimit);
    }
    if (!unicode::isValidUtf8(input))
    {
        return std::unexpected(JsonError::Invalid);
    }
    try
    {
        JsonParser parser{JsonDocument(input), limits};
        if (!parser.value(0))
        {
            return std::unexpected(parser.error);
        }
        parser.space();
        if (parser.offset != input.size())
        {
            return std::unexpected(JsonError::Invalid);
        }
        return std::move(parser.document);
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(JsonError::OutOfMemory);
    }
    catch (const std::length_error&)
    {
        return std::unexpected(JsonError::ResourceLimit);
    }
}

bool JsonDocument::is(JsonId id, JsonKind kind) const noexcept
{
    return id < nodes_.size() && nodes_[id].kind == kind;
}

JsonId JsonDocument::first(JsonId container) const noexcept
{
    if (!is(container, JsonKind::Object) && !is(container, JsonKind::Array))
    {
        return kNoJson;
    }
    return container + 1 < nodes_[container].next ? container + 1 : kNoJson;
}

JsonId JsonDocument::next(JsonId container, JsonId child) const noexcept
{
    if (container >= nodes_.size() || child <= container || child >= nodes_[container].next)
    {
        return kNoJson;
    }
    return nodes_[child].next < nodes_[container].next ? nodes_[child].next : kNoJson;
}

JsonId JsonDocument::member(JsonId object, std::string_view key) const noexcept
{
    if (!is(object, JsonKind::Object))
    {
        return kNoJson;
    }
    JsonId result = kNoJson;
    for (auto id = first(object); id != kNoJson;)
    {
        const auto value = next(object, id);
        if (string(id) == key)
        {
            if (result != kNoJson)
            {
                return kAmbiguousJson; // Distinguish an invalid field from an absent optional field.
            }
            result = value;
        }
        id = next(object, value);
    }
    return result;
}

std::string_view JsonDocument::string(JsonId id) const noexcept
{
    if (!is(id, JsonKind::String))
    {
        return {};
    }
    const auto& node = nodes_[id];
    const auto storage = node.borrowedString ? input_ : std::string_view(strings_);
    return storage.substr(node.textBegin, node.textSize);
}

std::string_view JsonDocument::raw(JsonId id) const noexcept
{
    return id < nodes_.size() ? input_.substr(nodes_[id].begin, nodes_[id].end - nodes_[id].begin) : std::string_view{};
}

std::optional<std::int32_t> JsonDocument::integer(JsonId id) const noexcept
{
    if (!is(id, JsonKind::Number))
    {
        return std::nullopt;
    }
    const auto text = raw(id);
    std::int32_t value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
    {
        return std::nullopt;
    }
    return value;
}

void appendJsonString(std::string& output, std::string_view value)
{
    constexpr char kHex[] = "0123456789abcdef";
    output.push_back('"');
    const auto prefixSize = plainTextEnd(value, 0);
    if (prefixSize != 0)
    {
        output.append(value.substr(0, prefixSize));
        value.remove_prefix(prefixSize);
    }
    for (const auto character : value)
    {
        const auto byte = static_cast<std::uint8_t>(character);
        switch (character)
        {
        case '"':
            output += "\\\"";
            break;
        case '\\':
            output += "\\\\";
            break;
        default:
            if (byte < 0x20)
            {
                output += "\\u00";
                output += kHex[byte >> 4];
                output += kHex[byte & 15];
            }
            else
            {
                output.push_back(character);
            }
            break;
        }
    }
    output.push_back('"');
}
} // namespace litrity
