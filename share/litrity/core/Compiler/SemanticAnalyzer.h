#pragma once

#include "Compiler/Ast.h"
#include "Compiler/Diagnostics.h"
#include "Compiler/InternIndex.h"
#include "Compiler/StringLiteral.h"
#include "Compiler/TypedIR.h"
#include "Compiler/GlobalBorrowAnalysis.h"
#include "Runtime/BorrowVerificationMemory.h"
#include "Runtime/HostOwnership.h"
#include "Runtime/StoragePath.h"
#include "Runtime/LibraryType.h"
#include "Compiler/NativeImports.h"
#include "Compiler/HostProjectBindings.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <limits>

namespace litrity
{
namespace runtime
{
enum class LibraryOperation : std::uint32_t;
}

class EditorIndex;

class SemanticAnalyzer
{
public:
    SemanticAnalyzer(const Ast& ast,
                     DiagnosticSink& diagnostics,
                     TypedProgram& program,
                     ModuleId entryModule = 0,
                     bool requireEntry = true,
                     std::span<const NativeModuleImport> nativeImports = {},
                     const HostProjectBindings* hostBindings = nullptr,
                     std::span<const HostModuleBinding> hostModules = {},
                     std::stop_token stop = {},
                     EditorIndex* editorIndex = nullptr);

    bool analyze(bool reportUnused = true, const SourceManager* sources = nullptr);
    // Project selection runs after source metadata exists and before these final
    // diagnostics. The declaration index check retains O(1) marking without a map.
    [[nodiscard]] bool markExportUsed(IrFunctionId function) noexcept;
    void reportUnusedSymbols(const SourceManager* sources = nullptr);

private:
    struct TypedValue
    {
        IrRegister reg = kInvalidIrRegister;
        ValueType type = ValueType::Invalid;
        IrEnumId enumType = kInvalidIrEnumId;
        IrStructId structType = kInvalidIrStructId;
        IrArrayId arrayType = kInvalidIrArrayId;
        IrContainerId containerType = kInvalidIrContainerId;
        IrReferenceId referenceType = kInvalidIrReferenceId;
        std::optional<std::int32_t> constantI32;
        std::optional<std::int64_t> constantSigned;
        std::optional<std::uint64_t> constantUnsigned;
        std::optional<double> constantFloat;
        std::optional<std::uint32_t> constantChar;
        std::optional<std::string> constantString;
        std::optional<bool> constantBool;
        std::size_t borrowedSymbol = static_cast<std::size_t>(-1);
        std::size_t borrowedGlobal = static_cast<std::size_t>(-1);
        std::size_t borrowedPath = static_cast<std::size_t>(-1);
        SourceRange borrowRange;
        bool temporaryBorrow = false;
        bool refersToLocalStorage = false;
        IrOperationId operation = kInvalidIrOperationId;
    };

    struct DeferredBorrow
    {
        std::vector<IrInstructionId> instructions;
        std::vector<runtime::StorageProjection> path;
        std::size_t symbol = std::numeric_limits<std::size_t>::max();
        std::size_t global = std::numeric_limits<std::size_t>::max();
    };

    struct ScalarProjection
    {
        const Expr* expression = nullptr;
        IrStructId structType = kInvalidIrStructId;
        std::uint32_t fieldIndex = 0;
    };

    struct ConstantIntegerValue
    {
        ValueType type = ValueType::Invalid;
        std::int64_t signedValue = 0;
        std::uint64_t unsignedValue = 0;
    };

    enum class StatementFrameKind : std::uint8_t
    {
        Block,
        If,
        While,
        For,
        Foreach,
        GeneratorForeach,
        Switch,
    };

    struct StatementFrame
    {
        StatementFrameKind kind = StatementFrameKind::Block;
        const Statement* statement = nullptr;
        StatementId nextStatement = kInvalidStatementId;
        IrBlockId conditionBlock = kInvalidIrBlockId;
        IrBlockId stepBlock = kInvalidIrBlockId;
        IrBlockId endBlock = kInvalidIrBlockId;
        IrBlockId elseBlock = kInvalidIrBlockId;
        IrRegister index = kInvalidIrRegister;
        IrRegister one = kInvalidIrRegister;
        IrOperationId operation = kInvalidIrOperationId;
        IrRegister cursor = kInvalidIrRegister;
        IrContainerId containerType = kInvalidIrContainerId;
        bool closeScope = false;
        bool releaseBorrow = false;
    };

    struct LoweredSwitchCase
    {
        const SwitchCase* switchCase;
        IrBlockId body;
    };

    struct SwitchFrame
    {
        std::vector<LoweredSwitchCase> cases;
        std::size_t nextCase = 0;
        IrBlockId endBlock = kInvalidIrBlockId;
    };

    struct GotoScanFrame
    {
        StatementId nextStatement = kInvalidStatementId;
        SwitchCaseId nextCase = kInvalidSwitchCaseId;
        std::size_t depth = 0;
        BlockId body = kInvalidBlockId;
    };

    struct BinaryFrame
    {
        const Expr* expression;
        ValueType expectedType;
        bool awaitingRight = false;
        std::optional<bool> leftConstant;
        IrRegister logicalResult = kInvalidIrRegister;
        IrBlockId logicalEnd = kInvalidIrBlockId;
    };

    struct ConditionalBranches
    {
        IrBlockId falseBlock = kInvalidIrBlockId;
        IrBlockId endBlock = kInvalidIrBlockId;
        IrBlockId trueEndBlock = kInvalidIrBlockId;
        IrRegister result = kInvalidIrRegister;
        IrRegister firstTemporary = kInvalidIrRegister;
        std::optional<bool> constantCondition;
    };

    struct EnumConstantValue
    {
        std::uint64_t value = 0;
        bool containsEnumValue = false;
    };

    template <typename Value> struct ConstantFrame
    {
        const Expr* expression;
        std::optional<Value> left;
        bool awaitingRight = false;
    };

