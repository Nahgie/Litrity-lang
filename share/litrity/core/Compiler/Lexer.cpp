#include "Compiler/Lexer.h"

#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>

namespace litrity
{
namespace
{
constexpr std::uint8_t kNonAsciiMask = 0x80;

constexpr auto kTokenStarts = []
{
    std::array<TokenKind, 256> starts{};
    starts.fill(TokenKind::Invalid);
    for (std::uint32_t byte = 'A'; byte <= 'Z'; ++byte)
    {
        starts[byte] = TokenKind::Identifier;
    }
    for (std::uint32_t byte = 'a'; byte <= 'z'; ++byte)
    {
        starts[byte] = TokenKind::Identifier;
    }
    for (std::uint32_t byte = '0'; byte <= '9'; ++byte)
    {
        starts[byte] = TokenKind::IntegerLiteral;
    }
    starts['_'] = TokenKind::Identifier;
    starts['r'] = TokenKind::RawStringLiteral;
    starts['\''] = TokenKind::CharacterLiteral;
    starts['"'] = TokenKind::StringLiteral;
    starts['('] = TokenKind::LeftParenthesis;
    starts[')'] = TokenKind::RightParenthesis;
    starts['['] = TokenKind::LeftBracket;
    starts[']'] = TokenKind::RightBracket;
    starts[','] = TokenKind::Comma;
    starts[';'] = TokenKind::Semicolon;
    starts[':'] = TokenKind::Colon;
    starts['.'] = TokenKind::Dot;
    starts['?'] = TokenKind::Question;
    return starts;
}();

// A keyword always starts with two ASCII bytes. Build the same prefix on every byte order.
constexpr std::uint32_t keywordPrefix(std::string_view text) noexcept
{
    return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(text[0])) << 8) | static_cast<std::uint8_t>(text[1]);
}

