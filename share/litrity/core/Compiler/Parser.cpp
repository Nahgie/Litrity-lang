#include "Compiler/Parser.h"

#include <cstdint>
#include <string_view>
#include <vector>
#include <utility>

namespace litrity
{
namespace
{

constexpr std::size_t kMaximumParserRecursionDepth = 256;

constexpr ContainerKind contextualContainerKind(std::string_view name) noexcept
{
    for (auto value = static_cast<std::uint32_t>(ContainerKind::List);
         value <= static_cast<std::uint32_t>(ContainerKind::Matrix);
         ++value)
    {
        const auto kind = static_cast<ContainerKind>(value);
        if (kind != ContainerKind::FlatMap && containerKindName(kind) == name)
        {
            return kind;
        }
    }
    return ContainerKind::Invalid;
}

constexpr std::uint8_t binaryPrecedence(TokenKind operation) noexcept
{
    switch (operation)
    {
    case TokenKind::PipePipe:
    case TokenKind::KwOr:
        return 1;
    case TokenKind::AmpersandAmpersand:
    case TokenKind::KwAnd:
        return 2;
    case TokenKind::Pipe:
        return 3;
    case TokenKind::Caret:
        return 4;
    case TokenKind::Ampersand:
        return 5;
    case TokenKind::EqualEqual:
    case TokenKind::BangEqual:
        return 6;
    case TokenKind::Less:
    case TokenKind::LessEqual:
    case TokenKind::Greater:
    case TokenKind::GreaterEqual:
        return 7;
    case TokenKind::ShiftLeft:
    case TokenKind::ShiftRight:
        return 8;
    case TokenKind::Plus:
    case TokenKind::Minus:
        return 9;
    case TokenKind::Star:
    case TokenKind::Slash:
    case TokenKind::Percent:
        return 10;
    default:
        return 0;
    }
}

Expr primaryValue(const Token& token) noexcept
{
    Expr expression{.range = token.range};
    switch (token.kind)
    {
    case TokenKind::IntegerLiteral:
        expression.kind = ExprKind::IntegerLiteral;
        expression.text = token.lexeme;
        break;
    case TokenKind::FloatLiteral:
        expression.kind = ExprKind::FloatLiteral;
        expression.text = token.lexeme;
        break;
    case TokenKind::CharacterLiteral:
        expression.kind = ExprKind::CharacterLiteral;
        expression.text = token.lexeme;
        break;
    case TokenKind::KwTrue:
    case TokenKind::KwFalse:
        expression.kind = ExprKind::BooleanLiteral;
        expression.booleanValue = token.kind == TokenKind::KwTrue;
        break;
    case TokenKind::StringLiteral:
    case TokenKind::RawStringLiteral:
        expression.kind = ExprKind::StringLiteral;
        expression.operation = token.kind;
        expression.text = token.lexeme;
        break;
    case TokenKind::Identifier:
    case TokenKind::KwSelf:
        expression.kind = ExprKind::Name;
        expression.text = token.lexeme;
        break;
    default:
        break;
    }
    return expression;
}

struct RecursionDepthGuard
{
    std::size_t& depth;

