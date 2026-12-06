#include "Compiler/Token.h"

#include <array>
#include <utility>

namespace litrity
{
namespace
{
constexpr auto kTokenNames = []() consteval
{
    std::array<std::string_view, std::to_underlying(TokenKind::ShiftRightEqual) + 1> names{};
    names[std::to_underlying(TokenKind::EndOfFile)] = "EndOfFile";
    names[std::to_underlying(TokenKind::Invalid)] = "Invalid";
    names[std::to_underlying(TokenKind::Identifier)] = "Identifier";
    names[std::to_underlying(TokenKind::IntegerLiteral)] = "IntegerLiteral";
    names[std::to_underlying(TokenKind::FloatLiteral)] = "FloatLiteral";
    names[std::to_underlying(TokenKind::CharacterLiteral)] = "CharacterLiteral";
    names[std::to_underlying(TokenKind::StringLiteral)] = "StringLiteral";
    names[std::to_underlying(TokenKind::RawStringLiteral)] = "RawStringLiteral";
    names[std::to_underlying(TokenKind::KwAnd)] = "KwAnd";
    names[std::to_underlying(TokenKind::KwBreak)] = "KwBreak";
    names[std::to_underlying(TokenKind::KwCase)] = "KwCase";
    names[std::to_underlying(TokenKind::KwConst)] = "KwConst";
    names[std::to_underlying(TokenKind::KwContinue)] = "KwContinue";
    names[std::to_underlying(TokenKind::KwDefault)] = "KwDefault";
    names[std::to_underlying(TokenKind::KwElse)] = "KwElse";
    names[std::to_underlying(TokenKind::KwElseIf)] = "KwElseIf";
    names[std::to_underlying(TokenKind::KwEnd)] = "KwEnd";
    names[std::to_underlying(TokenKind::KwEntry)] = "KwEntry";
    names[std::to_underlying(TokenKind::KwEnum)] = "KwEnum";
    names[std::to_underlying(TokenKind::KwFalse)] = "KwFalse";
    names[std::to_underlying(TokenKind::KwFlags)] = "KwFlags";
    names[std::to_underlying(TokenKind::KwFn)] = "KwFn";
    names[std::to_underlying(TokenKind::KwFor)] = "KwFor";
    names[std::to_underlying(TokenKind::KwForeach)] = "KwForeach";
    names[std::to_underlying(TokenKind::KwGlobal)] = "KwGlobal";
    names[std::to_underlying(TokenKind::KwGoto)] = "KwGoto";
    names[std::to_underlying(TokenKind::KwIf)] = "KwIf";
    names[std::to_underlying(TokenKind::KwIn)] = "KwIn";
    names[std::to_underlying(TokenKind::KwInclude)] = "KwInclude";
    names[std::to_underlying(TokenKind::KwLocal)] = "KwLocal";
    names[std::to_underlying(TokenKind::KwMap)] = "KwMap";
    names[std::to_underlying(TokenKind::KwNot)] = "KwNot";
    names[std::to_underlying(TokenKind::KwNull)] = "KwNull";
    names[std::to_underlying(TokenKind::KwOr)] = "KwOr";
    names[std::to_underlying(TokenKind::KwRef)] = "KwRef";
    names[std::to_underlying(TokenKind::KwReturn)] = "KwReturn";
    names[std::to_underlying(TokenKind::KwSelf)] = "KwSelf";
    names[std::to_underlying(TokenKind::KwStatic)] = "KwStatic";
    names[std::to_underlying(TokenKind::KwStruct)] = "KwStruct";
    names[std::to_underlying(TokenKind::KwSwitch)] = "KwSwitch";
    names[std::to_underlying(TokenKind::KwTrue)] = "KwTrue";
    names[std::to_underlying(TokenKind::KwVoid)] = "KwVoid";
    names[std::to_underlying(TokenKind::KwWhile)] = "KwWhile";
    names[std::to_underlying(TokenKind::KwBool)] = "KwBool";
    names[std::to_underlying(TokenKind::KwI8)] = "KwI8";
    names[std::to_underlying(TokenKind::KwI16)] = "KwI16";
    names[std::to_underlying(TokenKind::KwI32)] = "KwI32";
    names[std::to_underlying(TokenKind::KwI64)] = "KwI64";
    names[std::to_underlying(TokenKind::KwU8)] = "KwU8";
    names[std::to_underlying(TokenKind::KwU16)] = "KwU16";
    names[std::to_underlying(TokenKind::KwU32)] = "KwU32";
    names[std::to_underlying(TokenKind::KwU64)] = "KwU64";
    names[std::to_underlying(TokenKind::KwF32)] = "KwF32";
    names[std::to_underlying(TokenKind::KwF64)] = "KwF64";
    names[std::to_underlying(TokenKind::KwChar)] = "KwChar";
    names[std::to_underlying(TokenKind::KwString)] = "KwString";
    names[std::to_underlying(TokenKind::LeftParenthesis)] = "LeftParenthesis";
    names[std::to_underlying(TokenKind::RightParenthesis)] = "RightParenthesis";
    names[std::to_underlying(TokenKind::LeftBracket)] = "LeftBracket";
    names[std::to_underlying(TokenKind::RightBracket)] = "RightBracket";
    names[std::to_underlying(TokenKind::Comma)] = "Comma";
    names[std::to_underlying(TokenKind::Semicolon)] = "Semicolon";
    names[std::to_underlying(TokenKind::Colon)] = "Colon";
    names[std::to_underlying(TokenKind::Dot)] = "Dot";
    names[std::to_underlying(TokenKind::Question)] = "Question";
    names[std::to_underlying(TokenKind::Arrow)] = "Arrow";
    names[std::to_underlying(TokenKind::Plus)] = "Plus";
    names[std::to_underlying(TokenKind::Minus)] = "Minus";
    names[std::to_underlying(TokenKind::Star)] = "Star";
    names[std::to_underlying(TokenKind::Slash)] = "Slash";
    names[std::to_underlying(TokenKind::Percent)] = "Percent";
    names[std::to_underlying(TokenKind::PlusPlus)] = "PlusPlus";
    names[std::to_underlying(TokenKind::MinusMinus)] = "MinusMinus";
    names[std::to_underlying(TokenKind::Equal)] = "Equal";
    names[std::to_underlying(TokenKind::EqualEqual)] = "EqualEqual";
    names[std::to_underlying(TokenKind::Bang)] = "Bang";
    names[std::to_underlying(TokenKind::BangEqual)] = "BangEqual";
    names[std::to_underlying(TokenKind::Less)] = "Less";
    names[std::to_underlying(TokenKind::LessEqual)] = "LessEqual";
    names[std::to_underlying(TokenKind::Greater)] = "Greater";
    names[std::to_underlying(TokenKind::GreaterEqual)] = "GreaterEqual";
    names[std::to_underlying(TokenKind::Ampersand)] = "Ampersand";
    names[std::to_underlying(TokenKind::Pipe)] = "Pipe";
    names[std::to_underlying(TokenKind::Caret)] = "Caret";
    names[std::to_underlying(TokenKind::Tilde)] = "Tilde";
    names[std::to_underlying(TokenKind::AmpersandAmpersand)] = "AmpersandAmpersand";
    names[std::to_underlying(TokenKind::PipePipe)] = "PipePipe";
    names[std::to_underlying(TokenKind::ShiftLeft)] = "ShiftLeft";
    names[std::to_underlying(TokenKind::ShiftRight)] = "ShiftRight";
    names[std::to_underlying(TokenKind::PlusEqual)] = "PlusEqual";
    names[std::to_underlying(TokenKind::MinusEqual)] = "MinusEqual";
    names[std::to_underlying(TokenKind::StarEqual)] = "StarEqual";
    names[std::to_underlying(TokenKind::SlashEqual)] = "SlashEqual";
    names[std::to_underlying(TokenKind::PercentEqual)] = "PercentEqual";
    names[std::to_underlying(TokenKind::AmpersandEqual)] = "AmpersandEqual";
    names[std::to_underlying(TokenKind::PipeEqual)] = "PipeEqual";
    names[std::to_underlying(TokenKind::CaretEqual)] = "CaretEqual";
    names[std::to_underlying(TokenKind::ShiftLeftEqual)] = "ShiftLeftEqual";
    names[std::to_underlying(TokenKind::ShiftRightEqual)] = "ShiftRightEqual";
    return names;
}();

static_assert(
    []() consteval
    {
        for (const auto name : kTokenNames)
        {
            if (name.empty())
            {
                return false;
            }
        }
        return true;
    }());

[[nodiscard]] constexpr std::string_view lookupTokenName(TokenKind kind) noexcept
{
    const auto index = std::to_underlying(kind);
    return index < kTokenNames.size() ? kTokenNames[index] : "Unknown";
}

static_assert(lookupTokenName(TokenKind::EndOfFile) == "EndOfFile");
static_assert(lookupTokenName(TokenKind::ShiftRightEqual) == "ShiftRightEqual");
static_assert(lookupTokenName(static_cast<TokenKind>(255)) == "Unknown");
} // namespace

std::string_view tokenKindName(TokenKind kind) noexcept
{
    return lookupTokenName(kind);
}

bool isPrimitiveTypeToken(TokenKind kind) noexcept
{
    return kind >= TokenKind::KwBool && kind <= TokenKind::KwString;
}

} // namespace litrity