TokenKind keywordKind(std::string_view text) noexcept
{
    if (text.size() < 2 || text.size() > 8)
    {
        return TokenKind::Identifier;
    }
    switch (keywordPrefix(text))
    {
    case keywordPrefix("an"):
        return text == "and" ? TokenKind::KwAnd : TokenKind::Identifier;
    case keywordPrefix("bo"):
        return text == "bool" ? TokenKind::KwBool : TokenKind::Identifier;
    case keywordPrefix("br"):
        return text == "break" ? TokenKind::KwBreak : TokenKind::Identifier;
    case keywordPrefix("ca"):
        return text == "case" ? TokenKind::KwCase : TokenKind::Identifier;
    case keywordPrefix("ch"):
        return text == "char" ? TokenKind::KwChar : TokenKind::Identifier;
    case keywordPrefix("co"):
        if (text == "const")
        {
            return TokenKind::KwConst;
        }
        return text == "continue" ? TokenKind::KwContinue : TokenKind::Identifier;
    case keywordPrefix("de"):
        return text == "default" ? TokenKind::KwDefault : TokenKind::Identifier;
    case keywordPrefix("el"):
        if (text == "else")
        {
            return TokenKind::KwElse;
        }
        return text == "elseif" ? TokenKind::KwElseIf : TokenKind::Identifier;
    case keywordPrefix("en"):
        if (text == "end")
        {
            return TokenKind::KwEnd;
        }
        if (text == "enum")
        {
            return TokenKind::KwEnum;
        }
        return text == "entry" ? TokenKind::KwEntry : TokenKind::Identifier;
    case keywordPrefix("f3"):
        return text == "f32" ? TokenKind::KwF32 : TokenKind::Identifier;
    case keywordPrefix("f6"):
        return text == "f64" ? TokenKind::KwF64 : TokenKind::Identifier;
    case keywordPrefix("fa"):
        return text == "false" ? TokenKind::KwFalse : TokenKind::Identifier;
    case keywordPrefix("fl"):
        return text == "flags" ? TokenKind::KwFlags : TokenKind::Identifier;
    case keywordPrefix("fn"):
        return text.size() == 2 ? TokenKind::KwFn : TokenKind::Identifier;
    case keywordPrefix("fo"):
        if (text == "for")
        {
            return TokenKind::KwFor;
        }
        return text == "foreach" ? TokenKind::KwForeach : TokenKind::Identifier;
    case keywordPrefix("gl"):
        return text == "global" ? TokenKind::KwGlobal : TokenKind::Identifier;
    case keywordPrefix("go"):
        return text == "goto" ? TokenKind::KwGoto : TokenKind::Identifier;
    case keywordPrefix("i1"):
        return text == "i16" ? TokenKind::KwI16 : TokenKind::Identifier;
    case keywordPrefix("i3"):
        return text == "i32" ? TokenKind::KwI32 : TokenKind::Identifier;
    case keywordPrefix("i6"):
        return text == "i64" ? TokenKind::KwI64 : TokenKind::Identifier;
    case keywordPrefix("i8"):
        return text.size() == 2 ? TokenKind::KwI8 : TokenKind::Identifier;
    case keywordPrefix("if"):
        return text.size() == 2 ? TokenKind::KwIf : TokenKind::Identifier;
    case keywordPrefix("in"):
        if (text.size() == 2)
        {
            return TokenKind::KwIn;
        }
        return text == "include" ? TokenKind::KwInclude : TokenKind::Identifier;
    case keywordPrefix("lo"):
        return text == "local" ? TokenKind::KwLocal : TokenKind::Identifier;
    case keywordPrefix("ma"):
        return text == "map" ? TokenKind::KwMap : TokenKind::Identifier;
    case keywordPrefix("no"):
        return text == "not" ? TokenKind::KwNot : TokenKind::Identifier;
    case keywordPrefix("nu"):
        return text == "null" ? TokenKind::KwNull : TokenKind::Identifier;
    case keywordPrefix("or"):
        return text.size() == 2 ? TokenKind::KwOr : TokenKind::Identifier;
    case keywordPrefix("re"):
        if (text == "ref")
        {
            return TokenKind::KwRef;
        }
        return text == "return" ? TokenKind::KwReturn : TokenKind::Identifier;
    case keywordPrefix("se"):
        return text == "self" ? TokenKind::KwSelf : TokenKind::Identifier;
    case keywordPrefix("st"):
        if (text == "static")
        {
            return TokenKind::KwStatic;
        }
        if (text == "struct")
        {
            return TokenKind::KwStruct;
        }
        return text == "string" ? TokenKind::KwString : TokenKind::Identifier;
    case keywordPrefix("sw"):
        return text == "switch" ? TokenKind::KwSwitch : TokenKind::Identifier;
    case keywordPrefix("tr"):
        return text == "true" ? TokenKind::KwTrue : TokenKind::Identifier;
    case keywordPrefix("u1"):
        return text == "u16" ? TokenKind::KwU16 : TokenKind::Identifier;
    case keywordPrefix("u3"):
        return text == "u32" ? TokenKind::KwU32 : TokenKind::Identifier;
    case keywordPrefix("u6"):
        return text == "u64" ? TokenKind::KwU64 : TokenKind::Identifier;
    case keywordPrefix("u8"):
        return text.size() == 2 ? TokenKind::KwU8 : TokenKind::Identifier;
    case keywordPrefix("vo"):
        return text == "void" ? TokenKind::KwVoid : TokenKind::Identifier;
    case keywordPrefix("wh"):
        return text == "while" ? TokenKind::KwWhile : TokenKind::Identifier;
    default:
        return TokenKind::Identifier;
    }
}

bool isAsciiWhitespace(char value) noexcept
{
    switch (value)
    {
    case ' ':
    case '\t':
    case '\n':
    case '\r':
    case '\f':
    case '\v':
        return true;
    default:
        return false;
    }
}

bool isAsciiAlphaNumeric(char value) noexcept
{
    return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') || (value >= '0' && value <= '9');
}

} // namespace

Lexer::Lexer(const SourceManager& sourceManager, SourceId sourceId, DiagnosticSink& diagnostics, std::stop_token stop)
    : sourceId_(sourceId)
    , diagnostics_(diagnostics)
    , source_(sourceManager.contents(sourceId))
    , stop_(std::move(stop))
{
    if (!sourceManager.contains(sourceId_))
    {
        diagnostics_.error(DiagnosticCode::InternalFailure, {}, "invalid source file identifier");
        return;
    }

    validateSourceEncoding();
}