    struct Symbol
    {
        std::string_view name;
        SourceRange declarationRange;
        ValueType type = ValueType::Invalid;
        IrEnumId enumType = kInvalidIrEnumId;
        IrStructId structType = kInvalidIrStructId;
        IrArrayId arrayType = kInvalidIrArrayId;
        IrContainerId containerType = kInvalidIrContainerId;
        IrReferenceId referenceType = kInvalidIrReferenceId;
        IrRegister reg = kInvalidIrRegister;
        std::optional<std::int32_t> constantI32;
        std::optional<std::int64_t> constantSigned;
        std::optional<std::uint64_t> constantUnsigned;
        std::optional<double> constantFloat;
        std::optional<std::uint32_t> constantChar;
        std::optional<std::string> constantString;
        std::optional<bool> constantBool;
        bool used = false;
        bool parameter = false;
        bool immutable = false;
        std::size_t borrowedSymbol = static_cast<std::size_t>(-1);
        std::size_t borrowedGlobal = static_cast<std::size_t>(-1);
        std::size_t borrowedPath = static_cast<std::size_t>(-1);
        SourceRange borrowRange;
        std::uint32_t readOnlyBorrowCount = 0;
        SourceRange firstReadOnlyBorrowRange;
        std::uint32_t mutableBorrow = 0;
        SourceRange mutableBorrowRange;
        IrOperationId operation = kInvalidIrOperationId;
    };

    struct FunctionSignature
    {
        FunctionId astFunction = kInvalidFunctionId;
        IrFunctionId irFunction = kInvalidIrFunctionId;
        std::uint32_t hostDeclaration = std::numeric_limits<std::uint32_t>::max();
        std::uint32_t hostBinding = std::numeric_limits<std::uint32_t>::max();
        std::string_view name;
        SourceRange nameRange;
        ValueType returnType = ValueType::Invalid;
        IrEnumId returnEnumType = kInvalidIrEnumId;
        IrStructId returnStructType = kInvalidIrStructId;
        IrArrayId returnArrayType = kInvalidIrArrayId;
        IrContainerId returnContainerType = kInvalidIrContainerId;
        IrStructId ownerStruct = kInvalidIrStructId;
        IrReferenceId selfReferenceType = kInvalidIrReferenceId;
        std::vector<IrTypeMetadata> parameters;
        bool uniformParameterTypes = false;
        bool isEntry = false;
        bool isConstMethod = false;
        bool isStaticMethod = false;
        ModuleId module = 0;
        bool isGlobal = false;
        bool used = false;
        FunctionKind kind = FunctionKind::Ordinary;
    };

    struct GlobalSymbol
    {
        GlobalDeclId astGlobal = kInvalidGlobalDeclId;
        std::string_view name;
        SourceRange nameRange;
        ValueType type = ValueType::Invalid;
        IrEnumId enumType = kInvalidIrEnumId;
        IrStructId structType = kInvalidIrStructId;
        IrArrayId arrayType = kInvalidIrArrayId;
        IrContainerId containerType = kInvalidIrContainerId;
        IrReferenceId referenceType = kInvalidIrReferenceId;
        IrGlobalId irGlobal = kInvalidIrGlobalId;
        std::optional<std::int32_t> constantI32;
        std::optional<std::int64_t> constantSigned;
        std::optional<std::uint64_t> constantUnsigned;
        std::optional<double> constantFloat;
        std::optional<std::uint32_t> constantChar;
        std::optional<std::string> constantString;
        std::optional<bool> constantBool;
        bool immutable = false;
        ModuleId module = 0;
        bool isGlobal = false;
        bool initialized = false;
        bool used = false;
        std::uint32_t readOnlyBorrowCount = 0;
        SourceRange firstReadOnlyBorrowRange;
        std::uint32_t mutableBorrow = 0;
        SourceRange mutableBorrowRange;
    };

    struct LoopTargets
    {
        IrBlockId breakTarget = kInvalidIrBlockId;
        IrBlockId continueTarget = kInvalidIrBlockId;
        std::size_t retainedScopes = std::numeric_limits<std::size_t>::max();
    };

    struct ScopedStatement
    {
        const Statement* statement = nullptr;
        std::size_t depth = 0;
        BlockId body = kInvalidBlockId;
    };

    struct ValueLifetime
    {
        std::size_t scope = std::numeric_limits<std::size_t>::max();
        bool retained = false;
        bool retired = false;
        bool addressTaken = false;
    };

    struct LifetimeScope
    {
        std::size_t last = std::numeric_limits<std::size_t>::max();
        std::size_t first = std::numeric_limits<std::size_t>::max();
        BlockId body = kInvalidBlockId;
        SourceRange range;
    };

    struct LifetimeLink
    {
        IrRegister reg = kInvalidIrRegister;
        std::size_t previous = std::numeric_limits<std::size_t>::max();
    };

    struct EnumMemberSymbol
    {
        std::string_view name;
        SourceRange nameRange;
        std::uint64_t value = 0;
        bool atomic = false;
    };

    struct EnumSymbol
    {
        EnumDeclId astEnum = kInvalidEnumDeclId;
        IrEnumId irEnum = kInvalidIrEnumId;
        std::string_view name;
        SourceRange nameRange;
        ValueType underlyingType = ValueType::Invalid;
        std::vector<EnumMemberSymbol> members;
        std::uint64_t knownBits = 0;
        bool isFlags = false;
        ModuleId module = 0;
        bool isGlobal = false;
        bool used = false;
        runtime::LibraryEnumKind libraryKind = runtime::LibraryEnumKind::None;
    };

    struct StructFieldSymbol
    {
        std::string_view name;
        SourceRange nameRange;
        ValueType type = ValueType::Invalid;
        IrEnumId enumType = kInvalidIrEnumId;
        IrStructId structType = kInvalidIrStructId;
        IrArrayId arrayType = kInvalidIrArrayId;
        IrContainerId containerType = kInvalidIrContainerId;
        ExprId defaultValue = kInvalidExprId;
    };

