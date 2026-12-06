#include "Compiler/ArrayTransferValidation.h"
#include "Compiler/SemanticAnalyzer.h"

#include <array>
#include <span>

namespace litrity
{
SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerArrayTransferCall(const Expr& call, const Expr& member, GlobalSymbol* externalGlobal)
{
    using runtime::LibraryOperation;
    const auto operation = runtime::findLibraryOperation("array", member.text);
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature || signature->arguments != runtime::LibraryArguments::ArrayTransfer)
    {
        error(DiagnosticCode::UnknownMethod, member.range, "unknown array transfer");
        return {};
    }
    if (call.argumentCount + 1 != signature->argumentCount)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "array transfer has an incorrect argument count");
        return {};
    }
    const auto& owner = ast_.expr(member.first);
    DeferredBorrow deferred;
    Expr borrow;
    borrow.kind = ExprKind::Borrow;
    borrow.range = owner.range;
    borrow.operation = TokenKind::KwRef;
    borrow.first = member.first;
    auto receiver = externalGlobal ? borrowStorage(nullptr, externalGlobal, false, owner.range, false)
                                   : lowerBorrow(borrow, false, &deferred);
    if (receiver.type != ValueType::Reference || receiver.referenceType >= program_.referenceTypeCount())
    {
        return {};
    }
    const auto target = program_.referenceType(receiver.referenceType).target;
    if ((target.type != ValueType::FixedArray && target.type != ValueType::DynamicArray) ||
        target.arrayType >= program_.arrayTypeCount())
    {
        error(DiagnosticCode::InvalidMethodReceiver, owner.range, "array transfer requires a fixed or dynamic array");
        releaseBorrow(receiver);
        return {};
    }
    const auto element = program_.arrayType(target.arrayType).element;
    std::array<TypedValue, 5> values;
    std::array<IrRegister, 5> registers{};
    values[0] = receiver;
    registers[0] = receiver.reg;
    const auto release = [&]
    {
        for (auto& value : values)
        {
            releaseBorrow(value);
        }
    };
    auto argumentId = call.firstArgument;
    for (std::uint32_t index = 1; index < signature->argumentCount; ++index)
    {
        const auto& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for array transfers");
            release();
            return {};
        }
        const bool reference = operation == LibraryOperation::ArrayCopyFrom && index == 1;
        const auto expected =
            operation == LibraryOperation::ArrayInsert && index == 2 ? element : IrTypeMetadata{.type = ValueType::U64};
        auto value = lowerExpr(argument.expression, reference ? ValueType::Invalid : expected.type);
        if (!reference)
        {
            dereferenceInPlace(value, argument.range);
            convertImplicitInPlace(value,
                                   expected.type,
                                   argument.range,
                                   expected.enumType,
                                   expected.structType,
                                   expected.arrayType,
                                   expected.containerType);
            if (value.type != ValueType::Invalid)
            {
                // Snapshot an aliased inserted value before obtaining the receiver's
                // exclusive access, using the existing closed-method evaluation order.
                captureValue(value, argument.range);
                releaseBorrow(value);
                value.temporaryBorrow = false;
            }
        }
        values[index] = value;
        registers[index] = value.reg;
        if (value.type == ValueType::Invalid)
        {
            release();
            return {};
        }
        argumentId = argument.next;
    }
    if (!deferred.instructions.empty() && !finalizeDeferredBorrow(values[0], deferred, false, owner.range))
    {
        release();
        return {};
    }
    registers[0] = values[0].reg;
    if (!detail::arrayTransferSignatureMatches(
            operation,
            IrTypeMetadata{.type = ValueType::Void},
            [&](std::uint32_t index)
            {
                const auto& value = values[index];
                return IrTypeMetadata{.type = value.type,
                                      .enumType = value.enumType,
                                      .structType = value.structType,
                                      .arrayType = value.arrayType,
                                      .containerType = value.containerType,
                                      .referenceType = value.referenceType};
            },
            [&](IrReferenceId id) -> const IrReferenceType*
            {
                return id < program_.referenceTypeCount() ? &program_.referenceType(id) : nullptr;
            },
            [&](IrArrayId id) -> const IrArrayType*
            {
                return id < program_.arrayTypeCount() ? &program_.arrayType(id) : nullptr;
            }))
    {
        error(DiagnosticCode::TypeMismatch,
              call.range,
              "array transfer requires exact element types, u64 indices and a const source reference");
        release();
        return {};
    }
    program_.append(
        currentBlock_,
        {.opcode = IrOpcode::LibraryCall,
         .range = call.range,
         .result = kInvalidIrRegister,
         .fieldIndex = static_cast<std::uint32_t>(operation),
         .argumentOffset = program_.appendCallArguments(std::span(registers).first(signature->argumentCount)),
         .argumentCount = signature->argumentCount});
    release();
    return {.reg = kInvalidIrRegister, .type = ValueType::Void};
}
}
