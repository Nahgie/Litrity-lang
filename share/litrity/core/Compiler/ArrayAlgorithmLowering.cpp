#include "Compiler/SemanticAnalyzer.h"
#include "Compiler/LibraryCallValidation.h"
#include "Runtime/ArrayAlgorithmOperation.h"

#include <array>
#include <span>
#include <string>

namespace litrity
{
SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerArrayAlgorithmCall(const Expr& call, const Expr& member, GlobalSymbol* externalGlobal)
{
    const auto operation = runtime::findLibraryOperation("array", member.text);
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    const bool shuffle = operation == runtime::LibraryOperation::ArrayShuffle;
    if (!signature || (!shuffle && signature->arguments != runtime::LibraryArguments::Array))
    {
        error(DiagnosticCode::UnknownMethod, member.range, "unknown array algorithm");
        return {};
    }
    if (call.argumentCount + 1 != signature->argumentCount)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "array algorithm has an incorrect argument count");
        return {};
    }
    const auto& owner = ast_.expr(member.first);
    const bool readOnly = !shuffle && !runtime::arrayAlgorithmMutates(operation);
    DeferredBorrow deferred;
    Expr borrow;
    borrow.kind = ExprKind::Borrow;
    borrow.range = owner.range;
    borrow.operation = readOnly ? TokenKind::KwConst : TokenKind::KwRef;
    borrow.first = member.first;
    // Capture the receiver path now; its locator is used only after all value
    // arguments have been captured. It cannot escape the closed call.
    auto receiver = externalGlobal ? borrowStorage(nullptr, externalGlobal, readOnly, owner.range, false)
                                   : lowerBorrow(borrow, false, &deferred);
    if (receiver.type != ValueType::Reference || receiver.referenceType >= program_.referenceTypeCount())
    {
        return {};
    }
    const auto target = program_.referenceType(receiver.referenceType).target;
    if ((target.type != ValueType::FixedArray && target.type != ValueType::DynamicArray) ||
        target.arrayType >= program_.arrayTypeCount())
    {
        error(DiagnosticCode::InvalidMethodReceiver, owner.range, "array algorithm requires a fixed or dynamic array");
        releaseBorrow(receiver);
        return {};
    }
    const auto element = program_.arrayType(target.arrayType).element;
    std::array<TypedValue, 3> values;
    std::array<IrRegister, 3> registers{};
    values[0] = receiver;
    registers[0] = receiver.reg;
    const auto release = [&]()
    {
        for (std::uint32_t index = 0; index < signature->argumentCount; ++index)
        {
            releaseBorrow(values[index]);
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
                  "named bindings are not allowed for array algorithms");
            release();
            return {};
        }
        const bool reference = runtime::arrayAlgorithmOutput(operation) == index ||
                               ((operation == runtime::LibraryOperation::ArrayDot || shuffle) && index == 1);
        auto value = lowerExpr(argument.expression, reference ? ValueType::Invalid : element.type);
        if (!reference)
        {
            dereferenceInPlace(value, argument.range);
            convertImplicitInPlace(value,
                                   element.type,
                                   argument.range,
                                   element.enumType,
                                   element.structType,
                                   element.arrayType,
                                   element.containerType);
            if (value.type != ValueType::Invalid)
            {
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
    if (!deferred.instructions.empty() && !finalizeDeferredBorrow(values[0], deferred, readOnly, owner.range))
    {
        release();
        return {};
    }
    registers[0] = values[0].reg;
    IrTypeMetadata result{.type = ValueType::Void};
    switch (signature->result)
    {
    case runtime::LibraryResult::Bool:
        result.type = ValueType::Bool;
        break;
    case runtime::LibraryResult::U64:
        result.type = ValueType::U64;
        break;
    case runtime::LibraryResult::Element:
        result = element;
        break;
    case runtime::LibraryResult::Array:
    {
        IrArrayId output = kInvalidIrArrayId;
        for (const auto& array : arrays_)
        {
            if (array.dynamic && array.element == element)
            {
                output = array.irArray;
                break;
            }
        }
        if (output == kInvalidIrArrayId)
        {
            output = program_.addArrayType(element, 0, true);
            arrays_.push_back(
                {.irArray = output, .type = ValueType::DynamicArray, .element = element, .dynamic = true});
        }
        result = {.type = ValueType::DynamicArray, .arrayType = output};
        break;
    }
    default:
        break;
    }
    if (!detail::libraryCallSignatureMatches(
            static_cast<std::uint32_t>(operation),
            signature->argumentCount,
            result,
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
            },
            [&](IrEnumId id)
            {
                return id >= program_.enumTypeCount() || program_.enumType(id).isFlags;
            },
            [&](IrStructId id)
            {
                return id < program_.structTypeCount() ? program_.structType(id).libraryKind
                                                       : runtime::LibraryStructKind::None;
            },
            [&](IrEnumId id)
            {
                return id < program_.enumTypeCount() ? program_.enumType(id).libraryKind
                                                     : runtime::LibraryEnumKind::None;
            }))
    {
        error(DiagnosticCode::TypeMismatch,
              call.range,
              "array algorithm requires its exact element, output reference and ordering types");
        release();
        return {};
    }
    const auto output = result.type == ValueType::Void ? kInvalidIrRegister
                                                       : program_.addRegister(result.type,
                                                                              result.structType,
                                                                              result.arrayType,
                                                                              result.containerType,
                                                                              result.referenceType,
                                                                              result.enumType);
    program_.append(
        currentBlock_,
        {.opcode = IrOpcode::LibraryCall,
         .range = call.range,
         .result = output,
         .fieldIndex = static_cast<std::uint32_t>(operation),
         .argumentOffset = program_.appendCallArguments(std::span(registers).first(signature->argumentCount)),
         .argumentCount = signature->argumentCount});
    release();
    return {.reg = output, .type = result.type, .enumType = result.enumType, .arrayType = result.arrayType};
}
}