    struct StructSymbol
    {
        void reserveFields(std::size_t count);
        void appendField(StructFieldSymbol field);

        [[nodiscard]] std::optional<std::uint32_t> findFieldIndex(std::string_view fieldName) noexcept
        {
            if (lastFieldIndex < fields.size() && fields[lastFieldIndex].name == fieldName)
            {
                return lastFieldIndex;
            }
            lastFieldIndex = lookupFieldIndex(fieldName);
            if (lastFieldIndex == detail::InternIndex::kMissing)
            {
                return std::nullopt;
            }
            return lastFieldIndex;
        }

        [[nodiscard]] std::uint32_t lookupFieldIndex(std::string_view fieldName) const noexcept;

        StructDeclId astStruct = kInvalidStructDeclId;
        IrStructId irStruct = kInvalidIrStructId;
        std::string_view name;
        SourceRange nameRange;
        std::vector<StructFieldSymbol> fields;
        // Both lookups retain declaration ordinals across field vector growth.
        detail::InternIndex fieldNames;
        std::uint32_t lastFieldIndex = detail::InternIndex::kMissing;
        ModuleId module = 0;
        bool isGlobal = false;
        bool used = false;
        interop::HostObjectType hostObject;
        std::string_view provider;
        runtime::LibraryStructKind libraryKind = runtime::LibraryStructKind::None;
    };

    struct ArraySymbol
    {
        IrArrayId irArray = kInvalidIrArrayId;
        ValueType type = ValueType::Invalid;
        IrTypeMetadata element;
        std::uint64_t length = 0;
        bool dynamic = false;
    };

    bool declareEnums();
    using LibraryScopeMask = std::uint16_t;
    bool declareStructs(LibraryScopeMask scopes);
    void declareLibraryEnums(LibraryScopeMask scopes);
    void declareLibraryStructs(LibraryScopeMask scopes);
    [[nodiscard]] LibraryScopeMask usedLibraryScopes() const noexcept;
    [[nodiscard]] bool libraryScopeAvailable(std::string_view scope) const;
    [[nodiscard]] IrStructId libraryStruct(runtime::LibraryStructKind kind) const;
    [[nodiscard]] IrEnumId libraryEnum(runtime::LibraryEnumKind kind) const;
    bool declareHostTypes();
    bool declareFunctions();
    bool declareHostFunctions();
    void lowerHostAsyncFunction(FunctionSignature& signature);
    bool declareGlobals();
    bool validatePublicVisibility();
    [[nodiscard]] std::string_view privateNominalInType(TypeSyntaxId type) const;
    void recordLinkMetadata(const SourceManager* sources);
    bool analyzeGlobalInitializers();
    bool analyzeFunction(const FunctionDecl& function, FunctionSignature& signature);
    void lowerBlock(BlockId blockId, bool createScope = true);
    void pushBlock(BlockId blockId, bool createScope = true);
    void resumeStatement(StatementFrame frame);
    void resumeForeach(const StatementFrame& frame);
    void resumeSwitch();
    bool retainForeachBorrow(const TypedValue& value);
    void lowerStatement(const Statement& statement);
    void lowerReturn(const Statement& statement);
    void lowerExpressionStatement(const Statement& statement);
    void lowerLocalDeclaration(const Statement& statement);
    void lowerStructInitialization(const Statement& statement);
    void lowerMapInitialization(const Statement& statement);
    TypedValue lowerStructInitializerValue(TypeSyntaxId declaredType,
                                           SourceRange nameRange,
                                           SourceRange range,
                                           StructInitItemId firstItem);
    TypedValue lowerMapInitializerValue(TypeSyntaxId declaredType,
                                        SourceRange nameRange,
                                        SourceRange range,
                                        MapInitItemId firstItem);
    void lowerConstDeclaration(const Statement& statement);
    void lowerAssignment(const Statement& statement);
    void lowerModuleGlobalAssignment(const Statement& statement,
                                     const Expr& target,
                                     ModuleId module,
                                     TypedValue* result = nullptr,
                                     bool returnPrior = false);
    void lowerStructFieldAssignment(const Statement& statement,
                                    const Expr& target,
                                    TypedValue* result = nullptr,
                                    bool returnPrior = false);
    void lowerArrayElementAssignment(const Statement& statement,
                                     const Expr& target,
                                     TypedValue* result = nullptr,
                                     bool returnPrior = false);
    void lowerMapElementAssignment(const Statement& statement,
                                   const Expr& target,
                                   TypedValue* result = nullptr,
                                   bool returnPrior = false);
    bool isDirectArrayIndex(const Expr& target);
    void lowerProjectedAssignment(const Statement& statement,
                                  const Expr& target,
                                  TypedValue* result = nullptr,
                                  bool returnPrior = false);
    void lowerIf(const Statement& statement);
    void lowerWhile(const Statement& statement);
    void lowerFor(const Statement& statement);
    void lowerForeach(const Statement& statement);
    void lowerContainerForeach(const Statement& statement, TypedValue source);
    void lowerSwitch(const Statement& statement);
    void scanGotoStructure(BlockId blockId, std::size_t depth);
    void validateGotoStructure();