Token Lexer::nextToken()
{
    if (cancelled_ || stop_.stop_requested())
    {
        return makeToken(TokenKind::EndOfFile, offset_);
    }
    const char first = peek();
    if (isAsciiWhitespace(first) || first == '/')
    {
        skipTrivia();
    }
    const std::size_t beginOffset = offset_;
    if (isAtEnd())
    {
        return makeToken(TokenKind::EndOfFile, beginOffset);
    }

    const auto kind = kTokenStarts[static_cast<std::uint8_t>(source_[offset_])];
    switch (kind)
    {
    case TokenKind::RawStringLiteral:
        switch (peek(1))
        {
        case '"':
        case '#':
            if (const auto hashes = rawStringDelimiter())
            {
                return lexRawString(*hashes);
            }
            if (cancelled_)
            {
                return makeToken(TokenKind::EndOfFile, offset_);
            }
            break;
        default:
            break;
        }
        [[fallthrough]];
    case TokenKind::Identifier:
        return lexIdentifierOrKeyword();
    case TokenKind::IntegerLiteral:
        return lexNumber();
    case TokenKind::CharacterLiteral:
        return lexCharacter();
    case TokenKind::StringLiteral:
        return lexString();
    case TokenKind::Invalid:
        return lexPunctuationOrOperator();
    default:
        ++offset_;
        return makeToken(kind, beginOffset);
    }
}

std::vector<Token> Lexer::lexAll()
{
    std::vector<Token> tokens;
    appendTokens(tokens);
    return tokens;
}

void Lexer::appendTokens(std::vector<Token>& tokens)
{
    const auto start = offset_;
    const auto retained = tokens.size();
    while (true)
    {
        const Token token = nextToken();
        const auto count = tokens.size();
        if (count == tokens.capacity() && count - retained >= 4 && token.kind != TokenKind::EndOfFile)
        {
            // Every non-EOF token consumes at least one byte. Use observed density only when growth is due.
            const auto bytesPerToken = (offset_ - start) / (count - retained + 1);
            const auto remainingBytes = source_.size() - offset_;
            const auto estimatedRemaining = remainingBytes / bytesPerToken;
            constexpr std::size_t maxDensityHint = 4096;
            const auto sample = std::min(count - retained, maxDensityHint / 8);
            // Near the end of dense input the byte bound can cover the whole tail,
            // even if its tokens are shorter than the initial declarations.
            const auto extra =
                bytesPerToken <= 2 && estimatedRemaining > maxDensityHint && remainingBytes <= 32 * sample
                    ? remainingBytes
                    : std::min(estimatedRemaining, 8 * sample);
            if (extra > count / 2)
            {
                // Include the token in hand and the final EOF sentinel.
                tokens.reserve(count + std::min(extra + 2, tokens.max_size() - count));
            }
        }
        tokens.push_back(token);
        if (token.kind == TokenKind::EndOfFile)
        {
            break;
        }
    }
}

bool Lexer::isAtEnd() const noexcept
{
    return cancelled_ || offset_ >= source_.size();
}

char Lexer::peek(std::size_t lookahead) const noexcept
{
    return lookahead < source_.size() - offset_ ? source_[offset_ + lookahead] : '\0';
}

char Lexer::advance() noexcept
{
    if (isAtEnd())
    {
        return '\0';
    }

    return source_[offset_++];
}

bool Lexer::match(char expected) noexcept
{
    if (peek() != expected)
    {
        return false;
    }

    ++offset_;
    return true;
}

void Lexer::skipTo(char delimiter) noexcept
{
    const auto result = lexical::findCharacter(source_.substr(offset_), delimiter, stop_);
    offset_ += result.matched;
    cancelled_ = result.cancelled;
}

std::size_t Lexer::scanEnd(std::size_t position) noexcept
{
    if (stop_.stop_requested())
    {
        cancelled_ = true;
        return position;
    }
    if (!stop_.stop_possible())
    {
        return source_.size();
    }
    return position + std::min<std::size_t>(lexical::kScanBlockBytes, source_.size() - position);
}

