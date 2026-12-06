#include "Compiler/SemanticAnalyzer.h"
#include "Compiler/BuiltinMethods.h"
#include "Compiler/EditorIndex.h"
#include "Runtime/ScalarText.h"
#include "Runtime/StringFormat.h"
#include "Runtime/StringRange.h"
#include "Runtime/StringReplace.h"
#include "Runtime/StringGrapheme.h"
#include "Runtime/LibraryOperation.h"

#include <cstdint>
#include <algorithm>
#include <array>
#include <bit>
#include <map>
#include <memory_resource>
#include <variant>

namespace litrity
{
namespace
{
constexpr std::size_t kInlineFormatParts = 64;

using FormatPart = std::variant<IrRegister, std::string_view>;

// Bound both compile-time traversal and the largest possible constant-pool entry.
bool canFoldReplacement(std::size_t text, std::size_t pattern, std::size_t replacement, bool firstOnly) noexcept
{
    constexpr auto limit = std::uint32_t{64} * 1024;
    if (text > limit || pattern > text || replacement > limit)
    {
        return false;
    }
    return replacement <= pattern || (firstOnly ? 1 : text / pattern) <= (limit - text) / (replacement - pattern);
}

// Find an exact repeating sequence of already captured registers and literal bytes.
// Compute the prefix lengths only for long, mixed templates.
std::size_t formatPeriod(std::span<const FormatPart> parts)
{
    if (parts.size() < kInlineFormatParts)
    {
        return parts.size();
    }
    if (std::ranges::all_of(parts,
                            [&](const auto& part)
                            {
                                return part == parts.front();
                            }))
    {
        return 1;
    }
    std::vector<std::size_t> prefix(parts.size());
    for (std::size_t index = 1; index < parts.size(); ++index)
    {
        auto matched = prefix[index - 1];
        while (matched && parts[index] != parts[matched])
        {
            matched = prefix[matched - 1];
        }
        prefix[index] = matched + (parts[index] == parts[matched]);
    }
    const auto period = parts.size() - prefix.back();
    return parts.size() % period == 0 ? period : parts.size();
}
}

std::optional<std::string_view> SemanticAnalyzer::reachingStringLiteral(IrRegister value) const noexcept
{
    // Follow only adjacent instructions in this block. A call, indirect write or control-flow edge ends the proof.
    const auto& block = program_.block(currentBlock_);
    auto id = block.lastInstruction;
    for (unsigned visited = 0; visited < 32 && id != kInvalidIrInstructionId; ++visited)
    {
        const auto& op = program_.instruction(id);
        switch (op.opcode)
        {
        case IrOpcode::LoadString:
            if (op.result == value)
            {
                return program_.stringConstant(op.stringConstant);
            }
            break;
        case IrOpcode::Move:
            if (op.result == value)
            {
                value = op.first;
            }
            break;
        case IrOpcode::EndValueLifetime:
            if (op.first == value)
            {
                return {};
            }
            break;
        default:
            return {};
        }
        if (id == block.firstInstruction || id == 0 || program_.instruction(id - 1).next != id)
        {
            break;
        }
        --id;
    }
    return {};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerUnicodeCall(const Expr& call, const Expr& member)
{
    const auto* method = findBuiltinMethod<BuiltinScope::Unicode>(member.text);
    if (method == nullptr)
    {
        error(DiagnosticCode::UnknownMethod,
              member.range,
              "unknown Unicode operation '" + std::string(member.text) + "'");
        return {};
    }
    const IrOpcode opcode = method->opcode;
    const ValueType resultType = method->result == BuiltinTypeRule::Bool ? ValueType::Bool : ValueType::String;
    if (call.argumentCount != method->argumentCount)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "Unicode operation requires one string argument");
        return {};
    }
    const auto& argument = ast_.argument(call.firstArgument);
    if (!argument.bindingName.empty())
    {
        error(DiagnosticCode::NamedArgumentForbidden,
              argument.bindingNameRange,
              "named bindings are not allowed for Unicode operations");
        return {};
    }
    auto source = lowerExpr(argument.expression, ValueType::String);
    dereferenceInPlace(source, argument.range);
    convertImplicitInPlace(source, ValueType::String, argument.range);
    if (source.type == ValueType::Invalid)
    {
        releaseBorrow(source);
        return {};
    }
    const auto result = program_.addRegister(resultType);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = opcode, .range = call.range, .result = result, .first = source.reg});
    releaseBorrow(source);
    return TypedValue{.reg = result, .type = resultType};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerStringViewMethodCall(const Expr& call,
                                                                         const Expr& member,
                                                                         std::optional<TypedValue> evaluatedReceiver)
{
    auto view = evaluatedReceiver ? std::move(*evaluatedReceiver) : lowerExpr(member.first);
    dereferenceInPlace(view, ast_.expr(member.first).range);
    const auto* method = findBuiltinMethod<BuiltinScope::StringView>(member.text);
    if (!isStringViewType(view.type) || method == nullptr || call.argumentCount != method->argumentCount)
    {
        if (view.type != ValueType::Invalid)
        {
            error(!isStringViewType(view.type)
                      ? DiagnosticCode::InvalidMethodReceiver
                      : (method == nullptr ? DiagnosticCode::UnknownMethod : DiagnosticCode::ArgumentCountMismatch),
                  call.range,
                  "string unit operation requires a bytes/codepoints/graphemes view and two arguments");
        }
        releaseBorrow(view);
        return {};
    }
    if (method->opcode != IrOpcode::StringViewSubstring)
    {
        return lowerStringViewFindCall(call, view, method->opcode == IrOpcode::StringViewFindLast);
    }
    const auto saved = program_.addRegister(view.type);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::Move, .range = call.range, .result = saved, .first = view.reg});
    releaseBorrow(view);
    std::array<TypedValue, 2> arguments;
    auto id = call.firstArgument;
    for (auto& value : arguments)
    {
        const auto& argument = ast_.argument(id);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for string unit operations");
            return {};
        }
        value = lowerExpr(argument.expression, ValueType::U64);
        dereferenceInPlace(value, argument.range);
        convertImplicitInPlace(value, ValueType::U64, argument.range);
        if (value.type == ValueType::Invalid)
        {
            releaseBorrow(value);
            return {};
        }
        const auto reg = program_.addRegister(ValueType::U64);
        program_.append(
            currentBlock_,
            IrInstruction{.opcode = IrOpcode::Move, .range = argument.range, .result = reg, .first = value.reg});
        releaseBorrow(value);
        value.reg = reg;
        id = argument.next;
    }
    std::optional<std::string> constant;
    if (arguments[0].constantUnsigned && arguments[1].constantUnsigned)
    {
        const auto start = *arguments[0].constantUnsigned;
        const auto count = *arguments[1].constantUnsigned;
        if (count > std::numeric_limits<std::uint64_t>::max() - start)
        {
            error(DiagnosticCode::SubstringExtentOverflow, call.range, "string substring start + count overflows u64");
            return {};
        }
        if (view.constantString)
        {
            const auto range =
                view.type == ValueType::StringGraphemesView
                    ? runtime::graphemeRange(*view.constantString, start, count)
                          .transform_error(
                              [](runtime::GraphemeError)
                              {
                                  return runtime::StringRangeError::Bounds;
                              })
                    : runtime::stringRange(
                          *view.constantString, start, count, view.type == ValueType::StringCodepointsView);
            if (!range)
            {
                error(DiagnosticCode::InvalidSubstringBoundary,
                      call.range,
                      "string substring range is outside valid scalar boundaries");
                return {};
            }
            constant = std::string(*range);
        }
    }
    const auto result = program_.addRegister(ValueType::String);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::StringViewSubstring,
                                  .range = call.range,
                                  .result = result,
                                  .first = saved,
                                  .second = arguments[0].reg,
                                  .third = arguments[1].reg});
    return TypedValue{.reg = result, .type = ValueType::String, .constantString = std::move(constant)};
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerStringViewFindCall(const Expr& call, const TypedValue& view, bool last)
{
    const auto saved = program_.addRegister(view.type);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::Move, .range = call.range, .result = saved, .first = view.reg});
    releaseBorrow(view);
    const auto& patternArgument = ast_.argument(call.firstArgument);
    const auto& outputArgument = ast_.argument(patternArgument.next);
    if (!patternArgument.bindingName.empty() || !outputArgument.bindingName.empty())
    {
        error(DiagnosticCode::NamedArgumentForbidden,
              call.range,
              "named bindings are not allowed for string unit operations");
        return {};
    }
    auto pattern = lowerExpr(patternArgument.expression, ValueType::String);
    dereferenceInPlace(pattern, patternArgument.range);
    convertImplicitInPlace(pattern, ValueType::String, patternArgument.range);
    if (pattern.type == ValueType::Invalid)
    {
        releaseBorrow(pattern);
        return {};
    }
    const auto needle = program_.addRegister(ValueType::String);
    program_.append(
        currentBlock_,
        IrInstruction{
            .opcode = IrOpcode::Move, .range = patternArgument.range, .result = needle, .first = pattern.reg});
    releaseBorrow(pattern);
    auto output = lowerExpr(outputArgument.expression);
    if (output.type != ValueType::Reference || output.referenceType >= program_.referenceTypeCount() ||
        program_.referenceType(output.referenceType).readOnly ||
        program_.referenceType(output.referenceType).target.type != ValueType::U64 ||
        program_.referenceType(output.referenceType).target.enumType != kInvalidIrEnumId)
    {
        if (output.type != ValueType::Invalid)
        {
            error(DiagnosticCode::InvalidStringSearchOutput,
                  outputArgument.range,
                  "string search output must be a mutable ref u64");
        }
        releaseBorrow(output);
        return {};
    }
    const auto result = program_.addRegister(ValueType::Bool);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = last ? IrOpcode::StringViewFindLast : IrOpcode::StringViewFind,
                                  .range = call.range,
                                  .result = result,
                                  .first = saved,
                                  .second = needle,
                                  .third = output.reg});
    releaseBorrow(output);
    return TypedValue{.reg = result, .type = ValueType::Bool};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerStringSplitCall(const Expr& call, const TypedValue& receiver)
{
    if (call.argumentCount != 1)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "string split requires one separator argument");
        releaseBorrow(receiver);
        return {};
    }
    const auto saved = program_.addRegister(ValueType::String);
    program_.append(
        currentBlock_,
        IrInstruction{.opcode = IrOpcode::Move, .range = call.range, .result = saved, .first = receiver.reg});
    releaseBorrow(receiver);
    const auto& argument = ast_.argument(call.firstArgument);
    if (!argument.bindingName.empty())
    {
        error(DiagnosticCode::NamedArgumentForbidden,
              argument.bindingNameRange,
              "named bindings are not allowed for string split");
        return {};
    }
    auto separator = lowerExpr(argument.expression, ValueType::String);
    dereferenceInPlace(separator, argument.range);
    convertImplicitInPlace(separator, ValueType::String, argument.range);
    if (separator.type == ValueType::Invalid)
    {
        releaseBorrow(separator);
        return {};
    }
    if (separator.constantString && separator.constantString->empty())
    {
        error(DiagnosticCode::EmptyStringSplitSeparator, argument.range, "string split separator must not be empty");
        releaseBorrow(separator);
        return {};
    }
    IrArrayId array = kInvalidIrArrayId;
    for (const auto& candidate : arrays_)
    {
        if (candidate.dynamic && candidate.element.type == ValueType::String)
        {
            array = candidate.irArray;
            break;
        }
    }
    if (array == kInvalidIrArrayId)
    {
        const IrTypeMetadata element{.type = ValueType::String};
        array = program_.addArrayType(element, 0, true);
        arrays_.push_back(ArraySymbol{
            .irArray = array, .type = ValueType::DynamicArray, .element = element, .length = 0, .dynamic = true});
    }
    const auto result = program_.addRegister(ValueType::DynamicArray, kInvalidIrStructId, array);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::StringSplit,
                                  .range = call.range,
                                  .result = result,
                                  .first = saved,
                                  .second = separator.reg});
    releaseBorrow(separator);
    return TypedValue{.reg = result, .type = ValueType::DynamicArray, .arrayType = array};
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerStringReplaceCall(const Expr& call, TypedValue& receiver, bool firstOnly)
{
    if (call.argumentCount != 2)
    {
        error(DiagnosticCode::ArgumentCountMismatch,
              call.range,
              "string replacement requires pattern and replacement arguments");
        releaseBorrow(receiver);
        return {};
    }
    captureCallArgument(call, receiver, call.firstArgument, call.range);
    releaseBorrow(receiver);
    const auto& first = ast_.argument(call.firstArgument);
    const std::array arguments{call.firstArgument, first.next};
    const bool literalPair = !editorIndex_ && ast_.expr(first.expression).kind == ExprKind::StringLiteral &&
                             ast_.expr(ast_.argument(first.next).expression).kind == ExprKind::StringLiteral;
    std::array<IrRegister, 2> operands{};
    std::array<std::optional<DecodedStringLiteral>, 2> constants;
    for (std::size_t index = 0; index < arguments.size(); ++index)
    {
        const auto& argument = ast_.argument(arguments[index]);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for string operations");
            return {};
        }
        if (literalPair)
        {
            // Plain literals borrow the token bytes. Emit them only if the operation survives folding.
            constants[index] = stringLiteralValue(ast_.expr(argument.expression));
            if (!constants[index])
            {
                return {};
            }
        }
        else
        {
            auto value = lowerExpr(argument.expression, ValueType::String);
            dereferenceInPlace(value, argument.range);
            convertImplicitInPlace(value, ValueType::String, argument.range);
            if (value.type == ValueType::Invalid)
            {
                releaseBorrow(value);
                return {};
            }
            captureCallArgument(call, value, argument.next, argument.range);
            releaseBorrow(value);
            operands[index] = value.reg;
            if (value.constantString)
            {
                constants[index].emplace(std::move(*value.constantString));
            }
        }
        if (index == 0 && constants[0] && constants[0]->view().empty())
        {
            error(DiagnosticCode::EmptyStringReplacementPattern,
                  argument.range,
                  "string replacement pattern must not be empty");
            return {};
        }
    }
    if (constants[0] && constants[1])
    {
        const auto pattern = constants[0]->view();
        const auto replacement = constants[1]->view();
        // Preserve evaluation and capture semantics even when the result equals a mutable receiver.
        if (pattern == replacement || (receiver.constantString && pattern.size() > receiver.constantString->size()))
        {
            captureValue(receiver, call.range);
            return {.reg = receiver.reg, .type = ValueType::String};
        }
        if (receiver.constantString &&
            canFoldReplacement(receiver.constantString->size(), pattern.size(), replacement.size(), firstOnly))
        {
            // Empty patterns were diagnosed above. Keep the original register when no match exists.
            auto folded = runtime::replaceIfChanged(*receiver.constantString, pattern, replacement, firstOnly);
            return {.reg = *folded ? emitStringRegister(**folded, call.range) : receiver.reg,
                    .type = ValueType::String};
        }
    }
    if (literalPair)
    {
        for (std::size_t index = 0; index < operands.size(); ++index)
        {
            operands[index] = emitStringRegister(constants[index]->view(), ast_.argument(arguments[index]).range);
        }
    }
    const auto result = program_.addRegister(ValueType::String);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = firstOnly ? IrOpcode::StringReplaceFirst : IrOpcode::StringReplace,
                                  .range = call.range,
                                  .result = result,
                                  .first = receiver.reg,
                                  .second = operands[0],
                                  .third = operands[1]});
    return TypedValue{.reg = result, .type = ValueType::String};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerStringFormat(const Expr& call)
{
    if (call.firstArgument == kInvalidArgumentId)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "string.format requires a template argument");
        return {};
    }
    const Argument& first = ast_.argument(call.firstArgument);
    if (!first.bindingName.empty())
    {
        error(DiagnosticCode::FormatTemplateMustBePositional, first.range, "string.format template must be positional");
        return {};
    }
    const auto snapshot = [&](IrRegister source, SourceRange range)
    {
        const auto reg = program_.addRegister(ValueType::String);
        program_.append(currentBlock_,
                        IrInstruction{.opcode = IrOpcode::Move, .range = range, .result = reg, .first = source});
        return reg;
    };
    const bool mapForm = first.next != kInvalidArgumentId && ast_.argument(first.next).bindingName.empty();
    const auto& firstExpr = ast_.expr(first.expression);
    IrRegister formatRegister;
    IrRegister bindingsRegister;
    if (mapForm || firstExpr.kind != ExprKind::StringLiteral)
    {
        auto format = lowerExpr(first.expression);
        if (format.type != ValueType::String)
        {
            releaseBorrow(format);
            error(DiagnosticCode::FormatTemplateMustBeString, first.range, "string.format template must be a string");
            return {};
        }
        // A later map-producing expression may mutate the template's source.
        formatRegister = snapshot(format.reg, first.range);
        if (!mapForm)
        {
            error(DiagnosticCode::NamedFormatRequiresLiteral,
                  first.range,
                  "named string.format requires a literal template");
            return {};
        }
        const auto& argument = ast_.argument(first.next);
        if (argument.next != kInvalidArgumentId)
        {
            error(DiagnosticCode::ArgumentCountMismatch,
                  call.range,
                  "runtime string.format requires exactly template and bindings");
            return {};
        }
        auto bindings = lowerExpr(argument.expression);
        if (bindings.type != ValueType::Container || bindings.containerType >= program_.containerTypeCount() ||
            program_.containerType(bindings.containerType).kind != ContainerKind::FlatMap ||
            program_.containerType(bindings.containerType).key.type != ValueType::String ||
            program_.containerType(bindings.containerType).value.type != ValueType::String)
        {
            releaseBorrow(bindings);
            error(DiagnosticCode::InvalidFormatBindingsType,
                  argument.range,
                  "runtime string.format bindings must be map string -> string");
            return {};
        }
        bindingsRegister = bindings.reg;
        if (format.constantString && !runtime::scanFormat(
                                         *format.constantString,
                                         [](std::string_view)
                                         {
                                         },
                                         [](std::string_view) -> std::expected<void, runtime::FormatError>
                                         {
                                             return {};
                                         }))
        {
            error(DiagnosticCode::MalformedFormatTemplate, first.range, "malformed string.format placeholder or brace");
            return {};
        }
    }
    else
    {
        // Borrow plain source bytes or keep the decoded escape buffer alive through IR interning.
        const auto literalTemplate = stringLiteralValue(firstExpr);
        if (!literalTemplate)
        {
            return {};
        }

        struct Binding
        {
            IrRegister reg;
            std::optional<std::string> constant;
            bool used = false;
        };

        std::map<std::string_view, Binding> named;
        bool allConstant = true;
        for (ArgumentId id = first.next; id != kInvalidArgumentId; id = ast_.argument(id).next)
        {
            const auto& argument = ast_.argument(id);
            if (argument.bindingName.empty() || named.contains(argument.bindingName))
            {
                error(DiagnosticCode::DuplicateFormatBinding,
                      argument.range,
                      "string.format requires unique named bindings");
                return {};
            }
            auto value = lowerExpr(argument.expression);
            if (value.type == ValueType::Reference)
            {
                releaseBorrow(value);
                error(DiagnosticCode::FormatReferenceBindingForbidden,
                      argument.range,
                      "string.format does not accept reference bindings");
                return {};
            }
            value = lowerStringConversion(std::move(value), argument.range);
            if (value.type == ValueType::Invalid)
            {
                return {};
            }
            // Capture now: later bindings may mutate the original named storage.
            const auto reg = snapshot(value.reg, argument.range);
            allConstant = allConstant && value.constantString.has_value();
            named.emplace(argument.bindingName, Binding{reg, std::move(value.constantString)});
        }

        alignas(FormatPart) std::byte buffer[sizeof(FormatPart) * kInlineFormatParts];
        std::pmr::monotonic_buffer_resource scratch(buffer, sizeof(buffer));
        std::pmr::vector<FormatPart> parts(&scratch);
        if (!allConstant)
        {
            parts.reserve(kInlineFormatParts);
        }
        std::string constant;
        const auto parsed = runtime::scanFormat(
            literalTemplate->view(),
            [&](std::string_view literal)
            {
                if (allConstant)
                {
                    constant.append(literal);
                }
                else
                {
                    parts.emplace_back(literal);
                }
            },
            [&](std::string_view name) -> std::expected<void, runtime::FormatError>
            {
                const auto found = named.find(name);
                if (found == named.end())
                {
                    return std::unexpected(runtime::FormatError::MissingBinding);
                }
                auto& binding = found->second;
                binding.used = true;
                if (allConstant)
                {
                    constant += *binding.constant;
                }
                else
                {
                    parts.emplace_back(binding.reg);
                }
                return {};
            });
        if (!parsed)
        {
            error(parsed.error() == runtime::FormatError::Malformed ? DiagnosticCode::MalformedFormatTemplate
                                                                    : DiagnosticCode::MissingFormatBinding,
                  first.range,
                  parsed.error() == runtime::FormatError::Malformed ? "malformed string.format placeholder or brace"
                                                                    : "string.format placeholder has no binding");
            return {};
        }
        for (const auto& [name, binding] : named)
        {
            if (!binding.used)
            {
                error(DiagnosticCode::UnusedFormatBinding,
                      call.range,
                      "string.format has unused binding '" + std::string(name) + "'");
                return {};
            }
        }
        if (allConstant)
        {
            return emitString(std::move(constant), call.range);
        }
        const auto period = formatPeriod(parts);
        std::array<IrRegister, kInlineFormatParts> local;
        std::vector<IrRegister> large;
        if (period > local.size())
        {
            large.resize(period);
        }
        auto operands = large.empty() ? std::span(local).first(period) : std::span(large);
        for (std::size_t index = 0; index < period; ++index)
        {
            const auto* reg = std::get_if<IrRegister>(&parts[index]);
            operands[index] = reg ? *reg : emitStringRegister(std::get<std::string_view>(parts[index]), first.range);
        }
        auto unit = concatenateStrings(operands, call.range, kMaxStringConcatParts);
        if (period == parts.size())
        {
            return unit;
        }
        const auto count = emitUnsignedInteger(parts.size() / period, ValueType::U64, call.range);
        const auto result = program_.addRegister(ValueType::String);
        program_.append(currentBlock_,
                        {.opcode = IrOpcode::LibraryCall,
                         .range = call.range,
                         .result = result,
                         .fieldIndex = static_cast<std::uint32_t>(runtime::LibraryOperation::TextRepeat),
                         .argumentOffset = program_.appendCallArguments({unit.reg, count.reg}),
                         .argumentCount = 2});
        return TypedValue{.reg = result, .type = ValueType::String};
    }
    const auto result = program_.addRegister(ValueType::String);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::StringFormat,
                        .range = call.range,
                        .result = result,
                        .first = formatRegister,
                        .second = bindingsRegister,
                    });
    return TypedValue{.reg = result, .type = ValueType::String};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerPrintText(const Expr& call, bool newline)
{
    if (call.firstArgument == kInvalidArgumentId)
    {
        if (newline)
        {
            return emitString("", call.range);
        }
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "io.print requires a string");
        return {};
    }
    const auto& first = ast_.argument(call.firstArgument);
    if (!first.bindingName.empty())
    {
        error(DiagnosticCode::FormatTemplateMustBePositional, first.range, "the format string must be positional");
        return {};
    }
    const auto& expression = ast_.expr(first.expression);
    if (expression.kind == ExprKind::StringLiteral)
    {
        if (editorIndex_)
        {
            editorIndex_->expression(first.expression, {.type = ValueType::String});
        }
        if (first.next != kInvalidArgumentId && !ast_.argument(first.next).bindingName.empty())
        {
            return lowerStringFormat(call);
        }
        const auto format = stringLiteralValue(expression);
        return format ? lowerPrintLiteral(call, format->view(), first) : TypedValue{};
    }
    if (first.next != kInvalidArgumentId)
    {
        return lowerStringFormat(call);
    }
    auto text = lowerExpr(first.expression, ValueType::String);
    dereferenceInPlace(text, first.range);
    convertImplicitInPlace(text, ValueType::String, first.range);
    return text;
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerPrintLiteral(const Expr& call, std::string_view format, const Argument& first)
{
    std::vector<IrRegister> parts;
    std::string pending;
    std::string previousLiteral;
    IrRegister previousRegister = kInvalidIrRegister;
    const auto flush = [&]()
    {
        if (!pending.empty())
        {
            // Repeated separators can share their immutable register through the final concatenation.
            if (pending != previousLiteral)
            {
                previousRegister = program_.addRegister(ValueType::String);
                loadStringConstant(previousRegister, pending, first.range);
                previousLiteral.swap(pending);
            }
            parts.push_back(previousRegister);
            pending.clear();
        }
    };
    auto argumentId = first.next;
    while (!format.empty())
    {
        const auto brace = format.find_first_of("{}");
        pending.append(format.substr(0, brace));
        if (brace == std::string_view::npos)
        {
            break;
        }
        format.remove_prefix(brace);
        const char opening = format.front();
        format.remove_prefix(1);
        if (format.starts_with(opening))
        {
            pending.push_back(opening);
            format.remove_prefix(1);
            continue;
        }
        const auto end = format.find_first_of("{}");
        if (opening == '}' || end == std::string_view::npos || format[end] != '}')
        {
            error(DiagnosticCode::MalformedFormatTemplate, first.range, "unmatched or nested brace in print template");
            return {};
        }
        const auto field = format.substr(0, end);
        format.remove_prefix(end + 1);
        if (!field.empty() && field.front() != ':')
        {
            if (argumentId == first.next)
            {
                // The named map form retains string.format's strict identifier and binding checks.
                return lowerStringFormat(call);
            }
            error(DiagnosticCode::MalformedFormatTemplate, first.range, "cannot mix positional and named print fields");
            return {};
        }
        if (argumentId == kInvalidArgumentId)
        {
            error(DiagnosticCode::MissingFormatBinding, first.range, "print field has no argument");
            return {};
        }
        const auto& argument = ast_.argument(argumentId);
        argumentId = argument.next;
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden, argument.range, "a positional print field needs a value");
            return {};
        }
        const auto& expression = ast_.expr(argument.expression);
        const auto specification = field.empty() ? field : field.substr(1);
        if (expression.kind == ExprKind::StringLiteral && (specification.empty() || specification == "s"))
        {
            const auto literal = stringLiteralValue(expression);
            if (!literal)
            {
                return {};
            }
            if (editorIndex_)
            {
                editorIndex_->expression(argument.expression, {.type = ValueType::String});
            }
            pending.append(literal->view());
            continue;
        }
        auto value = lowerExpr(argument.expression);
        if (value.type == ValueType::Reference)
        {
            releaseBorrow(value);
            error(DiagnosticCode::FormatReferenceBindingForbidden, argument.range, "a print field cannot bind a ref");
            return {};
        }
        value = lowerPrintField(std::move(value), specification, argument.range);
        if (value.type != ValueType::String)
        {
            return {};
        }
        if (value.constantString)
        {
            pending.append(*value.constantString);
        }
        else
        {
            flush();
            captureCallArgument(call, value, argumentId, argument.range);
            parts.push_back(value.reg);
        }
    }
    if (argumentId != kInvalidArgumentId)
    {
        if (argumentId == first.next && call.argumentCount == 2)
        {
            // Even a placeholder-free literal accepts an empty runtime binding map.
            return lowerStringFormat(call);
        }
        error(DiagnosticCode::UnusedFormatBinding, ast_.argument(argumentId).range, "print argument has no field");
        return {};
    }
    if (parts.empty())
    {
        return emitString(std::move(pending), first.range);
    }
    flush();
    return concatenateStrings(parts, call.range);
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::concatenateStrings(std::span<const IrRegister> parts, SourceRange range, std::size_t batchSize)
{
    if (parts.empty())
    {
        return emitString("", range);
    }
    if (parts.size() == 1)
    {
        return TypedValue{.reg = parts.front(), .type = ValueType::String};
    }
    if (parts.size() > batchSize)
    {
        std::vector<IrRegister> batches;
        batches.reserve(1 + (parts.size() - 1) / batchSize);
        while (!parts.empty())
        {
            const auto count = std::min(batchSize, parts.size());
            batches.push_back(concatenateStrings(parts.first(count), range, batchSize).reg);
            parts = parts.subspan(count);
        }
        return concatenateStrings(batches, range, batchSize);
    }
    const IrRegister result = program_.addRegister(ValueType::String);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::ConcatStrings,
                        .range = range,
                        .result = result,
                        .argumentOffset = program_.appendCallArguments(parts),
                        .argumentCount = static_cast<std::uint32_t>(parts.size()),
                    });
    return TypedValue{.reg = result, .type = ValueType::String};
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerStringConversion(TypedValue value, SourceRange range, bool materializeConstant)
{
    if (value.type == ValueType::Invalid)
    {
        return {};
    }
    if (value.type == ValueType::String)
    {
        return value;
    }
    const auto constantText = [&](std::string text)
    {
        // A literal print field contributes bytes to its template without needing its own runtime string.
        return materializeConstant ? emitString(std::move(text), range)
                                   : TypedValue{.type = ValueType::String, .constantString = std::move(text)};
    };
    if (value.enumType != kInvalidIrEnumId)
    {
        const auto found = std::find_if(enums_.begin(),
                                        enums_.end(),
                                        [&](const EnumSymbol& item)
                                        {
                                            return item.irEnum == value.enumType;
                                        });
        if (found == enums_.end() || found->members.empty())
        {
            error(DiagnosticCode::InternalFailure, range, "enum string conversion has no declared members");
            return {};
        }
        const EnumSymbol& enumeration = *found;
        std::vector<const EnumMemberSymbol*> members;
        if (enumeration.isFlags)
        {
            std::array<const EnumMemberSymbol*, 64> bits{};
            for (const auto& member : enumeration.members)
            {
                if (member.atomic && member.value != 0)
                {
                    const std::uint32_t bit = std::countr_zero(member.value);
                    if (bits[bit] == nullptr)
                    {
                        bits[bit] = &member;
                    }
                }
            }
            for (const auto* member : bits)
            {
                if (member != nullptr)
                {
                    members.push_back(member);
                }
            }
        }
        else
        {
            for (const auto& member : enumeration.members)
            {
                members.push_back(&member);
            }
            std::sort(members.begin(),
                      members.end(),
                      [&](auto* left, auto* right)
                      {
                          return isSignedIntegerType(value.type) ? std::bit_cast<std::int64_t>(left->value) <
                                                                       std::bit_cast<std::int64_t>(right->value)
                                                                 : left->value < right->value;
                      });
        }
        const auto constantBits =
            value.constantSigned ? std::optional<std::uint64_t>(std::bit_cast<std::uint64_t>(*value.constantSigned))
                                 : value.constantUnsigned;
        if (constantBits)
        {
            if (!enumeration.isFlags)
            {
                for (auto* member : members)
                {
                    if (member->value == *constantBits)
                    {
                        return constantText(std::string(member->name));
                    }
                }
            }
            else
            {
                std::string text;
                for (auto* member : members)
                {
                    if ((*constantBits & member->value) != 0)
                    {
                        if (!text.empty())
                        {
                            text += " | ";
                        }
                        text += member->name;
                    }
                }
                return constantText(text.empty() ? "0" : std::move(text));
            }
        }

        // Nominal enum values have already been validated. Erase the nominal
        // identity only for the compiler-owned comparisons/bit tests below.
        const IrRegister raw = program_.addRegister(value.type);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::Move,
                            .range = range,
                            .result = raw,
                            .first = value.reg,
                        });
        const auto integer = [&](std::uint64_t bits)
        {
            return isSignedIntegerType(value.type)
                       ? emitSignedInteger(std::bit_cast<std::int64_t>(bits), value.type, range)
                       : emitUnsignedInteger(bits, value.type, range);
        };
        const auto binary = [&](IrOpcode opcode, IrRegister first, IrRegister second, ValueType type)
        {
            const auto result = program_.addRegister(type);
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = opcode,
                                .range = range,
                                .result = result,
                                .first = first,
                                .second = second,
                            });
            return result;
        };
        const auto assign = [&](IrRegister result, IrRegister source)
        {
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::Move,
                                .range = range,
                                .result = result,
                                .first = source,
                            });
        };
        const IrRegister result = program_.addRegister(ValueType::String);
        const IrBlockId end = program_.addBlock();
        if (!enumeration.isFlags)
        {
            // Balanced value comparisons, O(log n) runtime lookup. Member
            // names become ordinary string constants only at conversion sites.
            const auto search = [&](auto&& self, std::size_t begin, std::size_t count) -> void
            {
                if (count == 1)
                {
                    assign(result, emitString(std::string(members[begin]->name), range).reg);
                    emitJump(end, range);
                    return;
                }
                const std::size_t half = count / 2;
                const auto pivot = integer(members[begin + half]->value);
                const auto less = binary(IrOpcode::LessI32, raw, pivot.reg, ValueType::Bool);
                const auto left = program_.addBlock();
                const auto right = program_.addBlock();
                emitJumpIfFalse(less, right, range);
                emitJump(left, range);
                setCurrentBlock(left);
                self(self, begin, half);
                setCurrentBlock(right);
                self(self, begin + half, count - half);
            };
            search(search, 0, members.size());
        }
        else
        {
            const auto zero = integer(0);
            const auto nonzero = binary(IrOpcode::NotEqualI32, raw, zero.reg, ValueType::Bool);
            const auto zeroBlock = program_.addBlock();
            const auto bitsBlock = program_.addBlock();
            emitJumpIfFalse(nonzero, zeroBlock, range);
            emitJump(bitsBlock, range);
            setCurrentBlock(zeroBlock);
            assign(result, emitString("0", range).reg);
            emitJump(end, range);
            setCurrentBlock(bitsBlock);
            std::vector<IrRegister> parts;
            for (auto* member : members)
            {
                const auto fragment = program_.addRegister(ValueType::String);
                assign(fragment, emitString("", range).reg);
                const auto mask = integer(member->value);
                const auto masked = binary(IrOpcode::BitwiseAndI32, raw, mask.reg, value.type);
                const auto present = binary(IrOpcode::NotEqualI32, masked, zero.reg, ValueType::Bool);
                const auto selected = program_.addBlock();
                const auto next = program_.addBlock();
                emitJumpIfFalse(present, next, range);
                emitJump(selected, range);
                setCurrentBlock(selected);
                const auto earlierMask = integer(member->value - 1);
                const auto earlier = binary(IrOpcode::BitwiseAndI32, raw, earlierMask.reg, value.type);
                const auto hasEarlier = binary(IrOpcode::NotEqualI32, earlier, zero.reg, ValueType::Bool);
                const auto firstName = program_.addBlock();
                const auto laterName = program_.addBlock();
                emitJumpIfFalse(hasEarlier, firstName, range);
                emitJump(laterName, range);
                setCurrentBlock(firstName);
                assign(fragment, emitString(std::string(member->name), range).reg);
                emitJump(next, range);
                setCurrentBlock(laterName);
                assign(fragment, emitString(" | " + std::string(member->name), range).reg);
                emitJump(next, range);
                setCurrentBlock(next);
                parts.push_back(fragment);
            }
            assign(result, concatenateStrings(parts, range).reg);
            emitJump(end, range);
        }
        setCurrentBlock(end);
        return TypedValue{.reg = result, .type = ValueType::String};
    }

    using runtime::ScalarTextKind;
    ScalarTextKind kind;
    std::optional<std::uint64_t> bits;
    if (value.type == ValueType::Bool)
    {
        kind = ScalarTextKind::Boolean;
        if (value.constantBool)
        {
            bits = *value.constantBool ? 1 : 0;
        }
    }
    else if (isSignedIntegerType(value.type))
    {
        kind = ScalarTextKind::Signed;
        if (value.constantSigned)
        {
            bits = std::bit_cast<std::uint64_t>(*value.constantSigned);
        }
    }
    else if (isUnsignedIntegerType(value.type))
    {
        kind = ScalarTextKind::Unsigned;
        bits = value.constantUnsigned;
    }
    else if (isFloatingType(value.type))
    {
        kind = value.type == ValueType::F32 ? ScalarTextKind::F32 : ScalarTextKind::F64;
        if (value.constantFloat)
        {
            bits = value.type == ValueType::F32 ? std::bit_cast<std::uint32_t>(static_cast<float>(*value.constantFloat))
                                                : std::bit_cast<std::uint64_t>(*value.constantFloat);
        }
    }
    else if (value.type == ValueType::Char)
    {
        kind = ScalarTextKind::Character;
        if (value.constantChar)
        {
            bits = *value.constantChar;
        }
    }
    else
    {
        error(DiagnosticCode::UnsupportedStringConversion,
              range,
              "string conversion requires a scalar, string, enum or flags value");
        return {};
    }
    if (bits)
    {
        const auto text = runtime::scalarText(*bits, kind);
        if (!text)
        {
            error(DiagnosticCode::InternalFailure, range, "scalar string conversion failed");
            return {};
        }
        return constantText(std::string(text->view()));
    }
    const IrRegister result = program_.addRegister(ValueType::String);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::ScalarToString,
                        .range = range,
                        .result = result,
                        .first = value.reg,
                    });
    return TypedValue{.reg = result, .type = ValueType::String};
}
} // namespace litrity