    TypedValue lowerExpr(ExprId exprId,
                         ValueType expectedType = ValueType::Invalid,
                         IrEnumId expectedEnum = kInvalidIrEnumId,
                         IrStructId expectedStruct = kInvalidIrStructId,
                         IrArrayId expectedArray = kInvalidIrArrayId,
                         IrContainerId expectedMap = kInvalidIrContainerId,
                         IrReferenceId expectedReference = kInvalidIrReferenceId,
                         IrRegister destination = kInvalidIrRegister);
    TypedValue lowerExprValue(ExprId exprId,
                              ValueType expectedType,
                              IrEnumId expectedEnum,
                              IrStructId expectedStruct,
                              IrArrayId expectedArray,
                              IrContainerId expectedMap,
                              IrReferenceId expectedReference,
                              IrRegister destination);
    TypedValue lowerIntegerLiteral(const Expr& expr, ValueType expectedType);
    TypedValue lowerFloatLiteral(const Expr& expr, ValueType expectedType);
    TypedValue lowerCharacterLiteral(const Expr& expr);
    TypedValue lowerStringLiteral(const Expr& expr);
    TypedValue lowerFunctionArgument(ExprId id);
    std::optional<DecodedStringLiteral> stringLiteralValue(const Expr& expr);
    TypedValue lowerName(const Expr& expr);
    bool prepareLocalRead(Symbol& symbol, SourceRange range);
    TypedValue lowerGlobalValue(GlobalSymbol& global, SourceRange range);
    void captureValue(TypedValue& value, SourceRange range);
    [[nodiscard]] bool validateArrayIndex(const ArraySymbol& array, const TypedValue& index, SourceRange range);
    [[nodiscard]] bool requireNonnegativeCoordinate(const TypedValue& value, SourceRange range);
    [[nodiscard]] bool expressionMayModifyStorage(ExprId expression) const;
    [[nodiscard]] bool expressionMayModifyStorage(ExprId expression, std::uint32_t& remaining) const;
    TypedValue lowerBorrow(const Expr& expr, bool trackBorrow = true, DeferredBorrow* deferred = nullptr);
    TypedValue borrowExpression(
        const Expr& operand, bool readOnly, SourceRange range, bool trackBorrow, DeferredBorrow* deferred = nullptr);
    bool finalizeDeferredBorrow(TypedValue& value, const DeferredBorrow& deferred, bool readOnly, SourceRange range);
    TypedValue
    borrowStorage(Symbol* symbol, GlobalSymbol* global, bool readOnly, SourceRange range, bool trackBorrow = true);
    std::optional<IrTypeMetadata> storageMetadata(ExprId expression, bool* indexedProjection = nullptr);
    std::optional<IrTypeMetadata> storageMetadata(const Expr& expression,
                                                  bool* indexedProjection = nullptr,
                                                  bool* uniqueContainerProjection = nullptr);
    std::optional<IrTypeMetadata> storageMetadata(IrTypeMetadata type,
                                                  std::span<const Expr* const> projections,
                                                  bool* indexedProjection,
                                                  bool* uniqueContainerProjection);
    TypedValue lowerUnary(const Expr& expr, ValueType expectedType);
    TypedValue lowerNegativeIntegerLiteral(const Expr& expr, ValueType expectedType);
    TypedValue lowerIncrement(const Expr& expr);
    void lowerUnaryValue(const Expr& expr, TypedValue& operand);
    TypedValue lowerUnaryChain(const Expr& expr, ValueType expectedType);
    TypedValue lowerBinary(const Expr& expr, ValueType expectedType);
    TypedValue lowerBinaryInline(const Expr& expr, ValueType expectedType);
    TypedValue lowerBinaryTree(const Expr& expr, ValueType expectedType);
    bool resumeBinaryFrame(TypedValue& value);
    TypedValue lowerBinaryValues(const Expr& expr, TypedValue& left, TypedValue& right);
    [[nodiscard]] bool validateIntegerDivisor(TokenKind operation, const TypedValue& right, SourceRange range);
    TypedValue lowerShift(TokenKind operation, TypedValue left, TypedValue right, SourceRange range);
    [[nodiscard]] bool
    validateShiftOperands(ValueType leftType, IrEnumId leftEnumType, const TypedValue& right, SourceRange range);
    TypedValue lowerLogical(const Expr& expr);
    bool beginLogical(const Expr& expr, TypedValue& left, IrRegister& result, IrBlockId& endBlock);
    TypedValue finishLogical(
        const Expr& expr, std::optional<bool> leftConstant, TypedValue& right, IrRegister result, IrBlockId endBlock);
    TypedValue lowerConditional(const Expr& expr,
                                ValueType expectedType,
                                IrEnumId expectedEnum,
                                IrStructId expectedStruct,
                                IrArrayId expectedArray,
                                IrContainerId expectedMap);
    bool beginConditional(const Expr& expr, ConditionalBranches& branches);
    bool beginConditionalElse(const Expr& expr, const TypedValue& trueValue, ConditionalBranches& branches);
    TypedValue finishConditional(const Expr& expr,
                                 TypedValue& trueValue,
                                 TypedValue& falseValue,
                                 const ConditionalBranches& branches);
    TypedValue lowerCall(const Expr& expr, IrRegister destination = kInvalidIrRegister);
    TypedValue lowerCallValue(const Expr& expr, IrRegister destination);
    void collectEditorNativeCandidates();
    void validateNativeAliases();
    [[nodiscard]] const NativeModuleImport* findNativeAlias(std::string_view name) const noexcept;
    TypedValue lowerContextualCall(const Expr& expr);
    TypedValue lowerCallWithNativeImports(const Expr& expr);
    TypedValue lowerNamedCall(const Expr& expr, IrRegister destination = kInvalidIrRegister);
    FunctionSignature* prepareExactLocalCall(const Expr& call, std::string_view name, std::uint32_t& offset);
    TypedValue lowerCallValues(const Expr& expr,
                               ValueType conversionDestination,
                               IrArrayId conversionArray,
                               EnumSymbol* conversionEnum,
                               std::vector<TypedValue>& arguments);
    bool convertCallArguments(const Expr& call, const FunctionSignature& function, std::span<TypedValue> arguments);
    enum class CallUse : std::uint8_t
    {
        Ordinary,
        Await,
        Spawn,
        Aggregate,
        Foreach
    };
    [[nodiscard]] bool hasNamedFunction(std::string_view name) const;
    [[nodiscard]] bool contextualCall(const Expr& expr, std::string_view name) const;
    TypedValue lowerOperationOperand(ExprId expr, CallUse use);
    bool captureCallArgument(const Expr& call, TypedValue& value, ArgumentId following, SourceRange range);
    TypedValue emitResolvedCall(const Expr& call,
                                FunctionSignature& function,
                                std::span<const TypedValue> arguments,
                                std::optional<IrRegister> receiver = {});
    TypedValue emitOrdinaryCall(const Expr& call,
                                FunctionSignature& function,
                                std::uint32_t argumentOffset,
                                std::uint32_t argumentCount,
                                IrRegister destination = kInvalidIrRegister);
    TypedValue lowerAwait(ExprId operand, SourceRange range);
    TypedValue lowerAll(const Expr& call);
    TypedValue operationResult(IrOperationId operation, SourceRange range);
    void lowerGeneratorForeach(const Statement& statement, IrOperationId operation);
    void closeActiveGenerators(SourceRange range, std::size_t targetOffset = static_cast<std::size_t>(-1));
    void closeActiveCursors(SourceRange range, std::size_t targetOffset = static_cast<std::size_t>(-1));
    void lowerYield(const Statement& statement);
    void lowerContextualYield(const Statement& statement);
    std::optional<TypedValue> lowerNativeCall(const Expr& expr);
    [[nodiscard]] IrNativeHeaderId recordNativeHeader(std::size_t index);
    TypedValue lowerStringConversion(TypedValue value, SourceRange range, bool materializeConstant = true);
    TypedValue lowerStringFormat(const Expr& call);
    TypedValue lowerPrintText(const Expr& call, bool newline);
    TypedValue lowerPrintLiteral(const Expr& call, std::string_view format, const Argument& first);
    TypedValue lowerPrintField(TypedValue value, std::string_view spec, SourceRange range);
    TypedValue lowerStringReplaceCall(const Expr& call, TypedValue& receiver, bool firstOnly);
    TypedValue lowerFloatApproxEqualCall(const Expr& call, const TypedValue& receiver);
    TypedValue concatenateStrings(std::span<const IrRegister> parts, SourceRange range, std::size_t batchSize = 64);
    TypedValue lowerMethodCall(const Expr& call, const Expr& member, IrRegister destination);
    TypedValue lowerValueMethodChain(const Expr& call, const Expr& member);
    TypedValue lowerEvaluatedValueMethod(const Expr& call, const Expr& member, TypedValue receiver);
    TypedValue lowerModuleCall(const Expr& call, const Expr& member, ModuleId module);
    TypedValue lowerArrayMethodCall(const Expr& call, const Expr& member, GlobalSymbol* externalGlobal = nullptr);
    TypedValue lowerMapMethodCall(const Expr& call, const Expr& member, GlobalSymbol* externalGlobal = nullptr);
    TypedValue emitContainerCall(TypedValue receiver,
                                 ContainerOperation operation,
                                 std::span<const IrRegister> arguments,
                                 SourceRange range);
    TypedValue lowerStringMethodCall(const Expr& call,
                                     const Expr& member,
                                     std::optional<TypedValue> evaluatedReceiver = std::nullopt);
    TypedValue lowerStringViewMethodCall(const Expr& call,
                                         const Expr& member,
                                         std::optional<TypedValue> evaluatedReceiver = std::nullopt);
    TypedValue lowerStringViewFindCall(const Expr& call, const TypedValue& view, bool last);
    TypedValue lowerStringSplitCall(const Expr& call, const TypedValue& receiver);
    TypedValue lowerUnicodeCall(const Expr& call, const Expr& member);
    TypedValue
    lowerMathCall(const Expr& call, const Expr& member, runtime::LibraryOperation operation, IrRegister destination);
    TypedValue lowerScalarLibraryCall(const Expr& call,
                                      const Expr& member,
                                      runtime::LibraryOperation operation,
                                      IrRegister destination);
    TypedValue lowerTryMathCall(const Expr& call, const Expr& member, runtime::LibraryOperation operation);
    TypedValue lowerClosedNumericCall(const Expr& call, const Expr& member);
    TypedValue lowerComplexCall(const Expr& call, const Expr& member);
    TypedValue lowerC99NumericCall(const Expr& call, const Expr& member, runtime::LibraryOperation operation);
    TypedValue lowerFixedMathCall(const Expr& call, runtime::LibraryOperation operation);
    TypedValue lowerFileStreamCall(const Expr& call, const Expr& member);
    TypedValue lowerNumericTextCall(const Expr& call, const Expr& member);
    TypedValue lowerIntegerConversionCall(const Expr& call, const Expr& member);
    TypedValue lowerIntegerConstant(const Expr& call, const Expr& member);
    TypedValue lowerArrayTransferCall(const Expr& call, const Expr& member, GlobalSymbol* externalGlobal = nullptr);
    TypedValue lowerClosedTextCall(const Expr& call, const Expr& member, TypedValue receiver);
    TypedValue lowerClosedTextCall(const Expr& call,
                                   const Expr& member,
                                   TypedValue&& receiver,
                                   runtime::LibraryOperation operation);
    TypedValue lowerSystemLibraryCall(const Expr& call, const Expr& member);
    TypedValue lowerArrayAlgorithmCall(const Expr& call, const Expr& member, GlobalSymbol* externalGlobal = nullptr);
    TypedValue lowerMathConstant(const Expr& call, const Expr& member);
    TypedValue lowerFloatMethodCall(const Expr& call,
                                    const Expr& member,
                                    std::optional<TypedValue> evaluatedReceiver = std::nullopt);
    TypedValue lowerFloatTryFromExactCall(const Expr& call, const Expr& member);
    TypedValue lowerEnumMember(EnumSymbol& enumeration, std::string_view memberName, SourceRange range);
    TypedValue lowerMember(const Expr& expr);
    std::optional<TypedValue> lowerReferenceScalarProjection(const Expr& expr, const Expr& root, Symbol& symbol);
    TypedValue loadStructField(const Expr& expr, IrRegister receiver, IrStructId structType);
    TypedValue lowerMemberValue(const Expr& expr, TypedValue structureValue);
    TypedValue lowerIndex(const Expr& expr);
    TypedValue lowerIndexValue(const Expr& expr, TypedValue arrayValue);
    TypedValue lowerProjectionChain(const Expr& expr);
    TypedValue lowerArrayLiteral(const Expr& expr, IrArrayId expectedArray);
    TypedValue
    lowerFlagsQuery(const Expr& call, const Expr& member, std::optional<TypedValue> evaluatedReceiver = std::nullopt);