void Lexer::skipTrivia()
{
    while (!isAtEnd())
    {
        if (isAsciiWhitespace(peek()))
        {
            ++offset_;
            if (isAsciiWhitespace(peek()))
            {
                skipMatching(isAsciiWhitespace);
            }
            continue;
        }
        if (peek() != '/')
        {
            return;
        }
        switch (peek(1))
        {
        case '/':
            offset_ += 2;
            skipTo('\n');
            break;
        case '*':
        {
            const auto commentBegin = offset_;
            offset_ += 2;
            bool terminated = false;
            while (!isAtEnd())
            {
                skipTo('*');
                if (isAtEnd())
                {
                    break;
                }
                skipMatching(
                    [](char value) noexcept
                    {
                        return value == '*';
                    });
                if (cancelled_)
                {
                    return;
                }
                if (match('/'))
                {
                    terminated = true;
                    break;
                }
            }
            if (cancelled_)
            {
                return;
            }
            if (!terminated)
            {
                if (!triviaReachedUnterminatedComment_)
                {
                    error(
                        DiagnosticCode::UnterminatedBlockComment, commentBegin, offset_, "unterminated block comment");
                    triviaReachedUnterminatedComment_ = true;
                }
                return;
            }
            break;
        }
        default:
            return;
        }
    }
}

void Lexer::validateSourceEncoding()
{
    std::size_t position = 0;
    while (position < source_.size())
    {
        const auto end = scanEnd(position);
        if (cancelled_)
        {
            return;
        }
        while (position < end)
        {
            position += unicode::asciiPrefixLength(source_.substr(position, end - position));
            while (position < end && (static_cast<std::uint8_t>(source_[position]) & kNonAsciiMask) != 0)
            {
                const Utf8Scalar scalar = decodeUtf8(position);
                if (!scalar.valid)
                {
                    error(DiagnosticCode::SourceInvalidUtf8,
                          position,
                          position + 1,
                          "source file contains invalid UTF-8");
                    sourceHasInvalidUtf8_ = true;
                    return;
                }
                position += scalar.byteCount;
            }
        }
    }
}

Token Lexer::lexIdentifierOrKeyword()
{
    const std::size_t beginOffset = offset_;
    ++offset_;
    if (!isIdentifierContinue(peek()))
    {
        return makeToken(TokenKind::Identifier, beginOffset);
    }
    skipMatching(isIdentifierContinue);

    const std::string_view text = source_.substr(beginOffset, offset_ - beginOffset);
    return makeToken(keywordKind(text), beginOffset);
}

Token Lexer::lexNumber()
{
    const std::size_t beginOffset = offset_;

    if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'b' || peek(1) == 'o'))
    {
        const char prefix = peek(1);
        offset_ += 2;

        const auto isBaseDigit = [prefix](char value) noexcept
        {
            switch (prefix)
            {
            case 'x':
                return Lexer::isHexDigit(value);
            case 'b':
                return value == '0' || value == '1';
            default:
                return value >= '0' && value <= '7';
            }
        };

        bool valid = true;
        if (!isBaseDigit(peek()))
        {
            valid = false;
        }
        else
        {
            advance();
            skipMatching(
                [&](char value) noexcept
                {
                    return isBaseDigit(value) || value == '_';
                });
        }

        if (isAsciiAlphaNumeric(peek()))
        {
            valid = false;
            skipMatching(isIdentifierContinue);
        }

        if (!valid)
        {
            skipMatching(isIdentifierContinue);
            error(DiagnosticCode::InvalidBasePrefixedInteger,
                  beginOffset,
                  offset_,
                  "invalid digit or suffix in base-prefixed integer literal");
            return makeInvalidToken(beginOffset);
        }

        return makeToken(TokenKind::IntegerLiteral, beginOffset);
    }

    skipMatching(
        [](char value) noexcept
        {
            return isDecimalDigit(value) || value == '_';
        });

    bool isFloating = false;
    bool valid = true;
    DiagnosticCode numericError = DiagnosticCode::UnsupportedNumericSuffix;

    if (peek() == '.' && isDecimalDigit(peek(1)))
    {
        isFloating = true;
        offset_ += 2;
        skipMatching(
            [](char value) noexcept
            {
                return isDecimalDigit(value) || value == '_';
            });
    }

    if (peek() == 'e' || peek() == 'E')
    {
        isFloating = true;
        advance();
        if (peek() == '+' || peek() == '-')
        {
            advance();
        }

        if (!isDecimalDigit(peek()))
        {
            valid = false;
            numericError = DiagnosticCode::MissingExponentDigits;
        }
        else
        {
            advance();
            skipMatching(
                [](char value) noexcept
                {
                    return isDecimalDigit(value) || value == '_';
                });
        }
    }

    if (isAsciiLetter(peek()))
    {
        valid = false;
        skipMatching(isIdentifierContinue);
    }

    if (cancelled_)
    {
        return makeToken(TokenKind::EndOfFile, offset_);
    }

    if (!isFloating && source_[beginOffset] == '0' && offset_ - beginOffset > 1)
    {
        // A second decimal digit selects the leading-zero diagnostic, even inside a malformed suffix.
        const auto tail = source_.substr(beginOffset + 1, offset_ - beginOffset - 1);
        const auto secondDigit = lexical::scanPrefix(tail,
                                                     stop_,
                                                     [](char value) noexcept
                                                     {
                                                         return !isDecimalDigit(value);
                                                     });
        if (secondDigit.cancelled)
        {
            cancelled_ = true;
            return makeToken(TokenKind::EndOfFile, offset_);
        }
        if (secondDigit.matched < tail.size())
        {
            error(DiagnosticCode::UnsupportedLeadingZeroOctal,
                  beginOffset,
                  offset_,
                  "leading-zero octal notation is not supported; use the 0o prefix");
            return makeInvalidToken(beginOffset);
        }
    }

    if (!valid)
    {
        error(numericError, beginOffset, offset_, "malformed numeric literal");
        return makeInvalidToken(beginOffset);
    }

    return makeToken(isFloating ? TokenKind::FloatLiteral : TokenKind::IntegerLiteral, beginOffset);
}

