#include "Compiler/SemanticAnalyzer.h"
#include "Compiler/EditorIndex.h"
#include <cstdint>
#include <limits>

namespace litrity
{
bool SemanticAnalyzer::hasNamedFunction(std::string_view name) const
{
    for (const auto& function : functions_)
    {
        if (function.name == name && function.module == currentModule_ && function.ownerStruct == kInvalidIrStructId)
        {
            return true;
        }
    }
    return false;
}

bool SemanticAnalyzer::contextualCall(const Expr& expr, std::string_view name) const
{
    return expr.kind == ExprKind::Call && ast_.expr(expr.first).kind == ExprKind::Name &&
           ast_.expr(expr.first).text == name && !hasNamedFunction(name);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerOperationOperand(ExprId id, CallUse use)
{
    if (use != CallUse::Foreach && currentFunctionKind_ != FunctionKind::Async && !currentIsEntry_)
    {
        error(DiagnosticCode::AsyncOperationOutsideAsyncContext,
              ast_.expr(id).range,
              "concurrency operation requires async or executable main context");
        return {};
    }
    const auto& expr = ast_.expr(id);
    if (expr.kind == ExprKind::Name && (use == CallUse::Await || use == CallUse::Aggregate))
    {
        if (auto* symbol = findSymbol(expr.text, &expr.range); symbol && symbol->operation != kInvalidIrOperationId)
        {
            symbol->used = true;
            return {.operation = symbol->operation};
        }
    }
    if (expr.kind != ExprKind::Call)
    {
        if (use == CallUse::Foreach)
        {
            return lowerExpr(id);
        }
        error(DiagnosticCode::InvalidOperationOperand,
              expr.range,
              "operation operand must be a direct call or an unconsumed spawned handle");
        return {};
    }
    const auto* previous = operationCall_;
    const auto previousUse = operationCallUse_;
    operationCall_ = &expr;
    operationCallUse_ = use;
    auto value = lowerCall(expr);
    operationCall_ = previous;
    operationCallUse_ = previousUse;
    if (value.operation == kInvalidIrOperationId && use != CallUse::Foreach)
    {
        error(DiagnosticCode::InvalidOperationTarget,
              expr.range,
              "operation operand must call an eligible declared function");
    }
    return value;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::emitResolvedCall(const Expr& call,
                                                                FunctionSignature& function,
                                                                std::span<const TypedValue> arguments,
                                                                std::optional<IrRegister> receiver)
{
    const auto count = arguments.size() + receiver.has_value();
    const auto registerAt = [&](std::size_t index) noexcept
    {
        if (receiver)
        {
            return index == 0 ? *receiver : arguments[index - 1].reg;
        }
        return arguments[index].reg;
    };
    const CallUse use = operationCall_ == &call ? operationCallUse_ : CallUse::Ordinary;
    bool create = false;
    switch (use)
    {
    case CallUse::Ordinary:
        if (function.kind != FunctionKind::Ordinary)
        {
            error(DiagnosticCode::OperationConsumptionRequired,
                  call.range,
                  "async calls must be consumed by await/spawn/all; generator calls require foreach");
            return {};
        }
        break;
    case CallUse::Await:
    case CallUse::Aggregate:
        if (function.kind != FunctionKind::Async)
        {
            error(DiagnosticCode::AwaitRequiresAsyncOperation,
                  call.range,
                  "await and all require async calls or spawned handles");
            return {};
        }
        create = true;
        break;
    case CallUse::Spawn:
        if (function.kind == FunctionKind::Generator)
        {
            error(DiagnosticCode::GeneratorSpawnForbidden, call.range, "a generator cannot be spawned");
            return {};
        }
        create = true;
        break;
    case CallUse::Foreach:
        if (function.kind == FunctionKind::Async)
        {
            error(DiagnosticCode::AsyncForeachForbidden, call.range, "foreach cannot consume an async operation");
            return {};
        }
        create = function.kind == FunctionKind::Generator;
        break;
    }
    if (create)
    {
        if (function.isEntry ||
            (function.hostDeclaration != std::numeric_limits<std::uint32_t>::max() &&
             function.kind != FunctionKind::Async) ||
            (function.ownerStruct != kInvalidIrStructId && !function.isStaticMethod))
        {
            error(DiagnosticCode::InvalidOperationTarget,
                  call.range,
                  "operation target must be a non-entry free function or static method");
            return {};
        }
        if (use != CallUse::Await)
        {
            for (std::size_t index = 0; index < count; ++index)
            {
                if (program_.registerType(registerAt(index)) == ValueType::Reference)
                {
                    error(DiagnosticCode::OperationReferenceTransferForbidden,
                          call.range,
                          "spawn, all and generator boundaries cannot transfer references");
                    return {};
                }
            }
        }
        if (function.hostDeclaration != std::numeric_limits<std::uint32_t>::max() &&
            function.irFunction == kInvalidIrFunctionId)
        {
            function.irFunction = program_.addFunction({.name = function.name,
                                                        .range = call.range,
                                                        .returnType = function.returnType,
                                                        .returnEnumType = function.returnEnumType,
                                                        .returnStructType = function.returnStructType,
                                                        .returnArrayType = function.returnArrayType,
                                                        .returnContainerType = function.returnContainerType,
                                                        .module = function.module,
                                                        .kind = FunctionKind::Async});
        }
        const auto operation = program_.addOperation({currentFunction_, function.irFunction, call.range});
        if (function.hostDeclaration == std::numeric_limits<std::uint32_t>::max())
        {
            recordGlobalBorrowCall(function.irFunction, call.range);
        }
        const auto opcode = use == CallUse::Spawn     ? IrOpcode::SpawnOperation
                            : use == CallUse::Foreach ? IrOpcode::GeneratorCreate
                                                      : IrOpcode::CreateOperation;
        program_.append(currentBlock_,
                        IrInstruction{.opcode = opcode,
                                      .range = call.range,
                                      .callee = function.irFunction,
                                      .argumentOffset = program_.appendProjectedCallArguments(count, registerAt),
                                      .argumentCount = static_cast<std::uint32_t>(count),
                                      .operation = operation});
        return {.operation = operation};
    }

    const auto offset = program_.appendProjectedCallArguments(count, registerAt);
    return emitOrdinaryCall(call, function, offset, static_cast<std::uint32_t>(count));
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::emitOrdinaryCall(const Expr& call,
                                                                FunctionSignature& function,
                                                                std::uint32_t argumentOffset,
                                                                std::uint32_t argumentCount,
                                                                IrRegister destination)
{
    IrRegister result = kInvalidIrRegister;
    // The caller supplies only a writable scalar local. Arguments are read before
    // the callee returns, so the destination may also be an input register.
    if (destination != kInvalidIrRegister && function.returnEnumType == kInvalidIrEnumId &&
        function.hostDeclaration == std::numeric_limits<std::uint32_t>::max() &&
        program_.registerType(destination) == function.returnType)
    {
        result = destination;
    }
    else if (function.returnType != ValueType::Void)
    {
        result = program_.addRegister(function.returnType,
                                      function.returnStructType,
                                      function.returnArrayType,
                                      function.returnContainerType,
                                      kInvalidIrReferenceId,
                                      function.returnEnumType);
    }
    if (function.hostDeclaration != std::numeric_limits<std::uint32_t>::max() &&
        function.hostBinding == std::numeric_limits<std::uint32_t>::max())
    {
        function.hostBinding = program_.addHostBinding(hostDeclarations_[function.hostDeclaration]);
    }
    if (function.hostDeclaration == std::numeric_limits<std::uint32_t>::max())
    {
        recordGlobalBorrowCall(function.irFunction, call.range);
    }
    program_.append(currentBlock_,
                    IrInstruction{.opcode = function.hostDeclaration == std::numeric_limits<std::uint32_t>::max()
                                                ? IrOpcode::Call
                                                : IrOpcode::HostCall,
                                  .range = call.range,
                                  .result = result,
                                  .callee = function.hostDeclaration == std::numeric_limits<std::uint32_t>::max()
                                                ? function.irFunction
                                                : function.hostBinding,
                                  .argumentOffset = argumentOffset,
                                  .argumentCount = argumentCount});
    return {.reg = result,
            .type = function.returnType,
            .enumType = function.returnEnumType,
            .structType = function.returnStructType,
            .arrayType = function.returnArrayType,
            .containerType = function.returnContainerType};
}

bool SemanticAnalyzer::captureCallArgument(const Expr& call, TypedValue& value, ArgumentId following, SourceRange range)
{
    if (following == kInvalidArgumentId || !value.refersToLocalStorage)
    {
        return false;
    }
    if (operationCall_ == &call && operationCallUse_ != CallUse::Ordinary)
    {
        captureValue(value, range);
        return false;
    }
    // Stop after a bounded number of AST nodes. Unknown or unvisited expressions
    // conservatively require a snapshot; proving purity must never grow quadratically.
    std::uint32_t remaining = 32;
    for (auto argument = following; argument != kInvalidArgumentId;)
    {
        const auto& item = ast_.argument(argument);
        if (expressionMayModifyStorage(item.expression, remaining))
        {
            captureValue(value, range);
            return false;
        }
        argument = item.next;
    }
    return true;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::operationResult(IrOperationId operation, SourceRange range)
{
    if (operation == kInvalidIrOperationId)
    {
        return {};
    }
    const auto& function = program_.function(program_.operation(operation).callee);
    const auto result = function.returnType == ValueType::Void ? kInvalidIrRegister
                                                               : program_.addRegister(function.returnType,
                                                                                      function.returnStructType,
                                                                                      function.returnArrayType,
                                                                                      function.returnContainerType,
                                                                                      kInvalidIrReferenceId,
                                                                                      function.returnEnumType);
    program_.append(
        currentBlock_,
        IrInstruction{.opcode = IrOpcode::AwaitOperation, .range = range, .result = result, .operation = operation});
    return {.reg = result,
            .type = function.returnType,
            .enumType = function.returnEnumType,
            .structType = function.returnStructType,
            .arrayType = function.returnArrayType,
            .containerType = function.returnContainerType};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerAwait(ExprId operand, SourceRange range)
{
    if (contextualCall(ast_.expr(operand), "all"))
    {
        return lowerAll(ast_.expr(operand));
    }
    const auto first = static_cast<IrRegister>(program_.registerCount());
    auto result = operationResult(lowerOperationOperand(operand, CallUse::Await).operation, range);
    // A borrowed operation retains its locators through the immediately paired
    // await; no lifetime instruction may separate creation from consumption.
    endCallReferences(first, range);
    return result;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerAll(const Expr& call)
{
    if (editorIndex_)
    {
        editorIndex_->keyword(ast_.expr(call.first).range, EditorKeywordKind::All);
    }
    if (call.argumentCount < 2)
    {
        error(DiagnosticCode::AllRequiresMultipleOperations, call.range, "all requires at least two operations");
        return {};
    }
    std::vector<IrOperationId> operations;
    operations.reserve(call.argumentCount);
    IrTypeMetadata element;
    for (auto id = call.firstArgument; id != kInvalidArgumentId; id = ast_.argument(id).next)
    {
        const auto& argument = ast_.argument(id);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden, argument.range, "all does not accept named operands");
        }
        const auto operation = lowerOperationOperand(argument.expression, CallUse::Aggregate).operation;
        if (operation == kInvalidIrOperationId)
        {
            return {};
        }
        const auto& function = program_.function(program_.operation(operation).callee);
        const IrTypeMetadata result{.type = function.returnType,
                                    .enumType = function.returnEnumType,
                                    .structType = function.returnStructType,
                                    .arrayType = function.returnArrayType,
                                    .containerType = function.returnContainerType};
        if (operations.empty())
        {
            element = result;
        }
        else if (element != result)
        {
            error(DiagnosticCode::AllResultTypeMismatch, argument.range, "all requires homogeneous result types");
            return {};
        }
        operations.push_back(operation);
    }
    IrArrayId arrayType = kInvalidIrArrayId;
    IrRegister result = kInvalidIrRegister;
    if (element.type != ValueType::Void)
    {
        for (const auto& array : arrays_)
        {
            if (array.dynamic && array.element == element)
            {
                arrayType = array.irArray;
                break;
            }
        }
        if (arrayType == kInvalidIrArrayId)
        {
            arrayType = program_.addArrayType(element, 0, true);
            arrays_.push_back(ArraySymbol{
                .irArray = arrayType, .type = ValueType::DynamicArray, .element = element, .dynamic = true});
        }
        result = program_.addRegister(ValueType::DynamicArray, kInvalidIrStructId, arrayType);
    }
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::AwaitAll,
                                  .range = call.range,
                                  .result = result,
                                  .argumentOffset = program_.appendOperationArguments(operations),
                                  .argumentCount = static_cast<std::uint32_t>(operations.size())});
    return {.reg = result,
            .type = element.type == ValueType::Void ? ValueType::Void : ValueType::DynamicArray,
            .arrayType = arrayType};
}

void SemanticAnalyzer::lowerContextualYield(const Statement& statement)
{
    const auto& syntax = ast_.contextualYield(statement.contextualYield);
    const bool ordinary = findSymbol("yield") || findGlobal("yield");
    ast_.setExpressionsSelected(syntax.ordinary.expressionBegin, syntax.ordinary.expressionEnd, ordinary);
    ast_.setExpressionsSelected(syntax.yielding.expressionBegin, syntax.yielding.expressionEnd, !ordinary);
    const auto& selected = ordinary ? syntax.ordinary : syntax.yielding;
    bool failed = false;
    for (const auto& diagnostic : selected.diagnostics)
    {
        diagnostics_.report(diagnostic);
        failed |= diagnostic.severity == DiagnosticSeverity::Error;
    }
    if (!failed)
    {
        lowerStatementValue(ast_.statement(selected.statement));
    }
}

void SemanticAnalyzer::lowerYield(const Statement& statement)
{
    if (statement.firstExpression == kInvalidExprId)
    {
        if (findSymbol("yield") || findGlobal("yield"))
        {
            lowerName(Expr{.kind = ExprKind::Name, .range = statement.nameRange, .text = "yield"});
            return;
        }
        if (currentFunctionKind_ != FunctionKind::Async && !currentIsEntry_)
        {
            error(DiagnosticCode::AsyncOperationOutsideAsyncContext,
                  statement.range,
                  "bare yield requires an async function or executable main body");
            return;
        }
        if (editorIndex_)
        {
            editorIndex_->keyword(statement.nameRange, EditorKeywordKind::Yield);
        }
        program_.append(currentBlock_, IrInstruction{.opcode = IrOpcode::YieldTask, .range = statement.range});
        return;
    }
    if (currentFunctionKind_ != FunctionKind::Generator)
    {
        error(
            DiagnosticCode::YieldOutsideGenerator, statement.range, "yield with a value is valid only in a generator");
        return;
    }
    for (const auto& symbol : symbols_)
    {
        if (symbol.type == ValueType::Reference)
        {
            error(DiagnosticCode::ReferenceAcrossGeneratorYield,
                  statement.range,
                  "a reference cannot remain live across generator yield");
            return;
        }
    }
    const auto first = static_cast<IrRegister>(program_.registerCount());
    auto value = lowerExpr(statement.firstExpression,
                           currentReturnType_,
                           currentReturnEnumType_,
                           currentReturnStructType_,
                           currentReturnArrayType_,
                           currentReturnContainerType_);
    convertImplicitInPlace(value,
                           currentReturnType_,
                           statement.range,
                           currentReturnEnumType_,
                           currentReturnStructType_,
                           currentReturnArrayType_,
                           currentReturnContainerType_);
    if (value.type == ValueType::Invalid)
    {
        return;
    }
    if (editorIndex_)
    {
        editorIndex_->keyword(statement.nameRange, EditorKeywordKind::Yield);
    }
    captureUniqueTransfer(value, statement.range);
    endTemporaryValues(first, statement.range, value.reg);
    collectValueLifetimes();
    auto& lifetime = valueLifetimes_[value.reg - firstLifetimeRegister_];
    if (!lifetime.retained)
    {
        // The generator publishes this scratch by transfer. A later cleanup
        // must not turn it into a retained owner solely through liveness.
        lifetime.retired = true;
    }
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::GeneratorYield, .range = statement.range, .first = value.reg});
}

void SemanticAnalyzer::closeActiveGenerators(SourceRange range, std::size_t targetOffset)
{
    for (auto item = activeGenerators_.rbegin(); item != activeGenerators_.rend(); ++item)
    {
        if (targetOffset < item->range.endOffset)
        {
            break;
        }
        program_.append(
            currentBlock_,
            IrInstruction{.opcode = IrOpcode::GeneratorClose, .range = range, .operation = item->operation});
    }
}

void SemanticAnalyzer::lowerGeneratorForeach(const Statement& statement, IrOperationId operation)
{
    if (!statement.secondName.empty())
    {
        error(
            DiagnosticCode::InvalidForeachBindingCount, statement.range, "generator foreach accepts one value binding");
        return;
    }
    const auto& function = program_.function(program_.operation(operation).callee);
    const auto element = program_.addRegister(function.returnType,
                                              function.returnStructType,
                                              function.returnArrayType,
                                              function.returnContainerType,
                                              kInvalidIrReferenceId,
                                              function.returnEnumType);
    const auto available = program_.addRegister(ValueType::Bool);
    const auto condition = program_.addBlock();
    const auto body = program_.addBlock();
    const auto end = program_.addBlock();
    emitJump(condition, statement.range);
    setCurrentBlock(condition);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::GeneratorNext,
                                  .range = statement.range,
                                  .result = available,
                                  .first = element,
                                  .operation = operation});
    emitJumpIfFalse(available, end, statement.range);
    emitJump(body, statement.range);
    setCurrentBlock(body);
    beginScope();
    retainValueLifetime(element);
    if (statement.name != "_")
    {
        declareSymbol(statement.name,
                      statement.nameRange,
                      function.returnType,
                      element,
                      false,
                      function.returnEnumType,
                      function.returnStructType,
                      function.returnArrayType,
                      function.returnContainerType);
    }
    loops_.push_back({end, condition});
    activeGenerators_.push_back({operation, statement.range});
    statementFrames_.push_back(StatementFrame{.kind = StatementFrameKind::GeneratorForeach,
                                              .statement = &statement,
                                              .conditionBlock = condition,
                                              .endBlock = end,
                                              .operation = operation});
    pushBlock(statement.firstBlock, false);
}
}