    TypedValue emitI32(std::int32_t value, SourceRange range, IrEnumId enumType = kInvalidIrEnumId);
    TypedValue
    emitSignedInteger(std::int64_t value, ValueType type, SourceRange range, IrEnumId enumType = kInvalidIrEnumId);
    TypedValue
    emitUnsignedInteger(std::uint64_t value, ValueType type, SourceRange range, IrEnumId enumType = kInvalidIrEnumId);
    TypedValue emitFloat(double value, ValueType type, SourceRange range);
    TypedValue emitChar(std::uint32_t value, SourceRange range);
    TypedValue emitString(std::string value, SourceRange range);
    IrRegister emitStringRegister(std::string_view value, SourceRange range);
    std::optional<std::string_view> reachingStringLiteral(IrRegister value) const noexcept;
    void loadStringConstant(IrRegister destination, std::string_view value, SourceRange range);
    TypedValue emitBool(bool value, SourceRange range);
    void emitJump(IrBlockId target, SourceRange range);
    void emitJumpIfFalse(IrRegister condition, IrBlockId target, SourceRange range);

    void beginScope(SourceRange range = {});
    void endScope();
    void collectValueLifetimes();
    void linkValueLifetime(IrRegister reg, std::size_t scope, bool oldest = false);
    void retainValueLifetime(IrRegister reg);
    void endCallReferences(IrRegister first, SourceRange range);
    void endTemporaryValues(IrRegister first,
                            SourceRange range,
                            IrRegister protectedResult = kInvalidIrRegister,
                            IrRegister last = kInvalidIrRegister);
    void captureUniqueTransfer(TypedValue& value, SourceRange range);
    void emitScopeExit(std::size_t retainedScopes, SourceRange range, IrRegister protectedResult = kInvalidIrRegister);
    [[nodiscard]] bool needsValueLifetimeEnd(IrRegister reg) const;
    void lowerStatementValue(const Statement& statement);
    void lowerForeachValue(const Statement& statement);
    Symbol* findSymbol(std::string_view name, const SourceRange* use = nullptr);
    GlobalSymbol* findGlobal(std::string_view name, const SourceRange* use = nullptr);
    GlobalSymbol*
    findGlobal(ModuleId module, std::string_view name, bool externalOnly, const SourceRange* use = nullptr);
    EnumSymbol* findEnum(std::string_view name, const SourceRange* use = nullptr);
    EnumSymbol* findEnum(ModuleId module, std::string_view name, bool externalOnly, const SourceRange* use = nullptr);
    const EnumSymbol* findEnum(std::string_view name) const;
    const EnumSymbol* findEnum(const TypeSyntax& type) const;
    StructSymbol* findStruct(std::string_view name, const SourceRange* use = nullptr);
    StructSymbol* findStruct(ModuleId module, std::string_view name, const SourceRange* use = nullptr);
    const StructSymbol* findStruct(std::string_view name) const;
    const StructSymbol* findStruct(const TypeSyntax& type) const;
    [[nodiscard]] ModuleId findIncludedModule(std::string_view accessName, const SourceRange* use = nullptr) const;
    Symbol* declareSymbol(std::string_view name,
                          SourceRange range,
                          ValueType type,
                          IrRegister reg,
                          bool parameter = false,
                          IrEnumId enumType = kInvalidIrEnumId,
                          IrStructId structType = kInvalidIrStructId,
                          IrArrayId arrayType = kInvalidIrArrayId,
                          IrContainerId containerType = kInvalidIrContainerId,
                          IrReferenceId referenceType = kInvalidIrReferenceId);

