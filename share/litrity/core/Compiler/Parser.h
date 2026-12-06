#pragma once

#include "Compiler/Ast.h"
#include "Compiler/Diagnostics.h"
#include "Compiler/SourceManager.h"
#include "Compiler/Token.h"

#include <cstddef>
#include <span>
#include <stop_token>
#include <vector>

namespace litrity
{

class Parser
{
public:
    Parser(std::span<const Token> tokens,
           const SourceManager& sources,
           DiagnosticSink& diagnostics,
           Ast& ast,
           ModuleId moduleId = 0,
           bool nativeEnabled = false,
           std::stop_token stop = {});

    bool parse();

private:
    enum class BlockTerminator : std::uint8_t
    {
        Function,
        If,
        While,
        For,
        Foreach,
        Switch,
    };

    struct BlockParseState
    {
        BlockId block;
        BlockTerminator terminator;
    };

    struct IfBranch
    {
        ExprId condition;
        BlockId body;
    };

    struct StatementParseState
    {
        BlockParseState parent;
        Statement statement;
        std::vector<IfBranch> branches;
        ExprId pendingCondition = kInvalidExprId;
        SwitchCase clause;
        SwitchCaseId lastCase = kInvalidSwitchCaseId;
        bool parsingElse = false;
        bool foundDefault = false;
    };

    [[nodiscard]] const Token& current() const noexcept;
    [[nodiscard]] const Token& previous() const noexcept;
    [[nodiscard]] const Token& peek(std::size_t lookahead) const noexcept;
    [[nodiscard]] bool isAtEnd() const noexcept;
    [[nodiscard]] bool check(TokenKind kind) const noexcept;
    [[nodiscard]] bool checkNext(TokenKind kind) const noexcept;
    [[nodiscard]] bool contextual(std::string_view name, std::size_t lookahead = 0) const noexcept;
    [[nodiscard]] bool isFunctionDeclarationStart() const noexcept;
    [[nodiscard]] bool isConcurrencyPrefix() const noexcept;
    bool match(TokenKind kind);
    const Token& advance();
    const Token& expect(DiagnosticCode code, TokenKind kind, const char* message);

    void parseTopLevelItem();
    void parseIncludeDeclaration();
    void parseNativeIncludeDeclaration();
    void parseEntryFunction();
    void parseFunctionDeclaration();
    void parseGlobalDeclaration();
    void parseEnumDeclaration();
    void parseStructDeclaration();
    void parseParameterList(ParameterId& firstParameter, std::uint32_t& parameterCount);
    TypeSyntaxId parseType(bool allowVoid = false, bool stopAtLineBreakBeforeArray = false);
    TypeSyntaxId parseInitializedType(const Token& name, bool namedBlockAllowed, bool moduleScope);

    struct ReturnPrefix
    {
        TypeSyntaxId type;
        StatementId statement = kInvalidStatementId;
        std::size_t expressionBegin = 0;
        std::size_t expressionEnd = 0;
    };

    std::vector<ReturnPrefix> parseReturnPrefixes();
    BlockId parseBlock(BlockTerminator isTerminator);
    BlockParseState beginBlock(BlockTerminator isTerminator);
    [[nodiscard]] bool isBlockTerminator(BlockTerminator terminator) const;
    bool beginStructuredStatement(StatementParseState& state, BlockParseState& child);
    bool resumeStructuredStatement(StatementParseState& state, BlockId body, BlockParseState& child);
    bool beginSwitchClause(StatementParseState& state, BlockParseState& child);
    void finishStructuredStatement(Statement& statement);
    StatementId parseStatement();
    StatementId parseLocalDeclaration(bool requireLocalKeyword);
    StatementId parseConstDeclaration();
    StatementId parseReturnStatement();
    StatementId parseYieldStatement();
    StatementId parseContextualYieldStatement();
    StatementId parseForInitializer();
    StatementId parseGotoStatement();
    StatementId parseLabelStatement();
    StatementId parseBreakOrContinue(StatementKind kind);
    StatementId parseExpressionOrAssignmentStatement();
    StructInitItemId parseStructInitializerItems(const Token& variableName, Token& endToken);
    MapInitItemId parseMapInitializerItems(const Token& variableName, Token& endToken);

    ExprId parseExpression();
    ExprId parseConditionalExpression();
    ExprId parseBinaryExpression(std::uint8_t minimumPrecedence = 1);
    ExprId parseUnaryExpression();
    ExprId parsePostfixExpression();
    void makeNominalArrayTarget(ExprId expression);
    ExprId parsePrimaryExpression();
    ExprId parsePrimaryValue();
    ExprId parseArrayLiteral(const Token& opening);

    ExprId makeBinary(ExprId left, const Token& operation, ExprId right);
    ExprId makeErrorExpr(SourceRange range);

    [[nodiscard]] bool isFunctionTerminator() const;
    [[nodiscard]] bool isIfBranchTerminator() const;
    [[nodiscard]] bool isWhileTerminator() const;
    [[nodiscard]] bool isForTerminator() const;
    [[nodiscard]] bool isForeachTerminator() const;
    [[nodiscard]] bool isSwitchClauseTerminator() const;
    [[nodiscard]] bool isAssignmentOperator(TokenKind kind) const noexcept;
    [[nodiscard]] bool isPrimitiveType(TokenKind kind) const noexcept;
    [[nodiscard]] bool hasLineBreakBeforeCurrent() const noexcept;

    void synchronizeTopLevel();
    void error(DiagnosticCode code, const Token& token, const char* message);
    [[nodiscard]] bool enterRecursiveProduction();

    std::span<const Token> tokens_;
    const SourceManager& sources_;
    DiagnosticSink& diagnostics_;
    Ast& ast_;
    ModuleId moduleId_ = 0;
    bool nativeEnabled_ = false;
    std::stop_token stop_;
    std::size_t index_ = 0;
    std::size_t recursionDepth_ = 0;
    std::size_t contextualTypeStop_ = static_cast<std::size_t>(-1);
    std::vector<std::size_t>* contextualTypeStarts_ = nullptr;
    bool contextualTrial_ = false;
    bool recursionLimitReported_ = false;
    FunctionKind currentFunctionKind_ = FunctionKind::Ordinary;
    bool inEntryFunction_ = false;
    std::string_view currentFunctionName_;
    bool functionBodyStatement_ = false;

    struct PreparedInitializer
    {
        StructInitItemId first = kInvalidStructInitItemId;
        Token end;
        std::size_t endIndex = 0;
        bool ready = false;
    } preparedInitializer_;

    BlockId preparedBlockTail_ = kInvalidBlockId;
    std::size_t preparedBlockTailIndex_ = 0;
};

} // namespace litrity
