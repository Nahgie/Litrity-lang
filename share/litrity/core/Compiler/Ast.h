#pragma once

#include "Compiler/SourceManager.h"
#include "Compiler/Diagnostics.h"
#include "Compiler/FunctionKind.h"
#include "Compiler/Token.h"
#include "Runtime/ContainerKind.h"
#include "Runtime/OperationFailure.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace litrity
{

using ExprId = std::uint32_t;
using StatementId = std::uint32_t;
using BlockId = std::uint32_t;
using FunctionId = std::uint32_t;
using ParameterId = std::uint32_t;
using ArgumentId = std::uint32_t;
using SwitchCaseId = std::uint32_t;
using GlobalDeclId = std::uint32_t;
using TypeSyntaxId = std::uint32_t;
using EnumDeclId = std::uint32_t;
using EnumMemberId = std::uint32_t;
using StructDeclId = std::uint32_t;
using StructFieldId = std::uint32_t;
using StructInitItemId = std::uint32_t;
using MapInitItemId = std::uint32_t;
using ModuleId = std::uint32_t;
using IncludeDeclId = std::uint32_t;
using ModulePathComponentId = std::uint32_t;
using ContextualYieldId = std::uint32_t;

inline constexpr ExprId kInvalidExprId = static_cast<ExprId>(-1);
inline constexpr StatementId kInvalidStatementId = static_cast<StatementId>(-1);
inline constexpr BlockId kInvalidBlockId = static_cast<BlockId>(-1);
inline constexpr FunctionId kInvalidFunctionId = static_cast<FunctionId>(-1);
inline constexpr ParameterId kInvalidParameterId = static_cast<ParameterId>(-1);
inline constexpr ArgumentId kInvalidArgumentId = static_cast<ArgumentId>(-1);
inline constexpr SwitchCaseId kInvalidSwitchCaseId = static_cast<SwitchCaseId>(-1);
inline constexpr GlobalDeclId kInvalidGlobalDeclId = static_cast<GlobalDeclId>(-1);
inline constexpr TypeSyntaxId kInvalidTypeSyntaxId = static_cast<TypeSyntaxId>(-1);
inline constexpr EnumDeclId kInvalidEnumDeclId = static_cast<EnumDeclId>(-1);
inline constexpr EnumMemberId kInvalidEnumMemberId = static_cast<EnumMemberId>(-1);
inline constexpr StructDeclId kInvalidStructDeclId = static_cast<StructDeclId>(-1);
inline constexpr StructFieldId kInvalidStructFieldId = static_cast<StructFieldId>(-1);
inline constexpr StructInitItemId kInvalidStructInitItemId = static_cast<StructInitItemId>(-1);
inline constexpr MapInitItemId kInvalidMapInitItemId = static_cast<MapInitItemId>(-1);
inline constexpr ModuleId kInvalidModuleId = static_cast<ModuleId>(-1);
inline constexpr IncludeDeclId kInvalidIncludeDeclId = static_cast<IncludeDeclId>(-1);
inline constexpr ModulePathComponentId kInvalidModulePathComponentId = static_cast<ModulePathComponentId>(-1);
inline constexpr ContextualYieldId kInvalidContextualYieldId = static_cast<ContextualYieldId>(-1);

enum class TypeSyntaxKind : std::uint8_t
{
    Invalid,
    Void,
    Primitive,
    Named,
    Ref,
    FixedArray,
    DynamicArray,
    Map,
    Container,
};

struct TypeSyntax
{
    TypeSyntaxKind kind = TypeSyntaxKind::Invalid;
    SourceRange range;
    TokenKind primitive = TokenKind::Invalid;
    std::string_view name;
    std::string_view moduleAccess;
    TypeSyntaxId first = kInvalidTypeSyntaxId;
    TypeSyntaxId second = kInvalidTypeSyntaxId;
    ExprId lengthExpression = kInvalidExprId;
    bool constRef = false;
    ContainerKind containerKind = ContainerKind::Invalid;
};

enum class ExprKind : std::uint8_t
{
    Error,
    IntegerLiteral,
    FloatLiteral,
    CharacterLiteral,
    StringLiteral,
    BooleanLiteral,
    Name,
    Type,
    Unary,
    Borrow,
    Binary,
    Conditional,
    Call,
    Index,
    Member,
    ArrayLiteral,
    Await,
    Spawn,
};

inline constexpr std::size_t kMaxExactLocalCallArguments = 32;

struct Expr
{
    ExprKind kind = ExprKind::Error;
    TokenKind operation = TokenKind::Invalid;
    bool booleanValue = false;
    bool postfix = false;
    // Editor metadata for the grammar alternative selected during analysis.
    mutable bool selected = true;
    // All arguments in this call were parsed as the same bare positional name.
    bool repeatedNameArguments = false;
    SourceRange range;
    ExprId first = kInvalidExprId;
    ExprId second = kInvalidExprId;
    ExprId third = kInvalidExprId;
    ArgumentId firstArgument = kInvalidArgumentId;
    TypeSyntaxId typeSyntax = kInvalidTypeSyntaxId;
    std::uint32_t argumentCount = 0;
    std::string_view text;
};

struct Argument
{
    SourceRange range;
    ExprId expression = kInvalidExprId;
    ArgumentId next = kInvalidArgumentId;
    std::string_view bindingName;
    SourceRange bindingNameRange;
};

enum class StatementKind : std::uint8_t
{
    Error,
    LocalDeclaration,
    ConstDeclaration,
    Assignment,
    Expression,
    Return,
    If,
    While,
    For,
    Foreach,
    Switch,
    Goto,
    Label,
    Break,
    Continue,
    StructInitialization,
    MapInitialization,
    Yield,
    ContextualYield,
};

struct Statement
{
    StatementKind kind = StatementKind::Error;
    SourceRange range;
    StatementId next = kInvalidStatementId;

    std::string_view name;
    SourceRange nameRange;
    std::string_view secondName;
    SourceRange secondNameRange;
    TypeSyntaxId declaredType = kInvalidTypeSyntaxId;
    TokenKind operation = TokenKind::Invalid;

    ExprId firstExpression = kInvalidExprId;
    ExprId secondExpression = kInvalidExprId;
    StatementId initializer = kInvalidStatementId;
    BlockId firstBlock = kInvalidBlockId;
    BlockId secondBlock = kInvalidBlockId;
    SwitchCaseId firstSwitchCase = kInvalidSwitchCaseId;
    StructInitItemId firstStructInitItem = kInvalidStructInitItemId;
    MapInitItemId firstMapInitItem = kInvalidMapInitItemId;
    ContextualYieldId contextualYield = kInvalidContextualYieldId;
};

struct ContextualStatementAlternative
{
    StatementId statement = kInvalidStatementId;
    std::size_t expressionBegin = 0;
    std::size_t expressionEnd = 0;
    std::vector<Diagnostic> diagnostics;
};

struct ContextualYieldSyntax
{
    ContextualStatementAlternative ordinary;
    ContextualStatementAlternative yielding;
};

struct StructInitItem
{
    SourceRange range;
    SourceRange nameRange;
    std::string_view name;
    ExprId value = kInvalidExprId;
    StructInitItemId next = kInvalidStructInitItemId;
    bool useDefaults = false;
};

struct MapInitItem
{
    SourceRange range;
    ExprId key = kInvalidExprId;
    ExprId value = kInvalidExprId;
    MapInitItemId next = kInvalidMapInitItemId;
};

struct SwitchCase
{
    SourceRange range;
    ArgumentId firstValue = kInvalidArgumentId;
    std::uint32_t valueCount = 0;
    BlockId body = kInvalidBlockId;
    SwitchCaseId next = kInvalidSwitchCaseId;
    bool isDefault = false;
};

struct Block
{
    SourceRange range;
    StatementId firstStatement = kInvalidStatementId;
    StatementId lastStatement = kInvalidStatementId;
};

struct FunctionDecl
{
    SourceRange range;
    SourceRange nameRange;
    std::string_view name;
    std::string_view ownerTypeName;
    TypeSyntaxId returnType = kInvalidTypeSyntaxId;
    BlockId body = kInvalidBlockId;
    ParameterId firstParameter = kInvalidParameterId;
    std::uint32_t parameterCount = 0;
    FunctionKind kind = FunctionKind::Ordinary;
    bool isEntry = false;
    bool isGlobal = false;
    bool isLocal = false;
    bool isConstMethod = false;
    bool isStaticMethod = false;
    ModuleId module = 0;
};

struct FunctionSyntaxAlternative
{
    TypeSyntaxId returnType = kInvalidTypeSyntaxId;
    BlockId body = kInvalidBlockId;
    std::size_t expressionBegin = 0;
    std::size_t expressionEnd = 0;
};

struct ContextualFunctionSyntax
{
    FunctionId function = kInvalidFunctionId;
    std::size_t firstAlternative = 0;
    std::size_t count = 0;
};

struct Parameter
{
    SourceRange range;
    SourceRange nameRange;
    std::string_view name;
    TypeSyntaxId type = kInvalidTypeSyntaxId;
    ParameterId next = kInvalidParameterId;
};

enum class GlobalInitializerKind : std::uint8_t
{
    Expression,
    Struct,
    Map,
};

struct GlobalDecl
{
    SourceRange range;
    SourceRange nameRange;
    std::string_view name;
    TypeSyntaxId declaredType = kInvalidTypeSyntaxId;
    ExprId initializer = kInvalidExprId;
    StructInitItemId firstStructInitItem = kInvalidStructInitItemId;
    MapInitItemId firstMapInitItem = kInvalidMapInitItemId;
    GlobalInitializerKind initializerKind = GlobalInitializerKind::Expression;
    bool isConst = false;
    bool isGlobal = false;
    ModuleId module = 0;
};

struct EnumMember
{
    SourceRange range;
    SourceRange nameRange;
    std::string_view name;
    ExprId value = kInvalidExprId;
    EnumMemberId next = kInvalidEnumMemberId;
};

struct EnumDecl
{
    SourceRange range;
    SourceRange nameRange;
    std::string_view name;
    TokenKind underlyingType = TokenKind::Invalid;
    EnumMemberId firstMember = kInvalidEnumMemberId;
    std::uint32_t memberCount = 0;
    bool isFlags = false;
    bool isGlobal = false;
    ModuleId module = 0;
};

struct StructField
{
    SourceRange range;
    SourceRange nameRange;
    std::string_view name;
    TypeSyntaxId type = kInvalidTypeSyntaxId;
    ExprId defaultValue = kInvalidExprId;
    StructFieldId next = kInvalidStructFieldId;
};

struct StructDecl
{
    SourceRange range;
    SourceRange nameRange;
    std::string_view name;
    StructFieldId firstField = kInvalidStructFieldId;
    std::uint32_t fieldCount = 0;
    bool isGlobal = false;
    ModuleId module = 0;
};

struct ModulePathComponent
{
    SourceRange range;
    std::string_view name;
    ModulePathComponentId next = kInvalidModulePathComponentId;
};

struct IncludeDecl
{
    SourceRange range;
    ModulePathComponentId firstComponent = kInvalidModulePathComponentId;
    std::uint32_t componentCount = 0;
    std::string_view finalName;
    ModuleId module = 0;
    ModuleId resolvedModule = kInvalidModuleId;
};

struct NativeIncludeDecl
{
    SourceRange range;
    std::string_view literal;
    TokenKind literalKind = TokenKind::StringLiteral;
    ModuleId module = 0;
    std::string_view alias;
    SourceRange aliasRange;
    std::string_view libraryLiteral;
    TokenKind libraryLiteralKind = TokenKind::StringLiteral;
    SourceRange libraryRange;
};

class Ast
{
public:
    Ast()
        : expressions_(&arena_)
        , statements_(&arena_)
        , blocks_(&arena_)
        , functions_(&arena_)
        , parameters_(&arena_)
        , arguments_(&arena_)
        , switchCases_(&arena_)
        , globals_(&arena_)
        , types_(&arena_)
        , enums_(&arena_)
        , enumMembers_(&arena_)
        , structs_(&arena_)
        , structFields_(&arena_)
        , structInitItems_(&arena_)
        , mapInitItems_(&arena_)
        , includes_(&arena_)
        , modulePathComponents_(&arena_)
        , nativeIncludes_(&arena_)
    {
    }

    Ast(const Ast&) = delete;
    Ast& operator=(const Ast&) = delete;

    [[nodiscard]] std::size_t argumentCount() const noexcept
    {
        return arguments_.size();
    }

    void reserveCallNodes(std::size_t expressionGrowth,
                          std::size_t argumentGrowth,
                          std::size_t statementGrowth,
                          std::size_t batches)
    {
        // Old buffers stay live in the monotonic arena. Bound each hint and only
        // grow geometrically, including when several modules share this AST.
        constexpr std::size_t maxProjectedStatements = 128;
        const auto projectedBatches =
            std::min(batches, maxProjectedStatements / std::max<std::size_t>(statementGrowth, 1));
        const auto reserve = [projectedBatches](auto& nodes, std::size_t growth)
        {
            constexpr std::size_t maxExtra = 8192;
            const auto extra = std::min(maxExtra, std::min(maxExtra, growth) * projectedBatches);
            const auto spare = nodes.capacity() - nodes.size();
            if (extra > spare && extra - spare >= nodes.capacity() / 2 && extra <= nodes.max_size() - nodes.size())
            {
                nodes.reserve(nodes.size() + extra);
            }
        };
        reserve(expressions_, expressionGrowth);
        reserve(arguments_, argumentGrowth);
        reserve(statements_, statementGrowth);
    }

    ExprId addExpr(Expr expr)
    {
        const auto id = static_cast<ExprId>(expressions_.size());
        expressions_.push_back(expr);
        return id;
    }

    StatementId addStatement(Statement statement)
    {
        const auto id = static_cast<StatementId>(statements_.size());
        statements_.push_back(statement);
        return id;
    }

    ContextualYieldId addContextualYield(ContextualYieldSyntax syntax)
    {
        const auto id = static_cast<ContextualYieldId>(contextualYields_.size());
        contextualYields_.push_back(std::move(syntax));
        return id;
    }

    [[nodiscard]] const ContextualYieldSyntax& contextualYield(ContextualYieldId id) const noexcept
    {
        return contextualYields_[id];
    }

    BlockId addBlock(SourceRange range = {})
    {
        const auto id = static_cast<BlockId>(blocks_.size());
        blocks_.emplace_back(range);
        return id;
    }

    FunctionId addFunction(FunctionDecl function)
    {
        const auto id = static_cast<FunctionId>(functions_.size());
        functions_.push_back(function);
        return id;
    }

    void addFunctionAlternatives(FunctionId function, std::span<const FunctionSyntaxAlternative> alternatives)
    {
        if (!alternatives.empty())
        {
            setExpressionsSelected(alternatives.front().expressionBegin, alternatives.front().expressionEnd, true);
        }
        if (alternatives.size() < 2)
        {
            return;
        }
        contextualFunctions_.emplace_back(function, functionAlternatives_.size(), alternatives.size());
        functionAlternatives_.insert(functionAlternatives_.end(), alternatives.begin(), alternatives.end());
    }

    [[nodiscard]] std::span<const ContextualFunctionSyntax> contextualFunctions() const noexcept
    {
        return contextualFunctions_;
    }

    void selectFunctionAlternative(std::size_t group, std::size_t choice) noexcept
    {
        const auto& syntax = contextualFunctions_[group];
        for (std::size_t index = 0; index < syntax.count; ++index)
        {
            const auto& candidate = functionAlternatives_[syntax.firstAlternative + index];
            setExpressionsSelected(candidate.expressionBegin, candidate.expressionEnd, index == choice);
        }
        const auto& alternative = functionAlternatives_[syntax.firstAlternative + choice];
        auto& function = functions_[syntax.function];
        function.returnType = alternative.returnType;
        function.body = alternative.body;
    }

    void setExpressionsSelected(std::size_t begin, std::size_t end, bool selected) const noexcept
    {
        for (auto index = begin; index < end; ++index)
        {
            expressions_[index].selected = selected;
        }
    }

    void spendContextualParseWork()
    {
        if (contextualParseWork_ == 0)
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                            "contextual syntax selection exceeds its work budget"};
        }
        --contextualParseWork_;
    }

    ParameterId addParameter(Parameter parameter)
    {
        const auto id = static_cast<ParameterId>(parameters_.size());
        parameters_.push_back(parameter);
        return id;
    }

    ArgumentId addArgument(Argument argument)
    {
        const auto id = static_cast<ArgumentId>(arguments_.size());
        arguments_.push_back(argument);
        return id;
    }

    SwitchCaseId addSwitchCase(SwitchCase switchCase)
    {
        const auto id = static_cast<SwitchCaseId>(switchCases_.size());
        switchCases_.push_back(switchCase);
        return id;
    }

    GlobalDeclId addGlobal(GlobalDecl global)
    {
        const auto id = static_cast<GlobalDeclId>(globals_.size());
        globals_.push_back(global);
        return id;
    }

    TypeSyntaxId addType(TypeSyntax type)
    {
        const auto id = static_cast<TypeSyntaxId>(types_.size());
        types_.push_back(type);
        return id;
    }

    EnumDeclId addEnum(EnumDecl declaration)
    {
        const auto id = static_cast<EnumDeclId>(enums_.size());
        enums_.push_back(declaration);
        return id;
    }

    EnumMemberId addEnumMember(EnumMember member)
    {
        const auto id = static_cast<EnumMemberId>(enumMembers_.size());
        enumMembers_.push_back(member);
        return id;
    }

    StructDeclId addStruct(StructDecl declaration)
    {
        const auto id = static_cast<StructDeclId>(structs_.size());
        structs_.push_back(declaration);
        return id;
    }

    StructFieldId addStructField(StructField field)
    {
        const auto id = static_cast<StructFieldId>(structFields_.size());
        structFields_.push_back(field);
        return id;
    }

    StructInitItemId addStructInitItem(StructInitItem item)
    {
        const auto id = static_cast<StructInitItemId>(structInitItems_.size());
        structInitItems_.push_back(item);
        return id;
    }

    MapInitItemId addMapInitItem(MapInitItem item)
    {
        const auto id = static_cast<MapInitItemId>(mapInitItems_.size());
        mapInitItems_.push_back(item);
        return id;
    }

    ModulePathComponentId addModulePathComponent(ModulePathComponent component)
    {
        const auto id = static_cast<ModulePathComponentId>(modulePathComponents_.size());
        modulePathComponents_.push_back(component);
        return id;
    }

    IncludeDeclId addInclude(IncludeDecl include)
    {
        const auto id = static_cast<IncludeDeclId>(includes_.size());
        includes_.push_back(include);
        return id;
    }

    void appendStatement(BlockId blockId, StatementId statementId)
    {
        Block& block = blocks_[blockId];
        if (block.firstStatement == kInvalidStatementId)
        {
            block.firstStatement = statementId;
        }
        else
        {
            statements_[block.lastStatement].next = statementId;
        }
        block.lastStatement = statementId;
    }

    [[nodiscard]] const Expr& expr(ExprId id) const
    {
        return expressions_[id];
    }

    [[nodiscard]] Expr& expr(ExprId id)
    {
        return expressions_[id];
    }

    [[nodiscard]] const Statement& statement(StatementId id) const
    {
        return statements_[id];
    }

    [[nodiscard]] Statement& statement(StatementId id)
    {
        return statements_[id];
    }

    [[nodiscard]] const Block& block(BlockId id) const
    {
        return blocks_[id];
    }

    [[nodiscard]] Block& block(BlockId id)
    {
        return blocks_[id];
    }

    [[nodiscard]] const FunctionDecl& function(FunctionId id) const
    {
        return functions_[id];
    }

    [[nodiscard]] const Parameter& parameter(ParameterId id) const
    {
        return parameters_[id];
    }

    [[nodiscard]] Parameter& parameter(ParameterId id)
    {
        return parameters_[id];
    }

    [[nodiscard]] const Argument& argument(ArgumentId id) const
    {
        return arguments_[id];
    }

    [[nodiscard]] Argument& argument(ArgumentId id)
    {
        return arguments_[id];
    }

    [[nodiscard]] const SwitchCase& switchCase(SwitchCaseId id) const
    {
        return switchCases_[id];
    }

    [[nodiscard]] SwitchCase& switchCase(SwitchCaseId id)
    {
        return switchCases_[id];
    }

    [[nodiscard]] const GlobalDecl& global(GlobalDeclId id) const
    {
        return globals_[id];
    }

    [[nodiscard]] const TypeSyntax& type(TypeSyntaxId id) const
    {
        return types_[id];
    }

    [[nodiscard]] const EnumDecl& enumDecl(EnumDeclId id) const
    {
        return enums_[id];
    }

    [[nodiscard]] const EnumMember& enumMember(EnumMemberId id) const
    {
        return enumMembers_[id];
    }

    [[nodiscard]] EnumMember& enumMember(EnumMemberId id)
    {
        return enumMembers_[id];
    }

    [[nodiscard]] const StructDecl& structDecl(StructDeclId id) const
    {
        return structs_[id];
    }

    [[nodiscard]] const StructField& structField(StructFieldId id) const
    {
        return structFields_[id];
    }

    [[nodiscard]] StructField& structField(StructFieldId id)
    {
        return structFields_[id];
    }

    [[nodiscard]] const StructInitItem& structInitItem(StructInitItemId id) const
    {
        return structInitItems_[id];
    }

    [[nodiscard]] StructInitItem& structInitItem(StructInitItemId id)
    {
        return structInitItems_[id];
    }

    [[nodiscard]] const MapInitItem& mapInitItem(MapInitItemId id) const
    {
        return mapInitItems_[id];
    }

    [[nodiscard]] MapInitItem& mapInitItem(MapInitItemId id)
    {
        return mapInitItems_[id];
    }

    [[nodiscard]] const ModulePathComponent& modulePathComponent(ModulePathComponentId id) const
    {
        return modulePathComponents_[id];
    }

    [[nodiscard]] ModulePathComponent& modulePathComponent(ModulePathComponentId id)
    {
        return modulePathComponents_[id];
    }

    [[nodiscard]] const IncludeDecl& include(IncludeDeclId id) const
    {
        return includes_[id];
    }

    [[nodiscard]] IncludeDecl& include(IncludeDeclId id)
    {
        return includes_[id];
    }

    [[nodiscard]] const std::pmr::vector<Expr>& expressions() const noexcept
    {
        return expressions_;
    }

    [[nodiscard]] const std::pmr::vector<TypeSyntax>& types() const noexcept
    {
        return types_;
    }

    [[nodiscard]] const std::pmr::vector<FunctionDecl>& functions() const noexcept
    {
        return functions_;
    }

    [[nodiscard]] const std::pmr::vector<GlobalDecl>& globals() const noexcept
    {
        return globals_;
    }

    [[nodiscard]] const std::pmr::vector<EnumDecl>& enums() const noexcept
    {
        return enums_;
    }

    [[nodiscard]] const std::pmr::vector<StructDecl>& structs() const noexcept
    {
        return structs_;
    }

    [[nodiscard]] const std::pmr::vector<IncludeDecl>& includes() const noexcept
    {
        return includes_;
    }

    void addNativeInclude(NativeIncludeDecl declaration)
    {
        nativeIncludes_.push_back(declaration);
    }

    [[nodiscard]] const std::pmr::vector<NativeIncludeDecl>& nativeIncludes() const noexcept
    {
        return nativeIncludes_;
    }