Token Lexer::lexCharacter()
{
    const std::size_t beginOffset = offset_;
    advance();
    std::size_t scalarCount = 0;
    bool valid = true;
    while (!isAtEnd() && peek() != '\'' && peek() != '\n' && peek() != '\r')
    {
        const auto end = scanEnd(offset_);
        while (offset_ < end && peek() != '\'' && peek() != '\n' && peek() != '\r')
        {
            if (peek() == '\\')
            {
                std::uint32_t scalarValue = 0;
                if (!consumeEscape(scalarValue))
                {
                    valid = false;
                }
                ++scalarCount;
                if (cancelled_)
                {
                    return makeToken(TokenKind::EndOfFile, offset_);
                }
                continue;
            }
            const Utf8Scalar scalar = decodeUtf8(offset_);
            if (!scalar.valid)
            {
                valid = false;
                ++offset_;
            }
            else
            {
                offset_ += scalar.byteCount;
            }
            ++scalarCount;
        }
    }
    if (cancelled_)
    {
        return makeToken(TokenKind::EndOfFile, offset_);
    }
    if (!match('\''))
    {
        if (valid)
        {
            error(DiagnosticCode::UnterminatedCharacterLiteral, beginOffset, offset_, "unterminated character literal");
        }
        return makeInvalidToken(beginOffset);
    }
    if (valid && scalarCount != 1)
    {
        valid = false;
        error(DiagnosticCode::InvalidCharacterLiteralLength,
              beginOffset,
              offset_,
              "character literal must contain exactly one Unicode scalar value");
    }
    return valid ? makeToken(TokenKind::CharacterLiteral, beginOffset) : makeInvalidToken(beginOffset);
}