    ~RecursionDepthGuard()
    {
        --depth;
    }
};

SourceRange combinedRange(SourceRange first, SourceRange second)
{
    return SourceRange{
        .sourceId = first.sourceId,
        .beginOffset = first.beginOffset,
        .endOffset = second.endOffset,
    };
}

} // namespace

Parser::Parser(std::span<const Token> tokens,
               const SourceManager& sources,
               DiagnosticSink& diagnostics,
               Ast& ast,
               ModuleId moduleId,
               bool nativeEnabled,
               std::stop_token stop)
    : tokens_(tokens)
    , sources_(sources)
    , diagnostics_(diagnostics)
    , ast_(ast)
    , moduleId_(moduleId)
    , nativeEnabled_(nativeEnabled)
    , stop_(std::move(stop))
{
}

bool Parser::parse()
{
    if (stop_.stop_requested())
    {
        return false;
    }

    if (tokens_.empty() || tokens_.back().kind != TokenKind::EndOfFile)
    {
        diagnostics_.error(DiagnosticCode::InternalFailure, {}, "parser token stream is missing its end marker");
        return false;
    }

    while (!isAtEnd())
    {
        const std::size_t startIndex = index_;
        parseTopLevelItem();
        if (index_ == startIndex && !isAtEnd())
        {
            advance();
        }
    }

    return !stop_.stop_requested() && !diagnostics_.hasErrors();
}

const Token& Parser::current() const noexcept
{
    return tokens_[std::min<std::size_t>(index_, tokens_.size() - 1)];
}

const Token& Parser::previous() const noexcept
{
    return tokens_[index_ == 0 ? 0 : index_ - 1];
}

const Token& Parser::peek(std::size_t lookahead) const noexcept
{
    return tokens_[std::min<std::size_t>(index_ + lookahead, tokens_.size() - 1)];
}

bool Parser::isAtEnd() const noexcept
{
    return current().kind == TokenKind::EndOfFile;
}

bool Parser::check(TokenKind kind) const noexcept
{
    return current().kind == kind;
}

bool Parser::checkNext(TokenKind kind) const noexcept
{
    return peek(1).kind == kind;
}

bool Parser::contextual(std::string_view name, std::size_t lookahead) const noexcept
{
    const Token& token = peek(lookahead);
    return token.kind == TokenKind::Identifier && token.lexeme == name;
}

bool Parser::isFunctionDeclarationStart() const noexcept
{
    std::size_t offset = 0;
    if (peek(offset).kind == TokenKind::KwGlobal || peek(offset).kind == TokenKind::KwLocal)
    {
        ++offset;
    }
    if (peek(offset).kind == TokenKind::KwConst || peek(offset).kind == TokenKind::KwStatic)
    {
        ++offset;
    }
    for (std::uint32_t count = 0; count != 2; ++count)
    {
        if (!contextual("async", offset) && !contextual("generator", offset))
        {
            break;
        }
        ++offset;
    }
    return peek(offset).kind == TokenKind::KwFn;
}

bool Parser::isConcurrencyPrefix() const noexcept
{
    // Ordinary calls, member access and infix uses retain their existing AST.
    // Parenthesized forms require semantic name resolution before interpretation.
    switch (peek(1).kind)
    {
    case TokenKind::Identifier:
    case TokenKind::IntegerLiteral:
    case TokenKind::FloatLiteral:
    case TokenKind::CharacterLiteral:
    case TokenKind::StringLiteral:
    case TokenKind::RawStringLiteral:
    case TokenKind::KwTrue:
    case TokenKind::KwFalse:
    case TokenKind::KwSelf:
    case TokenKind::KwNot:
    case TokenKind::KwRef:
    case TokenKind::KwConst:
    case TokenKind::Bang:
    case TokenKind::Tilde:
        return true;
    default:
        // A primitive conversion or static primitive operation starts an
        // expression too (for example, yield string(value)). Adjacent type
        // tokens cannot be an ordinary infix use of a contextual identifier.
        return isPrimitiveType(peek(1).kind);
    }
}

bool Parser::match(TokenKind kind)
{
    if (!check(kind))
    {
        return false;
    }
    advance();
    return true;
}

const Token& Parser::advance()
{
    if (contextualTrial_)
    {
        ast_.spendContextualParseWork();
    }
    // The token stream already has an EOF sentinel. Unwind normal parser
    // productions through it; the caller discards the incomplete AST on stop.
    if (stop_.stop_requested())
    {
        index_ = tokens_.size() - 1;
        return current();
    }
    if (!isAtEnd())
    {
        ++index_;
    }
    return previous();
}

const Token& Parser::expect(DiagnosticCode code, TokenKind kind, const char* message)
{
    if (check(kind))
    {
        return advance();
    }

    error(code, current(), message);
    if (!isAtEnd())
    {
        return advance();
    }
    return current();
}

void Parser::parseTopLevelItem()
{
    if (check(TokenKind::Identifier) && current().lexeme == "native" && checkNext(TokenKind::KwInclude))
    {
        if (!nativeEnabled_)
        {
            error(DiagnosticCode::NativeHeaderConfigurationRequired,
                  current(),
                  "native header inclusion requires prepared project configuration; use the CMake native build");
        }
        parseNativeIncludeDeclaration();
        return;
    }
    if (check(TokenKind::KwFlags) && checkNext(TokenKind::KwGlobal))
    {
        error(DiagnosticCode::InvalidFlagsGlobalModifierOrder, current(), "'global' must precede 'flags enum'");
        advance();
        return;
    }

    if (check(TokenKind::KwLocal) &&
        (checkNext(TokenKind::KwStruct) || checkNext(TokenKind::KwEnum) || peek(1).kind == TokenKind::KwFlags))
    {
        error(DiagnosticCode::NominalLocalModifierForbidden,
              current(),
              "nominal type declarations are private by default and do not accept 'local'");
        advance();
        return;
    }

    if (check(TokenKind::KwInclude))
    {
        parseIncludeDeclaration();
        return;
    }

    if (check(TokenKind::KwStruct) || (check(TokenKind::KwGlobal) && checkNext(TokenKind::KwStruct)))
    {
        parseStructDeclaration();
        return;
    }

    if (check(TokenKind::KwEnum) || (check(TokenKind::KwFlags) && checkNext(TokenKind::KwEnum)) ||
        (check(TokenKind::KwGlobal) &&
         (checkNext(TokenKind::KwEnum) || (peek(1).kind == TokenKind::KwFlags && peek(2).kind == TokenKind::KwEnum))))
    {
        parseEnumDeclaration();
        return;
    }

    if (check(TokenKind::KwEntry))
    {
        parseEntryFunction();
        return;
    }

    const bool startsFunction =
        isFunctionDeclarationStart() || ((check(TokenKind::KwLocal) || check(TokenKind::KwGlobal)) &&
                                         (checkNext(TokenKind::KwConst) || checkNext(TokenKind::KwStatic)));
    if (startsFunction)
    {
        parseFunctionDeclaration();
        return;
    }

    if (check(TokenKind::KwConst) || check(TokenKind::KwGlobal) || check(TokenKind::KwLocal))
    {
        parseGlobalDeclaration();
        return;
    }

    error(DiagnosticCode::UnsupportedTopLevelConstruct, current(), "unsupported top-level declaration");
    synchronizeTopLevel();
}

void Parser::parseNativeIncludeDeclaration()
{
    const auto begin = advance().range;
    expect(DiagnosticCode::InternalFailure, TokenKind::KwInclude, "expected 'include'");
    if (!check(TokenKind::StringLiteral) && !check(TokenKind::RawStringLiteral))
    {
        error(DiagnosticCode::ExpectedNativeHeaderString, current(), "expected a configured native header string");
        synchronizeTopLevel();
        return;
    }
    const auto literal = advance();
    std::string_view libraryLiteral;
    TokenKind libraryLiteralKind = TokenKind::StringLiteral;
    SourceRange libraryRange;
    if (match(TokenKind::Colon))
    {
        if (!check(TokenKind::StringLiteral) && !check(TokenKind::RawStringLiteral))
        {
            error(DiagnosticCode::ExpectedNativeHeaderString, current(), "expected a native library string");
            synchronizeTopLevel();
            return;
        }
        const auto library = advance();
        libraryLiteral = library.lexeme;
        libraryLiteralKind = library.kind;
        libraryRange = library.range;
    }
    std::string_view alias;
    SourceRange aliasRange;
    if (check(TokenKind::Identifier) && current().lexeme == "using")
    {
        advance();
        const auto name =
            expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected native include alias");
        alias = name.lexeme;
        aliasRange = name.range;
    }
    const auto end =
        expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after native include").range;
    ast_.addNativeInclude({combinedRange(begin, end),
                           literal.lexeme,
                           literal.kind,
                           moduleId_,
                           alias,
                           aliasRange,
                           libraryLiteral,
                           libraryLiteralKind,
                           libraryRange});
}

void Parser::parseIncludeDeclaration()
{
    const Token& includeToken = expect(DiagnosticCode::InternalFailure, TokenKind::KwInclude, "expected 'include'");
    ModulePathComponentId firstComponent = kInvalidModulePathComponentId;
    ModulePathComponentId lastComponent = kInvalidModulePathComponentId;
    std::uint32_t componentCount = 0;
    std::string_view finalName;

    while (true)
    {
        const Token& component =
            expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected module path component");
        const ModulePathComponentId componentId = ast_.addModulePathComponent(ModulePathComponent{
            .range = component.range,
            .name = component.lexeme,
        });
        if (firstComponent == kInvalidModulePathComponentId)
        {
            firstComponent = componentId;
        }
        else
        {
            ast_.modulePathComponent(lastComponent).next = componentId;
        }
        lastComponent = componentId;
        finalName = component.lexeme;
        ++componentCount;
        if (!match(TokenKind::Dot))
        {
            break;
        }
    }

    const Token& semicolon =
        expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after include");
    ast_.addInclude(IncludeDecl{
        .range = combinedRange(includeToken.range, semicolon.range),
        .firstComponent = firstComponent,
        .componentCount = componentCount,
        .finalName = finalName,
        .module = moduleId_,
    });
}

void Parser::parseStructDeclaration()
{
    const Token startToken = current();
    const bool isGlobal = match(TokenKind::KwGlobal);
    expect(DiagnosticCode::InternalFailure, TokenKind::KwStruct, "expected 'struct'");
    const Token& name = expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected struct name");
    StructFieldId firstField = kInvalidStructFieldId;
    StructFieldId lastField = kInvalidStructFieldId;
    std::uint32_t fieldCount = 0;

    while (!isAtEnd() && !(check(TokenKind::Identifier) && checkNext(TokenKind::KwEnd)))
    {
        const Token& fieldName =
            expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected struct field name");
        expect(DiagnosticCode::ExpectedColon, TokenKind::Colon, "expected ':' after struct field name");
        const TypeSyntaxId type = parseType();
        ExprId defaultValue = kInvalidExprId;
        if (match(TokenKind::Equal))
        {
            defaultValue = parseExpression();
        }
        const Token& semicolon = expect(
            DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after struct field declaration");
        const StructFieldId fieldId = ast_.addStructField(StructField{
            .range = combinedRange(fieldName.range, semicolon.range),
            .nameRange = fieldName.range,
            .name = fieldName.lexeme,
            .type = type,
            .defaultValue = defaultValue,
        });
        if (firstField == kInvalidStructFieldId)
        {
            firstField = fieldId;
        }
        else
        {
            ast_.structField(lastField).next = fieldId;
        }
        lastField = fieldId;
        ++fieldCount;
    }

    const Token& endName =
        expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected struct name before 'end'");
    const Token& endToken = expect(DiagnosticCode::ExpectedEnd, TokenKind::KwEnd, "expected 'end' after struct name");
    if (endName.kind == TokenKind::Identifier && endName.lexeme != name.lexeme)
    {
        error(
            DiagnosticCode::ClosingIdentifierMismatch, endName, "struct end name must match the declared struct name");
    }
    ast_.addStruct(StructDecl{
        .range = combinedRange(startToken.range, endToken.range),
        .nameRange = name.range,
        .name = name.lexeme,
        .firstField = firstField,
        .fieldCount = fieldCount,
        .isGlobal = isGlobal,
        .module = moduleId_,
    });
}

void Parser::parseEnumDeclaration()
{
    const Token startToken = current();
    const bool isGlobal = match(TokenKind::KwGlobal);
    const bool isFlags = match(TokenKind::KwFlags);
    expect(DiagnosticCode::InternalFailure, TokenKind::KwEnum, "expected 'enum'");
    const Token& name = expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected enum name");
    expect(DiagnosticCode::ExpectedArrow, TokenKind::Arrow, "expected '->' before enum underlying type");

    const Token underlying = current();
    if (underlying.kind != TokenKind::KwI8 && underlying.kind != TokenKind::KwI16 &&
        underlying.kind != TokenKind::KwI32 && underlying.kind != TokenKind::KwI64 &&
        underlying.kind != TokenKind::KwU8 && underlying.kind != TokenKind::KwU16 &&
        underlying.kind != TokenKind::KwU32 && underlying.kind != TokenKind::KwU64)
    {
        error(DiagnosticCode::InvalidEnumUnderlyingType, underlying, "enum underlying type must be an integer type");
    }
    if (!isAtEnd())
    {
        advance();
    }

    EnumMemberId firstMember = kInvalidEnumMemberId;
    EnumMemberId lastMember = kInvalidEnumMemberId;
    std::uint32_t memberCount = 0;
    while (!isAtEnd() && !(check(TokenKind::Identifier) && checkNext(TokenKind::KwEnd)))
    {
        const Token& memberName =
            expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected enum member name");
        ExprId value = kInvalidExprId;
        SourceRange memberRange = memberName.range;
        if (match(TokenKind::Equal))
        {
            value = parseExpression();
            memberRange = combinedRange(memberName.range, ast_.expr(value).range);
        }

        const EnumMemberId memberId = ast_.addEnumMember(EnumMember{
            .range = memberRange,
            .nameRange = memberName.range,
            .name = memberName.lexeme,
            .value = value,
        });
        if (firstMember == kInvalidEnumMemberId)
        {
            firstMember = memberId;
        }
        else
        {
            ast_.enumMember(lastMember).next = memberId;
        }
        lastMember = memberId;
        ++memberCount;

        if (!match(TokenKind::Comma))
        {
            if (!(check(TokenKind::Identifier) && checkNext(TokenKind::KwEnd)))
            {
                error(DiagnosticCode::EnumMemberCommaRequired, current(), "expected ',' after enum member");
            }
            break;
        }
    }

    if (memberCount == 0)
    {
        error(DiagnosticCode::EnumRequiresMember, name, "enum must declare at least one member");
    }
    const Token& endName =
        expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected enum name before 'end'");
    const Token& endToken = expect(DiagnosticCode::ExpectedEnd, TokenKind::KwEnd, "expected 'end' after enum name");
    if (endName.kind == TokenKind::Identifier && endName.lexeme != name.lexeme)
    {
        error(DiagnosticCode::ClosingIdentifierMismatch, endName, "enum end name must match the declared enum name");
    }

    ast_.addEnum(EnumDecl{
        .range = combinedRange(startToken.range, endToken.range),
        .nameRange = name.range,
        .name = name.lexeme,
        .underlyingType = underlying.kind,
        .firstMember = firstMember,
        .memberCount = memberCount,
        .isFlags = isFlags,
        .isGlobal = isGlobal,
        .module = moduleId_,
    });
}

void Parser::parseGlobalDeclaration()
{
    const Token startToken = current();
    const bool isConst = match(TokenKind::KwConst);
    bool isGlobal = false;
    if (!isConst)
    {
        isGlobal = match(TokenKind::KwGlobal);
        if (!isGlobal)
        {
            expect(DiagnosticCode::InternalFailure, TokenKind::KwLocal, "expected 'local' or 'global'");
        }
    }

    const Token& name =
        expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected module variable name");
    expect(DiagnosticCode::ExpectedColon, TokenKind::Colon, "expected ':' after module variable name");
    const TypeSyntaxId declaredType = parseInitializedType(name, !isConst && !isGlobal, true);

    ExprId initializer = kInvalidExprId;
    StructInitItemId firstStructInitItem = kInvalidStructInitItemId;
    MapInitItemId firstMapInitItem = kInvalidMapInitItemId;
    GlobalInitializerKind initializerKind = GlobalInitializerKind::Expression;
    Token endToken;
    if (match(TokenKind::Equal))
    {
        if (check(TokenKind::Semicolon))
        {
            error(DiagnosticCode::ExpectedExpression, current(), "expected expression after '='");
            initializer = makeErrorExpr(current().range);
            endToken = advance();
        }
        else
        {
            initializer = parseExpression();
            endToken = expect(
                DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after module declaration");
        }
    }
    else if (ast_.type(declaredType).kind == TypeSyntaxKind::Map ||
             (ast_.type(declaredType).kind == TypeSyntaxKind::Container &&
              isMapContainerKind(ast_.type(declaredType).containerKind)))
    {
        if (isConst || isGlobal)
        {
            error(DiagnosticCode::ModuleInitializerRequiresLocal, name, "module block initializers must use 'local'");
        }
        initializerKind = GlobalInitializerKind::Map;
        firstMapInitItem = parseMapInitializerItems(name, endToken);
    }
    else if (ast_.type(declaredType).kind == TypeSyntaxKind::Named)
    {
        if (isConst || isGlobal)
        {
            error(DiagnosticCode::ModuleInitializerRequiresLocal, name, "module block initializers must use 'local'");
        }
        initializerKind = GlobalInitializerKind::Struct;
        firstStructInitItem = parseStructInitializerItems(name, endToken);
    }
    else
    {
        expect(DiagnosticCode::ExpectedEquals, TokenKind::Equal, "module variable must have an initializer");
        initializer = parseExpression();
        endToken =
            expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after module declaration");
    }

    ast_.addGlobal(GlobalDecl{
        .range = combinedRange(startToken.range, endToken.range),
        .nameRange = name.range,
        .name = name.lexeme,
        .declaredType = declaredType,
        .initializer = initializer,
        .firstStructInitItem = firstStructInitItem,
        .firstMapInitItem = firstMapInitItem,
        .initializerKind = initializerKind,
        .isConst = isConst,
        .isGlobal = isGlobal,
        .module = moduleId_,
    });
}

void Parser::parseEntryFunction()
{
    const Token& entryToken = expect(DiagnosticCode::InternalFailure, TokenKind::KwEntry, "expected 'entry'");
    while (contextual("async") || contextual("generator"))
    {
        error(DiagnosticCode::EntryConcurrencyModifierForbidden,
              advance(),
              "entry main must be ordinary; concurrency operations are allowed inside its body");
    }
    expect(DiagnosticCode::ExpectedFnAfterEntry, TokenKind::KwFn, "expected 'fn' after 'entry'");
    const Token& nameToken =
        expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected entry function name");

    if (nameToken.kind != TokenKind::Identifier)
    {
        synchronizeTopLevel();
        return;
    }
    if (nameToken.lexeme != "main")
    {
        error(DiagnosticCode::InvalidEntrySignature, nameToken, "entry function must be named 'main'");
    }

    ParameterId firstParameter = kInvalidParameterId;
    std::uint32_t parameterCount = 0;
    parseParameterList(firstParameter, parameterCount);
    expect(DiagnosticCode::ExpectedArrow, TokenKind::Arrow, "expected '->' before entry return type");
    const Token& returnToken =
        expect(DiagnosticCode::InvalidEntrySignature, TokenKind::KwI32, "entry return type must be i32");
    const TypeSyntaxId returnType = ast_.addType(TypeSyntax{
        .kind = TypeSyntaxKind::Primitive,
        .range = returnToken.range,
        .primitive = returnToken.kind,
    });

    inEntryFunction_ = true;
    currentFunctionName_ = nameToken.lexeme;
    const BlockId body = parseBlock(BlockTerminator::Function);
    inEntryFunction_ = false;
    currentFunctionName_ = {};
    const Token& endName =
        expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected function name before 'end'");
    expect(DiagnosticCode::ExpectedEnd, TokenKind::KwEnd, "expected 'end' after function name");

    if (endName.kind == TokenKind::Identifier && endName.lexeme != nameToken.lexeme)
    {
        error(DiagnosticCode::ClosingIdentifierMismatch,
              endName,
              "function end name must match the declared function name");
    }

    ast_.addFunction(FunctionDecl{
        .range = combinedRange(entryToken.range, previous().range),
        .nameRange = nameToken.range,
        .name = nameToken.lexeme,
        .returnType = returnType,
        .body = body,
        .firstParameter = firstParameter,
        .parameterCount = parameterCount,
        .isEntry = true,
        .module = moduleId_,
    });
}

void Parser::parseFunctionDeclaration()
{
    const Token startToken = current();
    bool isGlobal = false;
    bool isLocal = false;
    bool isConstMethod = false;
    bool isStaticMethod = false;

    if (match(TokenKind::KwGlobal))
    {
        isGlobal = true;
    }
    else if (match(TokenKind::KwLocal))
    {
        isLocal = true;
    }

    if (match(TokenKind::KwConst))
    {
        isConstMethod = true;
    }
    else if (match(TokenKind::KwStatic))
    {
        isStaticMethod = true;
    }

    FunctionKind kind = FunctionKind::Ordinary;
    while (contextual("async") || contextual("generator"))
    {
        const Token modifier = advance();
        if (kind != FunctionKind::Ordinary)
        {
            error(DiagnosticCode::InvalidConcurrencyModifier,
                  modifier,
                  "async and generator modifiers cannot be combined or repeated");
        }
        else
        {
            kind = modifier.lexeme == "async" ? FunctionKind::Async : FunctionKind::Generator;
        }
    }

    expect(DiagnosticCode::ExpectedFunctionKeyword, TokenKind::KwFn, "expected 'fn'");
    const Token& firstName =
        expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected function name");
    std::string_view ownerTypeName;
    Token nameToken = firstName;
    if (match(TokenKind::Dot))
    {
        ownerTypeName = firstName.lexeme;
        nameToken = expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected method name after '.'");
    }

    switch (kind)
    {
    case FunctionKind::Async:
        if (isConstMethod || (!ownerTypeName.empty() && !isStaticMethod))
        {
            error(DiagnosticCode::InvalidConcurrencyFunctionPlacement,
                  firstName,
                  "async functions must be free functions or static methods");
        }
        break;
    case FunctionKind::Generator:
        if (isConstMethod || isStaticMethod || !ownerTypeName.empty())
        {
            error(DiagnosticCode::InvalidConcurrencyFunctionPlacement, firstName, "generators must be free functions");
        }
        break;
    case FunctionKind::Ordinary:
        break;
    }

    ParameterId firstParameter = kInvalidParameterId;
    std::uint32_t parameterCount = 0;
    parseParameterList(firstParameter, parameterCount);

    if (kind == FunctionKind::Generator)
    {
        for (auto parameter = firstParameter; parameter != kInvalidParameterId;
             parameter = ast_.parameter(parameter).next)
        {
            const auto& declaration = ast_.parameter(parameter);
            if (ast_.type(declaration.type).kind == TypeSyntaxKind::Ref)
            {
                diagnostics_.error(DiagnosticCode::GeneratorReferenceParameterForbidden,
                                   declaration.range,
                                   "generator parameters cannot be references");
            }
        }
    }

    TypeSyntaxId returnType = ast_.addType(TypeSyntax{
        .kind = TypeSyntaxKind::Void,
        .range = nameToken.range,
        .primitive = TokenKind::KwVoid,
    });
    const FunctionKind previousKind = currentFunctionKind_;
    currentFunctionKind_ = kind;
    currentFunctionName_ = nameToken.lexeme;
    std::vector<ReturnPrefix> prefixes;
    if (match(TokenKind::Arrow))
    {
        prefixes = parseReturnPrefixes();
        returnType = prefixes.front().type;
    }
    if (kind == FunctionKind::Generator && ast_.type(returnType).kind == TypeSyntaxKind::Void)
    {
        error(DiagnosticCode::GeneratorElementTypeRequired,
              nameToken,
              "generator declaration requires a non-void yielded element type");
    }

    const BlockId body = parseBlock(BlockTerminator::Function);
    currentFunctionKind_ = previousKind;
    currentFunctionName_ = {};
    const Token& endName =
        expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected function name before 'end'");
    const Token& endToken = expect(DiagnosticCode::ExpectedEnd, TokenKind::KwEnd, "expected 'end' after function name");
    if (endName.kind == TokenKind::Identifier && endName.lexeme != nameToken.lexeme)
    {
        error(DiagnosticCode::ClosingIdentifierMismatch,
              endName,
              "function end name must match the declared function name");
    }

    std::vector<FunctionSyntaxAlternative> alternatives;
    for (const auto& prefix : prefixes)
    {
        auto alternativeBody = body;
        if (prefix.statement != kInvalidStatementId)
        {
            const auto common = ast_.block(body);
            alternativeBody = ast_.addBlock(combinedRange(ast_.statement(prefix.statement).range, common.range));
            ast_.block(alternativeBody).firstStatement = prefix.statement;
            ast_.block(alternativeBody).lastStatement =
                common.lastStatement == kInvalidStatementId ? prefix.statement : common.lastStatement;
            ast_.statement(prefix.statement).next = common.firstStatement;
        }
        alternatives.push_back({prefix.type, alternativeBody, prefix.expressionBegin, prefix.expressionEnd});
    }
    const auto function = ast_.addFunction(FunctionDecl{
        .range = combinedRange(startToken.range, endToken.range),
        .nameRange = nameToken.range,
        .name = nameToken.lexeme,
        .ownerTypeName = ownerTypeName,
        .returnType = returnType,
        .body = alternatives.empty() ? body : alternatives.front().body,
        .firstParameter = firstParameter,
        .parameterCount = parameterCount,
        .kind = kind,
        .isGlobal = isGlobal,
        .isLocal = isLocal,
        .isConstMethod = isConstMethod,
        .isStaticMethod = isStaticMethod,
        .module = moduleId_,
    });
    ast_.addFunctionAlternatives(function, alternatives);
}

void Parser::parseParameterList(ParameterId& firstParameter, std::uint32_t& parameterCount)
{
    expect(DiagnosticCode::ExpectedLeftParenthesis, TokenKind::LeftParenthesis, "expected '(' before parameters");
    ParameterId lastParameter = kInvalidParameterId;

    while (!check(TokenKind::RightParenthesis) && !isAtEnd())
    {
        const Token& name =
            expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected parameter name");
        expect(DiagnosticCode::ExpectedColon, TokenKind::Colon, "expected ':' after parameter name");

        const TypeSyntaxId type = parseType();
        const SourceRange parameterRange = combinedRange(name.range, ast_.type(type).range);

        const ParameterId parameterId = ast_.addParameter(Parameter{
            .range = parameterRange,
            .nameRange = name.range,
            .name = name.lexeme,
            .type = type,
        });
        if (firstParameter == kInvalidParameterId)
        {
            firstParameter = parameterId;
        }
        else
        {
            ast_.parameter(lastParameter).next = parameterId;
        }
        lastParameter = parameterId;
        ++parameterCount;

        if (!match(TokenKind::Comma))
        {
            break;
        }
        if (check(TokenKind::RightParenthesis))
        {
            break;
        }
    }
    expect(DiagnosticCode::ExpectedRightParenthesis, TokenKind::RightParenthesis, "expected ')' after parameters");
}

std::vector<Parser::ReturnPrefix> Parser::parseReturnPrefixes()
{
    const auto start = index_;
    DiagnosticSink greedyDiagnostics;
    Parser greedy(tokens_, sources_, greedyDiagnostics, ast_, moduleId_, nativeEnabled_, stop_);
    greedy.index_ = start;
    greedy.currentFunctionKind_ = currentFunctionKind_;
    std::vector<std::size_t> starts;
    greedy.contextualTypeStarts_ = &starts;
    const auto greedyExpressionBegin = ast_.expressions().size();
    const auto greedyType = greedy.parseType(true);
    const auto typeEnd = greedy.index_;
    if (starts.empty())
    {
        index_ = typeEnd;
        diagnostics_.append(std::move(greedyDiagnostics));
        return {{greedyType}};
    }

    std::vector<ReturnPrefix> prefixes;
    std::size_t join = typeEnd;
    const auto resourceFailure = [](const DiagnosticSink& diagnostics)
    {
        for (const auto& diagnostic : diagnostics.diagnostics())
        {
            if (diagnostic.code == DiagnosticCode::ParserNestingLimitExceeded)
            {
                throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                "contextual type prefix exceeds parser nesting limit"};
            }
        }
    };
    resourceFailure(greedyDiagnostics);
    ast_.setExpressionsSelected(greedyExpressionBegin, ast_.expressions().size(), false);
    for (const auto stop : starts)
    {
        DiagnosticSink trialDiagnostics;
        Parser trial(tokens_, sources_, trialDiagnostics, ast_, moduleId_, nativeEnabled_, stop_);
        trial.index_ = start;
        trial.currentFunctionKind_ = currentFunctionKind_;
        trial.contextualTypeStop_ = stop;
        trial.contextualTrial_ = true;
        const auto expressionBegin = ast_.expressions().size();
        const auto type = trial.parseType(true);
        if (trialDiagnostics.hasErrors() || trial.index_ >= typeEnd)
        {
            resourceFailure(trialDiagnostics);
            ast_.setExpressionsSelected(expressionBegin, ast_.expressions().size(), false);
            continue;
        }
        // Ambiguous return suffixes can share the first expression's semicolon.
        // Types followed by a structured statement cannot form a valid old
        // expression prefix, so the ordinary block parser owns that body once.
        const auto prefix = trial.parseStatement();
        const auto expressionEnd = ast_.expressions().size();
        ast_.setExpressionsSelected(expressionBegin, expressionEnd, false);
        resourceFailure(trialDiagnostics);
        if (!trialDiagnostics.hasErrors() && trial.index_ >= typeEnd)
        {
            if (!prefixes.empty() && join != trial.index_)
            {
                throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                                "contextual return prefixes have different statement boundaries"};
            }
            join = trial.index_;
            prefixes.push_back({type, prefix, expressionBegin, expressionEnd});
        }
    }
    if (!greedyDiagnostics.hasErrors())
    {
        if (prefixes.empty())
        {
            prefixes.push_back({greedyType});
            join = typeEnd;
        }
        else
        {
            greedy.contextualTypeStarts_ = nullptr;
            greedy.contextualTrial_ = true;
            const auto expressionBegin = ast_.expressions().size();
            const auto prefix = greedy.parseStatement();
            const auto expressionEnd = ast_.expressions().size();
            ast_.setExpressionsSelected(expressionBegin, expressionEnd, false);
            resourceFailure(greedyDiagnostics);
            if (!greedyDiagnostics.hasErrors() && greedy.index_ == join)
            {
                prefixes.push_back({greedyType, prefix, expressionBegin, expressionEnd});
            }
        }
    }
    if (prefixes.empty())
    {
        diagnostics_.append(std::move(greedyDiagnostics));
        prefixes.push_back({greedyType});
        join = typeEnd;
    }
    index_ = join;
    return prefixes;
}

TypeSyntaxId Parser::parseInitializedType(const Token& name, bool namedBlockAllowed, bool moduleScope)
{
    // Only a named field assignment can also be the beginning of a contextual
    // element type followed by '='. Parse that initializer once in isolation.
    if (!namedBlockAllowed || !check(TokenKind::Identifier) || !checkNext(TokenKind::Identifier) ||
        peek(2).kind != TokenKind::Equal || contextualContainerKind(current().lexeme) == ContainerKind::Invalid)
    {
        return parseType();
    }
    DiagnosticSink candidateDiagnostics;
    Parser candidate(tokens_, sources_, candidateDiagnostics, ast_, moduleId_, nativeEnabled_, stop_);
    candidate.index_ = index_;
    candidate.contextualTypeStop_ = index_;
    candidate.contextualTrial_ = true;
    candidate.currentFunctionKind_ = currentFunctionKind_;
    candidate.currentFunctionName_ = currentFunctionName_;
    candidate.inEntryFunction_ = inEntryFunction_;
    candidate.recursionDepth_ = recursionDepth_ + 1;
    const auto expressionBegin = ast_.expressions().size();
    const auto type = candidate.parseType();
    const auto typeEnd = candidate.index_;
    Token end;
    const auto first = candidate.parseStructInitializerItems(name, end);
    const auto initializerEnd = candidate.index_;
    auto tail = kInvalidBlockId;
    const bool sameFunctionClose = !moduleScope && functionBodyStatement_ && name.lexeme == currentFunctionName_;
    if (!candidateDiagnostics.hasErrors() && sameFunctionClose)
    {
        // A same-named local close may instead close its function. Reuse a
        // successfully parsed ordinary suffix; do not parse an old body twice.
        tail = candidate.parseBlock(BlockTerminator::Function);
        if (!candidate.isFunctionTerminator() || candidate.current().lexeme != currentFunctionName_)
        {
            candidateDiagnostics.error(DiagnosticCode::ClosingIdentifierMismatch,
                                       candidate.current().range,
                                       "contextual initializer has no enclosing function continuation");
        }
    }
    for (const auto& diagnostic : candidateDiagnostics.diagnostics())
    {
        if (diagnostic.code == DiagnosticCode::ParserNestingLimitExceeded)
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                            "contextual initializer exceeds parser nesting limit"};
        }
    }
    if (stop_.stop_requested() || candidateDiagnostics.hasErrors())
    {
        ast_.setExpressionsSelected(expressionBegin, ast_.expressions().size(), false);
        return parseType();
    }
    index_ = typeEnd;
    preparedInitializer_ = {first, end, initializerEnd, true};
    if (tail != kInvalidBlockId)
    {
        preparedBlockTail_ = tail;
        preparedBlockTailIndex_ = candidate.index_;
    }
    return type;
}