    FunctionSignature* resolveFunction(std::string_view name,
                                       const std::vector<TypedValue>& arguments,
                                       SourceRange range,
                                       ModuleId module,
                                       bool externalOnly = false);
    FunctionSignature* resolveMethod(IrStructId ownerStruct,
                                     std::string_view name,
                                     bool staticCall,
                                     const std::vector<TypedValue>& arguments,
                                     SourceRange range);

    [[nodiscard]] ValueType typeFromSyntax(TypeSyntaxId type) const noexcept;
    [[nodiscard]] IrEnumId enumFromSyntax(TypeSyntaxId type) const noexcept;
    [[nodiscard]] IrStructId structFromSyntax(TypeSyntaxId type) const noexcept;
    [[nodiscard]] IrArrayId arrayFromSyntax(TypeSyntaxId type);
    [[nodiscard]] IrContainerId containerFromSyntax(TypeSyntaxId type);
    [[nodiscard]] IrContainerId
    internContainerType(ContainerKind kind, const IrTypeMetadata& key, const IrTypeMetadata& value);
    [[nodiscard]] IrReferenceId referenceFromSyntax(TypeSyntaxId type);
    [[nodiscard]] IrTypeMetadata metadataFromSyntax(TypeSyntaxId type);
    [[nodiscard]] std::optional<ConstantIntegerValue> evaluateArrayLengthConstant(ExprId expression);
    [[nodiscard]] std::optional<std::uint64_t> evaluateArrayLength(ExprId expression);
    [[nodiscard]] std::optional<EnumConstantValue>
    evaluateEnumConstant(ExprId expression, const EnumSymbol& currentEnum, bool flagsComposite);
    [[nodiscard]] std::optional<EnumConstantValue>
    evaluateEnumConstantValue(const Expr& expr,
                              const EnumSymbol& currentEnum,
                              bool flagsComposite,
                              std::optional<EnumConstantValue> leftOperand = std::nullopt,
                              std::optional<EnumConstantValue> rightOperand = std::nullopt);
    [[nodiscard]] std::optional<ConstantIntegerValue>
    evaluateArrayLengthConstantValue(const Expr& expr,
                                     std::optional<ConstantIntegerValue> leftOperand = std::nullopt,
                                     std::optional<ConstantIntegerValue> rightOperand = std::nullopt);