Token Lexer::lexString()
{
    const std::size_t beginOffset = offset_;
    advance();
    if (!sourceHasInvalidUtf8_)
    {
        // Complete a long plain literal in one bounded lookahead. Escaped or
        // multiline input goes through the ordinary diagnostic path below.
        const auto window = source_.substr(offset_, lexical::kScanBlockBytes);
        const auto quote = window.find('"');
        if (quote != window.npos && quote >= 16)
        {
            const auto body = window.substr(0, quote);
            if (body.find('\\') == body.npos && body.find('\n') == body.npos && body.find('\r') == body.npos &&
                !stop_.stop_requested())
            {
                offset_ += quote + 1;
                return makeToken(TokenKind::StringLiteral, beginOffset);
            }
        }
    }

    bool valid = true;
    const auto isBodyByte = [](char value) noexcept
    {
        switch (value)
        {
        case '"':
        case '\\':
        case '\n':
        case '\r':
            return false;
        default:
            return true;
        }
    };

    while (!isAtEnd() && peek() != '"')
    {
        const auto end = scanEnd(offset_);
        while (offset_ < end && !cancelled_ && peek() != '"')
        {
            switch (peek())
            {
            case '\n':
            case '\r':
                error(DiagnosticCode::OrdinaryStringContainsLineBreak,
                      beginOffset,
                      offset_,
                      "ordinary string literal cannot span source lines");
                return makeInvalidToken(beginOffset);
            case '\\':
            {
                std::uint32_t scalarValue = 0;
                if (!consumeEscape(scalarValue))
                {
                    valid = false;
                }
                break;
            }
            default:
                if (!sourceHasInvalidUtf8_)
                {
                    // The constructor validated every source byte. Decoding the
                    // same UTF-8 scalars again cannot add a string diagnostic.
                    skipMatching(isBodyByte);
                }
                else
                {
                    // Preserve token recovery on malformed sources too.
                    while (offset_ < end && isBodyByte(peek()))
                    {
                        const Utf8Scalar scalar = decodeUtf8(offset_);
                        if (!scalar.valid)
                        {
                            valid = false;
                            ++offset_;
                        }
                        else
                        {
                            offset_ += scalar.byteCount;
                        }
                    }
                }
                break;
            }
        }
    }

    if (cancelled_)
    {
        return makeToken(TokenKind::EndOfFile, offset_);
    }
    if (!match('"'))
    {
        if (valid)
        {
            error(DiagnosticCode::UnterminatedStringLiteral, beginOffset, offset_, "unterminated string literal");
        }
        return makeInvalidToken(beginOffset);
    }

    return valid ? makeToken(TokenKind::StringLiteral, beginOffset) : makeInvalidToken(beginOffset);
}

Token Lexer::lexRawString(std::size_t delimiterCount)
{
    const std::size_t beginOffset = offset_;
    offset_ += delimiterCount + 2; // r, validated hashes and opening quote
    while (!isAtEnd())
    {
        auto end = scanEnd(offset_);
        while (offset_ < end)
        {
            const auto quote = source_.substr(offset_, end - offset_).find('"');
            if (quote == std::string_view::npos)
            {
                offset_ = end;
                break;
            }
            offset_ += quote + 1;
            std::size_t matched = 0;
            while (matched < delimiterCount && offset_ < source_.size())
            {
                if (offset_ == end)
                {
                    end = scanEnd(offset_);
                    if (cancelled_)
                    {
                        return makeToken(TokenKind::EndOfFile, offset_);
                    }
                }
                if (source_[offset_] != '#')
                {
                    break;
                }
                ++offset_;
                ++matched;
            }
            if (matched == delimiterCount)
            {
                return makeToken(TokenKind::RawStringLiteral, beginOffset);
            }
            // A failed hash prefix contains no quote; do not scan it twice.
        }
    }
    if (!cancelled_)
    {
        error(DiagnosticCode::UnterminatedRawStringLiteral, beginOffset, offset_, "unterminated raw string literal");
    }
    return makeInvalidToken(beginOffset);
}