TypeSyntaxId Parser::parseType(bool allowVoid, bool stopAtLineBreakBeforeArray)
{
    const Token startToken = current();
    if (!enterRecursiveProduction())
    {
        return ast_.addType(TypeSyntax{.range = startToken.range});
    }
    RecursionDepthGuard recursionGuard{recursionDepth_};

    if (allowVoid && match(TokenKind::KwVoid))
    {
        return ast_.addType(TypeSyntax{
            .kind = TypeSyntaxKind::Void,
            .range = startToken.range,
            .primitive = startToken.kind,
        });
    }

    if ((check(TokenKind::KwConst) && checkNext(TokenKind::KwRef)) || check(TokenKind::KwRef))
    {
        const bool constRef = match(TokenKind::KwConst);
        expect(DiagnosticCode::InternalFailure, TokenKind::KwRef, "expected 'ref'");
        const TypeSyntaxId target = parseType();
        return ast_.addType(TypeSyntax{
            .kind = TypeSyntaxKind::Ref,
            .range = combinedRange(startToken.range, ast_.type(target).range),
            .first = target,
            .constRef = constRef,
        });
    }

    if (match(TokenKind::KwMap))
    {
        const TypeSyntaxId key = parseType();
        expect(DiagnosticCode::ExpectedArrow, TokenKind::Arrow, "expected '->' between map key and value types");
        const TypeSyntaxId value = parseType(false, true);
        return ast_.addType(TypeSyntax{
            .kind = TypeSyntaxKind::Map,
            .range = combinedRange(startToken.range, ast_.type(value).range),
            .first = key,
            .second = value,
            .containerKind = ContainerKind::FlatMap,
        });
    }

    if (check(TokenKind::Identifier) && !checkNext(TokenKind::Dot) && index_ != contextualTypeStop_ &&
        (isPrimitiveType(peek(1).kind) || peek(1).kind == TokenKind::Identifier || peek(1).kind == TokenKind::KwMap ||
         peek(1).kind == TokenKind::KwRef || peek(1).kind == TokenKind::KwConst))
    {
        const auto kind = contextualContainerKind(current().lexeme);
        if (kind != ContainerKind::Invalid)
        {
            if (contextualTypeStarts_ != nullptr)
            {
                contextualTypeStarts_->push_back(index_);
            }
            advance();
            const auto first = parseType();
            auto second = kInvalidTypeSyntaxId;
            if (isMapContainerKind(kind))
            {
                expect(
                    DiagnosticCode::ExpectedArrow, TokenKind::Arrow, "expected '->' between map key and value types");
                second = parseType(false, true);
            }
            return ast_.addType(TypeSyntax{
                .kind = TypeSyntaxKind::Container,
                .range =
                    combinedRange(startToken.range, ast_.type(second == kInvalidTypeSyntaxId ? first : second).range),
                .first = first,
                .second = second,
                .containerKind = kind,
            });
        }
    }

    TypeSyntaxId base = kInvalidTypeSyntaxId;
    if (isPrimitiveType(current().kind))
    {
        const Token token = advance();
        base = ast_.addType(TypeSyntax{
            .kind = TypeSyntaxKind::Primitive,
            .range = token.range,
            .primitive = token.kind,
        });
    }
    else if (check(TokenKind::Identifier))
    {
        const Token token = advance();
        const bool qualified = match(TokenKind::Dot);
        const Token& name = qualified ? expect(DiagnosticCode::ExpectedIdentifier,
                                               TokenKind::Identifier,
                                               "expected type name after module access name")
                                      : token;
        base = ast_.addType(TypeSyntax{
            .kind = TypeSyntaxKind::Named,
            .range = combinedRange(token.range, name.range),
            .name = name.lexeme,
            .moduleAccess = qualified ? token.lexeme : std::string_view{},
        });
    }
    else
    {
        error(DiagnosticCode::ExpectedTypeSyntax, current(), "expected type");
        if (!isAtEnd())
        {
            advance();
        }
        return ast_.addType(TypeSyntax{.range = startToken.range});
    }

    if (stopAtLineBreakBeforeArray && check(TokenKind::LeftBracket) && hasLineBreakBeforeCurrent())
    {
        return base;
    }
    if (!match(TokenKind::LeftBracket))
    {
        return base;
    }

    if (match(TokenKind::RightBracket))
    {
        return ast_.addType(TypeSyntax{
            .kind = TypeSyntaxKind::DynamicArray,
            .range = combinedRange(ast_.type(base).range, previous().range),
            .first = base,
        });
    }

    const ExprId length = parseExpression();
    const Token& right =
        expect(DiagnosticCode::ExpectedRightBracket, TokenKind::RightBracket, "expected ']' after fixed array length");
    return ast_.addType(TypeSyntax{
        .kind = TypeSyntaxKind::FixedArray,
        .range = combinedRange(ast_.type(base).range, right.range),
        .first = base,
        .lengthExpression = length,
    });
}

