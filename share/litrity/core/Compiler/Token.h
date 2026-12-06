#pragma once

#include "Compiler/SourceManager.h"

#include <cstdint>
#include <string_view>

namespace litrity
{

enum class TokenKind : std::uint8_t
{
    EndOfFile,
    Invalid,
    Identifier,

    IntegerLiteral,
    FloatLiteral,
    CharacterLiteral,
    StringLiteral,
    RawStringLiteral,

    KwAnd,
    KwBreak,
    KwCase,
    KwConst,
    KwContinue,
    KwDefault,
    KwElse,
    KwElseIf,
    KwEnd,
    KwEntry,
    KwEnum,
    KwFalse,
    KwFlags,
    KwFn,
    KwFor,
    KwForeach,
    KwGlobal,
    KwGoto,
    KwIf,
    KwIn,
    KwInclude,
    KwLocal,
    KwMap,
    KwNot,
    KwNull,
    KwOr,
    KwRef,
    KwReturn,
    KwSelf,
    KwStatic,
    KwStruct,
    KwSwitch,
    KwTrue,
    KwVoid,
    KwWhile,

    KwBool,
    KwI8,
    KwI16,
    KwI32,
    KwI64,
    KwU8,
    KwU16,
    KwU32,
    KwU64,
    KwF32,
    KwF64,
    KwChar,
    KwString,

    LeftParenthesis,
    RightParenthesis,
    LeftBracket,
    RightBracket,
    Comma,
    Semicolon,
    Colon,
    Dot,
    Question,
    Arrow,

    Plus,
    Minus,
    Star,
    Slash,
    Percent,
    PlusPlus,
    MinusMinus,

    Equal,
    EqualEqual,
    Bang,
    BangEqual,
    Less,
    LessEqual,
    Greater,
    GreaterEqual,

    Ampersand,
    Pipe,
    Caret,
    Tilde,
    AmpersandAmpersand,
    PipePipe,
    ShiftLeft,
    ShiftRight,

    PlusEqual,
    MinusEqual,
    StarEqual,
    SlashEqual,
    PercentEqual,
    AmpersandEqual,
    PipeEqual,
    CaretEqual,
    ShiftLeftEqual,
    ShiftRightEqual,
};

struct Token
{
    TokenKind kind = TokenKind::Invalid;
    SourceRange range;
    std::string_view lexeme;
};

[[nodiscard]] std::string_view tokenKindName(TokenKind kind) noexcept;
[[nodiscard]] bool isPrimitiveTypeToken(TokenKind kind) noexcept;

} // namespace litrity