Token Lexer::lexPunctuationOrOperator()
{
    const std::size_t beginOffset = offset_;
    const char current = advance();

    switch (current)
    {
    case '+':
        if (match('+'))
        {
            return makeToken(TokenKind::PlusPlus, beginOffset);
        }
        if (match('='))
        {
            return makeToken(TokenKind::PlusEqual, beginOffset);
        }
        return makeToken(TokenKind::Plus, beginOffset);
    case '-':
        if (match('>'))
        {
            return makeToken(TokenKind::Arrow, beginOffset);
        }
        if (match('-'))
        {
            return makeToken(TokenKind::MinusMinus, beginOffset);
        }
        if (match('='))
        {
            return makeToken(TokenKind::MinusEqual, beginOffset);
        }
        return makeToken(TokenKind::Minus, beginOffset);
    case '*':
        if (match('='))
        {
            return makeToken(TokenKind::StarEqual, beginOffset);
        }
        return makeToken(TokenKind::Star, beginOffset);
    case '/':
        if (match('='))
        {
            return makeToken(TokenKind::SlashEqual, beginOffset);
        }
        return makeToken(TokenKind::Slash, beginOffset);
    case '%':
        if (match('='))
        {
            return makeToken(TokenKind::PercentEqual, beginOffset);
        }
        return makeToken(TokenKind::Percent, beginOffset);
    case '=':
        if (match('='))
        {
            return makeToken(TokenKind::EqualEqual, beginOffset);
        }
        return makeToken(TokenKind::Equal, beginOffset);
    case '!':
        if (match('='))
        {
            return makeToken(TokenKind::BangEqual, beginOffset);
        }
        return makeToken(TokenKind::Bang, beginOffset);
    case '<':
        if (match('<'))
        {
            if (match('='))
            {
                return makeToken(TokenKind::ShiftLeftEqual, beginOffset);
            }
            return makeToken(TokenKind::ShiftLeft, beginOffset);
        }
        if (match('='))
        {
            return makeToken(TokenKind::LessEqual, beginOffset);
        }
        return makeToken(TokenKind::Less, beginOffset);
    case '>':
        if (match('>'))
        {
            if (match('='))
            {
                return makeToken(TokenKind::ShiftRightEqual, beginOffset);
            }
            return makeToken(TokenKind::ShiftRight, beginOffset);
        }
        if (match('='))
        {
            return makeToken(TokenKind::GreaterEqual, beginOffset);
        }
        return makeToken(TokenKind::Greater, beginOffset);
    case '&':
        if (match('&'))
        {
            return makeToken(TokenKind::AmpersandAmpersand, beginOffset);
        }
        if (match('='))
        {
            return makeToken(TokenKind::AmpersandEqual, beginOffset);
        }
        return makeToken(TokenKind::Ampersand, beginOffset);
    case '|':
        if (match('|'))
        {
            return makeToken(TokenKind::PipePipe, beginOffset);
        }
        if (match('='))
        {
            return makeToken(TokenKind::PipeEqual, beginOffset);
        }
        return makeToken(TokenKind::Pipe, beginOffset);
    case '^':
        if (match('='))
        {
            return makeToken(TokenKind::CaretEqual, beginOffset);
        }
        return makeToken(TokenKind::Caret, beginOffset);
    case '~':
        return makeToken(TokenKind::Tilde, beginOffset);
    default:
        break;
    }

    const Utf8Scalar scalar = decodeUtf8(beginOffset);
    if (static_cast<std::uint8_t>(current) >= 0x80 && scalar.valid)
    {
        offset_ = beginOffset + scalar.byteCount;
        error(DiagnosticCode::NonAsciiSyntaxCharacter,
              beginOffset,
              offset_,
              "non-ASCII characters are not allowed in identifiers or syntax");
    }
    else if (!(static_cast<std::uint8_t>(current) >= 0x80 && sourceHasInvalidUtf8_))
    {
        error(DiagnosticCode::UnexpectedSourceCharacter, beginOffset, offset_, "unexpected character");
    }

    return makeInvalidToken(beginOffset);
}

std::optional<std::size_t> Lexer::rawStringDelimiter()
{
    const auto hashes = lexical::scanPrefix(source_.substr(offset_ + 1),
                                            stop_,
                                            [](char value) noexcept
                                            {
                                                return value == '#';
                                            });
    cancelled_ = hashes.cancelled;
    if (cancelled_)
    {
        return std::nullopt;
    }
    const auto quote = offset_ + 1 + hashes.matched;
    if (quote < source_.size() && source_[quote] == '"')
    {
        return hashes.matched;
    }
    return std::nullopt;
}