Parser::BlockParseState Parser::beginBlock(BlockTerminator isTerminator)
{
    return BlockParseState{.block = ast_.addBlock(current().range), .terminator = isTerminator};
}

bool Parser::isBlockTerminator(BlockTerminator terminator) const
{
    switch (terminator)
    {
    case BlockTerminator::Function:
        return isFunctionTerminator();
    case BlockTerminator::If:
        return isIfBranchTerminator();
    case BlockTerminator::While:
        return isWhileTerminator();
    case BlockTerminator::For:
        return isForTerminator();
    case BlockTerminator::Foreach:
        return isForeachTerminator();
    case BlockTerminator::Switch:
        return isSwitchClauseTerminator();
    }
    return false;
}

BlockId Parser::parseBlock(BlockTerminator isTerminator)
{
    BlockParseState block = beginBlock(isTerminator);
    auto startToken = index_;
    auto startExpressions = ast_.expressions().size();
    const auto startArguments = ast_.argumentCount();
    constexpr unsigned sampleSize = 4;
    constexpr std::size_t sampleArguments = 16;
    unsigned sampledStatements = 0;
    bool sampling = true;
    std::vector<StatementParseState> pending;
    while (true)
    {
        if (isAtEnd() || isBlockTerminator(block.terminator))
        {
            ast_.block(block.block).range.endOffset = current().range.beginOffset;
            if (pending.empty())
            {
                return block.block;
            }
            StatementParseState& state = pending.back();
            if (resumeStructuredStatement(state, block.block, block))
            {
                continue;
            }
            block = state.parent;
            ast_.appendStatement(block.block, ast_.addStatement(state.statement));
            pending.pop_back();
            continue;
        }

        switch (current().kind)
        {
        case TokenKind::KwIf:
        case TokenKind::KwWhile:
        case TokenKind::KwFor:
        case TokenKind::KwForeach:
        case TokenKind::KwSwitch:
        {
            StatementParseState state{.parent = block};
            if (beginStructuredStatement(state, block))
            {
                pending.push_back(std::move(state));
            }
            else
            {
                ast_.appendStatement(block.block, ast_.addStatement(state.statement));
            }
            continue;
        }
        default:
            break;
        }

        const std::size_t before = index_;
        functionBodyStatement_ = block.terminator == BlockTerminator::Function && pending.empty();
        const StatementId statementId = parseStatement();
        functionBodyStatement_ = false;
        ast_.appendStatement(block.block, statementId);
        if (sampling)
        {
            const auto arguments = ast_.argumentCount() - startArguments;
            if (arguments == 0)
            {
                startToken = index_;
                startExpressions = ast_.expressions().size();
            }
            else if (++sampledStatements == sampleSize || arguments >= sampleArguments)
            {
                // A wide call supplies a full argument sample early. Growing now
                // avoids retaining several intermediate AST buffers in the arena.
                sampling = false;
                const auto consumed = index_ - startToken;
                const auto remaining = tokens_.size() - index_;
                if (arguments >= sampleSize && consumed != 0 && remaining >= consumed)
                {
                    const auto batches = 1 + (remaining - 1) / consumed;
                    ast_.reserveCallNodes(ast_.expressions().size() - startExpressions,
                                          arguments,
                                          sampledStatements,
                                          batches);
                }
            }
        }
        if (preparedBlockTail_ != kInvalidBlockId)
        {
            auto& destination = ast_.block(block.block);
            const auto tail = ast_.block(preparedBlockTail_);
            ast_.statement(destination.lastStatement).next = tail.firstStatement;
            if (tail.lastStatement != kInvalidStatementId)
            {
                destination.lastStatement = tail.lastStatement;
            }
            index_ = preparedBlockTailIndex_;
            preparedBlockTail_ = kInvalidBlockId;
        }
        if (index_ == before && !isAtEnd())
        {
            advance();
        }
    }
}