private:
    friend class EditorRootSyntax;

    std::pmr::monotonic_buffer_resource arena_;
    std::pmr::vector<Expr> expressions_;
    std::pmr::vector<Statement> statements_;
    std::pmr::vector<Block> blocks_;
    std::pmr::vector<FunctionDecl> functions_;
    std::pmr::vector<Parameter> parameters_;
    std::pmr::vector<Argument> arguments_;
    std::pmr::vector<SwitchCase> switchCases_;
    std::pmr::vector<GlobalDecl> globals_;
    std::pmr::vector<TypeSyntax> types_;
    std::pmr::vector<EnumDecl> enums_;
    std::pmr::vector<EnumMember> enumMembers_;
    std::pmr::vector<StructDecl> structs_;
    std::pmr::vector<StructField> structFields_;
    std::pmr::vector<StructInitItem> structInitItems_;
    std::pmr::vector<MapInitItem> mapInitItems_;
    std::pmr::vector<IncludeDecl> includes_;
    std::pmr::vector<ModulePathComponent> modulePathComponents_;
    std::pmr::vector<NativeIncludeDecl> nativeIncludes_;
    std::vector<ContextualFunctionSyntax> contextualFunctions_;
    std::vector<FunctionSyntaxAlternative> functionAlternatives_;
    std::vector<ContextualYieldSyntax> contextualYields_;
    std::uint64_t contextualParseWork_ = 4ULL * 1024 * 1024;
};

} // namespace litrity