    [[nodiscard]] bool expressionReferencesEnumMember(ExprId expression, const EnumSymbol& currentEnum);
    [[nodiscard]] bool isValidEnumValue(const EnumSymbol& enumType, std::uint64_t value) const;
    [[nodiscard]] std::string typeDisplayName(ValueType type,
                                              IrEnumId enumType,
                                              IrStructId structType = kInvalidIrStructId,
                                              IrArrayId arrayType = kInvalidIrArrayId,
                                              IrContainerId containerType = kInvalidIrContainerId,
                                              IrReferenceId referenceType = kInvalidIrReferenceId) const;
    [[nodiscard]] bool requireType(TypedValue& value, ValueType expected, SourceRange range);
    TypedValue convertImplicit(TypedValue value,
                               ValueType destination,
                               SourceRange range,
                               IrEnumId destinationEnum = kInvalidIrEnumId,
                               IrStructId destinationStruct = kInvalidIrStructId,
                               IrArrayId destinationArray = kInvalidIrArrayId,
                               IrContainerId destinationMap = kInvalidIrContainerId,
                               IrReferenceId destinationReference = kInvalidIrReferenceId);
    TypedValue dereference(TypedValue value, SourceRange range);

    void dereferenceInPlace(TypedValue& value, SourceRange range)
    {
        if (value.type == ValueType::Reference)
        {
            loadReferenceInPlace(value, range);
        }
    }

    void loadReferenceInPlace(TypedValue& value, SourceRange range);

    void convertImplicitInPlace(TypedValue& value,
                                ValueType destination,
                                SourceRange range,
                                IrEnumId destinationEnum = kInvalidIrEnumId,
                                IrStructId destinationStruct = kInvalidIrStructId,
                                IrArrayId destinationArray = kInvalidIrArrayId,
                                IrContainerId destinationMap = kInvalidIrContainerId,
                                IrReferenceId destinationReference = kInvalidIrReferenceId)
    {
        if (value.type != destination || value.enumType != destinationEnum || value.structType != destinationStruct ||
            value.arrayType != destinationArray || value.containerType != destinationMap ||
            value.referenceType != destinationReference)
        {
            convertDifferentTypeInPlace(value,
                                        destination,
                                        range,
                                        destinationEnum,
                                        destinationStruct,
                                        destinationArray,
                                        destinationMap,
                                        destinationReference);
        }
    }

    void convertDifferentTypeInPlace(TypedValue& value,
                                     ValueType destination,
                                     SourceRange range,
                                     IrEnumId destinationEnum,
                                     IrStructId destinationStruct,
                                     IrArrayId destinationArray,
                                     IrContainerId destinationMap,
                                     IrReferenceId destinationReference);
    [[nodiscard]] bool checkDirectRead(Symbol& symbol, SourceRange range);
    [[nodiscard]] bool checkDirectRead(GlobalSymbol& global, SourceRange range);
    [[nodiscard]] bool checkDirectMutation(Symbol& symbol, SourceRange range);
    [[nodiscard]] bool checkDirectMutation(GlobalSymbol& global, SourceRange range);
    [[nodiscard]] bool containsUniqueHost(IrTypeMetadata type) const noexcept;
    [[nodiscard]] IrRegister emitStorageReference(Symbol* symbol, GlobalSymbol* global, SourceRange range);
    [[nodiscard]] IrRegister
    emitFieldReference(IrRegister parent, IrStructId type, std::uint32_t field, SourceRange range);
    void releaseBorrow(const TypedValue& value);
    void releaseSymbolBorrow(const Symbol& symbol);
    void releasePathBorrow(std::size_t index);
    TypedValue borrowProjectedStorage(Symbol* symbol,
                                      GlobalSymbol* global,
                                      bool readOnly,
                                      SourceRange range,
                                      std::span<const Expr* const> projections,
                                      bool trackBorrow = true,
                                      DeferredBorrow* deferred = nullptr,
                                      const TypedValue* temporaryOwner = nullptr);
    void releaseGlobalBorrow(std::size_t symbol);
    void recordGlobalBorrowCall(IrFunctionId callee, SourceRange range);
    void verifyGlobalBorrowCalls();
    [[nodiscard]] bool currentBlockTerminated() const;
    [[nodiscard]] bool currentBlockReachable() const;
    void setCurrentBlock(IrBlockId blockId);
    [[nodiscard]] std::vector<ModuleId> moduleInitializationOrder() const;

    std::optional<std::uint64_t> parseIntegerMagnitude(std::string_view text) const;
    void error(DiagnosticCode code, SourceRange range, std::string message);

    const Ast& ast_;
    DiagnosticSink& diagnostics_;
    TypedProgram& program_;
    runtime::HostOwnershipTypes hostOwnership_{std::pmr::get_default_resource()};
    std::span<const NativeModuleImport> nativeImports_;
    IrNativeHeaderId firstNativeHeader_ = kInvalidIrNativeHeaderId;
    std::pmr::vector<IrNativeHeaderId> otherNativeHeaders_;
    const HostProjectBindings* hostBindings_ = nullptr;
    std::span<const HostModuleBinding> hostModules_;
    std::stop_token stop_;
    EditorIndex* editorIndex_ = nullptr;
    std::vector<IrHostBinding> hostDeclarations_;
    ModuleId entryModule_ = 0;
    ModuleId currentModule_ = 0;
    bool requireEntry_ = true;
    IrBlockId currentBlock_ = kInvalidIrBlockId;
    std::vector<Symbol> symbols_;