StatementId Parser::parseStatement()
{
    const Token& token = current();
    switch (token.kind)
    {
    case TokenKind::KwLocal:
        return parseLocalDeclaration(true);
    case TokenKind::KwConst:
        return parseConstDeclaration();
    case TokenKind::KwReturn:
        return parseReturnStatement();
    case TokenKind::KwGoto:
        return parseGotoStatement();
    case TokenKind::KwBreak:
        return parseBreakOrContinue(StatementKind::Break);
    case TokenKind::KwContinue:
        return parseBreakOrContinue(StatementKind::Continue);
    case TokenKind::Identifier:
        if (token.lexeme == "yield")
        {
            const TokenKind next = peek(1).kind;
            switch (next)
            {
            case TokenKind::LeftBracket:
            case TokenKind::PlusPlus:
            case TokenKind::MinusMinus:
                return parseContextualYieldStatement();
            case TokenKind::Semicolon:
                return parseYieldStatement();
            case TokenKind::Minus:
            case TokenKind::Plus:
            case TokenKind::LeftParenthesis:
                if (currentFunctionKind_ == FunctionKind::Generator)
                {
                    return parseYieldStatement();
                }
                break;
            default:
                if (isConcurrencyPrefix())
                {
                    return parseYieldStatement();
                }
                break;
            }
        }
        if (checkNext(TokenKind::Colon))
        {
            return parseLabelStatement();
        }
        break;
    case TokenKind::Invalid:
        return ast_.addStatement(Statement{.kind = StatementKind::Error, .range = advance().range});
    default:
        break;
    }
    return parseExpressionOrAssignmentStatement();
}

StatementId Parser::parseConstDeclaration()
{
    const Token& constToken = expect(DiagnosticCode::InternalFailure, TokenKind::KwConst, "expected 'const'");
    const Token& name = expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected constant name");
    expect(DiagnosticCode::ExpectedColon, TokenKind::Colon, "expected ':' after constant name");

    const TypeSyntaxId declaredType = parseType();

    expect(DiagnosticCode::ExpectedEquals, TokenKind::Equal, "constant must have an initializer");
    const ExprId initializer = parseExpression();
    const Token& semicolon =
        expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after constant declaration");
    return ast_.addStatement(Statement{
        .kind = StatementKind::ConstDeclaration,
        .range = combinedRange(constToken.range, semicolon.range),
        .name = name.lexeme,
        .nameRange = name.range,
        .declaredType = declaredType,
        .firstExpression = initializer,
    });
}

StatementId Parser::parseGotoStatement()
{
    const Token& gotoToken = expect(DiagnosticCode::InternalFailure, TokenKind::KwGoto, "expected 'goto'");
    const Token& target =
        expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected goto target label");
    const Token& semicolon = expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after goto");
    return ast_.addStatement(Statement{
        .kind = StatementKind::Goto,
        .range = combinedRange(gotoToken.range, semicolon.range),
        .name = target.lexeme,
        .nameRange = target.range,
    });
}

StatementId Parser::parseLabelStatement()
{
    const Token& name = expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected label name");
    const Token& colon = expect(DiagnosticCode::ExpectedColon, TokenKind::Colon, "expected ':' after label name");
    return ast_.addStatement(Statement{
        .kind = StatementKind::Label,
        .range = combinedRange(name.range, colon.range),
        .name = name.lexeme,
        .nameRange = name.range,
    });
}

StatementId Parser::parseLocalDeclaration(bool requireLocalKeyword)
{
    const Token startToken = requireLocalKeyword
                                 ? expect(DiagnosticCode::InternalFailure, TokenKind::KwLocal, "expected 'local'")
                                 : current();
    const Token& name =
        expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected local variable name");

    if (requireLocalKeyword && match(TokenKind::Equal))
    {
        const ExprId initializer = parseExpression();
        const Token& semicolon =
            expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after local declaration");
        const Expr& value = ast_.expr(initializer);
        const bool parenthesizedSpawn = value.kind == ExprKind::Call && ast_.expr(value.first).kind == ExprKind::Name &&
                                        ast_.expr(value.first).text == "spawn";
        if (value.kind != ExprKind::Borrow && value.kind != ExprKind::Spawn && !parenthesizedSpawn)
        {
            error(DiagnosticCode::InferredLocalRequiresBorrowOrSpawn,
                  name,
                  "an inferred local declaration requires a borrow or spawn operation");
        }
        return ast_.addStatement(Statement{
            .kind = StatementKind::LocalDeclaration,
            .range = combinedRange(startToken.range, semicolon.range),
            .name = name.lexeme,
            .nameRange = name.range,
            .firstExpression = initializer,
        });
    }

    expect(DiagnosticCode::ExpectedColon, TokenKind::Colon, "expected ':' after local variable name");

    const TypeSyntaxId declaredType = parseInitializedType(name, true, false);

    if ((ast_.type(declaredType).kind == TypeSyntaxKind::Map ||
         (ast_.type(declaredType).kind == TypeSyntaxKind::Container &&
          isMapContainerKind(ast_.type(declaredType).containerKind))) &&
        !check(TokenKind::Equal))
    {
        Token endToken;
        const MapInitItemId firstItem = parseMapInitializerItems(name, endToken);
        return ast_.addStatement(Statement{
            .kind = StatementKind::MapInitialization,
            .range = combinedRange(startToken.range, endToken.range),
            .name = name.lexeme,
            .nameRange = name.range,
            .declaredType = declaredType,
            .firstMapInitItem = firstItem,
        });
    }

    if (ast_.type(declaredType).kind == TypeSyntaxKind::Named && !check(TokenKind::Equal))
    {
        Token endToken;
        const StructInitItemId firstItem = parseStructInitializerItems(name, endToken);
        return ast_.addStatement(Statement{
            .kind = StatementKind::StructInitialization,
            .range = combinedRange(startToken.range, endToken.range),
            .name = name.lexeme,
            .nameRange = name.range,
            .declaredType = declaredType,
            .firstStructInitItem = firstItem,
        });
    }

    expect(DiagnosticCode::ExpectedEquals, TokenKind::Equal, "all local variables must have an initializer");
    const ExprId initializer = parseExpression();
    const Token& semicolon =
        expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after local declaration");

    return ast_.addStatement(Statement{
        .kind = StatementKind::LocalDeclaration,
        .range = combinedRange(startToken.range, semicolon.range),
        .name = name.lexeme,
        .nameRange = name.range,
        .declaredType = declaredType,
        .firstExpression = initializer,
    });
}

