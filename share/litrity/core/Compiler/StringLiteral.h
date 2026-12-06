#pragma once

#include "Compiler/Token.h"
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace litrity
{

// Plain text borrows its original token bytes. Escaped text owns the decoded
// bytes. Views are consumed while the result and the token source are alive.
class DecodedStringLiteral
{
public:
    explicit DecodedStringLiteral(std::string_view source) noexcept
        : bytes_(source)
    {
    }

    explicit DecodedStringLiteral(std::string&& decoded) noexcept
        : bytes_(std::move(decoded))
    {
    }

    DecodedStringLiteral(const DecodedStringLiteral&) = delete;
    DecodedStringLiteral& operator=(const DecodedStringLiteral&) = delete;
    DecodedStringLiteral(DecodedStringLiteral&&) noexcept = default;
    DecodedStringLiteral& operator=(DecodedStringLiteral&&) noexcept = default;

    [[nodiscard]] std::string_view view() const& noexcept;
    std::string_view view() const&& = delete;
    [[nodiscard]] std::string takeString() &&;

private:
    std::variant<std::string_view, std::string> bytes_;
};

// Shared by ordinary expressions and native include keys. Lexer validation
// precedes decoding; decoding does not normalize Unicode or filesystem paths.
[[nodiscard]] std::optional<std::string_view> stringLiteralContents(std::string_view text, TokenKind kind) noexcept;
[[nodiscard]] std::optional<DecodedStringLiteral> readStringLiteral(std::string_view text, TokenKind kind);
[[nodiscard]] std::optional<std::string> decodeStringLiteral(std::string_view text, TokenKind kind);
}