    struct LocalSymbolIndex
    {
        LocalSymbolIndex()
            : names(&pool)
        {
        }

        // Reuse nodes across sibling scopes and release them together when the outer scope closes.
        std::pmr::unsynchronized_pool_resource pool;
        std::pmr::unordered_map<std::string_view, std::size_t> names;
    };

    // Index a prefix of the visible symbols on demand. Names borrow the same storage as Symbol::name.
    std::optional<LocalSymbolIndex> symbolIndex_;
    // Control frames are small; values that own constant data use a separate
    // arena. Raw buffer bytes are written by constructed objects before use.
    alignas(std::max_align_t) std::array<std::byte, 4096> traversalControlBuffer_;
    std::pmr::monotonic_buffer_resource traversalControlMemory_{traversalControlBuffer_.data(),
                                                                traversalControlBuffer_.size()};
    std::pmr::monotonic_buffer_resource traversalValueMemory_;
    std::pmr::vector<BinaryFrame> binaryFrames_{&traversalControlMemory_};
    std::uint8_t binaryRecursionDepth_ = 0;
    std::pmr::vector<TypedValue> binaryLeftValues_{&traversalValueMemory_};
    std::pmr::vector<const Expr*> expressionChain_{&traversalControlMemory_};
    std::pmr::vector<ScalarProjection> scalarProjections_{&traversalControlMemory_};
    std::vector<ConstantFrame<EnumConstantValue>> enumConstantFrames_;
    std::vector<ConstantFrame<ConstantIntegerValue>> arrayLengthFrames_;

    struct PathBorrow
    {
        std::size_t symbol = static_cast<std::size_t>(-1);
        std::size_t global = static_cast<std::size_t>(-1);
        std::vector<runtime::StorageProjection> path;
        bool readOnly = false;
        bool active = false;
    };

    std::vector<PathBorrow> pathBorrows_;
    std::vector<std::size_t> scopeStarts_;
    std::vector<LifetimeScope> lifetimeScopes_;
    std::vector<ValueLifetime> valueLifetimes_;
    std::vector<LifetimeLink> lifetimeLinks_;
    std::vector<IrRegister> pendingCallReferences_;
    IrRegister firstLifetimeRegister_ = kInvalidIrRegister;
    IrInstructionId nextLifetimeInstruction_ = 0;
    std::vector<LoopTargets> loops_;
    std::pmr::vector<StatementFrame> statementFrames_{&traversalControlMemory_};
    std::pmr::vector<SwitchFrame> switchFrames_{&traversalControlMemory_};
    std::pmr::vector<GotoScanFrame> gotoScanFrames_{&traversalControlMemory_};
    std::pmr::vector<TypedValue> foreachBorrows_{&traversalValueMemory_};
    std::vector<FunctionSignature> functions_;
    std::vector<GlobalSymbol> globals_;
    runtime::BorrowVerificationMemory globalBorrowMemory_{std::pmr::get_default_resource(),
                                                          detail::kGlobalBorrowScratchLimit};
    runtime::VerificationBuffer<std::size_t> borrowedGlobals_{&globalBorrowMemory_};
    runtime::VerificationBuffer<detail::GlobalBorrowCall> globalBorrowCalls_{&globalBorrowMemory_};
    std::vector<EnumSymbol> enums_;
    std::vector<StructSymbol> structs_;
    std::vector<ArraySymbol> arrays_;
    std::vector<ScopedStatement> gotoStatements_;
    std::vector<ScopedStatement> localDeclarations_;
    std::optional<ScopedStatement> labelStatement_;
    IrBlockId labelBlock_ = kInvalidIrBlockId;
    bool labelUsed_ = false;
    bool analyzingGlobals_ = false;
    FunctionKind currentFunctionKind_ = FunctionKind::Ordinary;
    IrFunctionId currentFunction_ = kInvalidIrFunctionId;
    bool currentIsEntry_ = false;
    const Expr* operationCall_ = nullptr;
    CallUse operationCallUse_ = CallUse::Ordinary;

    struct ActiveGenerator
    {
        IrOperationId operation;
        SourceRange range;
    };

    std::vector<ActiveGenerator> activeGenerators_;

    struct ActiveCursor
    {
        IrRegister cursor;
        IrContainerId containerType;
        SourceRange range;
    };

    std::vector<ActiveCursor> activeCursors_;
    ValueType currentReturnType_ = ValueType::Invalid;
    IrEnumId currentReturnEnumType_ = kInvalidIrEnumId;
    IrStructId currentReturnStructType_ = kInvalidIrStructId;
    IrArrayId currentReturnArrayType_ = kInvalidIrArrayId;
    IrContainerId currentReturnContainerType_ = kInvalidIrContainerId;
    std::vector<TypedValue> spareCallArguments_;

    struct CallArguments
    {
        explicit CallArguments(std::vector<TypedValue>& available, std::size_t count)
            : spare(available)
        {
            values.swap(spare);
            values.reserve(count);
        }

        CallArguments(const CallArguments&) = delete;
        CallArguments& operator=(const CallArguments&) = delete;

        void capture(SemanticAnalyzer& analyzer, const Expr& call, const Argument& argument)
        {
            // Once the entire remaining AST suffix is proven read-only, every
            // later suffix of this call is read-only as well.
            if (!readOnlySuffix)
            {
                readOnlySuffix = analyzer.captureCallArgument(call, values.back(), argument.next, argument.range);
            }
        }

        ~CallArguments()
        {
            // Nested calls own separate values. Keep the largest empty buffer
            // for the next call on this analyzer.
            if (values.capacity() > spare.capacity())
            {
                values.clear();
                values.swap(spare);
            }
        }

        std::vector<TypedValue>& spare;
        std::vector<TypedValue> values;
        bool readOnlySuffix = false;
    };
};

} // namespace litrity