StructInitItemId Parser::parseStructInitializerItems(const Token& variableName, Token& endToken)
{
    if (preparedInitializer_.ready)
    {
        const auto first = preparedInitializer_.first;
        endToken = preparedInitializer_.end;
        index_ = preparedInitializer_.endIndex;
        preparedInitializer_.ready = false;
        return first;
    }
    StructInitItemId firstItem = kInvalidStructInitItemId;
    StructInitItemId lastItem = kInvalidStructInitItemId;
    while (!isAtEnd() && !(check(TokenKind::Identifier) && checkNext(TokenKind::KwEnd)))
    {
        if (contextualTrial_ && diagnostics_.hasErrors())
        {
            break;
        }
        StructInitItem item;
        if (match(TokenKind::KwDefault))
        {
            item.range = previous().range;
            item.useDefaults = true;
            const Token& semicolon =
                expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after 'default'");
            item.range = combinedRange(item.range, semicolon.range);
        }
        else
        {
            // The closed time.ZonedDateTime descriptor owns the keyword field `local`.
            // Declaration identifiers remain reserved; semantic lookup validates this field.
            const Token& fieldName = check(TokenKind::KwLocal) ? advance()
                                                               : expect(DiagnosticCode::ExpectedIdentifier,
                                                                        TokenKind::Identifier,
                                                                        "expected struct field name or 'default'");
            expect(DiagnosticCode::ExpectedEquals, TokenKind::Equal, "expected '=' after struct field name");
            item.name = fieldName.lexeme;
            item.nameRange = fieldName.range;
            item.value = parseExpression();
            const Token& semicolon = expect(
                DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after struct field initializer");
            item.range = combinedRange(fieldName.range, semicolon.range);
        }
        const StructInitItemId itemId = ast_.addStructInitItem(item);
        if (firstItem == kInvalidStructInitItemId)
        {
            firstItem = itemId;
        }
        else
        {
            ast_.structInitItem(lastItem).next = itemId;
        }
        lastItem = itemId;
    }
    const Token& endName =
        expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected variable name before 'end'");
    endToken = expect(DiagnosticCode::ExpectedEnd, TokenKind::KwEnd, "expected 'end' after struct initializer name");
    if (endName.kind == TokenKind::Identifier && endName.lexeme != variableName.lexeme)
    {
        error(DiagnosticCode::ClosingIdentifierMismatch,
              endName,
              "struct initializer end name must match the variable name");
    }
    return firstItem;
}

MapInitItemId Parser::parseMapInitializerItems(const Token& variableName, Token& endToken)
{
    MapInitItemId firstItem = kInvalidMapInitItemId;
    MapInitItemId lastItem = kInvalidMapInitItemId;
    while (!isAtEnd() && !(check(TokenKind::Identifier) && checkNext(TokenKind::KwEnd)))
    {
        const Token& left =
            expect(DiagnosticCode::ExpectedMapEntryBracket, TokenKind::LeftBracket, "expected '[' before map key");
        const ExprId key = parseExpression();
        expect(DiagnosticCode::ExpectedRightBracket, TokenKind::RightBracket, "expected ']' after map key");
        expect(DiagnosticCode::ExpectedEquals, TokenKind::Equal, "expected '=' after map key");
        const ExprId value = parseExpression();
        const Token& semicolon =
            expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after map initializer entry");
        const MapInitItemId itemId = ast_.addMapInitItem(MapInitItem{
            .range = combinedRange(left.range, semicolon.range),
            .key = key,
            .value = value,
        });
        if (firstItem == kInvalidMapInitItemId)
        {
            firstItem = itemId;
        }
        else
        {
            ast_.mapInitItem(lastItem).next = itemId;
        }
        lastItem = itemId;
    }
    const Token& endName =
        expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected variable name before 'end'");
    endToken = expect(DiagnosticCode::ExpectedEnd, TokenKind::KwEnd, "expected 'end' after map initializer name");
    if (endName.kind == TokenKind::Identifier && endName.lexeme != variableName.lexeme)
    {
        error(DiagnosticCode::ClosingIdentifierMismatch,
              endName,
              "map initializer end name must match the variable name");
    }
    return firstItem;
}

StatementId Parser::parseContextualYieldStatement()
{
    const Token keyword = current();
    const auto start = index_;
    const auto parseAlternative = [&](bool yielding, std::size_t& end, bool& valid)
    {
        DiagnosticSink diagnostics;
        Parser trial(tokens_, sources_, diagnostics, ast_, moduleId_, nativeEnabled_, stop_);
        trial.index_ = start;
        trial.recursionDepth_ = recursionDepth_;
        trial.currentFunctionKind_ = currentFunctionKind_;
        trial.inEntryFunction_ = inEntryFunction_;
        trial.contextualTrial_ = true;
        ContextualStatementAlternative alternative;
        alternative.expressionBegin = ast_.expressions().size();
        alternative.statement = yielding ? trial.parseYieldStatement() : trial.parseExpressionOrAssignmentStatement();
        alternative.expressionEnd = ast_.expressions().size();
        ast_.setExpressionsSelected(alternative.expressionBegin, alternative.expressionEnd, false);
        for (const auto& diagnostic : diagnostics.diagnostics())
        {
            if (diagnostic.code == DiagnosticCode::ParserNestingLimitExceeded)
            {
                throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                "contextual yield exceeds parser nesting limit"};
            }
        }
        end = trial.index_;
        valid = !diagnostics.hasErrors();
        alternative.diagnostics = std::move(diagnostics).takeDiagnostics();
        return alternative;
    };
    // Name lookup belongs to semantic analysis. Parse the two bounded grammar
    // alternatives here; a failed variable interpretation must never fall back
    // to a successful yield when that variable is visible.
    std::size_t ordinaryEnd = start;
    std::size_t yieldingEnd = start;
    bool ordinaryValid = false;
    bool yieldingValid = false;
    ContextualYieldSyntax syntax{parseAlternative(false, ordinaryEnd, ordinaryValid),
                                 parseAlternative(true, yieldingEnd, yieldingValid)};
    if (ordinaryValid && yieldingValid && ordinaryEnd != yieldingEnd)
    {
        throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                        "contextual yield alternatives have different statement boundaries"};
    }
    if (ordinaryValid || yieldingValid)
    {
        index_ = ordinaryValid ? ordinaryEnd : yieldingEnd;
    }
    else
    {
        // Neither interpretation can be lowered. Recover the expression's
        // semicolon here, but defer its diagnostics until variable lookup.
        while (!isAtEnd() && !check(TokenKind::Semicolon))
        {
            ast_.spendContextualParseWork();
            advance();
        }
        match(TokenKind::Semicolon);
    }
    return ast_.addStatement(Statement{
        .kind = StatementKind::ContextualYield,
        .range = combinedRange(keyword.range, previous().range),
        .name = keyword.lexeme,
        .nameRange = keyword.range,
        .contextualYield = ast_.addContextualYield(std::move(syntax)),
    });
}

StatementId Parser::parseYieldStatement()
{
    const Token keyword = advance();
    const ExprId value = check(TokenKind::Semicolon) ? kInvalidExprId : parseExpression();
    if (value != kInvalidExprId && currentFunctionKind_ != FunctionKind::Generator)
    {
        error(DiagnosticCode::YieldOutsideGenerator, keyword, "yield with a value is valid only in a generator");
    }
    const Token& end = expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after yield");
    return ast_.addStatement(Statement{
        .kind = StatementKind::Yield,
        .range = combinedRange(keyword.range, end.range),
        .name = keyword.lexeme,
        .nameRange = keyword.range,
        .firstExpression = value,
    });
}

StatementId Parser::parseReturnStatement()
{
    const Token& returnToken = expect(DiagnosticCode::InternalFailure, TokenKind::KwReturn, "expected 'return'");
    ExprId expression = kInvalidExprId;
    if (!check(TokenKind::Semicolon))
    {
        expression = parseExpression();
        if (currentFunctionKind_ == FunctionKind::Generator)
        {
            error(DiagnosticCode::GeneratorReturnValueForbidden,
                  returnToken,
                  "generator return cannot have a value; use yield to produce an element");
        }
    }
    const Token& semicolon =
        expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after return");
    return ast_.addStatement(Statement{
        .kind = StatementKind::Return,
        .range = combinedRange(returnToken.range, semicolon.range),
        .firstExpression = expression,
    });
}

bool Parser::beginStructuredStatement(StatementParseState& state, BlockParseState& child)
{
    const Token& opening = advance();
    Statement& statement = state.statement;
    statement.range = opening.range;
    switch (opening.kind)
    {
    case TokenKind::KwIf:
        statement.kind = StatementKind::If;
        statement.firstExpression = parseExpression();
        child = beginBlock(BlockTerminator::If);
        return true;
    case TokenKind::KwWhile:
        statement.kind = StatementKind::While;
        statement.firstExpression = parseExpression();
        child = beginBlock(BlockTerminator::While);
        return true;
    case TokenKind::KwFor:
        statement.kind = StatementKind::For;
        statement.initializer = parseForInitializer();
        statement.firstExpression = parseExpression();
        expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after for condition");
        statement.secondExpression = parseExpression();
        child = beginBlock(BlockTerminator::For);
        return true;
    case TokenKind::KwForeach:
    {
        statement.kind = StatementKind::Foreach;
        const Token& binding =
            expect(DiagnosticCode::ExpectedIdentifier, TokenKind::Identifier, "expected foreach binding name");
        statement.name = binding.lexeme;
        statement.nameRange = binding.range;
        if (match(TokenKind::Comma))
        {
            const Token& second = expect(DiagnosticCode::ExpectedIdentifier,
                                         TokenKind::Identifier,
                                         "expected second foreach binding name after ','");
            statement.secondName = second.lexeme;
            statement.secondNameRange = second.range;
        }
        expect(DiagnosticCode::ExpectedForeachIn, TokenKind::KwIn, "expected 'in' after foreach binding");
        statement.firstExpression = parseExpression();
        child = beginBlock(BlockTerminator::Foreach);
        return true;
    }
    case TokenKind::KwSwitch:
        statement.kind = StatementKind::Switch;
        statement.firstExpression = parseExpression();
        return beginSwitchClause(state, child);
    default:
        return false;
    }
}

bool Parser::resumeStructuredStatement(StatementParseState& state, BlockId body, BlockParseState& child)
{
    Statement& statement = state.statement;
    switch (statement.kind)
    {
    case StatementKind::If:
        if (state.parsingElse)
        {
            statement.secondBlock = body;
        }
        else
        {
            if (statement.firstBlock == kInvalidBlockId)
            {
                statement.firstBlock = body;
            }
            else
            {
                state.branches.push_back(IfBranch{.condition = state.pendingCondition, .body = body});
            }
            if (match(TokenKind::KwElseIf))
            {
                state.pendingCondition = parseExpression();
                child = beginBlock(BlockTerminator::If);
                return true;
            }
            if (match(TokenKind::KwElse))
            {
                state.parsingElse = true;
                child = beginBlock(BlockTerminator::If);
                return true;
            }
        }
        finishStructuredStatement(statement);
        for (std::size_t index = state.branches.size(); index != 0; --index)
        {
            const IfBranch& branch = state.branches[index - 1];
            const StatementId nested = ast_.addStatement(Statement{
                .kind = StatementKind::If,
                .range = statement.range,
                .firstExpression = branch.condition,
                .firstBlock = branch.body,
                .secondBlock = statement.secondBlock,
            });
            const BlockId wrapper = ast_.addBlock(statement.range);
            ast_.appendStatement(wrapper, nested);
            statement.secondBlock = wrapper;
        }
        return false;
    case StatementKind::Switch:
    {
        state.clause.body = body;
        state.clause.range = combinedRange(state.clause.range, ast_.block(body).range);
        const SwitchCaseId caseId = ast_.addSwitchCase(state.clause);
        if (statement.firstSwitchCase == kInvalidSwitchCaseId)
        {
            statement.firstSwitchCase = caseId;
        }
        else
        {
            ast_.switchCase(state.lastCase).next = caseId;
        }
        state.lastCase = caseId;
        return beginSwitchClause(state, child);
    }
    default:
        statement.firstBlock = body;
        finishStructuredStatement(statement);
        return false;
    }
}

bool Parser::beginSwitchClause(StatementParseState& state, BlockParseState& child)
{
    while (!isAtEnd() && !(check(TokenKind::KwSwitch) && checkNext(TokenKind::KwEnd)))
    {
        const Token clauseToken = current();
        state.clause = SwitchCase{.range = clauseToken.range};
        ArgumentId lastValue = kInvalidArgumentId;
        if (match(TokenKind::KwCase))
        {
            while (!isAtEnd())
            {
                const ExprId value = parseExpression();
                const ArgumentId valueId = ast_.addArgument(Argument{
                    .range = ast_.expr(value).range,
                    .expression = value,
                });
                if (state.clause.firstValue == kInvalidArgumentId)
                {
                    state.clause.firstValue = valueId;
                }
                else
                {
                    ast_.argument(lastValue).next = valueId;
                }
                lastValue = valueId;
                ++state.clause.valueCount;
                if (!match(TokenKind::Comma))
                {
                    break;
                }
            }
        }
        else if (match(TokenKind::KwDefault))
        {
            state.clause.isDefault = true;
            if (state.foundDefault)
            {
                error(DiagnosticCode::DuplicateSwitchDefault,
                      clauseToken,
                      "switch statement may have only one default clause");
            }
            state.foundDefault = true;
        }
        else
        {
            error(DiagnosticCode::InvalidSwitchClauseStarter, current(), "expected 'case', 'default', or 'switch end'");
            if (!isAtEnd())
            {
                advance();
            }
            continue;
        }
        child = beginBlock(BlockTerminator::Switch);
        return true;
    }
    finishStructuredStatement(state.statement);
    return false;
}

