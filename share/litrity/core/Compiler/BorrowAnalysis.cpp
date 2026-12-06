#include "Compiler/SemanticAnalyzer.h"
#include "Compiler/EditorIndex.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>

namespace litrity
{
std::optional<IrTypeMetadata> SemanticAnalyzer::storageMetadata(ExprId expression, bool* indexedProjection)
{
    return storageMetadata(ast_.expr(expression), indexedProjection);
}

std::optional<IrTypeMetadata>
SemanticAnalyzer::storageMetadata(const Expr& expression, bool* indexedProjection, bool* uniqueContainerProjection)
{
    const auto* root = &expression;
    std::vector<const Expr*> projections;
    while (root->kind == ExprKind::Member || root->kind == ExprKind::Index)
    {
        projections.push_back(root);
        root = &ast_.expr(root->first);
    }
    if (root->kind != ExprKind::Name)
    {
        return std::nullopt;
    }
    std::reverse(projections.begin(), projections.end());
    auto* symbol = findSymbol(root->text);
    auto* global = symbol == nullptr ? findGlobal(root->text) : nullptr;
    if (symbol == nullptr && global == nullptr && !projections.empty() && projections.front()->kind == ExprKind::Member)
    {
        const auto module = findIncludedModule(root->text);
        if (module != kInvalidModuleId)
        {
            global = findGlobal(module, projections.front()->text, true);
            projections.erase(projections.begin());
        }
    }
    if (symbol == nullptr && global == nullptr)
    {
        return std::nullopt;
    }
    IrTypeMetadata type{.type = symbol ? symbol->type : global->type,
                        .enumType = symbol ? symbol->enumType : global->enumType,
                        .structType = symbol ? symbol->structType : global->structType,
                        .arrayType = symbol ? symbol->arrayType : global->arrayType,
                        .containerType = symbol ? symbol->containerType : global->containerType,
                        .referenceType = symbol ? symbol->referenceType : global->referenceType};
    return storageMetadata(type, projections, indexedProjection, uniqueContainerProjection);
}

std::optional<IrTypeMetadata> SemanticAnalyzer::storageMetadata(IrTypeMetadata type,
                                                                std::span<const Expr* const> projections,
                                                                bool* indexedProjection,
                                                                bool* uniqueContainerProjection)
{
    if (type.type == ValueType::Reference)
    {
        if (type.referenceType >= program_.referenceTypeCount())
        {
            return std::nullopt;
        }
        type = program_.referenceType(type.referenceType).target;
    }
    for (const auto* projection : projections)
    {
        if (projection->kind == ExprKind::Member && type.type == ValueType::Struct && type.structType < structs_.size())
        {
            auto& structure = structs_[type.structType];
            const auto fieldIndex = structure.findFieldIndex(projection->text);
            if (!fieldIndex)
            {
                return std::nullopt;
            }
            const auto& field = structure.fields[*fieldIndex];
            type = {.type = field.type,
                    .enumType = field.enumType,
                    .structType = field.structType,
                    .arrayType = field.arrayType,
                    .containerType = field.containerType};
        }
        else if (projection->kind == ExprKind::Index && type.arrayType < arrays_.size())
        {
            if (indexedProjection != nullptr)
            {
                *indexedProjection = true;
            }
            type = arrays_[type.arrayType].element;
        }
        else if (type.containerType < program_.containerTypeCount())
        {
            const auto& container = program_.containerType(type.containerType);
            const bool ends = container.kind == ContainerKind::List || container.kind == ContainerKind::Deque;
            if ((projection->kind == ExprKind::Index &&
                 (ends || container.kind == ContainerKind::Matrix ||
                  (isMapContainerKind(container.kind) && !isMultiContainerKind(container.kind)))) ||
                (projection->kind == ExprKind::Member && ends &&
                 (projection->text == "front" || projection->text == "back")))
            {
                if (indexedProjection != nullptr)
                {
                    *indexedProjection = true;
                }
                if (uniqueContainerProjection != nullptr && containsUniqueHost(container.value))
                {
                    *uniqueContainerProjection = true;
                }
                type = container.value;
            }
            else
            {
                return std::nullopt;
            }
        }
        else
        {
            return std::nullopt;
        }
    }
    return type;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerBorrow(const Expr& expr, bool trackBorrow, DeferredBorrow* deferred)
{
    return borrowExpression(
        ast_.expr(expr.first), expr.operation == TokenKind::KwConst, expr.range, trackBorrow, deferred);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::borrowExpression(
    const Expr& expression, bool readOnly, SourceRange range, bool trackBorrow, DeferredBorrow* deferred)
{
    const Expr* operand = &expression;
    std::vector<const Expr*> projections;
    while (operand->kind == ExprKind::Member || operand->kind == ExprKind::Index)
    {
        projections.push_back(operand);
        operand = &ast_.expr(operand->first);
    }
    std::reverse(projections.begin(), projections.end());
    if (operand->kind != ExprKind::Name || operand->text == "_")
    {
        error(DiagnosticCode::BorrowRequiresNamedLiveVariable, range, "ref(...) may borrow only a named live variable");
        return {};
    }

    Symbol* symbol = findSymbol(operand->text, &operand->range);
    GlobalSymbol* global = symbol == nullptr ? findGlobal(operand->text, &operand->range) : nullptr;
    const auto module = symbol == nullptr ? findIncludedModule(operand->text, &operand->range) : kInvalidModuleId;
    if (module != kInvalidModuleId && !projections.empty() && projections.front()->kind == ExprKind::Member)
    {
        global = findGlobal(module, projections.front()->text, true, &projections.front()->range);
        projections.erase(projections.begin());
    }
    if (symbol == nullptr && global == nullptr)
    {
        error(DiagnosticCode::UnknownName,
              operand->range,
              "unknown live borrow root '" + std::string(operand->text) + "'");
        return {};
    }
    if (projections.empty() && ((symbol != nullptr && symbol->type == ValueType::Reference) ||
                                (global != nullptr && global->type == ValueType::Reference)))
    {
        if (!trackBorrow && symbol != nullptr)
        {
            symbol->used = true;
            const auto& reference = program_.referenceType(symbol->referenceType);
            if (!readOnly && reference.readOnly)
            {
                error(DiagnosticCode::AssignmentThroughConstReference,
                      range,
                      "cannot mutate through a const ref binding");
                return {};
            }
            return {.reg = symbol->reg, .type = ValueType::Reference, .referenceType = symbol->referenceType};
        }
        error(DiagnosticCode::BorrowOfReferenceForbidden, range, "a reference binding cannot itself be borrowed");
        return {};
    }

    if (!projections.empty())
    {
        return borrowProjectedStorage(symbol, global, readOnly, range, projections, trackBorrow, deferred);
    }
    return borrowStorage(symbol, global, readOnly, range, trackBorrow);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::borrowProjectedStorage(Symbol* symbol,
                                                                      GlobalSymbol* global,
                                                                      bool readOnly,
                                                                      SourceRange range,
                                                                      std::span<const Expr* const> projections,
                                                                      bool trackBorrow,
                                                                      DeferredBorrow* deferred,
                                                                      const TypedValue* temporaryOwner)
{
    const auto symbolIndex = symbol ? static_cast<std::size_t>(symbol - symbols_.data()) : static_cast<std::size_t>(-1);
    const auto globalIndex = global ? static_cast<std::size_t>(global - globals_.data()) : static_cast<std::size_t>(-1);
    const bool immutable = symbol ? symbol->immutable : global ? global->immutable : false;
    if ((global && immutable) || (!readOnly && immutable))
    {
        error(global && immutable ? DiagnosticCode::ConstantNotBorrowable : DiagnosticCode::MutableBorrowOfConstant,
              range,
              "cannot borrow this constant storage");
        return {};
    }
    IrTypeMetadata target =
        temporaryOwner ? IrTypeMetadata{.type = temporaryOwner->type,
                                        .enumType = temporaryOwner->enumType,
                                        .structType = temporaryOwner->structType,
                                        .arrayType = temporaryOwner->arrayType,
                                        .containerType = temporaryOwner->containerType}
                       : IrTypeMetadata{.type = symbol ? symbol->type : global->type,
                                        .enumType = symbol ? symbol->enumType : global->enumType,
                                        .structType = symbol ? symbol->structType : global->structType,
                                        .arrayType = symbol ? symbol->arrayType : global->arrayType,
                                        .containerType = symbol ? symbol->containerType : global->containerType};
    IrReferenceId referenceType = kInvalidIrReferenceId;
    IrRegister result = kInvalidIrRegister;
    if (target.type == ValueType::Reference)
    {
        referenceType = temporaryOwner ? temporaryOwner->referenceType : symbol->referenceType;
        const auto& reference = program_.referenceType(referenceType);
        if (reference.readOnly && !readOnly)
        {
            error(trackBorrow ? DiagnosticCode::MutableBorrowThroughConstReference
                              : DiagnosticCode::AssignmentThroughConstReference,
                  range,
                  trackBorrow ? "cannot create a mutable borrow through a read-only reference"
                              : "cannot assign through a const ref binding");
            return {};
        }
        target = reference.target;
        result = temporaryOwner ? temporaryOwner->reg : symbol->reg;
    }
    else
    {
        referenceType = program_.addReferenceType(target, readOnly);
        result = program_.addRegister(
            ValueType::Reference, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, referenceType);
        const auto instruction =
            program_.append(currentBlock_,
                            IrInstruction{.opcode = IrOpcode::MakeReference,
                                          .referenceRole = projections.empty() && trackBorrow ? ReferenceRole::Loan
                                                                                              : ReferenceRole::Locator,
                                          .range = range,
                                          .result = result,
                                          .first = temporaryOwner ? temporaryOwner->reg
                                                   : symbol       ? symbol->reg
                                                                  : kInvalidIrRegister,
                                          .referenceType = referenceType,
                                          .global = global ? global->irGlobal : kInvalidIrGlobalId});
        if (deferred != nullptr)
        {
            deferred->instructions.push_back(instruction);
        }
    }
    std::vector<runtime::StorageProjection> path;
    path.reserve(projections.size());
    for (const auto* projection : projections)
    {
        IrInstruction instruction{.referenceRole = trackBorrow && projection == projections.back()
                                                       ? ReferenceRole::Loan
                                                       : ReferenceRole::Locator,
                                  .range = projection->range,
                                  .first = result};
        switch (projection->kind)
        {
        case ExprKind::Member:
        {
            if (target.type == ValueType::Container && target.containerType < program_.containerTypeCount())
            {
                const auto& container = program_.containerType(target.containerType);
                if ((container.kind != ContainerKind::List && container.kind != ContainerKind::Deque) ||
                    (projection->text != "front" && projection->text != "back"))
                {
                    error(DiagnosticCode::UnknownDataMember,
                          projection->range,
                          "only list and deque front/back properties are borrowable container members");
                    return {};
                }
                instruction.opcode = IrOpcode::ReferenceContainerElement;
                instruction.containerType = target.containerType;
                instruction.immediate = static_cast<std::int64_t>(
                    projection->text == "front" ? ContainerProjection::Front : ContainerProjection::Back);
                path.push_back({runtime::StorageProjectionKind::Element, std::numeric_limits<std::uint64_t>::max()});
                target = container.value;
                break;
            }
            if (target.type != ValueType::Struct || target.structType >= structs_.size())
            {
                error(DiagnosticCode::MemberAccessRequiresStruct,
                      projection->range,
                      "borrowed field must belong to a live struct");
                return {};
            }
            auto& structure = structs_[target.structType];
            const auto fieldIndex = structure.findFieldIndex(projection->text);
            if (!fieldIndex)
            {
                error(DiagnosticCode::UnknownDataMember,
                      projection->range,
                      "unknown borrowed struct field '" + std::string(projection->text) + "'");
                return {};
            }
            instruction.opcode = IrOpcode::ReferenceStructField;
            instruction.structType = target.structType;
            instruction.fieldIndex = *fieldIndex;
            if (editorIndex_)
            {
                editorIndex_->namedUse(projection->range, projection->text, structure.fields[*fieldIndex].nameRange);
            }
            path.push_back({runtime::StorageProjectionKind::Field, instruction.fieldIndex});
            target =
                program_.structFieldType(program_.structType(target.structType).fieldOffset + instruction.fieldIndex);
            break;
        }
        case ExprKind::Index:
        {
            const bool containerElement =
                target.type == ValueType::Container && target.containerType < program_.containerTypeCount();
            const auto kind =
                containerElement ? program_.containerType(target.containerType).kind : ContainerKind::Invalid;
            const bool matrix = kind == ContainerKind::Matrix;
            const bool mappedOwner = !trackBorrow && isMapContainerKind(kind) && !isMultiContainerKind(kind);
            if ((containerElement && kind != ContainerKind::List && kind != ContainerKind::Deque && !matrix &&
                 !mappedOwner) ||
                (!containerElement && target.arrayType >= arrays_.size()) ||
                (matrix != (projection->third != kInvalidExprId)))
            {
                error(
                    DiagnosticCode::IndexRequiresCollection,
                    projection->range,
                    "borrowed index requires an array, list, deque, or both matrix coordinates; map entries cannot be borrowed");
                return {};
            }
            if (mappedOwner)
            {
                const auto map = program_.containerType(target.containerType);
                auto key = lowerExpr(projection->second,
                                     map.key.type,
                                     map.key.enumType,
                                     map.key.structType,
                                     map.key.arrayType,
                                     map.key.containerType);
                convertImplicitInPlace(key,
                                       map.key.type,
                                       projection->range,
                                       map.key.enumType,
                                       map.key.structType,
                                       map.key.arrayType,
                                       map.key.containerType);
                if (key.type == ValueType::Invalid)
                {
                    releaseBorrow(key);
                    return {};
                }
                instruction.opcode = IrOpcode::ReferenceContainerElement;
                instruction.second = key.reg;
                instruction.immediate = static_cast<std::int64_t>(ContainerProjection::MappedOwner);
                instruction.containerType = target.containerType;
                path.push_back({runtime::StorageProjectionKind::Element, std::numeric_limits<std::uint64_t>::max()});
                target = map.value;
                releaseBorrow(key);
                break;
            }
            auto index = dereference(lowerExpr(projection->second), ast_.expr(projection->second).range);
            if (!isIntegerType(index.type) || index.enumType != kInvalidIrEnumId)
            {
                releaseBorrow(index);
                error(DiagnosticCode::IndexOrExtentRequiresInteger,
                      projection->range,
                      "borrowed array index must be an integer");
                return {};
            }
            const auto indexRange = ast_.expr(projection->second).range;
            if (containerElement ? !requireNonnegativeCoordinate(index, indexRange)
                                 : !validateArrayIndex(arrays_[target.arrayType], index, indexRange))
            {
                releaseBorrow(index);
                return {};
            }
            std::uint64_t constant = std::numeric_limits<std::uint64_t>::max();
            if (index.constantUnsigned)
            {
                constant = *index.constantUnsigned;
            }
            else if (index.constantSigned && *index.constantSigned >= 0)
            {
                constant = static_cast<std::uint64_t>(*index.constantSigned);
            }
            else if (index.constantI32 && *index.constantI32 >= 0)
            {
                constant = static_cast<std::uint64_t>(*index.constantI32);
            }
            if (matrix && expressionMayModifyStorage(projection->third))
            {
                captureValue(index, ast_.expr(projection->second).range);
            }
            instruction.second = index.reg;
            path.push_back(
                {matrix ? runtime::StorageProjectionKind::MatrixRow : runtime::StorageProjectionKind::Element,
                 constant});
            if (matrix)
            {
                auto column = dereference(lowerExpr(projection->third), ast_.expr(projection->third).range);
                if (!isIntegerType(column.type) || column.enumType != kInvalidIrEnumId)
                {
                    releaseBorrow(index);
                    releaseBorrow(column);
                    error(DiagnosticCode::IndexOrExtentRequiresInteger,
                          projection->range,
                          "borrowed matrix column must be an integer");
                    return {};
                }
                if (!requireNonnegativeCoordinate(column, ast_.expr(projection->third).range))
                {
                    releaseBorrow(index);
                    releaseBorrow(column);
                    return {};
                }
                const auto columnConstant = column.constantUnsigned ? *column.constantUnsigned
                                            : column.constantSigned && *column.constantSigned >= 0
                                                ? static_cast<std::uint64_t>(*column.constantSigned)
                                                : std::numeric_limits<std::uint64_t>::max();
                path.push_back({runtime::StorageProjectionKind::MatrixColumn, columnConstant});
                instruction.third = column.reg;
                releaseBorrow(column);
            }
            if (containerElement)
            {
                instruction.opcode = IrOpcode::ReferenceContainerElement;
                instruction.containerType = target.containerType;
                instruction.immediate =
                    static_cast<std::int64_t>(matrix ? ContainerProjection::Matrix : ContainerProjection::Index);
                target = program_.containerType(target.containerType).value;
            }
            else
            {
                instruction.opcode = IrOpcode::ReferenceArrayElement;
                instruction.arrayType = target.arrayType;
                target = program_.arrayType(target.arrayType).element;
            }
            releaseBorrow(index);
            break;
        }
        default:
            return {};
        }
        referenceType = program_.addReferenceType(target, readOnly);
        result = program_.addRegister(
            ValueType::Reference, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, referenceType);
        instruction.result = result;
        instruction.referenceType = referenceType;
        const auto instructionId = program_.append(currentBlock_, instruction);
        if (deferred != nullptr)
        {
            deferred->instructions.push_back(instructionId);
        }
    }
    if (temporaryOwner != nullptr)
    {
        return {.reg = result, .type = ValueType::Reference, .referenceType = referenceType};
    }
    // Index expressions can grow compiler symbol storage.
    symbol = symbolIndex < symbols_.size() ? &symbols_[symbolIndex] : nullptr;
    global = globalIndex < globals_.size() ? &globals_[globalIndex] : nullptr;
    auto& mutableCount = symbol ? symbol->mutableBorrow : global->mutableBorrow;
    auto& readOnlyCount = symbol ? symbol->readOnlyBorrowCount : global->readOnlyBorrowCount;
    std::uint32_t projectedMutable = 0;
    std::uint32_t projectedReadOnly = 0;
    std::size_t slot = pathBorrows_.size();
    for (std::size_t index = 0; index < pathBorrows_.size(); ++index)
    {
        const auto& borrow = pathBorrows_[index];
        if (!borrow.active)
        {
            slot = index;
            continue;
        }
        if (borrow.symbol != symbolIndex || borrow.global != globalIndex)
        {
            continue;
        }
        if (borrow.readOnly)
        {
            ++projectedReadOnly;
        }
        else
        {
            ++projectedMutable;
        }
        if ((!readOnly || !borrow.readOnly) && !runtime::storagePathsDisjoint(path, borrow.path))
        {
            error(DiagnosticCode::MutableBorrowNotExclusive,
                  range,
                  "mutable borrow must be exclusive; storage paths overlap");
            return {};
        }
    }
    if (mutableCount > projectedMutable || (!readOnly && readOnlyCount > projectedReadOnly))
    {
        error(DiagnosticCode::MutableBorrowNotExclusive,
              range,
              "mutable borrow must be exclusive; the enclosing storage is already borrowed");
        return {};
    }
    if (!trackBorrow)
    {
        if (deferred != nullptr)
        {
            deferred->path = std::move(path);
            deferred->symbol = symbolIndex;
            deferred->global = globalIndex;
        }
        if (symbol)
        {
            symbol->used = true;
        }
        else
        {
            global->used = true;
        }
        return {.reg = result, .type = ValueType::Reference, .referenceType = referenceType};
    }
    const bool alreadyBorrowed = mutableCount || readOnlyCount;
    PathBorrow borrow{
        .symbol = symbolIndex, .global = globalIndex, .path = std::move(path), .readOnly = readOnly, .active = true};
    if (slot == pathBorrows_.size())
    {
        pathBorrows_.push_back(std::move(borrow));
    }
    else
    {
        pathBorrows_[slot] = std::move(borrow);
    }
    if (readOnly)
    {
        ++readOnlyCount;
    }
    else
    {
        ++mutableCount;
    }
    if (global && !alreadyBorrowed)
    {
        borrowedGlobals_.push_back(globalIndex);
    }
    if (symbol)
    {
        symbol->used = true;
    }
    else
    {
        global->used = true;
    }
    return TypedValue{.reg = result,
                      .type = ValueType::Reference,
                      .referenceType = referenceType,
                      .borrowedSymbol = symbolIndex,
                      .borrowedGlobal = globalIndex,
                      .borrowedPath = slot,
                      .borrowRange = range,
                      .temporaryBorrow = true};
}

bool SemanticAnalyzer::finalizeDeferredBorrow(TypedValue& value,
                                              const DeferredBorrow& deferred,
                                              bool readOnly,
                                              SourceRange range)
{
    auto* symbol = deferred.symbol < symbols_.size() ? &symbols_[deferred.symbol] : nullptr;
    auto* global = deferred.global < globals_.size() ? &globals_[deferred.global] : nullptr;
    if (symbol == nullptr && global == nullptr)
    {
        error(DiagnosticCode::InternalFailure, range, "deferred method receiver has no live storage root");
        return false;
    }
    const bool immutable = symbol ? symbol->immutable : global->immutable;
    if (!readOnly && (immutable || (symbol && symbol->type == ValueType::Reference &&
                                    program_.referenceType(symbol->referenceType).readOnly)))
    {
        error(DiagnosticCode::AssignmentThroughConstReference,
              range,
              "a mutable method cannot be called through const storage");
        return false;
    }
    std::uint32_t projectedMutable = 0;
    std::uint32_t projectedReadOnly = 0;
    for (const auto& borrow : pathBorrows_)
    {
        if (!borrow.active || borrow.symbol != deferred.symbol || borrow.global != deferred.global)
        {
            continue;
        }
        projectedMutable += !borrow.readOnly;
        projectedReadOnly += borrow.readOnly;
        if ((!readOnly || !borrow.readOnly) && !runtime::storagePathsDisjoint(deferred.path, borrow.path))
        {
            error(DiagnosticCode::MutableBorrowNotExclusive,
                  range,
                  "method receiver and active reference arguments overlap");
            return false;
        }
    }
    const auto mutableCount = symbol ? symbol->mutableBorrow : global->mutableBorrow;
    const auto readOnlyCount = symbol ? symbol->readOnlyBorrowCount : global->readOnlyBorrowCount;
    if (mutableCount > projectedMutable || (!readOnly && readOnlyCount > projectedReadOnly))
    {
        error(DiagnosticCode::MutableBorrowNotExclusive,
              range,
              "method receiver requires exclusive access to its enclosing storage");
        return false;
    }
    if (readOnly)
    {
        return true;
    }
    // The checked path was emitted before arguments with const access. Finalize
    // only these private path definitions after actual overload resolution; no
    // source expression or coordinate is evaluated again, and no ref escapes.
    IrRegister previousOld = kInvalidIrRegister;
    IrRegister previousNew = kInvalidIrRegister;
    for (const auto id : deferred.instructions)
    {
        const auto instruction = program_.instruction(id);
        const auto oldResult = instruction.result;
        const auto target = program_.referenceType(instruction.referenceType).target;
        const auto referenceType = program_.addReferenceType(target, false);
        const auto result = program_.addRegister(
            ValueType::Reference, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, referenceType);
        const auto first = instruction.first == previousOld ? previousNew : instruction.first;
        program_.finalizeReferenceProjection(id, first, result, referenceType);
        previousOld = oldResult;
        previousNew = result;
    }
    value.reg = previousNew;
    value.referenceType = program_.registerReferenceType(previousNew);
    return true;
}

void SemanticAnalyzer::releasePathBorrow(std::size_t index)
{
    if (index >= pathBorrows_.size() || !pathBorrows_[index].active)
    {
        return;
    }
    auto& borrow = pathBorrows_[index];
    borrow.active = false;
    if (borrow.symbol < symbols_.size())
    {
        auto& target = symbols_[borrow.symbol];
        if (borrow.readOnly)
        {
            --target.readOnlyBorrowCount;
        }
        else
        {
            --target.mutableBorrow;
        }
    }
    else if (borrow.global < globals_.size())
    {
        auto& target = globals_[borrow.global];
        if (borrow.readOnly)
        {
            --target.readOnlyBorrowCount;
        }
        else
        {
            --target.mutableBorrow;
        }
        releaseGlobalBorrow(borrow.global);
    }
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::borrowStorage(
    Symbol* symbol, GlobalSymbol* global, bool readOnly, SourceRange range, bool trackBorrow)
{
    if (symbol == nullptr && global == nullptr)
    {
        return {};
    }
    const bool immutable = symbol != nullptr ? symbol->immutable : global->immutable;
    if (global != nullptr && immutable)
    {
        error(DiagnosticCode::ConstantNotBorrowable, range, "compile-time constants are not live borrowable storage");
        return {};
    }
    if (!readOnly && immutable)
    {
        error(DiagnosticCode::MutableBorrowOfConstant, range, "cannot create a mutable reference to a constant");
        return {};
    }

    std::uint32_t& readOnlyBorrowCount = symbol != nullptr ? symbol->readOnlyBorrowCount : global->readOnlyBorrowCount;
    std::uint32_t& mutableBorrow = symbol != nullptr ? symbol->mutableBorrow : global->mutableBorrow;
    SourceRange& firstReadOnlyBorrowRange =
        symbol != nullptr ? symbol->firstReadOnlyBorrowRange : global->firstReadOnlyBorrowRange;
    SourceRange& mutableBorrowRange = symbol != nullptr ? symbol->mutableBorrowRange : global->mutableBorrowRange;
    const bool alreadyBorrowed = mutableBorrow || readOnlyBorrowCount != 0;
    if (readOnly)
    {
        if (mutableBorrow)
        {
            error(DiagnosticCode::ReadBorrowConflictsWithMutable,
                  range,
                  "cannot create a read-only reference while a mutable borrow is active");
            return {};
        }
        if (trackBorrow && readOnlyBorrowCount == 0)
        {
            firstReadOnlyBorrowRange = range;
        }
        readOnlyBorrowCount += trackBorrow;
    }
    else
    {
        if (mutableBorrow || readOnlyBorrowCount != 0)
        {
            error(DiagnosticCode::MutableBorrowNotExclusive, range, "mutable borrow must be exclusive");
            return {};
        }
        if (trackBorrow)
        {
            mutableBorrow = true;
            mutableBorrowRange = range;
        }
    }

    if (trackBorrow && global && !alreadyBorrowed)
    {
        borrowedGlobals_.push_back(static_cast<std::size_t>(global - globals_.data()));
    }

    const IrTypeMetadata target{
        .type = symbol != nullptr ? symbol->type : global->type,
        .enumType = symbol != nullptr ? symbol->enumType : global->enumType,
        .structType = symbol != nullptr ? symbol->structType : global->structType,
        .arrayType = symbol != nullptr ? symbol->arrayType : global->arrayType,
        .containerType = symbol != nullptr ? symbol->containerType : global->containerType,
        .referenceType = symbol != nullptr ? symbol->referenceType : global->referenceType,
    };
    const IrReferenceId referenceType = program_.addReferenceType(target, readOnly);
    const IrRegister result = program_.addRegister(
        ValueType::Reference, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, referenceType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::MakeReference,
                        .referenceRole = trackBorrow ? ReferenceRole::Loan : ReferenceRole::Locator,
                        .range = range,
                        .result = result,
                        .first = symbol != nullptr ? symbol->reg : kInvalidIrRegister,
                        .referenceType = referenceType,
                        .global = global != nullptr ? global->irGlobal : kInvalidIrGlobalId,
                    });
    if (symbol)
    {
        symbol->used = true;
    }
    else
    {
        global->used = true;
    }
    return TypedValue{
        .reg = result,
        .type = ValueType::Reference,
        .referenceType = referenceType,
        .borrowedSymbol =
            symbol != nullptr ? static_cast<std::size_t>(symbol - symbols_.data()) : static_cast<std::size_t>(-1),
        .borrowedGlobal =
            global != nullptr ? static_cast<std::size_t>(global - globals_.data()) : static_cast<std::size_t>(-1),
        .borrowRange = range,
        .temporaryBorrow = trackBorrow,
    };
}

void SemanticAnalyzer::releaseBorrow(const TypedValue& value)
{
    if (!value.temporaryBorrow)
    {
        return;
    }
    if (value.borrowedPath != static_cast<std::size_t>(-1))
    {
        releasePathBorrow(value.borrowedPath);
        return;
    }
    if (value.borrowedSymbol < symbols_.size())
    {
        Symbol& target = symbols_[value.borrowedSymbol];
        if (target.mutableBorrow)
        {
            target.mutableBorrow = false;
        }
        else
        {
            if (target.readOnlyBorrowCount != 0)
            {
                --target.readOnlyBorrowCount;
            }
        }
    }
    else if (value.borrowedGlobal < globals_.size())
    {
        GlobalSymbol& target = globals_[value.borrowedGlobal];
        if (target.mutableBorrow)
        {
            target.mutableBorrow = false;
        }
        else
        {
            if (target.readOnlyBorrowCount != 0)
            {
                --target.readOnlyBorrowCount;
            }
        }
        releaseGlobalBorrow(value.borrowedGlobal);
    }
}

void SemanticAnalyzer::releaseSymbolBorrow(const Symbol& symbol)
{
    if (symbol.type != ValueType::Reference || symbol.referenceType >= program_.referenceTypeCount())
    {
        return;
    }
    if (symbol.borrowedPath != static_cast<std::size_t>(-1))
    {
        releasePathBorrow(symbol.borrowedPath);
        return;
    }
    const bool readOnly = program_.referenceType(symbol.referenceType).readOnly;
    if (symbol.borrowedSymbol < symbols_.size())
    {
        Symbol& target = symbols_[symbol.borrowedSymbol];
        if (readOnly)
        {
            if (target.readOnlyBorrowCount != 0)
            {
                --target.readOnlyBorrowCount;
            }
        }
        else
        {
            target.mutableBorrow = false;
        }
    }
    else if (symbol.borrowedGlobal < globals_.size())
    {
        GlobalSymbol& target = globals_[symbol.borrowedGlobal];
        if (readOnly)
        {
            if (target.readOnlyBorrowCount != 0)
            {
                --target.readOnlyBorrowCount;
            }
        }
        else
        {
            target.mutableBorrow = false;
        }
        releaseGlobalBorrow(symbol.borrowedGlobal);
    }
}

}