bool Lexer::consumeEscape(std::uint32_t& scalarValue)
{
    const std::size_t escapeBegin = offset_;
    advance();

    if (isAtEnd())
    {
        error(DiagnosticCode::IncompleteEscapeSequence, escapeBegin, offset_, "incomplete escape sequence");
        return false;
    }

    if (peek() == '\r' || peek() == '\n')
    {
        // Leave the physical terminator for the enclosing literal diagnostic.
        return true;
    }
    const char escape = advance();
    switch (escape)
    {
    case 'a':
        scalarValue = 0x07;
        return true;
    case 'b':
        scalarValue = 0x08;
        return true;
    case 'f':
        scalarValue = 0x0C;
        return true;
    case 'n':
        scalarValue = 0x0A;
        return true;
    case 'r':
        scalarValue = 0x0D;
        return true;
    case 't':
        scalarValue = 0x09;
        return true;
    case 'v':
        scalarValue = 0x0B;
        return true;
    case '\\':
        scalarValue = '\\';
        return true;
    case '\'':
        scalarValue = '\'';
        return true;
    case '"':
        scalarValue = '"';
        return true;
    case '?':
        scalarValue = '?';
        return true;
    case '0':
        scalarValue = 0;
        return true;
    case 'u':
        break;
    default:
        error(DiagnosticCode::UnknownEscapeSequence, escapeBegin, offset_, "unknown escape sequence");
        return false;
    }

    if (!match('{'))
    {
        error(DiagnosticCode::UnicodeEscapeMissingOpeningBrace,
              escapeBegin,
              offset_,
              "Unicode escape must use the form \\u{...}");
        return false;
    }

    std::uint32_t value = 0;
    std::size_t digitCount = 0;
    bool overflowed = false;

    while (!cancelled_ && isHexDigit(peek()))
    {
        const auto end = scanEnd(offset_);
        while (offset_ < end && isHexDigit(peek()))
        {
            if (value > 0x10FFFFU / 16U)
            {
                overflowed = true;
            }
            else
            {
                value = value * 16U + static_cast<std::uint32_t>(hexDigitValue(peek()));
                if (value > 0x10FFFFU)
                {
                    overflowed = true;
                }
            }
            ++digitCount;
            ++offset_;
        }
    }
    if (cancelled_)
    {
        return false;
    }

    if (digitCount == 0 || !match('}'))
    {
        skipMatching(
            [](char byte) noexcept
            {
                switch (byte)
                {
                case '}':
                case '\n':
                case '\r':
                case '\'':
                case '"':
                    return false;
                default:
                    return true;
                }
            });
        if (cancelled_)
        {
            return false;
        }
        match('}');
        error(DiagnosticCode::MalformedUnicodeEscape, escapeBegin, offset_, "malformed Unicode escape");
        return false;
    }

    if (overflowed || value > 0x10FFFFU || (value >= 0xD800U && value <= 0xDFFFU))
    {
        error(DiagnosticCode::UnicodeEscapeInvalidScalar,
              escapeBegin,
              offset_,
              "Unicode escape is not a valid scalar value");
        return false;
    }

    scalarValue = value;
    return true;
}

Lexer::Utf8Scalar Lexer::decodeUtf8(std::size_t offset) const noexcept
{
    const auto decoded = unicode::decodeUtf8(source_, offset);
    if (!decoded)
    {
        return {};
    }
    return Utf8Scalar{decoded->scalar, decoded->width, true};
}

Token Lexer::makeToken(TokenKind kind, std::size_t beginOffset) const noexcept
{
    // Every scanner publishes here. Cancellation replaces a partial token with
    // empty EOF in its final storage, without copying a temporary Token.
    if (cancelled_ || stop_.stop_requested())
    {
        kind = TokenKind::EndOfFile;
        beginOffset = offset_;
    }
    const SourceRange tokenRange = range(beginOffset, offset_);
    return Token{
        .kind = kind,
        .range = tokenRange,
        .lexeme = source_.substr(beginOffset, offset_ - beginOffset),
    };
}

Token Lexer::makeInvalidToken(std::size_t beginOffset) const noexcept
{
    return makeToken(TokenKind::Invalid, beginOffset);
}

SourceRange Lexer::range(std::size_t beginOffset, std::size_t endOffset) const noexcept
{
    return SourceRange{
        .sourceId = sourceId_,
        .beginOffset = beginOffset,
        .endOffset = endOffset,
    };
}

void Lexer::error(DiagnosticCode code, std::size_t beginOffset, std::size_t endOffset, std::string message)
{
    if (!cancelled_ && !stop_.stop_requested())
    {
        diagnostics_.error(code, range(beginOffset, endOffset), std::move(message));
    }
}

bool Lexer::isAsciiLetter(char value) noexcept
{
    return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z');
}

bool Lexer::isIdentifierContinue(char value) noexcept
{
    return isAsciiLetter(value) || isDecimalDigit(value) || value == '_';
}

bool Lexer::isDecimalDigit(char value) noexcept
{
    return value >= '0' && value <= '9';
}

bool Lexer::isHexDigit(char value) noexcept
{
    return isDecimalDigit(value) || (value >= 'A' && value <= 'F') || (value >= 'a' && value <= 'f');
}

std::int32_t Lexer::hexDigitValue(char value) noexcept
{
    if (value >= '0' && value <= '9')
    {
        return value - '0';
    }
    if (value >= 'A' && value <= 'F')
    {
        return value - 'A' + 10;
    }
    if (value >= 'a' && value <= 'f')
    {
        return value - 'a' + 10;
    }
    return 0;
}

} // namespace litrity