void Parser::finishStructuredStatement(Statement& statement)
{
    const Token* endToken = nullptr;
    switch (statement.kind)
    {
    case StatementKind::If:
        expect(
            DiagnosticCode::ExpectedClosingConstructMarker, TokenKind::KwIf, "expected 'if end' to close if statement");
        endToken = &expect(DiagnosticCode::ExpectedEnd, TokenKind::KwEnd, "expected 'end' after closing 'if'");
        break;
    case StatementKind::While:
        expect(DiagnosticCode::ExpectedClosingConstructMarker,
               TokenKind::KwWhile,
               "expected 'while end' to close while statement");
        endToken = &expect(DiagnosticCode::ExpectedEnd, TokenKind::KwEnd, "expected 'end' after closing 'while'");
        break;
    case StatementKind::For:
        expect(DiagnosticCode::ExpectedClosingConstructMarker,
               TokenKind::KwFor,
               "expected 'for end' to close for statement");
        endToken = &expect(DiagnosticCode::ExpectedEnd, TokenKind::KwEnd, "expected 'end' after closing 'for'");
        break;
    case StatementKind::Foreach:
        expect(DiagnosticCode::ExpectedClosingConstructMarker,
               TokenKind::KwForeach,
               "expected 'foreach end' to close foreach statement");
        endToken = &expect(DiagnosticCode::ExpectedEnd, TokenKind::KwEnd, "expected 'end' after closing 'foreach'");
        break;
    case StatementKind::Switch:
        expect(DiagnosticCode::ExpectedClosingConstructMarker,
               TokenKind::KwSwitch,
               "expected 'switch end' to close switch statement");
        endToken = &expect(DiagnosticCode::ExpectedEnd, TokenKind::KwEnd, "expected 'end' after closing 'switch'");
        break;
    default:
        return;
    }
    statement.range = combinedRange(statement.range, endToken->range);
}

StatementId Parser::parseForInitializer()
{
    StatementId initializer = kInvalidStatementId;

    if (check(TokenKind::Identifier) && checkNext(TokenKind::Colon))
    {
        initializer = parseLocalDeclaration(false);
    }
    else
    {
        const ExprId target = parseExpression();
        const Token& equal = expect(DiagnosticCode::ExpectedEquals, TokenKind::Equal, "for initializer must use '='");
        const ExprId value = parseExpression();
        const Token& semicolon =
            expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after for initializer");
        initializer = ast_.addStatement(Statement{
            .kind = StatementKind::Assignment,
            .range = combinedRange(ast_.expr(target).range, semicolon.range),
            .operation = equal.kind,
            .firstExpression = target,
            .secondExpression = value,
        });
    }

    return initializer;
}

StatementId Parser::parseBreakOrContinue(StatementKind kind)
{
    const Token& keyword = advance();
    const Token& semicolon =
        expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after loop control statement");
    return ast_.addStatement(Statement{
        .kind = kind,
        .range = combinedRange(keyword.range, semicolon.range),
    });
}

StatementId Parser::parseExpressionOrAssignmentStatement()
{
    const ExprId left = parseExpression();
    if (isAssignmentOperator(current().kind))
    {
        const Token operation = advance();
        const ExprId right = parseExpression();
        const Token& semicolon =
            expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after assignment");
        return ast_.addStatement(Statement{
            .kind = StatementKind::Assignment,
            .range = combinedRange(ast_.expr(left).range, semicolon.range),
            .operation = operation.kind,
            .firstExpression = left,
            .secondExpression = right,
        });
    }

    const Token& semicolon =
        expect(DiagnosticCode::ExpectedSemicolon, TokenKind::Semicolon, "expected ';' after expression");
    return ast_.addStatement(Statement{
        .kind = StatementKind::Expression,
        .range = combinedRange(ast_.expr(left).range, semicolon.range),
        .firstExpression = left,
    });
}

ExprId Parser::parseExpression()
{
    // A delimiter ends a single name or literal without any postfix, infix or
    // conditional operator. Preserve both depth checks near the recursion limit.
    if (recursionDepth_ <= kMaximumParserRecursionDepth - 2)
    {
        switch (peek(1).kind)
        {
        case TokenKind::RightParenthesis:
        case TokenKind::Comma:
        case TokenKind::Semicolon:
        case TokenKind::Equal:
            switch (current().kind)
            {
            case TokenKind::Identifier:
            case TokenKind::IntegerLiteral:
            case TokenKind::FloatLiteral:
            case TokenKind::StringLiteral:
            case TokenKind::RawStringLiteral:
            case TokenKind::CharacterLiteral:
            case TokenKind::KwTrue:
            case TokenKind::KwFalse:
            case TokenKind::KwSelf:
                return parsePrimaryValue();
            default:
                break;
            }
            break;
        default:
            break;
        }
    }
    return parseConditionalExpression();
}

ExprId Parser::parseConditionalExpression()
{
    if (!enterRecursiveProduction())
    {
        return makeErrorExpr(current().range);
    }
    RecursionDepthGuard recursionGuard{recursionDepth_};

    const ExprId condition = parseBinaryExpression();
    if (!match(TokenKind::Question))
    {
        return condition;
    }

    const ExprId whenTrue = parseExpression();
    expect(DiagnosticCode::ExpectedColon, TokenKind::Colon, "expected ':' in conditional expression");
    const ExprId whenFalse = parseConditionalExpression();
    return ast_.addExpr(Expr{
        .kind = ExprKind::Conditional,
        .range = combinedRange(ast_.expr(condition).range, ast_.expr(whenFalse).range),
        .first = condition,
        .second = whenTrue,
        .third = whenFalse,
    });
}

ExprId Parser::parseBinaryExpression(std::uint8_t minimumPrecedence)
{
    ExprId left = parseUnaryExpression();
    while (true)
    {
        const std::uint8_t precedence = binaryPrecedence(current().kind);
        if (precedence < minimumPrecedence)
        {
            return left;
        }
        const Token operation = advance();
        const ExprId right = parseBinaryExpression(static_cast<std::uint8_t>(precedence + 1));
        left = makeBinary(left, operation, right);
    }
}

ExprId Parser::parseUnaryExpression()
{
    if (!enterRecursiveProduction())
    {
        return makeErrorExpr(current().range);
    }
    RecursionDepthGuard recursionGuard{recursionDepth_};

    if ((contextual("await") || contextual("spawn")) && isConcurrencyPrefix())
    {
        const Token keyword = advance();
        if (currentFunctionKind_ != FunctionKind::Async && !inEntryFunction_)
        {
            error(DiagnosticCode::AsyncOperationOutsideAsyncContext,
                  keyword,
                  "await and spawn require an async function or executable main body");
        }
        const ExprId operand = parseUnaryExpression();
        return ast_.addExpr(Expr{
            .kind = keyword.lexeme == "await" ? ExprKind::Await : ExprKind::Spawn,
            .range = combinedRange(keyword.range, ast_.expr(operand).range),
            .first = operand,
        });
    }

    if ((check(TokenKind::KwConst) && checkNext(TokenKind::KwRef)) || check(TokenKind::KwRef))
    {
        const Token startToken = current();
        const bool constRef = match(TokenKind::KwConst);
        expect(DiagnosticCode::InternalFailure, TokenKind::KwRef, "expected 'ref'");
        expect(DiagnosticCode::ExpectedLeftParenthesis, TokenKind::LeftParenthesis, "expected '(' after 'ref'");
        const ExprId operand = parseExpression();
        const Token& right = expect(DiagnosticCode::ExpectedRightParenthesis,
                                    TokenKind::RightParenthesis,
                                    "expected ')' after borrowed expression");
        return ast_.addExpr(Expr{
            .kind = ExprKind::Borrow,
            .operation = constRef ? TokenKind::KwConst : TokenKind::KwRef,
            .range = combinedRange(startToken.range, right.range),
            .first = operand,
        });
    }

    if (check(TokenKind::Bang) || check(TokenKind::KwNot) || check(TokenKind::Tilde) || check(TokenKind::Plus) ||
        check(TokenKind::Minus) || check(TokenKind::PlusPlus) || check(TokenKind::MinusMinus))
    {
        const Token operation = advance();
        const ExprId operand = parseUnaryExpression();
        return ast_.addExpr(Expr{
            .kind = ExprKind::Unary,
            .operation = operation.kind,
            .range = combinedRange(operation.range, ast_.expr(operand).range),
            .first = operand,
        });
    }

    return parsePostfixExpression();
}

