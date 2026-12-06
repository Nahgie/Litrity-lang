#pragma once

#include "Compiler/Diagnostics.h"
#include "Compiler/LexerScan.h"
#include "Compiler/SourceManager.h"
#include "Compiler/Token.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace litrity
{

class Lexer
{
public:
    Lexer(const SourceManager& sourceManager,
          SourceId sourceId,
          DiagnosticSink& diagnostics,
          std::stop_token stop = {});

    [[nodiscard]] Token nextToken();
    [[nodiscard]] std::vector<Token> lexAll();

private:
    friend class EditorTokenCache;
    void appendTokens(std::vector<Token>& tokens);

    struct Utf8Scalar
    {
        std::uint32_t value = 0;
        std::size_t byteCount = 0;
        bool valid = false;
    };

    [[nodiscard]] bool isAtEnd() const noexcept;
    [[nodiscard]] char peek(std::size_t lookahead = 0) const noexcept;
    char advance() noexcept;
    bool match(char expected) noexcept;

    void skipTrivia();
    void validateSourceEncoding();

    [[nodiscard]] Token lexIdentifierOrKeyword();
    [[nodiscard]] Token lexNumber();
    [[nodiscard]] Token lexCharacter();
    [[nodiscard]] Token lexString();
    [[nodiscard]] Token lexRawString(std::size_t delimiterCount);
    [[nodiscard]] Token lexPunctuationOrOperator();

    [[nodiscard]] std::optional<std::size_t> rawStringDelimiter();

    template <typename Predicate> void skipMatching(Predicate matches)
    {
        const auto result = lexical::scanPrefix(source_.substr(offset_), stop_, matches);
        offset_ += result.matched;
        cancelled_ = result.cancelled;
    }

    void skipTo(char delimiter) noexcept;
    [[nodiscard]] std::size_t scanEnd(std::size_t position) noexcept;
    [[nodiscard]] bool consumeEscape(std::uint32_t& scalarValue);
    [[nodiscard]] Utf8Scalar decodeUtf8(std::size_t offset) const noexcept;

    [[nodiscard]] Token makeToken(TokenKind kind, std::size_t beginOffset) const noexcept;
    [[nodiscard]] Token makeInvalidToken(std::size_t beginOffset) const noexcept;
    [[nodiscard]] SourceRange range(std::size_t beginOffset, std::size_t endOffset) const noexcept;
    void error(DiagnosticCode code, std::size_t beginOffset, std::size_t endOffset, std::string message);

    [[nodiscard]] static bool isAsciiLetter(char value) noexcept;
    [[nodiscard]] static bool isIdentifierContinue(char value) noexcept;
    [[nodiscard]] static bool isDecimalDigit(char value) noexcept;
    [[nodiscard]] static bool isHexDigit(char value) noexcept;
    [[nodiscard]] static std::int32_t hexDigitValue(char value) noexcept;

    SourceId sourceId_;
    DiagnosticSink& diagnostics_;
    std::string_view source_;
    std::stop_token stop_;
    std::size_t offset_ = 0;
    bool sourceHasInvalidUtf8_ = false;
    bool triviaReachedUnterminatedComment_ = false;
    bool cancelled_ = false;
};

} // namespace litrity