ExprId Parser::parsePostfixExpression()
{
    ExprId expression = parsePrimaryExpression();
    while (true)
    {
        if (match(TokenKind::LeftParenthesis))
        {
            if (ast_.expr(expression).kind == ExprKind::Index)
            {
                makeNominalArrayTarget(expression);
            }
            ArgumentId firstArgument = kInvalidArgumentId;
            ArgumentId lastArgument = kInvalidArgumentId;
            std::uint32_t argumentCount = 0;
            std::string_view repeatedName;
            const auto append = [&](const Argument& argument)
            {
                const ArgumentId argumentId = ast_.addArgument(argument);
                if (firstArgument == kInvalidArgumentId)
                {
                    firstArgument = argumentId;
                }
                else
                {
                    ast_.argument(lastArgument).next = argumentId;
                }
                lastArgument = argumentId;
                ++argumentCount;
            };
            // A separator fixes the extent of a positional name or literal.
            // Trial and cancellable parses must account for each token in advance().
            if (!contextualTrial_ && !stop_.stop_possible() && recursionDepth_ <= kMaximumParserRecursionDepth - 2)
            {
                while (true)
                {
                    const auto separator = peek(1).kind;
                    if (separator != TokenKind::Comma && separator != TokenKind::RightParenthesis)
                    {
                        break;
                    }
                    const auto value = primaryValue(current());
                    if (value.kind == ExprKind::Error)
                    {
                        break;
                    }
                    if (argumentCount == 0 && separator == TokenKind::Comma && value.kind == ExprKind::Name)
                    {
                        repeatedName = value.text;
                    }
                    else if (!repeatedName.empty() && (argumentCount == kMaxExactLocalCallArguments ||
                                                       value.kind != ExprKind::Name || value.text != repeatedName))
                    {
                        repeatedName = {};
                    }
                    append(Argument{.range = value.range, .expression = ast_.addExpr(value)});
                    ++index_;
                    if (separator == TokenKind::RightParenthesis)
                    {
                        break;
                    }
                    ++index_;
                }
            }
            while (!check(TokenKind::RightParenthesis) && !isAtEnd())
            {
                repeatedName = {};
                std::string_view bindingName;
                SourceRange bindingNameRange;
                if (check(TokenKind::Identifier) && checkNext(TokenKind::Equal))
                {
                    const Token binding = advance();
                    advance();
                    bindingName = binding.lexeme;
                    bindingNameRange = binding.range;
                }
                const ExprId argumentExpr = parseExpression();
                append(Argument{.range = ast_.expr(argumentExpr).range,
                                .expression = argumentExpr,
                                .bindingName = bindingName,
                                .bindingNameRange = bindingNameRange});
                if (!match(TokenKind::Comma))
                {
                    break;
                }
                if (check(TokenKind::RightParenthesis))
                {
                    break;
                }
            }
            const Token& right = expect(
                DiagnosticCode::ExpectedRightParenthesis, TokenKind::RightParenthesis, "expected ')' after arguments");
            expression = ast_.addExpr(Expr{
                .kind = ExprKind::Call,
                .repeatedNameArguments = argumentCount > 1 && !repeatedName.empty(),
                .range = combinedRange(ast_.expr(expression).range, right.range),
                .first = expression,
                .firstArgument = firstArgument,
                .argumentCount = argumentCount,
            });
            continue;
        }

        if (match(TokenKind::LeftBracket))
        {
            const ExprId index = check(TokenKind::RightBracket) ? kInvalidExprId : parseExpression();
            const ExprId column = match(TokenKind::Comma) ? parseExpression() : kInvalidExprId;
            const Token& right =
                expect(DiagnosticCode::ExpectedRightBracket, TokenKind::RightBracket, "expected ']' after index");
            if (index == kInvalidExprId)
            {
                const auto& base = ast_.expr(expression);
                if (!check(TokenKind::LeftParenthesis) ||
                    (base.kind != ExprKind::Name &&
                     !(base.kind == ExprKind::Member && ast_.expr(base.first).kind == ExprKind::Name)))
                {
                    error(DiagnosticCode::ExpectedExpression, right, "expected an index expression");
                }
            }
            expression = ast_.addExpr(Expr{
                .kind = ExprKind::Index,
                .range = combinedRange(ast_.expr(expression).range, right.range),
                .first = expression,
                .second = index,
                .third = column,
            });
            continue;
        }

        if (match(TokenKind::Dot))
        {
            const auto& owner = ast_.expr(expression);
            const bool mapping = check(TokenKind::KwMap) && owner.kind == ExprKind::Name &&
                                 (owner.text == "ascii" || owner.text == "unicode");
            const Token& member = mapping || check(TokenKind::KwLocal) ? advance()
                                                                       : expect(DiagnosticCode::ExpectedIdentifier,
                                                                                TokenKind::Identifier,
                                                                                "expected member name after '.'");
            expression = ast_.addExpr(Expr{
                .kind = ExprKind::Member,
                .range = combinedRange(ast_.expr(expression).range, member.range),
                .first = expression,
                .text = member.lexeme,
            });
            continue;
        }

        if (check(TokenKind::PlusPlus) || check(TokenKind::MinusMinus))
        {
            const Token operation = advance();
            expression = ast_.addExpr(Expr{
                .kind = ExprKind::Unary,
                .operation = operation.kind,
                .postfix = true,
                .range = combinedRange(ast_.expr(expression).range, operation.range),
                .first = expression,
            });
            continue;
        }
        break;
    }

    return expression;
}

void Parser::makeNominalArrayTarget(ExprId expression)
{
    const auto& indexed = ast_.expr(expression);
    if (indexed.third != kInvalidExprId)
    {
        return;
    }
    const auto& base = ast_.expr(indexed.first);
    const bool qualified = base.kind == ExprKind::Member && ast_.expr(base.first).kind == ExprKind::Name;
    if (base.kind != ExprKind::Name && !qualified)
    {
        return;
    }
    // A subscripted runtime value is not callable. Semantic analysis resolves
    // this nominal type and constant extent. Reuse the index node at the call
    // boundary, without another postfix lookahead on ordinary indexing. Keep
    // AST-building temporaries out of the frame retained by nested calls.
    const auto named = ast_.addType(TypeSyntax{
        .kind = TypeSyntaxKind::Named,
        .range = base.range,
        .name = base.text,
        .moduleAccess = qualified ? ast_.expr(base.first).text : std::string_view{},
    });
    const auto range = indexed.range;
    const auto type = ast_.addType(TypeSyntax{
        .kind = indexed.second == kInvalidExprId ? TypeSyntaxKind::DynamicArray : TypeSyntaxKind::FixedArray,
        .range = range,
        .first = named,
        .lengthExpression = indexed.second,
    });
    ast_.expr(expression) = Expr{
        .kind = ExprKind::Type,
        .range = range,
        .typeSyntax = type,
    };
}

ExprId Parser::parsePrimaryExpression()
{
    switch (current().kind)
    {
    case TokenKind::LeftParenthesis:
    {
        const Token opening = advance();
        const ExprId expression = parseExpression();
        const Token& right = expect(
            DiagnosticCode::ExpectedRightParenthesis, TokenKind::RightParenthesis, "expected ')' after expression");
        ast_.expr(expression).range = combinedRange(opening.range, right.range);
        return expression;
    }
    case TokenKind::LeftBracket:
    {
        const Token opening = advance();
        return parseArrayLiteral(opening);
    }
    default:
        return parsePrimaryValue();
    }
}

ExprId Parser::parseArrayLiteral(const Token& opening)
{
    ArgumentId firstElement = kInvalidArgumentId;
    ArgumentId lastElement = kInvalidArgumentId;
    std::uint32_t elementCount = 0;
    while (!check(TokenKind::RightBracket) && !isAtEnd())
    {
        const ExprId element = parseExpression();
        const ArgumentId elementId = ast_.addArgument(Argument{
            .range = ast_.expr(element).range,
            .expression = element,
        });
        if (firstElement == kInvalidArgumentId)
        {
            firstElement = elementId;
        }
        else
        {
            ast_.argument(lastElement).next = elementId;
        }
        lastElement = elementId;
        ++elementCount;
        if (!match(TokenKind::Comma))
        {
            break;
        }
        if (check(TokenKind::RightBracket))
        {
            break;
        }
    }
    const Token& right =
        expect(DiagnosticCode::ExpectedRightBracket, TokenKind::RightBracket, "expected ']' after array literal");
    return ast_.addExpr(Expr{
        .kind = ExprKind::ArrayLiteral,
        .range = combinedRange(opening.range, right.range),
        .firstArgument = firstElement,
        .argumentCount = elementCount,
    });
}

ExprId Parser::parsePrimaryValue()
{
    const Token& token = current();
    const Expr expression = primaryValue(token);
    if (expression.kind == ExprKind::Error)
    {
        if (isPrimitiveType(token.kind))
        {
            const TypeSyntaxId type = parseType();
            return ast_.addExpr(Expr{
                .kind = ExprKind::Type,
                .operation = token.kind,
                .range = ast_.type(type).range,
                .typeSyntax = type,
                .text = token.lexeme,
            });
        }
        error(DiagnosticCode::ExpectedExpression, token, "expected expression");
        if (!isAtEnd())
        {
            advance();
        }
        return makeErrorExpr(token.range);
    }
    advance();
    return ast_.addExpr(expression);
}

ExprId Parser::makeBinary(ExprId left, const Token& operation, ExprId right)
{
    return ast_.addExpr(Expr{
        .kind = ExprKind::Binary,
        .operation = operation.kind,
        .range = combinedRange(ast_.expr(left).range, ast_.expr(right).range),
        .first = left,
        .second = right,
    });
}

ExprId Parser::makeErrorExpr(SourceRange range)
{
    return ast_.addExpr(Expr{.kind = ExprKind::Error, .range = range});
}

bool Parser::isFunctionTerminator() const
{
    return check(TokenKind::Identifier) && checkNext(TokenKind::KwEnd);
}

bool Parser::isIfBranchTerminator() const
{
    return check(TokenKind::KwElseIf) || check(TokenKind::KwElse) ||
           (check(TokenKind::KwIf) && checkNext(TokenKind::KwEnd));
}

bool Parser::isWhileTerminator() const
{
    return check(TokenKind::KwWhile) && checkNext(TokenKind::KwEnd);
}

bool Parser::isForTerminator() const
{
    return check(TokenKind::KwFor) && checkNext(TokenKind::KwEnd);
}

bool Parser::isForeachTerminator() const
{
    return check(TokenKind::KwForeach) && checkNext(TokenKind::KwEnd);
}

bool Parser::isSwitchClauseTerminator() const
{
    return check(TokenKind::KwCase) || check(TokenKind::KwDefault) ||
           (check(TokenKind::KwSwitch) && checkNext(TokenKind::KwEnd));
}

bool Parser::isAssignmentOperator(TokenKind kind) const noexcept
{
    return kind == TokenKind::Equal || kind == TokenKind::PlusEqual || kind == TokenKind::MinusEqual ||
           kind == TokenKind::StarEqual || kind == TokenKind::SlashEqual || kind == TokenKind::PercentEqual ||
           kind == TokenKind::AmpersandEqual || kind == TokenKind::PipeEqual || kind == TokenKind::CaretEqual ||
           kind == TokenKind::ShiftLeftEqual || kind == TokenKind::ShiftRightEqual;
}

bool Parser::isPrimitiveType(TokenKind kind) const noexcept
{
    return isPrimitiveTypeToken(kind);
}

bool Parser::hasLineBreakBeforeCurrent() const noexcept
{
    if (index_ == 0 || current().range.sourceId == kInvalidSourceId ||
        previous().range.sourceId != current().range.sourceId)
    {
        return false;
    }
    const std::string_view source = sources_.contents(current().range.sourceId);
    const std::size_t begin = previous().range.endOffset;
    const std::size_t end = std::min(current().range.beginOffset, source.size());
    if (begin > end)
    {
        return false;
    }
    const std::string_view trivia = source.substr(begin, end - begin);
    return trivia.find('\n') != std::string_view::npos || trivia.find('\r') != std::string_view::npos;
}

void Parser::synchronizeTopLevel()
{
    while (!isAtEnd() && !isFunctionDeclarationStart() && !check(TokenKind::KwEntry) && !check(TokenKind::KwFn) &&
           !check(TokenKind::KwInclude) && !check(TokenKind::KwEnum) && !check(TokenKind::KwFlags) &&
           !check(TokenKind::KwStruct) && !check(TokenKind::KwGlobal) && !check(TokenKind::KwLocal) &&
           !check(TokenKind::KwConst) && !check(TokenKind::KwStatic))
    {
        advance();
    }
}

void Parser::error(DiagnosticCode code, const Token& token, const char* message)
{
    if (stop_.stop_requested() || token.kind == TokenKind::Invalid)
    {
        return;
    }
    diagnostics_.error(code, token.range, message);
}

bool Parser::enterRecursiveProduction()
{
    if (recursionDepth_ >= kMaximumParserRecursionDepth)
    {
        if (!recursionLimitReported_)
        {
            error(DiagnosticCode::ParserNestingLimitExceeded,
                  current(),
                  "parser nesting exceeds the implementation safety limit");
            recursionLimitReported_ = true;
        }
        return false;
    }
    ++recursionDepth_;
    return true;
}

} // namespace litrity
