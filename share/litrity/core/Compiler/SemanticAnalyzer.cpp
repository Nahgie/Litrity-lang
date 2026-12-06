#include "Compiler/SemanticAnalyzer.h"
#include "Compiler/BuiltinMethods.h"
#include "Compiler/EditorIndex.h"
#include "Compiler/ConcurrencyAnalysis.h"
#include "Compiler/SuspensionAnalysis.h"
#include "Compiler/ContainerVerification.h"
#include "Compiler/StringLiteral.h"
#include "Compiler/IntegerLiteral.h"

#include "Runtime/UnicodeCore.h"
#include "Runtime/NumericCore.h"
#include "Runtime/IntegerWrapping.h"
#include "Runtime/FloatingArithmetic.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/MapIndexTypes.h"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <charconv>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <memory_resource>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <cstddef>
#include <cstdint>

namespace litrity
{
namespace
{

template <typename T, typename Allocator>
void reserveTraversalCapacity(std::vector<T, Allocator>& values, std::size_t required)
{
    const std::size_t capacity = values.capacity();
    if (required > capacity)
    {
        const std::size_t maximum = values.max_size();
        const std::size_t grown = capacity > maximum / 2 ? maximum : capacity * 2;
        values.reserve(std::max(required, grown));
    }
}

template <typename T, std::size_t InlineCapacity = 0> class SwitchCaseValues
{
public:
    SwitchCaseValues(std::size_t labelCount, std::size_t linearLimit)
        : inlineStorage_(labelCount <= InlineCapacity)
    {
        if (labelCount > linearLimit)
        {
            ordered_.emplace();
        }
        else if (!inlineStorage_)
        {
            linear_.reserve(labelCount);
        }
    }

    bool insert(T value)
    {
        if (ordered_)
        {
            return ordered_->values.insert(std::move(value)).second;
        }
        if constexpr (InlineCapacity != 0)
        {
            if (inlineStorage_)
            {
                auto used = std::span(inline_).first(inlineSize_);
                if (std::ranges::find(used, value) != used.end())
                {
                    return false;
                }
                // The parser supplies the exact count before any values are read.
                inline_[inlineSize_++] = std::move(value);
                return true;
            }
        }
        if (std::ranges::find(linear_, value) != linear_.end())
        {
            return false;
        }
        linear_.push_back(std::move(value));
        return true;
    }

private:
    struct OrderedValues
    {
        std::pmr::monotonic_buffer_resource memory;
        std::pmr::set<T> values{&memory};
    };

    // Contiguous storage for ordinary switches. Ordered insertion bounds work
    // for large switches, including when input values would collide in a hash table.
    std::array<T, InlineCapacity> inline_;
    std::vector<T> linear_;
    std::optional<OrderedValues> ordered_;
    std::size_t inlineSize_ = 0;
    bool inlineStorage_;
};

bool isFloatMethodName(std::string_view name) noexcept
{
    const auto* method = findBuiltinMethod<BuiltinScope::Float>(name);
    return method != nullptr;
}

bool isValueReceiverMethodName(std::string_view name) noexcept
{
    if (isFloatMethodName(name))
    {
        return true;
    }
    const auto* method = findBuiltinMethod<BuiltinScope::String>(name);
    if (method != nullptr)
    {
        return true;
    }
    method = findBuiltinMethod<BuiltinScope::StringView>(name);
    return method != nullptr;
}

enum class ConstantIntegerFault : std::uint8_t
{
    None,
    Overflow,
    Underflow,
    DivisionByZero,
    InvalidShiftCount,
};

bool isShiftOperation(TokenKind operation) noexcept
{
    return operation == TokenKind::ShiftLeft || operation == TokenKind::ShiftRight;
}

ValueType commonConditionalValueType(ValueType left, ValueType right) noexcept
{
    if (left == right)
    {
        return left;
    }
    if ((isSignedIntegerType(left) && isSignedIntegerType(right)) ||
        (isUnsignedIntegerType(left) && isUnsignedIntegerType(right)))
    {
        return integerBitWidth(left) >= integerBitWidth(right) ? left : right;
    }
    if (isFloatingType(left) && isFloatingType(right))
    {
        return ValueType::F64;
    }
    return ValueType::Invalid;
}

bool isShiftAssignmentOperation(TokenKind operation) noexcept
{
    return operation == TokenKind::ShiftLeftEqual || operation == TokenKind::ShiftRightEqual;
}

bool isIntegerConstantUnaryOperation(TokenKind operation) noexcept
{
    switch (operation)
    {
    case TokenKind::Plus:
    case TokenKind::Minus:
    case TokenKind::Tilde:
        return true;
    default:
        return false;
    }
}

bool isIntegerConstantBinaryOperation(TokenKind operation) noexcept
{
    switch (operation)
    {
    case TokenKind::Plus:
    case TokenKind::Minus:
    case TokenKind::Star:
    case TokenKind::Slash:
    case TokenKind::Percent:
    case TokenKind::Ampersand:
    case TokenKind::Pipe:
    case TokenKind::Caret:
    case TokenKind::ShiftLeft:
    case TokenKind::ShiftRight:
        return true;
    default:
        return false;
    }
}

std::uint8_t constantOperandCount(const Expr& expr, const Ast& ast, bool flagsComposite) noexcept
{
    switch (expr.kind)
    {
    case ExprKind::Unary:
        if (flagsComposite || !isIntegerConstantUnaryOperation(expr.operation) ||
            (expr.operation == TokenKind::Minus && ast.expr(expr.first).kind == ExprKind::IntegerLiteral))
        {
            return 0;
        }
        return 1;
    case ExprKind::Binary:
        if (flagsComposite)
        {
            return expr.operation == TokenKind::Pipe ? 2 : 0;
        }
        return isIntegerConstantBinaryOperation(expr.operation) ? 2 : 0;
    default:
        return 0;
    }
}

std::int64_t wrapSignedInteger(std::int64_t value, ValueType type) noexcept
{
    switch (type)
    {
    case ValueType::I8:
        return runtime::wrappingIntegerCast<std::int8_t>(value);
    case ValueType::I16:
        return runtime::wrappingIntegerCast<std::int16_t>(value);
    case ValueType::I32:
        return runtime::wrappingIntegerCast<std::int32_t>(value);
    default:
        return value;
    }
}

ConstantIntegerFault evaluateSignedInteger(TokenKind operation,
                                           std::int64_t lhs,
                                           std::int64_t rhs,
                                           ValueType type,
                                           std::int64_t& result,
                                           IntegerOverflowMode mode)
{
    const std::int64_t minimum = signedIntegerMinimum(type);
    const std::int64_t maximum = signedIntegerMaximum(type);
    switch (operation)
    {
    case TokenKind::Plus:
        if (mode == IntegerOverflowMode::Wrapping)
        {
            result = wrapSignedInteger(runtime::wrappingAdd(lhs, rhs), type);
            return ConstantIntegerFault::None;
        }
        if (rhs > 0 && lhs > maximum - rhs)
        {
            return ConstantIntegerFault::Overflow;
        }
        if (rhs < 0 && lhs < minimum - rhs)
        {
            return ConstantIntegerFault::Underflow;
        }
        result = lhs + rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Minus:
        if (mode == IntegerOverflowMode::Wrapping)
        {
            result = wrapSignedInteger(runtime::wrappingSubtract(lhs, rhs), type);
            return ConstantIntegerFault::None;
        }
        if (rhs < 0 && lhs > maximum + rhs)
        {
            return ConstantIntegerFault::Overflow;
        }
        if (rhs > 0 && lhs < minimum + rhs)
        {
            return ConstantIntegerFault::Underflow;
        }
        result = lhs - rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Star:
        if (mode == IntegerOverflowMode::Wrapping)
        {
            result = wrapSignedInteger(runtime::wrappingMultiply(lhs, rhs), type);
            return ConstantIntegerFault::None;
        }
        if (lhs > 0)
        {
            if (rhs > 0 && lhs > maximum / rhs)
            {
                return ConstantIntegerFault::Overflow;
            }
            if (rhs < 0 && rhs < minimum / lhs)
            {
                return ConstantIntegerFault::Underflow;
            }
        }
        else if (lhs < 0)
        {
            if (rhs > 0 && lhs < minimum / rhs)
            {
                return ConstantIntegerFault::Underflow;
            }
            if (rhs < 0 && lhs < maximum / rhs)
            {
                return ConstantIntegerFault::Overflow;
            }
        }
        result = lhs * rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Slash:
        if (rhs == 0)
        {
            return ConstantIntegerFault::DivisionByZero;
        }
        if (lhs == minimum && rhs == -1)
        {
            if (mode == IntegerOverflowMode::Wrapping)
            {
                result = minimum;
                return ConstantIntegerFault::None;
            }
            return ConstantIntegerFault::Overflow;
        }
        result = lhs / rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Percent:
        if (rhs == 0)
        {
            return ConstantIntegerFault::DivisionByZero;
        }
        result = lhs == minimum && rhs == -1 ? 0 : lhs % rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Ampersand:
        result = lhs & rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Pipe:
        result = lhs | rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Caret:
        result = lhs ^ rhs;
        return ConstantIntegerFault::None;
    default:
        return ConstantIntegerFault::None;
    }
}

ConstantIntegerFault evaluateUnsignedInteger(TokenKind operation,
                                             std::uint64_t lhs,
                                             std::uint64_t rhs,
                                             ValueType type,
                                             std::uint64_t& result,
                                             IntegerOverflowMode mode)
{
    const std::uint64_t maximum = unsignedIntegerMaximum(type);
    switch (operation)
    {
    case TokenKind::Plus:
        if (mode == IntegerOverflowMode::Wrapping)
        {
            result = runtime::wrappingAdd(lhs, rhs) & maximum;
            return ConstantIntegerFault::None;
        }
        if (lhs > maximum - rhs)
        {
            return ConstantIntegerFault::Overflow;
        }
        result = lhs + rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Minus:
        if (mode == IntegerOverflowMode::Wrapping)
        {
            result = runtime::wrappingSubtract(lhs, rhs) & maximum;
            return ConstantIntegerFault::None;
        }
        if (lhs < rhs)
        {
            return ConstantIntegerFault::Underflow;
        }
        result = lhs - rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Star:
        if (mode == IntegerOverflowMode::Wrapping)
        {
            result = runtime::wrappingMultiply(lhs, rhs) & maximum;
            return ConstantIntegerFault::None;
        }
        if (rhs != 0 && lhs > maximum / rhs)
        {
            return ConstantIntegerFault::Overflow;
        }
        result = lhs * rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Slash:
        if (rhs == 0)
        {
            return ConstantIntegerFault::DivisionByZero;
        }
        result = lhs / rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Percent:
        if (rhs == 0)
        {
            return ConstantIntegerFault::DivisionByZero;
        }
        result = lhs % rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Ampersand:
        result = lhs & rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Pipe:
        result = lhs | rhs;
        return ConstantIntegerFault::None;
    case TokenKind::Caret:
        result = lhs ^ rhs;
        return ConstantIntegerFault::None;
    default:
        return ConstantIntegerFault::None;
    }
}

ConstantIntegerFault evaluateSignedShift(TokenKind operation,
                                         std::int64_t lhs,
                                         std::uint32_t count,
                                         ValueType type,
                                         std::int64_t& result,
                                         IntegerOverflowMode mode)
{
    const std::uint32_t width = integerBitWidth(type);
    if (count >= width)
    {
        return ConstantIntegerFault::InvalidShiftCount;
    }
    if (count == 0)
    {
        result = lhs;
        return ConstantIntegerFault::None;
    }
    if (operation == TokenKind::ShiftRight)
    {
        // Count is below the language width, hence below the int64_t width.
        // C++23 arithmetic right shift has the required floor-division result.
        result = lhs >> count;
        return ConstantIntegerFault::None;
    }

    if (mode == IntegerOverflowMode::Wrapping)
    {
        result = wrapSignedInteger(*runtime::wrappingShiftLeft(lhs, count), type);
        return ConstantIntegerFault::None;
    }
    const std::int64_t minimum = signedIntegerMinimum(type);
    const std::int64_t maximum = signedIntegerMaximum(type);
    const bool negative = lhs < 0;
    const std::uint64_t magnitude =
        negative ? static_cast<std::uint64_t>(-(lhs + 1)) + 1U : static_cast<std::uint64_t>(lhs);
    const std::uint64_t limit =
        negative ? static_cast<std::uint64_t>(-(minimum + 1)) + 1U : static_cast<std::uint64_t>(maximum);
    if (magnitude > (limit >> count))
    {
        return negative ? ConstantIntegerFault::Underflow : ConstantIntegerFault::Overflow;
    }
    const std::uint64_t shifted = magnitude << count;
    if (!negative)
    {
        result = static_cast<std::int64_t>(shifted);
    }
    else if (shifted == (std::uint64_t{1} << 63U))
    {
        result = std::numeric_limits<std::int64_t>::min();
    }
    else
    {
        result = -static_cast<std::int64_t>(shifted);
    }
    return ConstantIntegerFault::None;
}

ConstantIntegerFault evaluateUnsignedShift(TokenKind operation,
                                           std::uint64_t lhs,
                                           std::uint32_t count,
                                           ValueType type,
                                           std::uint64_t& result,
                                           IntegerOverflowMode mode)
{
    const std::uint32_t width = integerBitWidth(type);
    if (count >= width)
    {
        return ConstantIntegerFault::InvalidShiftCount;
    }
    if (operation == TokenKind::ShiftRight)
    {
        result = lhs >> count;
        return ConstantIntegerFault::None;
    }
    const std::uint64_t maximum = unsignedIntegerMaximum(type);
    if (mode == IntegerOverflowMode::Wrapping)
    {
        result = *runtime::wrappingShiftLeft(lhs, count) & maximum;
        return ConstantIntegerFault::None;
    }
    if (lhs > (maximum >> count))
    {
        return ConstantIntegerFault::Overflow;
    }
    result = lhs << count;
    return ConstantIntegerFault::None;
}

std::optional<std::uint32_t> decodeCharacterLiteral(std::string_view text)
{
    if (text.size() < 3 || text.front() != '\'' || text.back() != '\'')
    {
        return std::nullopt;
    }
    const std::string_view content = text.substr(1, text.size() - 2);
    if (content.empty())
    {
        return std::nullopt;
    }

    if (content.front() == '\\')
    {
        if (content.size() == 2)
        {
            switch (content[1])
            {
            case 'a':
                return 0x07U;
            case 'b':
                return 0x08U;
            case 'f':
                return 0x0CU;
            case 'n':
                return 0x0AU;
            case 'r':
                return 0x0DU;
            case 't':
                return 0x09U;
            case 'v':
                return 0x0BU;
            case '\\':
            case '\'':
            case '"':
            case '?':
                return static_cast<std::uint32_t>(content[1]);
            case '0':
                return 0U;
            default:
                return std::nullopt;
            }
        }
        if (!content.starts_with("\\u{") || content.back() != '}')
        {
            return std::nullopt;
        }

        std::uint32_t value = 0;
        const std::string_view digits = content.substr(3, content.size() - 4);
        if (digits.empty())
        {
            return std::nullopt;
        }
        for (const char digit : digits)
        {
            std::uint32_t numeric = 0;
            if (digit >= '0' && digit <= '9')
            {
                numeric = digit - '0';
            }
            else if (digit >= 'A' && digit <= 'F')
            {
                numeric = digit - 'A' + 10U;
            }
            else if (digit >= 'a' && digit <= 'f')
            {
                numeric = digit - 'a' + 10U;
            }
            else
            {
                return std::nullopt;
            }
            value = value * 16U + numeric;
        }
        return unicode::isScalar(value) ? std::optional<std::uint32_t>(value) : std::nullopt;
    }

    const auto decoded = unicode::decodeUtf8(content, 0);
    if (!decoded || decoded->width != content.size())
    {
        return std::nullopt;
    }
    return decoded->scalar;
}

ValueType integerTypeFromToken(TokenKind kind) noexcept
{
    switch (kind)
    {
    case TokenKind::KwI8:
        return ValueType::I8;
    case TokenKind::KwI16:
        return ValueType::I16;
    case TokenKind::KwI32:
        return ValueType::I32;
    case TokenKind::KwI64:
        return ValueType::I64;
    case TokenKind::KwU8:
        return ValueType::U8;
    case TokenKind::KwU16:
        return ValueType::U16;
    case TokenKind::KwU32:
        return ValueType::U32;
    case TokenKind::KwU64:
        return ValueType::U64;
    default:
        return ValueType::Invalid;
    }
}

std::uint64_t integerTypeMask(ValueType type) noexcept
{
    const std::uint32_t width = integerBitWidth(type);
    return width == 64 ? std::numeric_limits<std::uint64_t>::max() : (std::uint64_t{1} << width) - 1U;
}

} // namespace

SemanticAnalyzer::SemanticAnalyzer(const Ast& ast,
                                   DiagnosticSink& diagnostics,
                                   TypedProgram& program,
                                   ModuleId entryModule,
                                   bool requireEntry,
                                   std::span<const NativeModuleImport> nativeImports,
                                   const HostProjectBindings* hostBindings,
                                   std::span<const HostModuleBinding> hostModules,
                                   std::stop_token stop,
                                   EditorIndex* editorIndex)
    : ast_(ast)
    , diagnostics_(diagnostics)
    , program_(program)
    , nativeImports_(nativeImports)
    , hostBindings_(hostBindings)
    , hostModules_(hostModules)
    , stop_(std::move(stop))
    , editorIndex_(editorIndex)
    , entryModule_(entryModule)
    , currentModule_(entryModule)
    , requireEntry_(requireEntry)
{
}

bool SemanticAnalyzer::analyze(bool reportUnused, const SourceManager* sources)
{
    if (stop_.stop_requested())
    {
        return false;
    }
    declareEnums();
    const auto libraryScopes = usedLibraryScopes();
    declareLibraryEnums(libraryScopes);
    if (stop_.stop_requested())
    {
        return false;
    }
    declareStructs(libraryScopes);
    if (stop_.stop_requested())
    {
        return false;
    }
    declareFunctions();
    if (stop_.stop_requested())
    {
        return false;
    }
    declareGlobals();
    validateNativeAliases();
    if (stop_.stop_requested())
    {
        return false;
    }
    validatePublicVisibility();
    if (stop_.stop_requested())
    {
        return false;
    }
    if (!diagnostics_.hasErrors())
    {
        declareHostFunctions();
    }
    if (stop_.stop_requested())
    {
        return false;
    }

    std::size_t entryCount = 0;
    for (const FunctionSignature& signature : functions_)
    {
        if (!signature.isEntry)
        {
            continue;
        }
        if (!requireEntry_)
        {
            error(DiagnosticCode::EntryNotAllowedInModule,
                  signature.nameRange,
                  "library modules may not declare an entry function");
            continue;
        }
        if (signature.module != entryModule_)
        {
            error(DiagnosticCode::EntryNotAllowedInModule,
                  signature.nameRange,
                  "included modules may not declare an entry function");
            continue;
        }
        for (const FunctionSignature& candidate : functions_)
        {
            if (candidate.astFunction != signature.astFunction && candidate.module == signature.module &&
                candidate.ownerStruct == kInvalidIrStructId && candidate.name == signature.name)
            {
                error(DiagnosticCode::EntryOverloadForbidden,
                      candidate.nameRange,
                      "entry function may not be overloaded");
            }
        }
        ++entryCount;
    }
    if (requireEntry_ && entryCount != 1)
    {
        if (entryCount == 0)
        {
            error(DiagnosticCode::MissingEntryPoint, {}, "executable source must define exactly one entry function");
        }
        else
        {
            for (const FunctionSignature& signature : functions_)
            {
                if (signature.isEntry)
                {
                    error(DiagnosticCode::MultipleEntryPoints,
                          signature.nameRange,
                          "executable source must define exactly one entry function");
                }
            }
        }
    }

    if (!diagnostics_.hasErrors())
    {
        auto ownership = runtime::HostOwnershipTypes::build(program_, std::pmr::get_default_resource());
        if (!ownership)
        {
            throw ownership.error();
        }
        hostOwnership_ = std::move(*ownership);
    }
    analyzeGlobalInitializers();
    if (stop_.stop_requested())
    {
        return false;
    }

    for (FunctionSignature& signature : functions_)
    {
        if (signature.hostDeclaration != std::numeric_limits<std::uint32_t>::max())
        {
            continue;
        }
        currentModule_ = signature.module;
        analyzeFunction(ast_.function(signature.astFunction), signature);
        if (stop_.stop_requested())
        {
            return false;
        }
    }

    if (!diagnostics_.hasErrors())
    {
        for (auto& signature : functions_)
        {
            if (signature.hostDeclaration != std::numeric_limits<std::uint32_t>::max() &&
                signature.kind == FunctionKind::Async)
            {
                lowerHostAsyncFunction(signature);
            }
        }
    }
    if (!diagnostics_.hasErrors())
    {
        verifyGlobalBorrowCalls();
    }
    if (stop_.stop_requested())
    {
        return false;
    }
    if (!diagnostics_.hasErrors())
    {
        recordLinkMetadata(sources);
    }
    if (!diagnostics_.hasErrors() && program_.requiresConcurrency())
    {
        auto checked = detail::verifyConcurrencyProgram(program_, stop_);
        if (stop_.stop_requested())
        {
            return false;
        }
        if (!checked)
        {
            error(checked.error().code, checked.error().range, checked.error().message);
        }
    }
    if (!diagnostics_.hasErrors() && program_.requiresConcurrency())
    {
        auto checked = detail::buildSuspensionMetadata(program_, stop_);
        if (stop_.stop_requested())
        {
            return false;
        }
        if (!checked)
        {
            error(checked.error().code, checked.error().range, checked.error().message);
        }
    }
    if (stop_.stop_requested())
    {
        return false;
    }

    if (reportUnused)
    {
        reportUnusedSymbols(sources);
    }
    if (editorIndex_ && !diagnostics_.hasErrors())
    {
        for (const auto& global : globals_)
        {
            if (stop_.stop_requested())
            {
                return false;
            }
            editorIndex_->declare(global.nameRange,
                                  {global.type,
                                   global.enumType,
                                   global.structType,
                                   global.arrayType,
                                   global.containerType,
                                   global.referenceType},
                                  false,
                                  EditorBindingKind::Global,
                                  std::numeric_limits<std::uint32_t>::max(),
                                  global.module,
                                  global.isGlobal,
                                  !global.immutable);
        }
        for (const auto& enumeration : enums_)
        {
            if (stop_.stop_requested())
            {
                return false;
            }
            const IrTypeMetadata type{.type = enumeration.underlyingType, .enumType = enumeration.irEnum};
            editorIndex_->declare(enumeration.nameRange,
                                  type,
                                  false,
                                  EditorBindingKind::Enumeration,
                                  std::numeric_limits<std::uint32_t>::max(),
                                  enumeration.module,
                                  enumeration.isGlobal);
            for (const auto& member : enumeration.members)
            {
                if (stop_.stop_requested())
                {
                    return false;
                }
                editorIndex_->declare(member.nameRange,
                                      type,
                                      false,
                                      EditorBindingKind::EnumMember,
                                      enumeration.irEnum,
                                      enumeration.module,
                                      enumeration.isGlobal);
            }
        }
        for (const auto& structure : structs_)
        {
            if (stop_.stop_requested())
            {
                return false;
            }
            editorIndex_->declare(structure.nameRange,
                                  {.type = ValueType::Struct, .structType = structure.irStruct},
                                  false,
                                  EditorBindingKind::Structure,
                                  std::numeric_limits<std::uint32_t>::max(),
                                  structure.module,
                                  structure.isGlobal);
            for (const auto& field : structure.fields)
            {
                if (stop_.stop_requested())
                {
                    return false;
                }
                editorIndex_->declare(
                    field.nameRange,
                    {field.type, field.enumType, field.structType, field.arrayType, field.containerType},
                    false,
                    EditorBindingKind::Field,
                    structure.irStruct,
                    structure.module,
                    structure.isGlobal);
            }
        }
        for (const auto& include : ast_.includes())
        {
            if (stop_.stop_requested())
            {
                return false;
            }
            SourceRange name;
            for (auto component = include.firstComponent; component != kInvalidModulePathComponentId;)
            {
                if (stop_.stop_requested())
                {
                    return false;
                }
                const auto& value = ast_.modulePathComponent(component);
                name = value.range;
                component = value.next;
            }
            editorIndex_->declare(name, {}, false, EditorBindingKind::Module, include.resolvedModule, include.module);
        }
        collectEditorNativeCandidates();
        static_cast<void>(editorIndex_->finish(ast_, program_, stop_));
    }
    return !stop_.stop_requested() && !diagnostics_.hasErrors();
}

bool SemanticAnalyzer::markExportUsed(IrFunctionId function) noexcept
{
    // Source declarations append one IR function and one signature in the same
    // order before initializers or host lowering append other IR functions.
    if (function >= functions_.size())
    {
        return false;
    }
    auto& signature = functions_[function];
    if (signature.irFunction != function || !signature.isGlobal ||
        signature.hostDeclaration != std::numeric_limits<std::uint32_t>::max())
    {
        return false;
    }
    signature.used = true;
    return true;
}

void SemanticAnalyzer::reportUnusedSymbols(const SourceManager* sources)
{
    for (const FunctionSignature& signature : functions_)
    {
        if (!signature.isEntry && !signature.used && !(sources && sources->isBundled(signature.nameRange.sourceId)) &&
            signature.hostDeclaration == std::numeric_limits<std::uint32_t>::max())
        {
            diagnostics_.warning(DiagnosticCode::UnusedFunction,
                                 signature.nameRange,
                                 "unused function '" + std::string(signature.name) + "'");
        }
    }
    for (const GlobalSymbol& global : globals_)
    {
        if (!global.used && !(sources && sources->isBundled(global.nameRange.sourceId)))
        {
            diagnostics_.warning(DiagnosticCode::UnusedModuleSymbol,
                                 global.nameRange,
                                 "unused module symbol '" + std::string(global.name) + "'");
        }
    }
    for (const StructSymbol& structure : structs_)
    {
        if (!structure.used && !structure.isGlobal && !(sources && sources->isBundled(structure.nameRange.sourceId)))
        {
            diagnostics_.warning(DiagnosticCode::UnusedStructType,
                                 structure.nameRange,
                                 "unused struct type '" + std::string(structure.name) + "'");
        }
    }
}

void SemanticAnalyzer::recordLinkMetadata(const SourceManager* sources)
{
    // A standalone library embeds bundled functions. A multi-project closure gives
    // them their own provider so each consumer can link to the shared definitions.
    const auto embeddedInRoot = [&](SourceRange name, ModuleId module)
    {
        return sources && sources->isBundled(name.sourceId) && program_.linkModule(module).project == 0;
    };
    for (const FunctionSignature& signature : functions_)
    {
        if (signature.hostDeclaration != std::numeric_limits<std::uint32_t>::max())
        {
            continue;
        }
        std::vector<IrLinkNamedType> parameters;
        parameters.reserve(signature.parameters.size());
        ParameterId parameterId = ast_.function(signature.astFunction).firstParameter;
        std::size_t parameterIndex = 0;
        while (parameterId != kInvalidParameterId && parameterIndex < signature.parameters.size())
        {
            const Parameter& parameter = ast_.parameter(parameterId);
            parameters.push_back(IrLinkNamedType{
                .name = parameter.name,
                .type = signature.parameters[parameterIndex],
            });
            parameterId = parameter.next;
            ++parameterIndex;
        }
        program_.addLinkFunction(
            IrLinkFunction{
                .function = signature.irFunction,
                .module = signature.module,
                .returnType =
                    IrTypeMetadata{
                        .type = signature.returnType,
                        .enumType = signature.returnEnumType,
                        .structType = signature.returnStructType,
                        .arrayType = signature.returnArrayType,
                        .containerType = signature.returnContainerType,
                    },
                .ownerStruct = signature.ownerStruct,
                .isGlobal = signature.isGlobal && !embeddedInRoot(signature.nameRange, signature.module),
                .isStaticMethod = signature.isStaticMethod,
                .isConstMethod = signature.isConstMethod,
            },
            parameters);
    }

    for (const GlobalSymbol& global : globals_)
    {
        program_.addLinkGlobal(IrLinkGlobal{
            .global = global.irGlobal,
            .module = global.module,
            .name = global.name,
            .type =
                IrTypeMetadata{
                    .type = global.type,
                    .enumType = global.enumType,
                    .structType = global.structType,
                    .arrayType = global.arrayType,
                    .containerType = global.containerType,
                    .referenceType = global.referenceType,
                },
            .isGlobal = global.isGlobal && !embeddedInRoot(global.nameRange, global.module),
            .isConstant = global.immutable,
        });
    }

    for (const EnumSymbol& enumeration : enums_)
    {
        if (program_.enumType(enumeration.irEnum).libraryKind != runtime::LibraryEnumKind::None)
        {
            continue;
        }
        std::vector<IrLinkEnumMember> members;
        members.reserve(enumeration.members.size());
        for (const EnumMemberSymbol& member : enumeration.members)
        {
            members.push_back(IrLinkEnumMember{
                .name = member.name,
                .value = member.value,
            });
        }
        program_.addLinkEnum(
            IrLinkEnum{
                .type = enumeration.irEnum,
                .module = enumeration.module,
                .name = enumeration.name,
                .isGlobal = enumeration.isGlobal,
            },
            members);
    }

    for (const StructSymbol& structure : structs_)
    {
        if (program_.structType(structure.irStruct).libraryKind != runtime::LibraryStructKind::None)
        {
            continue;
        }
        std::vector<IrLinkNamedType> fields;
        fields.reserve(structure.fields.size());
        for (const StructFieldSymbol& field : structure.fields)
        {
            fields.push_back(IrLinkNamedType{
                .name = field.name,
                .type =
                    IrTypeMetadata{
                        .type = field.type,
                        .enumType = field.enumType,
                        .structType = field.structType,
                        .arrayType = field.arrayType,
                        .containerType = field.containerType,
                    },
            });
        }
        program_.addLinkStruct(
            IrLinkStruct{
                .type = structure.irStruct,
                .module = structure.module,
                .name = structure.name,
                .isGlobal = structure.isGlobal,
                .provider = structure.provider,
            },
            fields);
    }
}

bool SemanticAnalyzer::declareEnums()
{
    enums_.reserve(ast_.enums().size());
    for (EnumDeclId enumId = 0; enumId < ast_.enums().size(); ++enumId)
    {
        if (stop_.stop_requested())
        {
            return false;
        }
        const EnumDecl& declaration = ast_.enumDecl(enumId);
        currentModule_ = declaration.module;
        if (findEnum(declaration.name) != nullptr)
        {
            error(DiagnosticCode::DuplicateTypeDeclaration,
                  declaration.nameRange,
                  "duplicate enum type '" + std::string(declaration.name) + "'");
        }
        auto& enumeration = enums_.emplace_back();
        enumeration.astEnum = enumId;
        enumeration.name = declaration.name;
        enumeration.nameRange = declaration.nameRange;
        enumeration.underlyingType = integerTypeFromToken(declaration.underlyingType);
        enumeration.isFlags = declaration.isFlags;
        enumeration.module = declaration.module;
        enumeration.isGlobal = declaration.isGlobal;
    }

    for (std::size_t enumIndex = 0; enumIndex < enums_.size(); ++enumIndex)
    {
        if (stop_.stop_requested())
        {
            return false;
        }
        EnumSymbol& enumType = enums_[enumIndex];
        currentModule_ = enumType.module;
        const EnumDecl& declaration = ast_.enumDecl(enumType.astEnum);
        enumType.members.reserve(declaration.memberCount);
        std::optional<detail::InternIndex> memberNames;
        std::optional<detail::InternIndex> memberValues;
        if (declaration.memberCount >= detail::InternIndex::kLinearLimit)
        {
            memberNames.emplace().reserve(declaration.memberCount);
            if (!enumType.isFlags)
            {
                memberValues.emplace().reserve(declaration.memberCount);
            }
        }
        const auto containsMember =
            [&](const std::optional<detail::InternIndex>& index, auto field, const auto& key, std::size_t hash)
        {
            if (!index)
            {
                return std::ranges::find(enumType.members, key, field) != enumType.members.end();
            }
            return index->find(hash,
                               [&](std::uint32_t id)
                               {
                                   return enumType.members[id].*field == key;
                               }) != detail::InternIndex::kMissing;
        };
        bool hasPrevious = false;
        std::uint64_t previous = 0;
        EnumMemberId memberId = declaration.firstMember;
        while (memberId != kInvalidEnumMemberId)
        {
            const EnumMember& member = ast_.enumMember(memberId);
            const auto nameHash = memberNames ? std::hash<std::string_view>{}(member.name) : std::size_t{0};
            const bool duplicateName = containsMember(memberNames, &EnumMemberSymbol::name, member.name, nameHash);
            if (duplicateName)
            {
                error(DiagnosticCode::DuplicateEnumMember,
                      member.nameRange,
                      "duplicate enum member '" + std::string(member.name) + "'");
            }

            std::optional<std::uint64_t> value;
            std::size_t valueHash = 0;
            bool atomic = false;
            if (member.value != kInvalidExprId)
            {
                const bool composite = enumType.isFlags && expressionReferencesEnumMember(member.value, enumType);
                const auto evaluated = evaluateEnumConstant(member.value, enumType, composite);
                if (evaluated)
                {
                    value = evaluated->value;
                }
                atomic = enumType.isFlags && !composite;
            }
            else if (enumType.isFlags)
            {
                std::uint64_t candidate = 1;
                while ((candidate & enumType.knownBits) != 0 && candidate != 0)
                {
                    candidate <<= 1U;
                }
                const std::uint64_t maximum =
                    isSignedIntegerType(enumType.underlyingType)
                        ? static_cast<std::uint64_t>(signedIntegerMaximum(enumType.underlyingType))
                        : unsignedIntegerMaximum(enumType.underlyingType);
                if (candidate == 0 || candidate > maximum)
                {
                    error(DiagnosticCode::AutomaticEnumValueOverflow,
                          member.range,
                          "automatic flags value overflows its underlying type");
                }
                else
                {
                    value = candidate;
                }
                atomic = true;
            }
            else if (!hasPrevious)
            {
                error(DiagnosticCode::FirstEnumValueRequired,
                      member.range,
                      "the first ordinary enum member requires an explicit value");
            }
            else if (isSignedIntegerType(enumType.underlyingType))
            {
                const std::int64_t prior = static_cast<std::int64_t>(previous);
                if (prior == signedIntegerMaximum(enumType.underlyingType))
                {
                    error(DiagnosticCode::AutomaticEnumValueOverflow,
                          member.range,
                          "automatic enum value overflows its underlying type");
                }
                else
                {
                    value = static_cast<std::uint64_t>(prior + 1);
                }
            }
            else
            {
                if (previous == unsignedIntegerMaximum(enumType.underlyingType))
                {
                    error(DiagnosticCode::AutomaticEnumValueOverflow,
                          member.range,
                          "automatic enum value overflows its underlying type");
                }
                else
                {
                    value = previous + 1U;
                }
            }

            if (value)
            {
                if (enumType.isFlags)
                {
                    if (atomic && *value != 0 && (*value & (*value - 1U)) != 0)
                    {
                        error(DiagnosticCode::InvalidAtomicFlagsValue,
                              member.range,
                              "atomic flags value must be zero or one single bit");
                        value.reset();
                    }
                    else if (!atomic && (*value & ~enumType.knownBits) != 0)
                    {
                        error(DiagnosticCode::UnknownFlagsBit,
                              member.range,
                              "composite flags member introduces an unknown bit");
                        value.reset();
                    }
                }
                else
                {
                    if (memberValues)
                    {
                        valueHash = static_cast<std::size_t>(runtime::detail::finalizeMapHash(*value));
                    }
                    if (containsMember(memberValues, &EnumMemberSymbol::value, *value, valueHash))
                    {
                        error(DiagnosticCode::DuplicateEnumValue, member.range, "duplicate enum value is not allowed");
                        value.reset();
                    }
                }
            }

            if (value && !duplicateName)
            {
                // Only accepted members can shadow a later name or value. Keep IDs independent of vector relocation.
                const auto index = static_cast<std::uint32_t>(enumType.members.size());
                enumType.members.push_back(EnumMemberSymbol{
                    .name = member.name,
                    .nameRange = member.nameRange,
                    .value = *value,
                    .atomic = atomic,
                });
                if (memberNames)
                {
                    // The parser supplies the exact count. Also accommodate directly constructed ASTs.
                    if (enumType.members.size() > declaration.memberCount)
                    {
                        memberNames->reserve(enumType.members.size());
                        if (memberValues)
                        {
                            memberValues->reserve(enumType.members.size());
                        }
                    }
                    memberNames->insert(nameHash, index);
                    if (memberValues)
                    {
                        memberValues->insert(valueHash, index);
                    }
                }
                if (enumType.isFlags && atomic)
                {
                    enumType.knownBits |= *value;
                }
                previous = *value;
                hasPrevious = true;
            }
            memberId = member.next;
        }

        std::vector<std::uint64_t> values;
        values.reserve(enumType.members.size());
        for (const EnumMemberSymbol& member : enumType.members)
        {
            values.push_back(member.value);
        }
        enumType.irEnum =
            program_.addEnumType(enumType.name, enumType.underlyingType, enumType.isFlags, values, enumType.knownBits);
        if (enumType.irEnum != static_cast<IrEnumId>(enumIndex))
        {
            error(DiagnosticCode::InternalFailure, enumType.nameRange, "internal enum type indexing mismatch");
        }
    }
    return !diagnostics_.hasErrors();
}

bool SemanticAnalyzer::expressionReferencesEnumMember(ExprId expression, const EnumSymbol& currentEnum)
{
    if (expression == kInvalidExprId)
    {
        return false;
    }
    const std::size_t chainBase = expressionChain_.size();
    const Expr* next = &ast_.expr(expression);
    while (true)
    {
        const Expr& expr = *next;
        bool found = false;
        ExprId first = kInvalidExprId;
        ExprId second = kInvalidExprId;
        switch (expr.kind)
        {
        case ExprKind::Name:
            found = std::any_of(currentEnum.members.begin(),
                                currentEnum.members.end(),
                                [&](const EnumMemberSymbol& member)
                                {
                                    return member.name == expr.text;
                                });
            break;
        case ExprKind::Member:
        {
            const Expr& owner = ast_.expr(expr.first);
            found = owner.kind == ExprKind::Name && owner.text == currentEnum.name;
            break;
        }
        case ExprKind::Unary:
            first = expr.first;
            break;
        case ExprKind::Binary:
            first = expr.first;
            second = expr.second;
            break;
        case ExprKind::Conditional:
            first = expr.second;
            second = expr.third;
            break;
        default:
            break;
        }
        if (found)
        {
            expressionChain_.resize(chainBase);
            return true;
        }
        if (second != kInvalidExprId)
        {
            expressionChain_.push_back(&ast_.expr(second));
        }
        if (first != kInvalidExprId)
        {
            next = &ast_.expr(first);
            continue;
        }
        if (expressionChain_.size() == chainBase)
        {
            break;
        }
        next = expressionChain_.back();
        expressionChain_.pop_back();
    }
    return false;
}

void SemanticAnalyzer::StructSymbol::reserveFields(std::size_t count)
{
    fields.reserve(count);
    if (count >= detail::InternIndex::kLinearLimit)
    {
        fieldNames.reserve(count);
    }
}

void SemanticAnalyzer::StructSymbol::appendField(StructFieldSymbol field)
{
    const auto index = fields.size();
    if (index >= detail::InternIndex::kMissing)
    {
        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                        "struct field index limit exceeded"};
    }
    if (fieldNames.empty())
    {
        fields.push_back(field);
        return;
    }
    fieldNames.reserve(index + 1);
    fields.push_back(field);
    fieldNames.insert(std::hash<std::string_view>{}(field.name), static_cast<std::uint32_t>(index));
}

std::uint32_t SemanticAnalyzer::StructSymbol::lookupFieldIndex(std::string_view fieldName) const noexcept
{
    if (!fieldNames.empty())
    {
        return fieldNames.find(std::hash<std::string_view>{}(fieldName),
                               [&](std::uint32_t id)
                               {
                                   return fields[id].name == fieldName;
                               });
    }
    for (const auto& field : fields)
    {
        if (field.name == fieldName)
        {
            return static_cast<std::uint32_t>(&field - fields.data());
        }
    }
    return detail::InternIndex::kMissing;
}

bool SemanticAnalyzer::declareStructs(LibraryScopeMask scopes)
{
    structs_.reserve(ast_.structs().size() + (hostBindings_ ? hostBindings_->objectTypes.size() : 0));
    for (StructDeclId structId = 0; structId < ast_.structs().size(); ++structId)
    {
        if (stop_.stop_requested())
        {
            return false;
        }
        const StructDecl& declaration = ast_.structDecl(structId);
        currentModule_ = declaration.module;
        if (findStruct(declaration.name) != nullptr)
        {
            error(DiagnosticCode::DuplicateTypeDeclaration,
                  declaration.nameRange,
                  "duplicate struct type '" + std::string(declaration.name) + "'");
        }
        if (findEnum(declaration.name) != nullptr)
        {
            error(DiagnosticCode::ConflictingDeclarationKind,
                  declaration.nameRange,
                  "struct conflicts with enum type '" + std::string(declaration.name) + "'");
        }
        auto& structure = structs_.emplace_back();
        structure.astStruct = structId;
        structure.irStruct = structId;
        structure.name = declaration.name;
        structure.nameRange = declaration.nameRange;
        structure.module = declaration.module;
        structure.isGlobal = declaration.isGlobal;
    }

    if (!declareHostTypes())
    {
        return false;
    }
    declareLibraryStructs(scopes);
    for (StructSymbol& structure : structs_)
    {
        if (stop_.stop_requested())
        {
            return false;
        }
        if (structure.astStruct == kInvalidStructDeclId)
        {
            continue;
        }
        currentModule_ = structure.module;
        const StructDecl& declaration = ast_.structDecl(structure.astStruct);
        structure.reserveFields(declaration.fieldCount);
        StructFieldId fieldId = declaration.firstField;
        while (fieldId != kInvalidStructFieldId)
        {
            const StructField& field = ast_.structField(fieldId);
            const bool duplicate = structure.lookupFieldIndex(field.name) != detail::InternIndex::kMissing;
            if (duplicate)
            {
                error(DiagnosticCode::DuplicateStructField,
                      field.nameRange,
                      "duplicate struct field '" + std::string(field.name) + "'");
            }

            const TypeSyntax& syntax = ast_.type(field.type);
            if (syntax.kind == TypeSyntaxKind::Ref)
            {
                error(DiagnosticCode::InvalidStructFieldType,
                      field.nameRange,
                      "reference types are forbidden as struct fields");
            }

            const ValueType type = typeFromSyntax(field.type);
            const IrEnumId enumType = enumFromSyntax(field.type);
            const IrStructId structType = structFromSyntax(field.type);
            const IrArrayId arrayType = arrayFromSyntax(field.type);
            const IrContainerId containerType = containerFromSyntax(field.type);
            if (type == ValueType::Invalid)
            {
                error(DiagnosticCode::InvalidStructFieldType,
                      field.nameRange,
                      "unknown or unsupported struct field type");
            }
            else if (type == ValueType::Void)
            {
                error(DiagnosticCode::InvalidStructFieldType, field.nameRange, "void is not a valid struct field type");
            }
            if (!duplicate)
            {
                structure.appendField(StructFieldSymbol{
                    .name = field.name,
                    .nameRange = field.nameRange,
                    .type = type,
                    .enumType = enumType,
                    .structType = structType,
                    .arrayType = arrayType,
                    .containerType = containerType,
                    .defaultValue = field.defaultValue,
                });
            }
            fieldId = field.next;
        }
    }

    if (arrays_.size() > std::numeric_limits<std::size_t>::max() - structs_.size() ||
        program_.containerTypeCount() > std::numeric_limits<std::size_t>::max() - structs_.size() - arrays_.size())
    {
        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                        "aggregate type graph exceeds its index range"};
    }
    const auto arrayOffset = structs_.size();
    const auto containerOffset = arrayOffset + arrays_.size();
    const auto nodeCount = containerOffset + program_.containerTypeCount();
    const auto nodeFor = [&](const IrTypeMetadata& type)
    {
        if (type.type == ValueType::Struct && type.structType < structs_.size())
        {
            return static_cast<std::size_t>(type.structType);
        }
        if ((type.type == ValueType::FixedArray || type.type == ValueType::DynamicArray) &&
            type.arrayType < arrays_.size())
        {
            return arrayOffset + type.arrayType;
        }
        if (type.type == ValueType::Container && type.containerType < program_.containerTypeCount())
        {
            return containerOffset + type.containerType;
        }
        return std::numeric_limits<std::size_t>::max();
    };

    struct TypeFrame
    {
        std::size_t node = 0;
        std::size_t nextChild = 0;
    };

    std::vector<std::uint8_t> state(nodeCount, 0);
    std::vector<TypeFrame> pending;
    bool recursiveLayout = false;
    for (std::size_t root = 0; root < nodeCount && !recursiveLayout; ++root)
    {
        if (state[root] != 0)
        {
            continue;
        }
        state[root] = 1;
        pending.push_back({root});
        while (!pending.empty())
        {
            if (stop_.stop_requested())
            {
                return false;
            }
            auto& frame = pending.back();
            IrTypeMetadata child;
            if (frame.node < arrayOffset && frame.nextChild < structs_[frame.node].fields.size())
            {
                const auto& field = structs_[frame.node].fields[frame.nextChild++];
                child = {.type = field.type,
                         .enumType = field.enumType,
                         .structType = field.structType,
                         .arrayType = field.arrayType,
                         .containerType = field.containerType};
            }
            else if (frame.node >= arrayOffset && frame.node < containerOffset && frame.nextChild == 0)
            {
                ++frame.nextChild;
                child = arrays_[frame.node - arrayOffset].element;
            }
            else if (frame.node >= containerOffset && frame.nextChild == 0)
            {
                ++frame.nextChild;
                child = program_.containerType(static_cast<IrContainerId>(frame.node - containerOffset)).value;
            }
            else
            {
                state[frame.node] = 2;
                pending.pop_back();
                continue;
            }
            const auto target = nodeFor(child);
            if (target == std::numeric_limits<std::size_t>::max() || state[target] == 2)
            {
                continue;
            }
            if (state[target] == 1)
            {
                error(DiagnosticCode::RecursiveStructLayout,
                      root < structs_.size() ? structs_[root].nameRange : SourceRange{},
                      "recursive by-value struct layout cycle through an owned struct, array, or container");
                recursiveLayout = true;
                break;
            }
            state[target] = 1;
            pending.push_back({target});
        }
    }

    for (std::size_t index = 0; index < structs_.size(); ++index)
    {
        std::vector<IrTypeMetadata> fields;
        fields.reserve(structs_[index].fields.size());
        for (const StructFieldSymbol& field : structs_[index].fields)
        {
            fields.push_back(IrTypeMetadata{
                .type = field.type,
                .enumType = field.enumType,
                .structType = field.structType,
                .arrayType = field.arrayType,
                .containerType = field.containerType,
            });
        }
        const IrStructId id = program_.addStructType(
            structs_[index].name, fields, structs_[index].hostObject, structs_[index].libraryKind);
        if (id != structs_[index].irStruct)
        {
            error(DiagnosticCode::InternalFailure, structs_[index].nameRange, "internal struct type indexing mismatch");
        }
    }
    return !diagnostics_.hasErrors();
}

std::optional<SemanticAnalyzer::EnumConstantValue>
SemanticAnalyzer::evaluateEnumConstant(ExprId expression, const EnumSymbol& currentEnum, bool flagsComposite)
{
    const std::size_t frameBase = enumConstantFrames_.size();
    ExprId next = expression;
    std::optional<EnumConstantValue> value;
    while (true)
    {
        while (constantOperandCount(ast_.expr(next), ast_, flagsComposite) != 0)
        {
            const Expr& expr = ast_.expr(next);
            enumConstantFrames_.push_back(ConstantFrame<EnumConstantValue>{.expression = &expr});
            next = expr.first;
        }
        value = evaluateEnumConstantValue(ast_.expr(next), currentEnum, flagsComposite);
        while (enumConstantFrames_.size() != frameBase)
        {
            const auto frame = enumConstantFrames_.back();
            if (frame.expression->kind == ExprKind::Unary)
            {
                enumConstantFrames_.pop_back();
                value = evaluateEnumConstantValue(*frame.expression, currentEnum, flagsComposite, value);
                continue;
            }
            if (!frame.awaitingRight)
            {
                enumConstantFrames_.back().left = value;
                enumConstantFrames_.back().awaitingRight = true;
                next = frame.expression->second;
                break;
            }
            enumConstantFrames_.pop_back();
            value = evaluateEnumConstantValue(*frame.expression, currentEnum, flagsComposite, frame.left, value);
        }
        if (enumConstantFrames_.size() == frameBase)
        {
            return value;
        }
    }
}

std::optional<SemanticAnalyzer::EnumConstantValue>
SemanticAnalyzer::evaluateEnumConstantValue(const Expr& expr,
                                            const EnumSymbol& currentEnum,
                                            bool flagsComposite,
                                            std::optional<EnumConstantValue> leftOperand,
                                            std::optional<EnumConstantValue> rightOperand)
{
    if (expr.kind == ExprKind::IntegerLiteral)
    {
        if (flagsComposite)
        {
            error(DiagnosticCode::InvalidFlagsCompositeOperand,
                  expr.range,
                  "flags composites may combine only declared atomic members");
            return std::nullopt;
        }
        const auto magnitude = parseIntegerMagnitude(expr.text);
        if (!magnitude)
        {
            error(DiagnosticCode::InvalidIntegerLiteral, expr.range, "enum integer constant is invalid or too large");
            return std::nullopt;
        }
        const std::uint64_t maximum = isSignedIntegerType(currentEnum.underlyingType)
                                          ? static_cast<std::uint64_t>(signedIntegerMaximum(currentEnum.underlyingType))
                                          : unsignedIntegerMaximum(currentEnum.underlyingType);
        if (*magnitude > maximum)
        {
            error(
                DiagnosticCode::EnumValueOutOfRange, expr.range, "enum value is outside its underlying integer range");
            return std::nullopt;
        }
        return EnumConstantValue{.value = *magnitude};
    }

    const auto findMemberValue = [&](std::string_view name) -> const EnumMemberSymbol*
    {
        for (const EnumMemberSymbol& member : currentEnum.members)
        {
            if (member.name == name)
            {
                return &member;
            }
        }
        return nullptr;
    };

    if (expr.kind == ExprKind::Name)
    {
        const EnumMemberSymbol* member = findMemberValue(expr.text);
        if (member == nullptr)
        {
            error(DiagnosticCode::InvalidEnumMemberReference,
                  expr.range,
                  "enum value references an unknown or later member '" + std::string(expr.text) + "'");
            return std::nullopt;
        }
        if (flagsComposite && !member->atomic)
        {
            error(DiagnosticCode::InvalidFlagsCompositeOperand,
                  expr.range,
                  "flags composites may combine only atomic members");
            return std::nullopt;
        }
        return EnumConstantValue{
            .value = member->value,
            .containsEnumValue = true,
        };
    }

    if (expr.kind == ExprKind::Member)
    {
        const Expr& owner = ast_.expr(expr.first);
        if (owner.kind != ExprKind::Name || owner.text != currentEnum.name)
        {
            error(DiagnosticCode::CrossEnumMemberReference,
                  expr.range,
                  "enum value may reference members only from its own enum type");
            return std::nullopt;
        }
        const EnumMemberSymbol* member = findMemberValue(expr.text);
        if (member == nullptr)
        {
            error(DiagnosticCode::InvalidEnumMemberReference,
                  expr.range,
                  "enum value references an unknown or later member '" + std::string(expr.text) + "'");
            return std::nullopt;
        }
        if (flagsComposite && !member->atomic)
        {
            error(DiagnosticCode::InvalidFlagsCompositeOperand,
                  expr.range,
                  "flags composites may combine only atomic members");
            return std::nullopt;
        }
        return EnumConstantValue{
            .value = member->value,
            .containsEnumValue = true,
        };
    }

    if (expr.kind == ExprKind::Unary)
    {
        if (flagsComposite)
        {
            error(DiagnosticCode::InvalidFlagsCompositeOperator,
                  expr.range,
                  "flags composites support only '|' between atomic members");
            return std::nullopt;
        }
        if (expr.operation != TokenKind::Plus && expr.operation != TokenKind::Minus &&
            expr.operation != TokenKind::Tilde)
        {
            error(DiagnosticCode::EnumConstantExpressionRequired,
                  expr.range,
                  "enum value requires an integer constant expression");
            return std::nullopt;
        }

        if (expr.operation == TokenKind::Minus && ast_.expr(expr.first).kind == ExprKind::IntegerLiteral)
        {
            if (!isSignedIntegerType(currentEnum.underlyingType))
            {
                error(DiagnosticCode::NegativeEnumRequiresSignedUnderlying,
                      expr.range,
                      "negative enum value requires a signed underlying type");
                return std::nullopt;
            }
            const auto magnitude = parseIntegerMagnitude(ast_.expr(expr.first).text);
            const std::uint64_t minimumMagnitude =
                static_cast<std::uint64_t>(signedIntegerMaximum(currentEnum.underlyingType)) + 1U;
            if (!magnitude || *magnitude > minimumMagnitude)
            {
                error(DiagnosticCode::EnumValueOutOfRange,
                      expr.range,
                      "enum value is outside its underlying integer range");
                return std::nullopt;
            }
            const std::int64_t value = *magnitude == minimumMagnitude ? signedIntegerMinimum(currentEnum.underlyingType)
                                                                      : -static_cast<std::int64_t>(*magnitude);
            return EnumConstantValue{
                .value = static_cast<std::uint64_t>(value),
            };
        }

        const auto operand = leftOperand;
        if (!operand)
        {
            return std::nullopt;
        }
        if (expr.operation == TokenKind::Plus)
        {
            return operand;
        }
        if (expr.operation == TokenKind::Tilde)
        {
            const std::uint64_t value = (~operand->value) & integerTypeMask(currentEnum.underlyingType);
            if (isSignedIntegerType(currentEnum.underlyingType) && integerBitWidth(currentEnum.underlyingType) < 64 &&
                (value & (std::uint64_t{1} << (integerBitWidth(currentEnum.underlyingType) - 1U))))
            {
                return EnumConstantValue{
                    .value = value | ~integerTypeMask(currentEnum.underlyingType),
                    .containsEnumValue = operand->containsEnumValue,
                };
            }
            return EnumConstantValue{
                .value = value,
                .containsEnumValue = operand->containsEnumValue,
            };
        }
        if (!isSignedIntegerType(currentEnum.underlyingType))
        {
            error(DiagnosticCode::NegativeEnumRequiresSignedUnderlying,
                  expr.range,
                  "negative enum value requires a signed underlying type");
            return std::nullopt;
        }
        const std::int64_t value = std::bit_cast<std::int64_t>(operand->value);
        if (value == signedIntegerMinimum(currentEnum.underlyingType) &&
            program_.integerOverflowMode() == IntegerOverflowMode::Checked)
        {
            error(DiagnosticCode::CompileTimeArithmeticOverflow,
                  expr.range,
                  "enum constant negation overflows its underlying type");
            return std::nullopt;
        }
        return EnumConstantValue{
            .value = static_cast<std::uint64_t>(
                wrapSignedInteger(runtime::wrappingNegate(value), currentEnum.underlyingType)),
            .containsEnumValue = operand->containsEnumValue,
        };
    }

    if (expr.kind == ExprKind::Binary)
    {
        if (flagsComposite && expr.operation != TokenKind::Pipe)
        {
            error(DiagnosticCode::InvalidFlagsCompositeOperator,
                  expr.range,
                  "flags composites support only '|' between atomic members");
            return std::nullopt;
        }
        if (!flagsComposite && expr.operation != TokenKind::Plus && expr.operation != TokenKind::Minus &&
            expr.operation != TokenKind::Star && expr.operation != TokenKind::Slash &&
            expr.operation != TokenKind::Percent && expr.operation != TokenKind::Ampersand &&
            expr.operation != TokenKind::Pipe && expr.operation != TokenKind::Caret &&
            expr.operation != TokenKind::ShiftLeft && expr.operation != TokenKind::ShiftRight)
        {
            error(DiagnosticCode::UnsupportedEnumConstantOperator,
                  expr.range,
                  "enum value uses an unsupported constant operator");
            return std::nullopt;
        }
        const auto left = leftOperand;
        const auto right = rightOperand;
        if (!left || !right)
        {
            return std::nullopt;
        }

        if (flagsComposite)
        {
            return EnumConstantValue{
                .value = left->value | right->value,
                .containsEnumValue = true,
            };
        }

        const bool containsEnumValue = left->containsEnumValue || right->containsEnumValue;
        if (isShiftOperation(expr.operation) && containsEnumValue)
        {
            error(DiagnosticCode::IntegerOperatorRequiresInteger,
                  expr.range,
                  "shift operators require built-in integer operands");
            return std::nullopt;
        }

        std::uint64_t result = 0;
        ConstantIntegerFault fault = ConstantIntegerFault::None;
        if (isSignedIntegerType(currentEnum.underlyingType))
        {
            const std::int64_t leftValue = std::bit_cast<std::int64_t>(left->value);
            const std::int64_t rightValue = std::bit_cast<std::int64_t>(right->value);
            std::int64_t signedResult = 0;
            if (isShiftOperation(expr.operation))
            {
                if (rightValue < 0 ||
                    static_cast<std::uint64_t>(rightValue) >= integerBitWidth(currentEnum.underlyingType))
                {
                    fault = ConstantIntegerFault::InvalidShiftCount;
                }
                else
                {
                    fault = evaluateSignedShift(expr.operation,
                                                leftValue,
                                                static_cast<std::uint32_t>(rightValue),
                                                currentEnum.underlyingType,
                                                signedResult,
                                                program_.integerOverflowMode());
                }
            }
            else
            {
                fault = evaluateSignedInteger(expr.operation,
                                              leftValue,
                                              rightValue,
                                              currentEnum.underlyingType,
                                              signedResult,
                                              program_.integerOverflowMode());
            }
            result = static_cast<std::uint64_t>(signedResult);
        }
        else
        {
            if (isShiftOperation(expr.operation))
            {
                if (right->value >= integerBitWidth(currentEnum.underlyingType))
                {
                    fault = ConstantIntegerFault::InvalidShiftCount;
                }
                else
                {
                    fault = evaluateUnsignedShift(expr.operation,
                                                  left->value,
                                                  static_cast<std::uint32_t>(right->value),
                                                  currentEnum.underlyingType,
                                                  result,
                                                  program_.integerOverflowMode());
                }
            }
            else
            {
                fault = evaluateUnsignedInteger(expr.operation,
                                                left->value,
                                                right->value,
                                                currentEnum.underlyingType,
                                                result,
                                                program_.integerOverflowMode());
            }
        }
        if (fault == ConstantIntegerFault::InvalidShiftCount)
        {
            error(DiagnosticCode::CompileTimeShiftCountOutOfRange,
                  expr.range,
                  "compile-time shift count must satisfy 0 <= count < " +
                      std::to_string(integerBitWidth(currentEnum.underlyingType)));
            return std::nullopt;
        }
        if (fault == ConstantIntegerFault::DivisionByZero)
        {
            error(DiagnosticCode::CompileTimeZeroDivisor, expr.range, "enum constant divides by zero");
            return std::nullopt;
        }
        if (fault != ConstantIntegerFault::None)
        {
            if (isShiftOperation(expr.operation))
            {
                error(DiagnosticCode::CompileTimeArithmeticOverflow,
                      expr.range,
                      fault == ConstantIntegerFault::Underflow
                          ? "compile-time left shift underflows " +
                                std::string(valueTypeName(currentEnum.underlyingType))
                          : "compile-time left shift overflows " +
                                std::string(valueTypeName(currentEnum.underlyingType)));
            }
            else
            {
                error(DiagnosticCode::CompileTimeArithmeticOverflow,
                      expr.range,
                      "enum constant overflows or underflows its underlying type");
            }
            return std::nullopt;
        }
        return EnumConstantValue{
            .value = result,
            .containsEnumValue = containsEnumValue,
        };
    }

    error(DiagnosticCode::EnumConstantExpressionRequired,
          expr.range,
          "enum value requires an integer constant expression");
    return std::nullopt;
}

bool SemanticAnalyzer::declareFunctions()
{
    functions_.reserve(ast_.functions().size());
    for (FunctionId functionId = 0; functionId < ast_.functions().size(); ++functionId)
    {
        if (stop_.stop_requested())
        {
            return false;
        }
        const FunctionDecl& function = ast_.function(functionId);
        currentModule_ = function.module;
        ValueType returnType = typeFromSyntax(function.returnType);
        const IrEnumId returnEnumType = enumFromSyntax(function.returnType);
        const IrStructId returnStructType = structFromSyntax(function.returnType);
        const IrArrayId returnArrayType = arrayFromSyntax(function.returnType);
        const IrContainerId returnContainerType = containerFromSyntax(function.returnType);
        static_cast<void>(referenceFromSyntax(function.returnType));
        if (returnType == ValueType::Reference)
        {
            error(DiagnosticCode::ReferenceReturnForbidden,
                  function.nameRange,
                  "references may not be returned from functions");
        }
        if (returnType != ValueType::Void && returnType != ValueType::Bool && returnType != ValueType::Char &&
            returnType != ValueType::String && returnType != ValueType::Struct && returnType != ValueType::FixedArray &&
            returnType != ValueType::DynamicArray && returnType != ValueType::Container &&
            returnType != ValueType::Reference && !isIntegerType(returnType) && !isFloatingType(returnType))
        {
            error(
                DiagnosticCode::InvalidDeclaredType, function.nameRange, "function return type is unknown or invalid");
        }
        IrStructId ownerStruct = kInvalidIrStructId;
        if (!function.ownerTypeName.empty())
        {
            const StructSymbol* owner = findStruct(function.ownerTypeName);
            if (owner == nullptr)
            {
                error(DiagnosticCode::InvalidMethodOwner,
                      function.nameRange,
                      "method owner '" + std::string(function.ownerTypeName) + "' is not a declared struct");
            }
            else
            {
                ownerStruct = owner->irStruct;
            }
        }
        if (function.ownerTypeName.empty() && (function.isConstMethod || function.isStaticMethod))
        {
            error(DiagnosticCode::InvalidFunctionModifier,
                  function.nameRange,
                  "const/static modifiers are valid only on methods");
        }
        if (function.ownerTypeName.empty() && findEnum(function.name) != nullptr)
        {
            error(DiagnosticCode::ConflictingDeclarationKind,
                  function.nameRange,
                  "function conflicts with enum type '" + std::string(function.name) + "'");
        }
        if (function.ownerTypeName.empty() && findStruct(function.name) != nullptr)
        {
            error(DiagnosticCode::ConflictingDeclarationKind,
                  function.nameRange,
                  "function conflicts with struct type '" + std::string(function.name) + "'");
        }

        FunctionSignature signature{
            .astFunction = functionId,
            .name = function.name,
            .nameRange = function.nameRange,
            .returnType = returnType,
            .returnEnumType = returnEnumType,
            .returnStructType = returnStructType,
            .returnArrayType = returnArrayType,
            .returnContainerType = returnContainerType,
            .ownerStruct = ownerStruct,
            .isEntry = function.isEntry,
            .isConstMethod = function.isConstMethod,
            .isStaticMethod = function.isStaticMethod,
            .module = function.module,
            .isGlobal = function.isGlobal,
            .used = function.isEntry,
            .kind = function.kind,
        };
        if (ownerStruct != kInvalidIrStructId && !function.isStaticMethod)
        {
            signature.selfReferenceType = program_.addReferenceType(
                IrTypeMetadata{
                    .type = ValueType::Struct,
                    .structType = ownerStruct,
                },
                function.isConstMethod);
        }

        signature.parameters.reserve(function.parameterCount);
        ParameterId parameterId = function.firstParameter;
        while (parameterId != kInvalidParameterId)
        {
            const Parameter& parameter = ast_.parameter(parameterId);
            const ValueType parameterType = typeFromSyntax(parameter.type);
            const IrEnumId parameterEnumType = enumFromSyntax(parameter.type);
            const IrStructId parameterStructType = structFromSyntax(parameter.type);
            const IrArrayId parameterArrayType = arrayFromSyntax(parameter.type);
            const IrContainerId parameterContainerType = containerFromSyntax(parameter.type);
            const IrReferenceId parameterReferenceType = referenceFromSyntax(parameter.type);
            if (parameterType != ValueType::Bool && !isIntegerType(parameterType) && !isFloatingType(parameterType) &&
                parameterType != ValueType::Char && parameterType != ValueType::String &&
                parameterType != ValueType::Struct)
            {
                if (parameterType != ValueType::FixedArray && parameterType != ValueType::DynamicArray &&
                    parameterType != ValueType::Container && parameterType != ValueType::Reference)
                {
                    error(DiagnosticCode::InvalidDeclaredType, parameter.range, "parameter type is unknown or invalid");
                }
            }
            signature.parameters.push_back({.type = parameterType,
                                            .enumType = parameterEnumType,
                                            .structType = parameterStructType,
                                            .arrayType = parameterArrayType,
                                            .containerType = parameterContainerType,
                                            .referenceType = parameterReferenceType});
            parameterId = parameter.next;
        }

        for (const FunctionSignature& previous : functions_)
        {
            if (previous.module == signature.module && previous.ownerStruct == signature.ownerStruct &&
                previous.name == signature.name && previous.parameters == signature.parameters)
            {
                error(DiagnosticCode::DuplicateFunctionOverload,
                      function.nameRange,
                      "duplicate function overload for '" + std::string(function.name) + "'");
                break;
            }
        }

        if (signature.parameters.size() > 1 && signature.parameters.size() <= kMaxExactLocalCallArguments)
        {
            const auto& first = signature.parameters.front();
            signature.uniformParameterTypes = std::ranges::all_of(
                std::span(signature.parameters).subspan(1), [&](const auto& parameter) { return parameter == first; });
        }

        signature.irFunction = program_.addFunction(IrFunction{
            .name = function.name,
            .range = function.range,
            .returnType = returnType,
            .returnEnumType = returnEnumType,
            .returnStructType = returnStructType,
            .returnArrayType = returnArrayType,
            .returnContainerType = returnContainerType,
            .module = function.module,
            .isEntry = function.isEntry,
            .kind = function.kind,
        });
        functions_.push_back(std::move(signature));
    }
    return !diagnostics_.hasErrors();
}

bool SemanticAnalyzer::declareGlobals()
{
    globals_.reserve(ast_.globals().size());
    std::optional<detail::InternIndex> declaredNames;
    if (globals_.empty() && ast_.globals().size() >= detail::InternIndex::kLinearLimit)
    {
        declaredNames.emplace().reserve(ast_.globals().size());
    }
    const auto isDuplicate = [&](GlobalDeclId id, const GlobalDecl& declaration)
    {
        if (!declaredNames)
        {
            return findGlobal(declaration.name) != nullptr;
        }
        const auto hash =
            std::hash<std::string_view>{}(declaration.name) ^ static_cast<std::size_t>(declaration.module);
        const auto previous =
            declaredNames->find(hash,
                                [&](GlobalDeclId candidate)
                                {
                                    const auto& other = ast_.global(candidate);
                                    return other.module == declaration.module && other.name == declaration.name;
                                });
        if (previous != detail::InternIndex::kMissing)
        {
            return true;
        }
        declaredNames->insert(hash, id);
        return false;
    };
    for (GlobalDeclId globalId = 0; globalId < ast_.globals().size(); ++globalId)
    {
        if (stop_.stop_requested())
        {
            return false;
        }
        const GlobalDecl& declaration = ast_.global(globalId);
        currentModule_ = declaration.module;
        const ValueType type = typeFromSyntax(declaration.declaredType);
        const IrEnumId enumType = enumFromSyntax(declaration.declaredType);
        const IrStructId structType = structFromSyntax(declaration.declaredType);
        const IrArrayId arrayType = arrayFromSyntax(declaration.declaredType);
        const IrContainerId containerType = containerFromSyntax(declaration.declaredType);
        const IrReferenceId referenceType = referenceFromSyntax(declaration.declaredType);
        if (type == ValueType::Reference)
        {
            error(DiagnosticCode::ReferenceStorageRequiresMutableLocal,
                  declaration.nameRange,
                  "references may not be stored in module variables");
        }
        if (type != ValueType::Bool && type != ValueType::Char && type != ValueType::String &&
            type != ValueType::Struct && !isIntegerType(type) && !isFloatingType(type))
        {
            if (type != ValueType::FixedArray && type != ValueType::DynamicArray && type != ValueType::Container &&
                type != ValueType::Reference)
            {
                error(DiagnosticCode::InvalidDeclaredType,
                      declaration.nameRange,
                      "module variable type is unknown or invalid");
            }
        }

        if (isDuplicate(globalId, declaration))
        {
            error(DiagnosticCode::DuplicateModuleSymbol,
                  declaration.nameRange,
                  "duplicate module symbol '" + std::string(declaration.name) + "'");
        }
        if (findEnum(declaration.name) != nullptr)
        {
            error(DiagnosticCode::ConflictingDeclarationKind,
                  declaration.nameRange,
                  "module variable conflicts with enum type '" + std::string(declaration.name) + "'");
        }
        if (findStruct(declaration.name) != nullptr)
        {
            error(DiagnosticCode::ConflictingDeclarationKind,
                  declaration.nameRange,
                  "module variable conflicts with struct type '" + std::string(declaration.name) + "'");
        }
        for (const FunctionSignature& function : functions_)
        {
            if (function.module == declaration.module && function.ownerStruct == kInvalidIrStructId &&
                function.name == declaration.name)
            {
                error(DiagnosticCode::ConflictingDeclarationKind,
                      declaration.nameRange,
                      "module variable conflicts with function '" + std::string(declaration.name) + "'");
                break;
            }
        }

        IrGlobalId irGlobal = kInvalidIrGlobalId;
        if (!declaration.isConst && type != ValueType::Invalid && type != ValueType::Reference)
        {
            irGlobal = program_.addGlobal(type, structType, arrayType, containerType, referenceType, enumType);
        }
        globals_.push_back(GlobalSymbol{
            .astGlobal = globalId,
            .name = declaration.name,
            .nameRange = declaration.nameRange,
            .type = type,
            .enumType = enumType,
            .structType = structType,
            .arrayType = arrayType,
            .containerType = containerType,
            .referenceType = referenceType,
            .irGlobal = irGlobal,
            .immutable = declaration.isConst,
            .module = declaration.module,
            .isGlobal = declaration.isGlobal,
        });
    }
    return !diagnostics_.hasErrors();
}

std::string_view SemanticAnalyzer::privateNominalInType(TypeSyntaxId typeId) const
{
    if (typeId == kInvalidTypeSyntaxId)
    {
        return {};
    }
    const TypeSyntax& type = ast_.type(typeId);
    if (type.kind == TypeSyntaxKind::Named)
    {
        const EnumSymbol* enumeration = findEnum(type);
        if (enumeration != nullptr && !enumeration->isGlobal)
        {
            return enumeration->name;
        }
        const StructSymbol* structure = findStruct(type);
        if (structure != nullptr && !structure->isGlobal)
        {
            return structure->name;
        }
        return {};
    }
    if (type.kind == TypeSyntaxKind::FixedArray || type.kind == TypeSyntaxKind::DynamicArray ||
        type.kind == TypeSyntaxKind::Ref)
    {
        return privateNominalInType(type.first);
    }
    if (type.kind == TypeSyntaxKind::Map || type.kind == TypeSyntaxKind::Container)
    {
        const std::string_view key = privateNominalInType(type.first);
        return key.empty() ? privateNominalInType(type.second) : key;
    }
    return {};
}

bool SemanticAnalyzer::validatePublicVisibility()
{
    for (const StructSymbol& structure : structs_)
    {
        if (!structure.isGlobal || structure.astStruct == kInvalidStructDeclId)
        {
            continue;
        }
        currentModule_ = structure.module;
        const StructDecl& declaration = ast_.structDecl(structure.astStruct);
        StructFieldId fieldId = declaration.firstField;
        while (fieldId != kInvalidStructFieldId)
        {
            const StructField& field = ast_.structField(fieldId);
            const std::string_view privateType = privateNominalInType(field.type);
            if (!privateType.empty())
            {
                error(DiagnosticCode::PublicApiExposesPrivateType,
                      field.nameRange,
                      "global struct '" + std::string(structure.name) + "' field '" + std::string(field.name) +
                          "' exposes module-private type '" + std::string(privateType) + "'");
            }
            fieldId = field.next;
        }
    }

    for (const FunctionSignature& signature : functions_)
    {
        if (!signature.isGlobal)
        {
            continue;
        }
        currentModule_ = signature.module;
        const FunctionDecl& function = ast_.function(signature.astFunction);
        if (signature.ownerStruct < structs_.size() && !structs_[signature.ownerStruct].isGlobal)
        {
            error(DiagnosticCode::PublicApiExposesPrivateType,
                  function.nameRange,
                  "global method '" + std::string(function.name) + "' exposes module-private owner type '" +
                      std::string(structs_[signature.ownerStruct].name) + "'");
        }

        const std::string_view privateReturn = privateNominalInType(function.returnType);
        if (!privateReturn.empty())
        {
            error(DiagnosticCode::PublicApiExposesPrivateType,
                  ast_.type(function.returnType).range,
                  "global function '" + std::string(function.name) + "' return type exposes module-private type '" +
                      std::string(privateReturn) + "'");
        }

        ParameterId parameterId = function.firstParameter;
        while (parameterId != kInvalidParameterId)
        {
            const Parameter& parameter = ast_.parameter(parameterId);
            const std::string_view privateParameter = privateNominalInType(parameter.type);
            if (!privateParameter.empty())
            {
                error(DiagnosticCode::PublicApiExposesPrivateType,
                      parameter.nameRange,
                      "global function '" + std::string(function.name) + "' parameter '" + std::string(parameter.name) +
                          "' exposes module-private type '" + std::string(privateParameter) + "'");
            }
            parameterId = parameter.next;
        }
    }

    for (const GlobalSymbol& global : globals_)
    {
        if (!global.isGlobal)
        {
            continue;
        }
        currentModule_ = global.module;
        const GlobalDecl& declaration = ast_.global(global.astGlobal);
        const std::string_view privateType = privateNominalInType(declaration.declaredType);
        if (!privateType.empty())
        {
            error(DiagnosticCode::PublicApiExposesPrivateType,
                  global.nameRange,
                  "global module symbol '" + std::string(global.name) + "' exposes module-private type '" +
                      std::string(privateType) + "'");
        }
    }
    return !diagnostics_.hasErrors();
}

bool SemanticAnalyzer::analyzeGlobalInitializers()
{
    if (globals_.empty())
    {
        return true;
    }

    symbolIndex_.reset();
    symbols_.clear();
    scopeStarts_.clear();
    lifetimeScopes_.clear();
    loops_.clear();
    analyzingGlobals_ = true;
    currentReturnType_ = ValueType::Void;

    for (const ModuleId module : moduleInitializationOrder())
    {
        if (stop_.stop_requested())
        {
            analyzingGlobals_ = false;
            return false;
        }
        GlobalSymbol* firstGlobal = nullptr;
        GlobalSymbol* lastGlobal = nullptr;
        for (GlobalSymbol& global : globals_)
        {
            if (global.module != module)
            {
                continue;
            }
            if (firstGlobal == nullptr)
            {
                firstGlobal = &global;
            }
            lastGlobal = &global;
        }
        if (firstGlobal == nullptr)
        {
            continue;
        }

        currentModule_ = module;
        const auto firstBlock = static_cast<IrBlockId>(program_.blockCount());
        const auto firstRegister = static_cast<IrRegister>(program_.registerCount());
        currentBlock_ = program_.addBlock(true);
        const IrBlockId entryBlock = currentBlock_;
        beginScope(ast_.global(firstGlobal->astGlobal).range);

        for (GlobalSymbol& global : globals_)
        {
            if (global.module != module)
            {
                continue;
            }
            const GlobalDecl& declaration = ast_.global(global.astGlobal);
            const auto firstTemporary = static_cast<IrRegister>(program_.registerCount());
            TypedValue initializer;
            switch (declaration.initializerKind)
            {
            case GlobalInitializerKind::Expression:
                initializer = lowerExpr(declaration.initializer,
                                        global.type,
                                        global.enumType,
                                        global.structType,
                                        global.arrayType,
                                        global.containerType);
                break;
            case GlobalInitializerKind::Struct:
                initializer = lowerStructInitializerValue(declaration.declaredType,
                                                          declaration.nameRange,
                                                          declaration.range,
                                                          declaration.firstStructInitItem);
                break;
            case GlobalInitializerKind::Map:
                initializer = lowerMapInitializerValue(
                    declaration.declaredType, declaration.nameRange, declaration.range, declaration.firstMapInitItem);
                break;
            }
            if (global.type != ValueType::Invalid)
            {
                convertImplicitInPlace(initializer,
                                       global.type,
                                       declaration.range,
                                       global.enumType,
                                       global.structType,
                                       global.arrayType,
                                       global.containerType);
            }
            if (global.type == ValueType::Invalid || initializer.type == ValueType::Invalid)
            {
                global.initialized = true;
                endTemporaryValues(firstTemporary, declaration.range);
                continue;
            }

            if (global.immutable)
            {
                if ((isSignedIntegerType(global.type) && !initializer.constantSigned) ||
                    (isUnsignedIntegerType(global.type) && !initializer.constantUnsigned) ||
                    (isFloatingType(global.type) && !initializer.constantFloat) ||
                    (global.type == ValueType::Char && !initializer.constantChar) ||
                    (global.type == ValueType::String && !initializer.constantString) ||
                    (global.type == ValueType::Bool && !initializer.constantBool) || global.type == ValueType::Struct ||
                    global.type == ValueType::FixedArray || global.type == ValueType::DynamicArray ||
                    global.type == ValueType::Container)
                {
                    error(DiagnosticCode::ConstInitializerNotConstant,
                          declaration.range,
                          "const initializer must be a compile-time constant expression");
                }
                else
                {
                    global.constantI32 = initializer.constantI32;
                    global.constantSigned = initializer.constantSigned;
                    global.constantUnsigned = initializer.constantUnsigned;
                    global.constantFloat = initializer.constantFloat;
                    global.constantChar = initializer.constantChar;
                    global.constantString = initializer.constantString;
                    global.constantBool = initializer.constantBool;
                }
            }
            else
            {
                program_.append(currentBlock_,
                                IrInstruction{
                                    .opcode = IrOpcode::StoreGlobal,
                                    .range = declaration.range,
                                    .first = initializer.reg,
                                    .global = global.irGlobal,
                                });
            }
            global.initialized = true;
            endTemporaryValues(firstTemporary, declaration.range);
        }

        const SourceRange firstRange = ast_.global(firstGlobal->astGlobal).range;
        const SourceRange lastRange = ast_.global(lastGlobal->astGlobal).range;
        endScope();
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::Return,
                            .range = lastRange,
                        });
        static_cast<void>(program_.addFunction(IrFunction{
            .name = "<module-init>",
            .range =
                SourceRange{
                    .sourceId = firstRange.sourceId,
                    .beginOffset = firstRange.beginOffset,
                    .endOffset = lastRange.sourceId == firstRange.sourceId ? lastRange.endOffset : firstRange.endOffset,
                },
            .entryBlock = entryBlock,
            .firstBlock = firstBlock,
            .blockCount = static_cast<std::uint32_t>(program_.blockCount() - firstBlock),
            .firstRegister = firstRegister,
            .registerCount = static_cast<std::uint32_t>(program_.registerCount() - firstRegister),
            .returnType = ValueType::Void,
            .module = module,
            .isInitializer = true,
        }));
    }
    analyzingGlobals_ = false;
    return !diagnostics_.hasErrors();
}

bool SemanticAnalyzer::analyzeFunction(const FunctionDecl& function, FunctionSignature& signature)
{
    analyzingGlobals_ = false;
    currentFunctionKind_ = function.kind;
    currentFunction_ = signature.irFunction;
    currentIsEntry_ = function.isEntry;
    activeGenerators_.clear();
    activeCursors_.clear();
    if (function.isEntry && (function.name != "main" || signature.returnType != ValueType::I32))
    {
        error(DiagnosticCode::InvalidEntrySignature, function.nameRange, "entry function must be 'main' returning i32");
    }
    if (function.isEntry)
    {
        bool validParameters = function.parameterCount == 0;
        if (function.parameterCount == 1 && function.firstParameter != kInvalidParameterId &&
            signature.parameters.size() == 1 && signature.parameters[0].type == ValueType::DynamicArray &&
            signature.parameters[0].arrayType < arrays_.size())
        {
            const Parameter& parameter = ast_.parameter(function.firstParameter);
            const ArraySymbol& array = arrays_[signature.parameters[0].arrayType];
            validParameters = parameter.name == "args" && array.dynamic && array.element.type == ValueType::String;
        }
        if (!validParameters)
        {
            error(DiagnosticCode::InvalidEntryParameters,
                  function.nameRange,
                  "entry function parameters must be empty or exactly 'args:string[]'");
        }
    }

    symbolIndex_.reset();
    symbols_.clear();
    scopeStarts_.clear();
    lifetimeScopes_.clear();
    loops_.clear();
    gotoStatements_.clear();
    localDeclarations_.clear();
    labelStatement_.reset();
    labelBlock_ = kInvalidIrBlockId;
    labelUsed_ = false;
    currentReturnType_ = signature.returnType;
    currentReturnEnumType_ = signature.returnEnumType;
    currentReturnStructType_ = signature.returnStructType;
    currentReturnArrayType_ = signature.returnArrayType;
    currentReturnContainerType_ = signature.returnContainerType;

    const auto firstBlock = static_cast<IrBlockId>(program_.blockCount());
    const auto firstRegister = static_cast<IrRegister>(program_.registerCount());
    currentBlock_ = program_.addBlock(true);
    const IrBlockId entryBlock = currentBlock_;

    scanGotoStructure(function.body, 0);
    if (stop_.stop_requested())
    {
        return false;
    }
    validateGotoStructure();
    if (labelStatement_)
    {
        labelBlock_ = program_.addBlock();
    }

    beginScope(function.range);

    std::uint32_t parameterOffset = 0;
    bool hasParameterOffset = false;
    const bool hasSelfParameter = signature.ownerStruct != kInvalidIrStructId && !signature.isStaticMethod;
    if (hasSelfParameter)
    {
        const IrRegister selfRegister = program_.addRegister(ValueType::Reference,
                                                             kInvalidIrStructId,
                                                             kInvalidIrArrayId,
                                                             kInvalidIrContainerId,
                                                             signature.selfReferenceType);
        parameterOffset = program_.appendParameterRegister(selfRegister);
        hasParameterOffset = true;
        Symbol* self = declareSymbol("self",
                                     function.nameRange,
                                     ValueType::Reference,
                                     selfRegister,
                                     true,
                                     kInvalidIrEnumId,
                                     kInvalidIrStructId,
                                     kInvalidIrArrayId,
                                     kInvalidIrContainerId,
                                     signature.selfReferenceType);
        if (self != nullptr)
        {
            self->used = true;
        }
    }
    ParameterId parameterId = function.firstParameter;
    std::size_t parameterIndex = 0;
    while (parameterId != kInvalidParameterId)
    {
        const Parameter& parameter = ast_.parameter(parameterId);
        const auto [type, enumType, structType, arrayType, containerType, referenceType] =
            parameterIndex < signature.parameters.size() ? signature.parameters[parameterIndex] : IrTypeMetadata{};
        if (type != ValueType::Invalid)
        {
            const IrRegister reg =
                program_.addRegister(type, structType, arrayType, containerType, referenceType, enumType);
            retainValueLifetime(reg);
            const std::uint32_t offset = program_.appendParameterRegister(reg);
            if (!hasParameterOffset)
            {
                parameterOffset = offset;
                hasParameterOffset = true;
            }
            if (parameter.name != "_")
            {
                declareSymbol(parameter.name,
                              parameter.nameRange,
                              type,
                              reg,
                              true,
                              enumType,
                              structType,
                              arrayType,
                              containerType,
                              referenceType);
            }
        }
        parameterId = parameter.next;
        ++parameterIndex;
    }

    lowerBlock(function.body, false);
    endScope();
    if (stop_.stop_requested())
    {
        return false;
    }

    if (labelStatement_ && !labelUsed_)
    {
        diagnostics_.warning(DiagnosticCode::UnusedGotoLabel,
                             labelStatement_->statement->nameRange,
                             "unused label '" + std::string(labelStatement_->statement->name) + "'");
    }

    if (currentBlockReachable() && !currentBlockTerminated())
    {
        if (currentReturnType_ == ValueType::Void || currentFunctionKind_ == FunctionKind::Generator)
        {
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::Return,
                                .range = function.range,
                            });
        }
        else if (currentIsEntry_ && currentReturnType_ == ValueType::I32)
        {
            const auto exitCode = emitSignedInteger(0, ValueType::I32, function.range);
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::Return,
                                .range = function.range,
                                .first = exitCode.reg,
                            });
        }
        else
        {
            error(DiagnosticCode::MissingReturn,
                  function.range,
                  "not every reachable path returns a " +
                      typeDisplayName(currentReturnType_,
                                      currentReturnEnumType_,
                                      currentReturnStructType_,
                                      currentReturnArrayType_,
                                      currentReturnContainerType_) +
                      " value");
        }
    }

    program_.setFunction(signature.irFunction,
                         IrFunction{
                             .name = function.name,
                             .range = function.range,
                             .entryBlock = entryBlock,
                             .firstBlock = firstBlock,
                             .blockCount = static_cast<std::uint32_t>(program_.blockCount() - firstBlock),
                             .firstRegister = firstRegister,
                             .registerCount = static_cast<std::uint32_t>(program_.registerCount() - firstRegister),
                             .returnType = currentReturnType_,
                             .returnEnumType = currentReturnEnumType_,
                             .returnStructType = currentReturnStructType_,
                             .returnArrayType = currentReturnArrayType_,
                             .returnContainerType = currentReturnContainerType_,
                             .parameterOffset = parameterOffset,
                             .parameterCount = function.parameterCount + (hasSelfParameter ? 1U : 0U),
                             .module = signature.module,
                             .isEntry = function.isEntry,
                             .kind = function.kind,
                         });
    return !diagnostics_.hasErrors();
}

void SemanticAnalyzer::pushBlock(BlockId blockId, bool createScope)
{
    if (createScope)
    {
        beginScope();
    }
    lifetimeScopes_.back().body = blockId;
    lifetimeScopes_.back().range = ast_.block(blockId).range;
    if (!loops_.empty() && loops_.back().retainedScopes == std::numeric_limits<std::size_t>::max())
    {
        loops_.back().retainedScopes = lifetimeScopes_.size() - 1;
    }
    statementFrames_.push_back(StatementFrame{
        .nextStatement = ast_.block(blockId).firstStatement,
        .closeScope = createScope,
    });
}

void SemanticAnalyzer::lowerBlock(BlockId blockId, bool createScope)
{
    pushBlock(blockId, createScope);
    bool inAssignmentRun = false;
    while (!statementFrames_.empty())
    {
        StatementFrame& frame = statementFrames_.back();
        if (frame.kind != StatementFrameKind::Block)
        {
            const StatementFrame continuation = frame;
            statementFrames_.pop_back();
            resumeStatement(continuation);
            continue;
        }
        if (frame.nextStatement == kInvalidStatementId || stop_.stop_requested())
        {
            if (frame.closeScope)
            {
                endScope();
            }
            statementFrames_.pop_back();
            continue;
        }
        const Statement& statement = ast_.statement(frame.nextStatement);
        frame.nextStatement = statement.next;
        if ((currentBlockTerminated() || !currentBlockReachable()) && statement.kind != StatementKind::Label)
        {
            continue;
        }
        // Dispatch can grow the continuation storage; do not retain its references.
        const bool assignment = statement.kind == StatementKind::Assignment;
        const bool sampleRun = assignment && !inAssignmentRun && statement.next != kInvalidStatementId &&
                               ast_.statement(statement.next).kind == StatementKind::Assignment;
        inAssignmentRun = assignment;
        if (sampleRun)
        {
            const auto argumentStart = program_.callArgumentCount();
            const auto before = program_.instructionCount();
            lowerStatement(statement);
            // The first reachable assignment includes its actual argument loads and lifetime ends.
            // Limit lookahead and speculative space for runs with changing expression shapes.
            const auto perAssignment = std::min<std::size_t>(8, program_.instructionCount() - before);
            const auto perCall = std::min<std::size_t>(64, program_.callArgumentCount() - argumentStart);
            std::size_t argumentHint = 0;
            std::size_t remaining = 0;
            auto next = statement.next;
            while (next != kInvalidStatementId && remaining < 512)
            {
                const Statement& following = ast_.statement(next);
                if (following.kind != StatementKind::Assignment)
                {
                    break;
                }
                // Calls and array literals carry their arity on the RHS node.
                // Plain assignments after a wide call contribute no operand slots.
                if (perCall != 0 && following.secondExpression != kInvalidExprId)
                {
                    argumentHint += std::min<std::size_t>(perCall, ast_.expr(following.secondExpression).argumentCount);
                }
                ++remaining;
                next = following.next;
            }
            if (remaining >= 8)
            {
                program_.reserveAdditionalInstructions(remaining * perAssignment);
                program_.reserveAdditionalCallArguments(std::min<std::size_t>(8192, argumentHint));
            }
        }
        else
        {
            lowerStatement(statement);
        }
    }
}

void SemanticAnalyzer::resumeStatement(StatementFrame frame)
{
    if (frame.kind == StatementFrameKind::Switch)
    {
        resumeSwitch();
        return;
    }
    const Statement& statement = *frame.statement;
    switch (frame.kind)
    {
    case StatementFrameKind::If:
        if (currentBlockReachable() && !currentBlockTerminated())
        {
            emitJump(frame.endBlock, statement.range);
        }
        if (frame.elseBlock != kInvalidIrBlockId)
        {
            setCurrentBlock(frame.elseBlock);
            frame.elseBlock = kInvalidIrBlockId;
            statementFrames_.push_back(frame);
            pushBlock(statement.secondBlock);
            return;
        }
        setCurrentBlock(frame.endBlock);
        endScope();
        return;
    case StatementFrameKind::While:
        loops_.pop_back();
        if (currentBlockReachable() && !currentBlockTerminated())
        {
            emitJump(frame.conditionBlock, statement.range);
        }
        setCurrentBlock(frame.endBlock);
        endScope();
        return;
    case StatementFrameKind::For:
        loops_.pop_back();
        if (currentBlockReachable() && !currentBlockTerminated())
        {
            emitJump(frame.stepBlock, statement.range);
        }
        setCurrentBlock(frame.stepBlock);
        {
            const auto first = static_cast<IrRegister>(program_.registerCount());
            lowerExpr(statement.secondExpression);
            endTemporaryValues(first, statement.range);
        }
        if (currentBlockReachable() && !currentBlockTerminated())
        {
            emitJump(frame.conditionBlock, statement.range);
        }
        setCurrentBlock(frame.endBlock);
        endScope();
        return;
    case StatementFrameKind::Foreach:
        resumeForeach(frame);
        return;
    case StatementFrameKind::GeneratorForeach:
        activeGenerators_.pop_back();
        loops_.pop_back();
        endScope();
        if (currentBlockReachable() && !currentBlockTerminated())
        {
            emitJump(frame.conditionBlock, statement.range);
        }
        setCurrentBlock(frame.endBlock);
        program_.append(
            currentBlock_,
            IrInstruction{.opcode = IrOpcode::GeneratorClose, .range = statement.range, .operation = frame.operation});
        endScope();
        return;
    case StatementFrameKind::Block:
    case StatementFrameKind::Switch:
        return;
    }
}

bool SemanticAnalyzer::retainForeachBorrow(const TypedValue& value)
{
    if (!value.temporaryBorrow)
    {
        return false;
    }
    foreachBorrows_.push_back(value);
    return true;
}

void SemanticAnalyzer::resumeForeach(const StatementFrame& frame)
{
    const Statement& statement = *frame.statement;
    loops_.pop_back();
    endScope();
    if (currentBlockReachable() && !currentBlockTerminated())
    {
        emitJump(frame.stepBlock, statement.range);
    }
    setCurrentBlock(frame.stepBlock);
    if (frame.index != kInvalidIrRegister)
    {
        const IrRegister nextIndex = program_.addRegister(ValueType::U64);
        program_.append(currentBlock_,
                        IrInstruction{.opcode = IrOpcode::AddI32Checked,
                                      .range = statement.range,
                                      .result = nextIndex,
                                      .first = frame.index,
                                      .second = frame.one});
        program_.append(
            currentBlock_,
            IrInstruction{
                .opcode = IrOpcode::Move, .range = statement.range, .result = frame.index, .first = nextIndex});
    }
    emitJump(frame.conditionBlock, statement.range);
    setCurrentBlock(frame.endBlock);
    if (frame.cursor != kInvalidIrRegister)
    {
        program_.append(currentBlock_,
                        IrInstruction{.opcode = IrOpcode::ContainerCursorEnd,
                                      .range = statement.range,
                                      .first = frame.cursor,
                                      .containerType = frame.containerType});
        activeCursors_.pop_back();
    }
    if (frame.releaseBorrow)
    {
        releaseBorrow(foreachBorrows_.back());
        foreachBorrows_.pop_back();
    }
    endScope();
}

void SemanticAnalyzer::resumeSwitch()
{
    SwitchFrame& frame = switchFrames_.back();
    if (frame.nextCase != 0 && currentBlockReachable() && !currentBlockTerminated())
    {
        emitJump(frame.endBlock, frame.cases[frame.nextCase - 1].switchCase->range);
    }
    if (frame.nextCase == frame.cases.size())
    {
        setCurrentBlock(frame.endBlock);
        switchFrames_.pop_back();
        endScope();
        return;
    }
    const LoweredSwitchCase next = frame.cases[frame.nextCase++];
    setCurrentBlock(next.body);
    statementFrames_.push_back(StatementFrame{.kind = StatementFrameKind::Switch});
    pushBlock(next.switchCase->body);
}

void SemanticAnalyzer::lowerStatement(const Statement& statement)
{
    const auto first = static_cast<IrRegister>(program_.registerCount());
    const auto frames = statementFrames_.size();
    lowerStatementValue(statement);
    if (statementFrames_.size() == frames)
    {
        endTemporaryValues(first, statement.range);
    }
}

void SemanticAnalyzer::lowerStatementValue(const Statement& statement)
{
    switch (statement.kind)
    {
    case StatementKind::Error:
        return;
    case StatementKind::LocalDeclaration:
        lowerLocalDeclaration(statement);
        return;
    case StatementKind::StructInitialization:
        lowerStructInitialization(statement);
        return;
    case StatementKind::MapInitialization:
        lowerMapInitialization(statement);
        return;
    case StatementKind::ConstDeclaration:
        lowerConstDeclaration(statement);
        return;
    case StatementKind::Assignment:
        lowerAssignment(statement);
        return;
    case StatementKind::Expression:
        lowerExpressionStatement(statement);
        return;
    case StatementKind::Yield:
        lowerYield(statement);
        return;
    case StatementKind::ContextualYield:
        lowerContextualYield(statement);
        return;
    case StatementKind::Return:
        lowerReturn(statement);
        return;
    case StatementKind::If:
        lowerIf(statement);
        return;
    case StatementKind::While:
        lowerWhile(statement);
        return;
    case StatementKind::For:
        lowerFor(statement);
        return;
    case StatementKind::Foreach:
        lowerForeach(statement);
        return;
    case StatementKind::Switch:
        lowerSwitch(statement);
        return;
    case StatementKind::Goto:
        if (labelBlock_ != kInvalidIrBlockId && labelStatement_ && statement.name == labelStatement_->statement->name)
        {
            labelUsed_ = true;
            closeActiveGenerators(statement.range, labelStatement_->statement->range.beginOffset);
            closeActiveCursors(statement.range, labelStatement_->statement->range.beginOffset);
            const auto target = std::find_if(lifetimeScopes_.begin(),
                                             lifetimeScopes_.end(),
                                             [&](const auto& scope)
                                             {
                                                 return scope.body == labelStatement_->body;
                                             });
            if (target == lifetimeScopes_.end())
            {
                error(DiagnosticCode::GotoEntersScope, statement.range, "goto target must be in an outer scope");
                return;
            }
            emitScopeExit(static_cast<std::size_t>(target - lifetimeScopes_.begin()) + 1, statement.range);
            emitJump(labelBlock_, statement.range);
        }
        return;
    case StatementKind::Label:
        if (labelBlock_ != kInvalidIrBlockId && labelStatement_ && &statement == labelStatement_->statement)
        {
            if (currentBlockReachable() && !currentBlockTerminated())
            {
                emitJump(labelBlock_, statement.range);
            }
            setCurrentBlock(labelBlock_);
        }
        return;
    case StatementKind::Break:
    case StatementKind::Continue:
        if (loops_.empty())
        {
            error(DiagnosticCode::LoopControlOutsideLoop,
                  statement.range,
                  "break and continue may only be used inside a loop");
            return;
        }
        emitScopeExit(loops_.back().retainedScopes, statement.range);
        emitJump(statement.kind == StatementKind::Break ? loops_.back().breakTarget : loops_.back().continueTarget,
                 statement.range);
        return;
    }
}

void SemanticAnalyzer::lowerExpressionStatement(const Statement& statement)
{
    if (lowerExpr(statement.firstExpression).operation != kInvalidIrOperationId)
    {
        error(DiagnosticCode::SpawnRequiresLocalHandle,
              statement.range,
              "spawn must initialize an inferred local operation handle");
    }
}

void SemanticAnalyzer::lowerReturn(const Statement& statement)
{
    if (currentReturnType_ == ValueType::Void || currentFunctionKind_ == FunctionKind::Generator)
    {
        if (statement.firstExpression != kInvalidExprId)
        {
            lowerExpr(statement.firstExpression);
            error(DiagnosticCode::UnexpectedReturnValue, statement.range, "void function cannot return a value");
            return;
        }
        closeActiveGenerators(statement.range);
        closeActiveCursors(statement.range);
        emitScopeExit(0, statement.range);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::Return,
                            .range = statement.range,
                        });
        return;
    }

    if (statement.firstExpression == kInvalidExprId)
    {
        error(DiagnosticCode::MissingReturnValue,
              statement.range,
              "function must return a " +
                  typeDisplayName(currentReturnType_,
                                  currentReturnEnumType_,
                                  currentReturnStructType_,
                                  currentReturnArrayType_,
                                  currentReturnContainerType_) +
                  " value");
        return;
    }
    TypedValue value = lowerExpr(statement.firstExpression,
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
    captureUniqueTransfer(value, statement.range);
    closeActiveGenerators(statement.range);
    closeActiveCursors(statement.range);
    emitScopeExit(0, statement.range, value.reg);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::Return,
                        .range = statement.range,
                        .first = value.reg,
                    });
    return;
}

void SemanticAnalyzer::lowerLocalDeclaration(const Statement& statement)
{
    if (statement.declaredType == kInvalidTypeSyntaxId && statement.firstExpression != kInvalidExprId &&
        (ast_.expr(statement.firstExpression).kind == ExprKind::Spawn ||
         contextualCall(ast_.expr(statement.firstExpression), "spawn")))
    {
        const auto value = lowerExpr(statement.firstExpression);
        if (value.operation == kInvalidIrOperationId)
        {
            return;
        }
        if (statement.name == "_")
        {
            error(DiagnosticCode::OperationHandleDiscardForbidden,
                  statement.range,
                  "a spawned operation cannot be discarded");
            return;
        }
        auto* symbol =
            declareSymbol(statement.name, statement.nameRange, ValueType::Invalid, kInvalidIrRegister, false);
        if (symbol)
        {
            symbol->operation = value.operation;
            symbol->immutable = true;
        }
        return;
    }
    ValueType declaredType = typeFromSyntax(statement.declaredType);
    const IrEnumId declaredEnumType = enumFromSyntax(statement.declaredType);
    const IrStructId declaredStructType = structFromSyntax(statement.declaredType);
    const IrArrayId declaredArrayType = arrayFromSyntax(statement.declaredType);
    const IrContainerId declaredContainerType = containerFromSyntax(statement.declaredType);
    IrReferenceId declaredReferenceType = referenceFromSyntax(statement.declaredType);
    const bool inferredReference = statement.declaredType == kInvalidTypeSyntaxId &&
                                   statement.firstExpression != kInvalidExprId &&
                                   ast_.expr(statement.firstExpression).kind == ExprKind::Borrow;
    if (declaredType == ValueType::Invalid && !inferredReference)
    {
        error(DiagnosticCode::InvalidDeclaredType, statement.nameRange, "local variable type is unknown or invalid");
    }

    TypedValue initializer = lowerExpr(statement.firstExpression,
                                       declaredType,
                                       declaredEnumType,
                                       declaredStructType,
                                       declaredArrayType,
                                       declaredContainerType,
                                       declaredReferenceType);
    if (inferredReference && initializer.type == ValueType::Reference)
    {
        declaredType = ValueType::Reference;
        declaredReferenceType = initializer.referenceType;
    }
    if (declaredType == ValueType::Reference && ast_.expr(statement.firstExpression).kind != ExprKind::Borrow)
    {
        error(DiagnosticCode::InvalidLocalReferenceInitializer,
              statement.range,
              "a local reference must be initialized directly with ref(...) or const ref(...)");
        releaseBorrow(initializer);
        return;
    }
    if (declaredType != ValueType::Invalid)
    {
        convertImplicitInPlace(initializer,
                               declaredType,
                               statement.range,
                               declaredEnumType,
                               declaredStructType,
                               declaredArrayType,
                               declaredContainerType,
                               declaredReferenceType);
    }
    if (declaredType == ValueType::Invalid || initializer.type == ValueType::Invalid)
    {
        releaseBorrow(initializer);
        return;
    }

    if (statement.name == "_")
    {
        releaseBorrow(initializer);
        return;
    }

    const IrRegister variable = program_.addRegister(declaredType,
                                                     declaredStructType,
                                                     declaredArrayType,
                                                     declaredContainerType,
                                                     declaredReferenceType,
                                                     declaredEnumType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::Move,
                        .range = statement.range,
                        .result = variable,
                        .first = initializer.reg,
                    });
    Symbol* declared = declareSymbol(statement.name,
                                     statement.nameRange,
                                     declaredType,
                                     variable,
                                     false,
                                     declaredEnumType,
                                     declaredStructType,
                                     declaredArrayType,
                                     declaredContainerType,
                                     declaredReferenceType);
    if (declared != nullptr && declaredType == ValueType::Reference)
    {
        declared->borrowedSymbol = initializer.borrowedSymbol;
        declared->borrowedGlobal = initializer.borrowedGlobal;
        declared->borrowedPath = initializer.borrowedPath;
        declared->borrowRange = initializer.borrowRange;
        initializer.temporaryBorrow = false;
    }
    else
    {
        releaseBorrow(initializer);
    }
}

void SemanticAnalyzer::lowerStructInitialization(const Statement& statement)
{
    TypedValue value = lowerStructInitializerValue(
        statement.declaredType, statement.nameRange, statement.range, statement.firstStructInitItem);
    if (value.type == ValueType::Invalid || statement.name == "_")
    {
        return;
    }

    const IrRegister variable = program_.addRegister(ValueType::Struct, value.structType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::Move,
                        .range = statement.range,
                        .result = variable,
                        .first = value.reg,
                    });
    declareSymbol(
        statement.name, statement.nameRange, ValueType::Struct, variable, false, kInvalidIrEnumId, value.structType);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerStructInitializerValue(TypeSyntaxId declaredType,
                                                                           SourceRange nameRange,
                                                                           SourceRange range,
                                                                           StructInitItemId firstItem)
{
    const IrStructId structType = structFromSyntax(declaredType);
    if (structType >= structs_.size())
    {
        error(DiagnosticCode::StructInitializerRequiresStruct,
              nameRange,
              "struct initializer requires a declared struct type");
        return {};
    }
    StructSymbol& structure = structs_[structType];
    structure.used = true;
    if (runtime::opaqueLibraryStruct(structure.libraryKind))
    {
        error(DiagnosticCode::StructInitializerRequiresStruct,
              nameRange,
              "this library value requires its library constructor");
        return {};
    }
    if (structure.hostObject.kind != interop::HostObjectKind::None)
    {
        error(DiagnosticCode::HostObjectRequiresProviderConstruction,
              nameRange,
              "opaque host objects must be created by their registered host provider");
        return {};
    }

    // A nested initializer can re-enter lowering, so each call owns its scratch.
    constexpr std::size_t kInlineFields = 8;
    const std::size_t fieldCount = structure.fields.size();
    const bool fitsInline = fieldCount <= kInlineFields;
    std::array<ExprId, kInlineFields> inlineValues;
    const auto wideValues = fitsInline ? nullptr : std::make_unique_for_overwrite<ExprId[]>(fieldCount);
    const std::span explicitValues(fitsInline ? inlineValues.data() : wideValues.get(), fieldCount);
    std::ranges::fill(explicitValues, kInvalidExprId);

    bool useDefaults = false;
    bool valid = true;
    for (StructInitItemId itemId = firstItem; itemId != kInvalidStructInitItemId;
         itemId = ast_.structInitItem(itemId).next)
    {
        const StructInitItem& item = ast_.structInitItem(itemId);
        if (item.useDefaults)
        {
            if (useDefaults)
            {
                error(DiagnosticCode::DuplicateStructInitializerDefault,
                      item.range,
                      "default may appear at most once in a struct initializer");
                valid = false;
            }
            useDefaults = true;
            continue;
        }

        const auto fieldIndex = structure.findFieldIndex(item.name);
        if (!fieldIndex)
        {
            error(DiagnosticCode::UnknownDataMember,
                  item.nameRange,
                  "struct type '" + std::string(structure.name) + "' has no field named '" + std::string(item.name) +
                      "'");
            valid = false;
            continue;
        }
        if (editorIndex_)
        {
            editorIndex_->use(item.nameRange, structure.fields[*fieldIndex].nameRange);
        }
        if (explicitValues[*fieldIndex] != kInvalidExprId)
        {
            error(DiagnosticCode::DuplicateStructFieldInitializer,
                  item.nameRange,
                  "duplicate initializer for struct field '" + std::string(item.name) + "'");
            valid = false;
            continue;
        }
        explicitValues[*fieldIndex] = item.value;
    }

    std::array<IrRegister, kInlineFields> inlineRegisters;
    const auto wideRegisters = fitsInline ? nullptr : std::make_unique_for_overwrite<IrRegister[]>(fieldCount);
    const std::span fieldRegisters(fitsInline ? inlineRegisters.data() : wideRegisters.get(), fieldCount);
    for (std::size_t index = 0; index < fieldCount; ++index)
    {
        const StructFieldSymbol& field = structure.fields[index];
        ExprId valueExpression = explicitValues[index];
        if (valueExpression == kInvalidExprId && useDefaults)
        {
            valueExpression = field.defaultValue;
        }
        if (valueExpression == kInvalidExprId)
        {
            error(DiagnosticCode::MissingRequiredStructField,
                  nameRange,
                  "missing required struct field '" + std::string(field.name) + "'");
            valid = false;
            continue;
        }
        TypedValue value = lowerExpr(
            valueExpression, field.type, field.enumType, field.structType, field.arrayType, field.containerType);
        convertImplicitInPlace(value,
                               field.type,
                               ast_.expr(valueExpression).range,
                               field.enumType,
                               field.structType,
                               field.arrayType,
                               field.containerType);
        if (value.type == ValueType::Invalid)
        {
            valid = false;
            continue;
        }
        fieldRegisters[index] = value.reg;
    }
    if (!valid)
    {
        return {};
    }

    const std::uint32_t argumentOffset = program_.appendCallArguments(fieldRegisters);
    const IrRegister value = program_.addRegister(ValueType::Struct, structType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::MakeStruct,
                        .range = range,
                        .result = value,
                        .structType = structType,
                        .argumentOffset = argumentOffset,
                        .argumentCount = static_cast<std::uint32_t>(fieldRegisters.size()),
                    });
    return TypedValue{
        .reg = value,
        .type = ValueType::Struct,
        .structType = structType,
    };
}

void SemanticAnalyzer::lowerMapInitialization(const Statement& statement)
{
    TypedValue value = lowerMapInitializerValue(
        statement.declaredType, statement.nameRange, statement.range, statement.firstMapInitItem);
    if (value.type == ValueType::Invalid || statement.name == "_")
    {
        return;
    }

    const IrRegister variable =
        program_.addRegister(ValueType::Container, kInvalidIrStructId, kInvalidIrArrayId, value.containerType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::Move,
                        .range = statement.range,
                        .result = variable,
                        .first = value.reg,
                    });
    declareSymbol(statement.name,
                  statement.nameRange,
                  ValueType::Container,
                  variable,
                  false,
                  kInvalidIrEnumId,
                  kInvalidIrStructId,
                  kInvalidIrArrayId,
                  value.containerType);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerMapInitializerValue(TypeSyntaxId declaredType,
                                                                        SourceRange nameRange,
                                                                        SourceRange range,
                                                                        MapInitItemId firstItem)
{
    const IrContainerId containerType = containerFromSyntax(declaredType);
    if (containerType >= program_.containerTypeCount() ||
        !isMapContainerKind(program_.containerType(containerType).kind))
    {
        if (!diagnostics_.hasErrors())
        {
            error(DiagnosticCode::InternalFailure, nameRange, "map initializer requires a valid map type");
        }
        return {};
    }
    // Nested expressions can grow the type table while their operands are lowered.
    const IrContainerType map = program_.containerType(containerType);
    std::vector<IrRegister> entries;
    for (MapInitItemId itemId = firstItem; itemId != kInvalidMapInitItemId; itemId = ast_.mapInitItem(itemId).next)
    {
        const MapInitItem& item = ast_.mapInitItem(itemId);
        TypedValue key = lowerExpr(
            item.key, map.key.type, map.key.enumType, map.key.structType, map.key.arrayType, map.key.containerType);
        convertImplicitInPlace(key,
                               map.key.type,
                               ast_.expr(item.key).range,
                               map.key.enumType,
                               map.key.structType,
                               map.key.arrayType,
                               map.key.containerType);
        captureValue(key, ast_.expr(item.key).range);
        TypedValue value = lowerExpr(item.value,
                                     map.value.type,
                                     map.value.enumType,
                                     map.value.structType,
                                     map.value.arrayType,
                                     map.value.containerType);
        convertImplicitInPlace(value,
                               map.value.type,
                               ast_.expr(item.value).range,
                               map.value.enumType,
                               map.value.structType,
                               map.value.arrayType,
                               map.value.containerType);
        if (key.type == ValueType::Invalid || value.type == ValueType::Invalid)
        {
            return {};
        }
        captureValue(value, ast_.expr(item.value).range);
        entries.push_back(key.reg);
        entries.push_back(value.reg);
    }

    const std::uint32_t argumentOffset = program_.appendCallArguments(entries);
    const IrRegister value =
        program_.addRegister(ValueType::Container, kInvalidIrStructId, kInvalidIrArrayId, containerType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::MakeContainer,
                        .range = range,
                        .result = value,
                        .containerType = containerType,
                        .argumentOffset = argumentOffset,
                        .argumentCount = static_cast<std::uint32_t>(entries.size()),
                    });
    return TypedValue{
        .reg = value,
        .type = ValueType::Container,
        .containerType = containerType,
    };
}

void SemanticAnalyzer::lowerConstDeclaration(const Statement& statement)
{
    const ValueType declaredType = typeFromSyntax(statement.declaredType);
    const IrEnumId declaredEnumType = enumFromSyntax(statement.declaredType);
    const IrStructId declaredStructType = structFromSyntax(statement.declaredType);
    const IrArrayId declaredArrayType = arrayFromSyntax(statement.declaredType);
    const IrContainerId declaredContainerType = containerFromSyntax(statement.declaredType);
    if (declaredType == ValueType::Reference)
    {
        error(DiagnosticCode::ReferenceStorageRequiresMutableLocal,
              statement.nameRange,
              "references may be stored only in mutable local temporaries");
        return;
    }
    if (declaredType == ValueType::Invalid)
    {
        error(DiagnosticCode::InvalidDeclaredType, statement.nameRange, "constant declaration has an invalid type");
    }

    TypedValue initializer = lowerExpr(statement.firstExpression,
                                       declaredType,
                                       declaredEnumType,
                                       declaredStructType,
                                       declaredArrayType,
                                       declaredContainerType);
    if (declaredType != ValueType::Invalid)
    {
        convertImplicitInPlace(initializer,
                               declaredType,
                               statement.range,
                               declaredEnumType,
                               declaredStructType,
                               declaredArrayType,
                               declaredContainerType);
    }
    if (declaredType == ValueType::Invalid || initializer.type == ValueType::Invalid)
    {
        return;
    }
    if ((isSignedIntegerType(declaredType) && !initializer.constantSigned) ||
        (isUnsignedIntegerType(declaredType) && !initializer.constantUnsigned) ||
        (isFloatingType(declaredType) && !initializer.constantFloat) ||
        (declaredType == ValueType::Char && !initializer.constantChar) ||
        (declaredType == ValueType::String && !initializer.constantString) ||
        (declaredType == ValueType::Bool && !initializer.constantBool) || declaredType == ValueType::Struct ||
        declaredType == ValueType::FixedArray || declaredType == ValueType::DynamicArray ||
        declaredType == ValueType::Container)
    {
        error(DiagnosticCode::ConstInitializerNotConstant,
              statement.range,
              "const initializer must be a compile-time constant expression");
        return;
    }
    if (statement.name == "_")
    {
        return;
    }

    const IrRegister constantRegister = program_.addRegister(declaredType,
                                                             declaredStructType,
                                                             declaredArrayType,
                                                             declaredContainerType,
                                                             kInvalidIrReferenceId,
                                                             declaredEnumType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::Move,
                        .range = statement.range,
                        .result = constantRegister,
                        .first = initializer.reg,
                    });
    Symbol* symbol = declareSymbol(statement.name,
                                   statement.nameRange,
                                   declaredType,
                                   constantRegister,
                                   false,
                                   declaredEnumType,
                                   declaredStructType,
                                   declaredArrayType,
                                   declaredContainerType);
    if (symbol != nullptr)
    {
        symbol->constantI32 = initializer.constantI32;
        symbol->constantSigned = initializer.constantSigned;
        symbol->constantUnsigned = initializer.constantUnsigned;
        symbol->constantFloat = initializer.constantFloat;
        symbol->constantChar = initializer.constantChar;
        symbol->constantString = initializer.constantString;
        symbol->constantBool = initializer.constantBool;
        symbol->immutable = true;
    }
}

void SemanticAnalyzer::lowerAssignment(const Statement& statement)
{
    const Expr& target = ast_.expr(statement.firstExpression);
    if (target.kind == ExprKind::Member || target.kind == ExprKind::Index)
    {
        bool indexedProjection = false;
        if (storageMetadata(statement.firstExpression, &indexedProjection) && indexedProjection &&
            !isDirectArrayIndex(target))
        {
            lowerProjectedAssignment(statement, target);
            return;
        }
    }
    if (target.kind == ExprKind::Index)
    {
        const Expr& owner = ast_.expr(target.first);
        Symbol* indexedSymbol = owner.kind == ExprKind::Name ? findSymbol(owner.text, &owner.range) : nullptr;
        GlobalSymbol* indexedGlobal =
            owner.kind == ExprKind::Name && indexedSymbol == nullptr ? findGlobal(owner.text, &owner.range) : nullptr;
        if (owner.kind == ExprKind::Member)
        {
            const Expr& moduleOwner = ast_.expr(owner.first);
            const ModuleId module = moduleOwner.kind == ExprKind::Name
                                        ? findIncludedModule(moduleOwner.text, &moduleOwner.range)
                                        : kInvalidModuleId;
            if (module != kInvalidModuleId)
            {
                indexedGlobal = findGlobal(module, owner.text, true, &owner.range);
            }
        }
        const IrContainerId containerType =
            indexedSymbol != nullptr
                ? indexedSymbol->containerType
                : (indexedGlobal != nullptr ? indexedGlobal->containerType : kInvalidIrContainerId);
        IrContainerId effectiveContainerType = containerType;
        if (indexedSymbol != nullptr && indexedSymbol->type == ValueType::Reference &&
            indexedSymbol->referenceType < program_.referenceTypeCount())
        {
            effectiveContainerType = program_.referenceType(indexedSymbol->referenceType).target.containerType;
        }
        if (effectiveContainerType != kInvalidIrContainerId)
        {
            lowerMapElementAssignment(statement, target);
        }
        else
        {
            lowerArrayElementAssignment(statement, target);
        }
        return;
    }
    if (target.kind == ExprKind::Member)
    {
        const Expr& owner = ast_.expr(target.first);
        if (owner.kind == ExprKind::Name)
        {
            const ModuleId module = findIncludedModule(owner.text, &owner.range);
            if (module != kInvalidModuleId)
            {
                lowerModuleGlobalAssignment(statement, target, module);
                return;
            }
        }
        lowerStructFieldAssignment(statement, target);
        return;
    }
    if (target.kind != ExprKind::Name)
    {
        error(DiagnosticCode::InvalidAssignmentTarget,
              target.range,
              "the assignment target must be a named local variable");
        lowerExpr(statement.secondExpression);
        return;
    }

    if (target.text == "_")
    {
        if (statement.operation != TokenKind::Equal)
        {
            error(DiagnosticCode::DiscardNotReadable, target.range, "discard '_' is not readable");
        }
        lowerExpr(statement.secondExpression);
        return;
    }

    Symbol* symbol = findSymbol(target.text, &target.range);
    GlobalSymbol* global = symbol == nullptr ? findGlobal(target.text, &target.range) : nullptr;
    if (symbol == nullptr && global == nullptr)
    {
        error(DiagnosticCode::UnknownName, target.range, "unknown variable '" + std::string(target.text) + "'");
        return;
    }
    if (symbol != nullptr)
    {
        symbol->used = true;
    }
    else
    {
        global->used = true;
    }

    if ((symbol != nullptr && symbol->immutable) || (global != nullptr && global->immutable))
    {
        error(DiagnosticCode::AssignmentToConstant,
              target.range,
              "cannot assign to constant '" + std::string(target.text) + "'");
        return;
    }

    const bool referenceTarget = symbol != nullptr && symbol->type == ValueType::Reference;
    IrTypeMetadata referencedType;
    if (referenceTarget)
    {
        if (symbol->referenceType >= program_.referenceTypeCount())
        {
            error(DiagnosticCode::InternalFailure, target.range, "reference assignment has invalid target metadata");
            return;
        }
        const IrReferenceType& reference = program_.referenceType(symbol->referenceType);
        if (reference.readOnly)
        {
            error(DiagnosticCode::AssignmentThroughConstReference,
                  target.range,
                  "cannot assign through a const ref binding");
            return;
        }
        referencedType = reference.target;
    }
    else if (symbol != nullptr)
    {
        if (!checkDirectMutation(*symbol, target.range))
        {
            return;
        }
    }
    else if (!checkDirectMutation(*global, target.range))
    {
        return;
    }

    if (symbol && symbol->type == ValueType::String && statement.operation == TokenKind::Equal)
    {
        const Expr& source = ast_.expr(statement.secondExpression);
        if (source.kind == ExprKind::StringLiteral)
        {
            if (const auto value = stringLiteralValue(source))
            {
                loadStringConstant(symbol->reg, value->view(), source.range);
                if (editorIndex_)
                {
                    editorIndex_->expression(statement.secondExpression, {.type = ValueType::String});
                }
            }
            return;
        }
    }

    const ValueType targetType =
        referenceTarget ? referencedType.type : (symbol != nullptr ? symbol->type : global->type);
    const IrEnumId targetEnumType =
        referenceTarget ? referencedType.enumType : (symbol != nullptr ? symbol->enumType : global->enumType);
    const IrStructId targetStructType =
        referenceTarget ? referencedType.structType : (symbol != nullptr ? symbol->structType : global->structType);
    const IrArrayId targetArrayType =
        referenceTarget ? referencedType.arrayType : (symbol != nullptr ? symbol->arrayType : global->arrayType);
    const IrContainerId targetContainerType = referenceTarget
                                                  ? referencedType.containerType
                                                  : (symbol != nullptr ? symbol->containerType : global->containerType);
    const bool shiftAssignment = isShiftAssignmentOperation(statement.operation);
    const IrRegister destination =
        symbol && statement.operation == TokenKind::Equal && targetEnumType == kInvalidIrEnumId &&
                (isIntegerType(symbol->type) || isFloatingType(symbol->type) || symbol->type == ValueType::Bool)
            ? symbol->reg
            : kInvalidIrRegister;
    TypedValue right = shiftAssignment ? lowerExpr(statement.secondExpression)
                                       : lowerExpr(statement.secondExpression,
                                                   targetType,
                                                   targetEnumType,
                                                   targetStructType,
                                                   targetArrayType,
                                                   targetContainerType,
                                                   kInvalidIrReferenceId,
                                                   destination);
    if (shiftAssignment)
    {
        dereferenceInPlace(right, ast_.expr(statement.secondExpression).range);
    }
    else
    {
        convertImplicitInPlace(
            right, targetType, statement.range, targetEnumType, targetStructType, targetArrayType, targetContainerType);
    }
    if (right.type == ValueType::Invalid)
    {
        return;
    }

    if (statement.operation == TokenKind::Equal)
    {
        if (right.reg == destination && destination != kInvalidIrRegister)
        {
            return;
        }
        if (referenceTarget)
        {
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::StoreReference,
                                .range = statement.range,
                                .first = symbol->reg,
                                .second = right.reg,
                                .referenceType = symbol->referenceType,
                            });
        }
        else if (symbol != nullptr)
        {
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::Move,
                                .range = statement.range,
                                .result = symbol->reg,
                                .first = right.reg,
                            });
        }
        else
        {
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::StoreGlobal,
                                .range = statement.range,
                                .first = right.reg,
                                .global = global->irGlobal,
                            });
        }
        return;
    }

    if (!validateIntegerDivisor(statement.operation, right, statement.range))
    {
        return;
    }

    if (shiftAssignment && !validateShiftOperands(targetType, targetEnumType, right, statement.range))
    {
        return;
    }

    if (targetEnumType != kInvalidIrEnumId)
    {
        const bool bitwiseAssignment = statement.operation == TokenKind::AmpersandEqual ||
                                       statement.operation == TokenKind::PipeEqual ||
                                       statement.operation == TokenKind::CaretEqual;
        if (!enums_[targetEnumType].isFlags || !bitwiseAssignment)
        {
            error(enums_[targetEnumType].isFlags ? DiagnosticCode::InvalidFlagsCompoundAssignment
                                                 : DiagnosticCode::OrdinaryEnumCompoundAssignmentForbidden,
                  statement.range,
                  enums_[targetEnumType].isFlags ? "flags enums support only bitwise compound assignment"
                                                 : "compound assignment is not allowed for ordinary enums");
            return;
        }
    }

    if (!isIntegerType(targetType) && !isFloatingType(targetType) && targetType != ValueType::String)
    {
        error(DiagnosticCode::InvalidCompoundAssignment,
              statement.range,
              "compound assignment is not valid for this type");
        return;
    }

    IrOpcode opcode;
    if (targetType == ValueType::String)
    {
        if (statement.operation != TokenKind::PlusEqual)
        {
            error(DiagnosticCode::InvalidStringCompoundAssignment,
                  statement.range,
                  "only += is valid as a compound assignment for string");
            return;
        }
        opcode = IrOpcode::ConcatString;
    }
    else if (isFloatingType(targetType))
    {
        switch (statement.operation)
        {
        case TokenKind::PlusEqual:
            opcode = IrOpcode::AddFloat;
            break;
        case TokenKind::MinusEqual:
            opcode = IrOpcode::SubtractFloat;
            break;
        case TokenKind::StarEqual:
            opcode = IrOpcode::MultiplyFloat;
            break;
        case TokenKind::SlashEqual:
            opcode = IrOpcode::DivideFloat;
            break;
        default:
            error(DiagnosticCode::InvalidFloatingCompoundAssignment,
                  statement.range,
                  "this compound assignment is not valid for floating operands");
            return;
        }
    }
    else
    {
        switch (statement.operation)
        {
        case TokenKind::PlusEqual:
            opcode = IrOpcode::AddI32Checked;
            break;
        case TokenKind::MinusEqual:
            opcode = IrOpcode::SubtractI32Checked;
            break;
        case TokenKind::StarEqual:
            opcode = IrOpcode::MultiplyI32Checked;
            break;
        case TokenKind::SlashEqual:
            opcode = IrOpcode::DivideI32Checked;
            break;
        case TokenKind::PercentEqual:
            opcode = IrOpcode::RemainderI32Checked;
            break;
        case TokenKind::AmpersandEqual:
            opcode = IrOpcode::BitwiseAndI32;
            break;
        case TokenKind::PipeEqual:
            opcode = IrOpcode::BitwiseOrI32;
            break;
        case TokenKind::CaretEqual:
            opcode = IrOpcode::BitwiseXorI32;
            break;
        case TokenKind::ShiftLeftEqual:
            opcode = IrOpcode::ShiftLeftChecked;
            break;
        case TokenKind::ShiftRightEqual:
            opcode = IrOpcode::ShiftRightChecked;
            break;
        default:
            error(DiagnosticCode::InvalidCompoundAssignment,
                  statement.range,
                  "this compound assignment is not valid for integer operands");
            return;
        }
    }

    IrRegister currentValue = referenceTarget ? dereference(
                                                    TypedValue{
                                                        .reg = symbol->reg,
                                                        .type = ValueType::Reference,
                                                        .referenceType = symbol->referenceType,
                                                    },
                                                    target.range)
                                                    .reg
                                              : (symbol != nullptr ? symbol->reg
                                                                   : program_.addRegister(targetType,
                                                                                          targetStructType,
                                                                                          targetArrayType,
                                                                                          targetContainerType,
                                                                                          kInvalidIrReferenceId,
                                                                                          targetEnumType));
    if (global != nullptr)
    {
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::LoadGlobal,
                            .range = target.range,
                            .result = currentValue,
                            .global = global->irGlobal,
                        });
    }
    const IrRegister result = program_.addRegister(
        targetType, targetStructType, targetArrayType, targetContainerType, kInvalidIrReferenceId, targetEnumType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = opcode,
                        .range = statement.range,
                        .result = result,
                        .first = currentValue,
                        .second = right.reg,
                    });
    if (referenceTarget)
    {
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::StoreReference,
                            .range = statement.range,
                            .first = symbol->reg,
                            .second = result,
                            .referenceType = symbol->referenceType,
                        });
    }
    else if (symbol != nullptr)
    {
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::Move,
                            .range = statement.range,
                            .result = symbol->reg,
                            .first = result,
                        });
    }
    else
    {
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::StoreGlobal,
                            .range = statement.range,
                            .first = result,
                            .global = global->irGlobal,
                        });
    }
}

void SemanticAnalyzer::lowerModuleGlobalAssignment(
    const Statement& statement, const Expr& target, ModuleId module, TypedValue* result, bool returnPrior)
{
    GlobalSymbol* global = findGlobal(module, target.text, true, &target.range);
    if (global == nullptr)
    {
        error(DiagnosticCode::InaccessibleModuleSymbol,
              target.range,
              "included module has no externally visible variable named '" + std::string(target.text) + "'");
        if (statement.secondExpression != kInvalidExprId)
        {
            lowerExpr(statement.secondExpression);
        }
        return;
    }
    global->used = true;
    if (global->immutable)
    {
        error(DiagnosticCode::AssignmentToConstant,
              target.range,
              "cannot assign to constant '" + std::string(target.text) + "'");
        return;
    }
    if (!checkDirectMutation(*global, target.range))
    {
        return;
    }

    const ValueType targetType = global->type;
    if (statement.secondExpression == kInvalidExprId && global->enumType != kInvalidIrEnumId)
    {
        error(DiagnosticCode::EnumIncrementForbidden,
              statement.range,
              "increment and decrement are not allowed for enum values");
        return;
    }

    TypedValue right;
    if (statement.secondExpression == kInvalidExprId)
    {
        if (isSignedIntegerType(targetType))
        {
            right = emitSignedInteger(1, targetType, statement.range);
        }
        else if (isUnsignedIntegerType(targetType))
        {
            right = emitUnsignedInteger(1, targetType, statement.range);
        }
        else if (isFloatingType(targetType))
        {
            right = emitFloat(1.0, targetType, statement.range);
        }
        else
        {
            error(DiagnosticCode::IncrementRequiresNumeric,
                  statement.range,
                  "increment and decrement require a numeric lvalue");
            return;
        }
    }
    else
    {
        if (isShiftAssignmentOperation(statement.operation))
        {
            right = lowerExpr(statement.secondExpression);
            dereferenceInPlace(right, ast_.expr(statement.secondExpression).range);
        }
        else
        {
            right = lowerExpr(statement.secondExpression,
                              targetType,
                              global->enumType,
                              global->structType,
                              global->arrayType,
                              global->containerType);
            convertImplicitInPlace(right,
                                   targetType,
                                   statement.range,
                                   global->enumType,
                                   global->structType,
                                   global->arrayType,
                                   global->containerType);
        }
        if (right.type == ValueType::Invalid)
        {
            return;
        }
    }

    if (statement.operation == TokenKind::Equal)
    {
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::StoreGlobal,
                            .range = statement.range,
                            .first = right.reg,
                            .global = global->irGlobal,
                        });
        if (result != nullptr)
        {
            *result = right;
        }
        return;
    }

    if (!validateIntegerDivisor(statement.operation, right, statement.range))
    {
        return;
    }

    if (isShiftAssignmentOperation(statement.operation) &&
        !validateShiftOperands(targetType, global->enumType, right, statement.range))
    {
        return;
    }

    if (global->enumType != kInvalidIrEnumId)
    {
        const bool bitwiseAssignment = statement.operation == TokenKind::AmpersandEqual ||
                                       statement.operation == TokenKind::PipeEqual ||
                                       statement.operation == TokenKind::CaretEqual;
        if (!enums_[global->enumType].isFlags || !bitwiseAssignment)
        {
            error(enums_[global->enumType].isFlags ? DiagnosticCode::InvalidFlagsCompoundAssignment
                                                   : DiagnosticCode::OrdinaryEnumCompoundAssignmentForbidden,
                  statement.range,
                  enums_[global->enumType].isFlags ? "flags enums support only bitwise compound assignment"
                                                   : "compound assignment is not allowed for ordinary enums");
            return;
        }
    }

    IrOpcode opcode;
    if (targetType == ValueType::String)
    {
        if (statement.operation != TokenKind::PlusEqual)
        {
            error(DiagnosticCode::InvalidStringCompoundAssignment,
                  statement.range,
                  "only += is valid as a compound assignment for string");
            return;
        }
        opcode = IrOpcode::ConcatString;
    }
    else if (isFloatingType(targetType))
    {
        switch (statement.operation)
        {
        case TokenKind::PlusEqual:
            opcode = IrOpcode::AddFloat;
            break;
        case TokenKind::MinusEqual:
            opcode = IrOpcode::SubtractFloat;
            break;
        case TokenKind::StarEqual:
            opcode = IrOpcode::MultiplyFloat;
            break;
        case TokenKind::SlashEqual:
            opcode = IrOpcode::DivideFloat;
            break;
        default:
            error(DiagnosticCode::InvalidFloatingCompoundAssignment,
                  statement.range,
                  "this compound assignment is not valid for floating operands");
            return;
        }
    }
    else if (isIntegerType(targetType))
    {
        switch (statement.operation)
        {
        case TokenKind::PlusEqual:
            opcode = IrOpcode::AddI32Checked;
            break;
        case TokenKind::MinusEqual:
            opcode = IrOpcode::SubtractI32Checked;
            break;
        case TokenKind::StarEqual:
            opcode = IrOpcode::MultiplyI32Checked;
            break;
        case TokenKind::SlashEqual:
            opcode = IrOpcode::DivideI32Checked;
            break;
        case TokenKind::PercentEqual:
            opcode = IrOpcode::RemainderI32Checked;
            break;
        case TokenKind::AmpersandEqual:
            opcode = IrOpcode::BitwiseAndI32;
            break;
        case TokenKind::PipeEqual:
            opcode = IrOpcode::BitwiseOrI32;
            break;
        case TokenKind::CaretEqual:
            opcode = IrOpcode::BitwiseXorI32;
            break;
        case TokenKind::ShiftLeftEqual:
            opcode = IrOpcode::ShiftLeftChecked;
            break;
        case TokenKind::ShiftRightEqual:
            opcode = IrOpcode::ShiftRightChecked;
            break;
        default:
            error(DiagnosticCode::InvalidCompoundAssignment,
                  statement.range,
                  "this compound assignment is not valid for integer operands");
            return;
        }
    }
    else
    {
        error(DiagnosticCode::InvalidCompoundAssignment,
              statement.range,
              "compound assignment is not valid for this type");
        return;
    }

    const IrRegister currentValue = program_.addRegister(targetType,
                                                         global->structType,
                                                         global->arrayType,
                                                         global->containerType,
                                                         global->referenceType,
                                                         global->enumType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::LoadGlobal,
                        .range = target.range,
                        .result = currentValue,
                        .global = global->irGlobal,
                    });
    const IrRegister updated = program_.addRegister(targetType,
                                                    global->structType,
                                                    global->arrayType,
                                                    global->containerType,
                                                    global->referenceType,
                                                    global->enumType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = opcode,
                        .range = statement.range,
                        .result = updated,
                        .first = currentValue,
                        .second = right.reg,
                    });
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::StoreGlobal,
                        .range = statement.range,
                        .first = updated,
                        .global = global->irGlobal,
                    });
    if (result != nullptr)
    {
        *result = TypedValue{
            .reg = returnPrior ? currentValue : updated,
            .type = targetType,
            .enumType = global->enumType,
            .structType = global->structType,
            .arrayType = global->arrayType,
            .containerType = global->containerType,
        };
    }
}

void SemanticAnalyzer::lowerStructFieldAssignment(const Statement& statement,
                                                  const Expr& target,
                                                  TypedValue* result,
                                                  bool returnPrior)
{
    std::vector<const Expr*> members;
    const Expr* current = &target;
    while (current->kind == ExprKind::Member)
    {
        members.push_back(current);
        current = &ast_.expr(current->first);
    }
    if (current->kind != ExprKind::Name)
    {
        error(DiagnosticCode::RootedStorageRequired,
              target.range,
              "struct field assignment must be rooted in a named variable");
        if (statement.secondExpression != kInvalidExprId)
        {
            lowerExpr(statement.secondExpression);
        }
        return;
    }
    std::reverse(members.begin(), members.end());

    Symbol* symbol = findSymbol(current->text, &current->range);
    GlobalSymbol* global = symbol == nullptr ? findGlobal(current->text, &current->range) : nullptr;
    if (symbol == nullptr && global == nullptr && !members.empty())
    {
        const ModuleId module = findIncludedModule(current->text, &current->range);
        if (module != kInvalidModuleId)
        {
            global = findGlobal(module, members.front()->text, true, &members.front()->range);
            if (global == nullptr)
            {
                error(DiagnosticCode::InaccessibleModuleSymbol,
                      members.front()->range,
                      "included module has no externally visible variable named '" +
                          std::string(members.front()->text) + "'");
                return;
            }
            members.erase(members.begin());
        }
    }
    if (symbol == nullptr && global == nullptr)
    {
        error(DiagnosticCode::UnknownName, current->range, "unknown variable '" + std::string(current->text) + "'");
        return;
    }
    if (members.empty())
    {
        error(DiagnosticCode::InvalidModuleFieldAssignment,
              target.range,
              "struct field assignment requires a field after the module variable");
        return;
    }
    if ((symbol != nullptr && symbol->immutable) || (global != nullptr && global->immutable))
    {
        error(DiagnosticCode::AssignmentToConstant,
              current->range,
              "cannot assign through constant '" + std::string(current->text) + "'");
        return;
    }
    if (symbol != nullptr)
    {
        symbol->used = true;
    }
    else
    {
        global->used = true;
    }

    const bool referenceTarget = symbol != nullptr && symbol->type == ValueType::Reference;
    IrTypeMetadata referencedType;
    if (referenceTarget)
    {
        if (symbol->referenceType >= program_.referenceTypeCount())
        {
            error(DiagnosticCode::InternalFailure,
                  current->range,
                  "reference field assignment has invalid target metadata");
            return;
        }
        const IrReferenceType& reference = program_.referenceType(symbol->referenceType);
        if (reference.readOnly)
        {
            error(DiagnosticCode::AssignmentThroughConstReference,
                  current->range,
                  "cannot assign through a const ref binding");
            return;
        }
        referencedType = reference.target;
    }
    else if (symbol != nullptr)
    {
        if (!checkDirectMutation(*symbol, current->range))
        {
            return;
        }
    }
    else if (!checkDirectMutation(*global, current->range))
    {
        return;
    }

    IrStructId currentStruct =
        referenceTarget ? referencedType.structType : (symbol != nullptr ? symbol->structType : global->structType);
    if (currentStruct >= structs_.size())
    {
        error(
            DiagnosticCode::MemberAccessRequiresStruct, current->range, "field assignment requires a struct variable");
        return;
    }
    // Writing back a copied parent would discard sibling mutations performed
    // by the right-hand side. Keep the named destination as a storage path.
    const bool directStorage = referenceTarget || global != nullptr || members.size() > 1 ||
                               containsUniqueHost({.type = ValueType::Struct, .structType = currentStruct});
    IrRegister currentRegister =
        directStorage     ? kInvalidIrRegister
        : referenceTarget ? dereference(
                                TypedValue{
                                    .reg = symbol->reg,
                                    .type = ValueType::Reference,
                                    .referenceType = symbol->referenceType,
                                },
                                current->range)
                                .reg
                          : (symbol != nullptr ? symbol->reg : program_.addRegister(ValueType::Struct, currentStruct));
    if (global != nullptr && !directStorage)
    {
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::LoadGlobal,
                            .range = current->range,
                            .result = currentRegister,
                            .global = global->irGlobal,
                        });
    }
    const IrRegister rootRegister = currentRegister;

    struct FieldFrame
    {
        IrRegister parent = kInvalidIrRegister;
        IrStructId parentType = kInvalidIrStructId;
        std::uint32_t fieldIndex = 0;
        const StructFieldSymbol* field = nullptr;
    };

    std::vector<FieldFrame> frames;
    frames.reserve(members.size());

    for (std::size_t pathIndex = 0; pathIndex < members.size(); ++pathIndex)
    {
        StructSymbol& structure = structs_[currentStruct];
        structure.used = true;
        const Expr& member = *members[pathIndex];
        const auto fieldIndex = structure.findFieldIndex(member.text);
        if (!fieldIndex)
        {
            error(DiagnosticCode::UnknownDataMember,
                  member.range,
                  "struct type '" + std::string(structure.name) + "' has no field named '" + std::string(member.text) +
                      "'");
            return;
        }
        const auto& field = structure.fields[*fieldIndex];
        if (editorIndex_)
        {
            editorIndex_->namedUse(member.range, member.text, field.nameRange);
        }
        frames.push_back(FieldFrame{
            .parent = currentRegister,
            .parentType = currentStruct,
            .fieldIndex = *fieldIndex,
            .field = &field,
        });
        if (pathIndex + 1 == members.size())
        {
            break;
        }
        if (field.structType >= structs_.size())
        {
            error(DiagnosticCode::MemberChainRequiresStruct,
                  member.range,
                  "member access continues through a non-struct field");
            return;
        }
        if (directStorage)
        {
            currentStruct = field.structType;
            continue;
        }
        const IrRegister child = program_.addRegister(ValueType::Struct, field.structType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::LoadStructField,
                            .range = member.range,
                            .result = child,
                            .first = currentRegister,
                            .structType = currentStruct,
                            .fieldIndex = *fieldIndex,
                        });
        currentRegister = child;
        currentStruct = field.structType;
    }

    const FieldFrame& destination = frames.back();
    const StructFieldSymbol& field = *destination.field;
    const bool increment = statement.secondExpression == kInvalidExprId;
    if (increment && (!isIntegerType(field.type) && !isFloatingType(field.type)))
    {
        error(DiagnosticCode::IncrementRequiresNumeric,
              statement.range,
              "increment and decrement require a numeric field");
        return;
    }
    if (increment && field.enumType != kInvalidIrEnumId)
    {
        error(DiagnosticCode::EnumIncrementForbidden,
              statement.range,
              "increment and decrement are not allowed for enum values");
        return;
    }
    TypedValue right;
    if (increment)
    {
        right = isFloatingType(field.type)
                    ? emitFloat(1.0, field.type, statement.range)
                    : (isSignedIntegerType(field.type) ? emitSignedInteger(1, field.type, statement.range)
                                                       : emitUnsignedInteger(1, field.type, statement.range));
    }
    else if (isShiftAssignmentOperation(statement.operation))
    {
        right = lowerExpr(statement.secondExpression);
        dereferenceInPlace(right, ast_.expr(statement.secondExpression).range);
    }
    else
    {
        right = lowerExpr(statement.secondExpression,
                          field.type,
                          field.enumType,
                          field.structType,
                          field.arrayType,
                          field.containerType);
        convertImplicitInPlace(
            right, field.type, statement.range, field.enumType, field.structType, field.arrayType, field.containerType);
    }
    if (right.type == ValueType::Invalid)
    {
        return;
    }

    if (!validateIntegerDivisor(statement.operation, right, statement.range))
    {
        return;
    }

    IrRegister destinationReference = kInvalidIrRegister;
    if (directStorage)
    {
        destinationReference = emitStorageReference(symbol, global, current->range);
        for (const auto& frame : frames)
        {
            destinationReference =
                emitFieldReference(destinationReference, frame.parentType, frame.fieldIndex, target.range);
        }
    }
    IrRegister assigned = right.reg;
    IrRegister prior = kInvalidIrRegister;
    if (statement.operation != TokenKind::Equal)
    {
        if (isShiftAssignmentOperation(statement.operation) &&
            !validateShiftOperands(field.type, field.enumType, right, statement.range))
        {
            return;
        }
        if (field.enumType != kInvalidIrEnumId)
        {
            const bool bitwiseAssignment = statement.operation == TokenKind::AmpersandEqual ||
                                           statement.operation == TokenKind::PipeEqual ||
                                           statement.operation == TokenKind::CaretEqual;
            if (!enums_[field.enumType].isFlags || !bitwiseAssignment)
            {
                error(enums_[field.enumType].isFlags ? DiagnosticCode::InvalidFlagsCompoundAssignment
                                                     : DiagnosticCode::OrdinaryEnumCompoundAssignmentForbidden,
                      statement.range,
                      enums_[field.enumType].isFlags ? "flags enums support only bitwise compound assignment"
                                                     : "compound assignment is not allowed for ordinary enums");
                return;
            }
        }
        if (!isIntegerType(field.type) && !isFloatingType(field.type) && field.type != ValueType::String)
        {
            error(DiagnosticCode::InvalidCompoundAssignment,
                  statement.range,
                  "compound assignment is not valid for this field type");
            return;
        }

        IrOpcode opcode = IrOpcode::Move;
        if (field.type == ValueType::String)
        {
            if (statement.operation != TokenKind::PlusEqual)
            {
                error(DiagnosticCode::InvalidStringCompoundAssignment,
                      statement.range,
                      "only += is valid as a compound assignment for string");
                return;
            }
            opcode = IrOpcode::ConcatString;
        }
        else if (isFloatingType(field.type))
        {
            switch (statement.operation)
            {
            case TokenKind::PlusEqual:
                opcode = IrOpcode::AddFloat;
                break;
            case TokenKind::MinusEqual:
                opcode = IrOpcode::SubtractFloat;
                break;
            case TokenKind::StarEqual:
                opcode = IrOpcode::MultiplyFloat;
                break;
            case TokenKind::SlashEqual:
                opcode = IrOpcode::DivideFloat;
                break;
            default:
                error(DiagnosticCode::InvalidFloatingCompoundAssignment,
                      statement.range,
                      "this compound assignment is not valid for floating operands");
                return;
            }
        }
        else
        {
            switch (statement.operation)
            {
            case TokenKind::PlusEqual:
                opcode = IrOpcode::AddI32Checked;
                break;
            case TokenKind::MinusEqual:
                opcode = IrOpcode::SubtractI32Checked;
                break;
            case TokenKind::StarEqual:
                opcode = IrOpcode::MultiplyI32Checked;
                break;
            case TokenKind::SlashEqual:
                opcode = IrOpcode::DivideI32Checked;
                break;
            case TokenKind::PercentEqual:
                opcode = IrOpcode::RemainderI32Checked;
                break;
            case TokenKind::AmpersandEqual:
                opcode = IrOpcode::BitwiseAndI32;
                break;
            case TokenKind::PipeEqual:
                opcode = IrOpcode::BitwiseOrI32;
                break;
            case TokenKind::CaretEqual:
                opcode = IrOpcode::BitwiseXorI32;
                break;
            case TokenKind::ShiftLeftEqual:
                opcode = IrOpcode::ShiftLeftChecked;
                break;
            case TokenKind::ShiftRightEqual:
                opcode = IrOpcode::ShiftRightChecked;
                break;
            default:
                error(DiagnosticCode::InvalidCompoundAssignment,
                      statement.range,
                      "this compound assignment is not valid for integer operands");
                return;
            }
        }
        prior = program_.addRegister(
            field.type, field.structType, field.arrayType, field.containerType, kInvalidIrReferenceId, field.enumType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = directStorage ? IrOpcode::LoadReference : IrOpcode::LoadStructField,
                            .range = target.range,
                            .result = prior,
                            .first = directStorage ? destinationReference : destination.parent,
                            .structType = destination.parentType,
                            .referenceType = directStorage ? program_.registerReferenceType(destinationReference)
                                                           : kInvalidIrReferenceId,
                            .fieldIndex = destination.fieldIndex,
                        });
        assigned = program_.addRegister(
            field.type, field.structType, field.arrayType, field.containerType, kInvalidIrReferenceId, field.enumType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = opcode,
                            .range = statement.range,
                            .result = assigned,
                            .first = prior,
                            .second = right.reg,
                        });
    }

    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = directStorage ? IrOpcode::StoreReference : IrOpcode::StoreStructField,
                        .range = statement.range,
                        .first = directStorage ? destinationReference : destination.parent,
                        .second = assigned,
                        .structType = destination.parentType,
                        .referenceType = directStorage ? program_.registerReferenceType(destinationReference)
                                                       : kInvalidIrReferenceId,
                        .fieldIndex = destination.fieldIndex,
                    });
    if (!directStorage)
    {
        IrRegister updatedChild = destination.parent;
        for (std::size_t index = frames.size() - 1; index > 0; --index)
        {
            const FieldFrame& ancestor = frames[index - 1];
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::StoreStructField,
                                .range = statement.range,
                                .first = ancestor.parent,
                                .second = updatedChild,
                                .structType = ancestor.parentType,
                                .fieldIndex = ancestor.fieldIndex,
                            });
            updatedChild = ancestor.parent;
        }
        if (referenceTarget)
        {
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::StoreReference,
                                .range = statement.range,
                                .first = symbol->reg,
                                .second = rootRegister,
                                .referenceType = symbol->referenceType,
                            });
        }
        else if (global != nullptr)
        {
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::StoreGlobal,
                                .range = statement.range,
                                .first = rootRegister,
                                .global = global->irGlobal,
                            });
        }
    }
    if (result != nullptr)
    {
        *result = TypedValue{
            .reg = returnPrior ? prior : assigned,
            .type = field.type,
            .enumType = field.enumType,
            .structType = field.structType,
            .arrayType = field.arrayType,
            .containerType = field.containerType,
        };
    }
}

void SemanticAnalyzer::lowerArrayElementAssignment(const Statement& statement,
                                                   const Expr& target,
                                                   TypedValue* result,
                                                   bool returnPrior)
{
    const Expr& owner = ast_.expr(target.first);
    Symbol* symbol = owner.kind == ExprKind::Name ? findSymbol(owner.text, &owner.range) : nullptr;
    GlobalSymbol* global =
        owner.kind == ExprKind::Name && symbol == nullptr ? findGlobal(owner.text, &owner.range) : nullptr;
    bool structFieldTarget = false;
    const Expr* root = &owner;
    std::vector<const Expr*> members;
    if (owner.kind == ExprKind::Member)
    {
        const Expr& moduleOwner = ast_.expr(owner.first);
        const ModuleId module = moduleOwner.kind == ExprKind::Name
                                    ? findIncludedModule(moduleOwner.text, &moduleOwner.range)
                                    : kInvalidModuleId;
        if (module != kInvalidModuleId)
        {
            global = findGlobal(module, owner.text, true, &owner.range);
        }

        if (global == nullptr)
        {
            while (root->kind == ExprKind::Member)
            {
                members.push_back(root);
                root = &ast_.expr(root->first);
            }
            if (root->kind == ExprKind::Name)
            {
                std::reverse(members.begin(), members.end());
                symbol = findSymbol(root->text, &root->range);
                global = symbol == nullptr ? findGlobal(root->text, &root->range) : nullptr;
                if (symbol == nullptr && global == nullptr && !members.empty())
                {
                    const ModuleId rootModule = findIncludedModule(root->text, &root->range);
                    if (rootModule != kInvalidModuleId)
                    {
                        global = findGlobal(rootModule, members.front()->text, true, &members.front()->range);
                        if (global == nullptr)
                        {
                            error(DiagnosticCode::InaccessibleModuleSymbol,
                                  members.front()->range,
                                  "included module has no externally visible variable named '" +
                                      std::string(members.front()->text) + "'");
                            return;
                        }
                        members.erase(members.begin());
                    }
                }
                structFieldTarget = (symbol != nullptr || global != nullptr) && !members.empty();
            }
        }
    }
    if (symbol == nullptr && global == nullptr)
    {
        error(DiagnosticCode::RootedStorageRequired,
              owner.range,
              "array element assignment must be rooted in a named array or struct variable");
        if (statement.secondExpression != kInvalidExprId)
        {
            lowerExpr(statement.secondExpression);
        }
        return;
    }
    if ((symbol != nullptr && symbol->immutable) || (global != nullptr && global->immutable))
    {
        error(DiagnosticCode::AssignmentToConstant,
              owner.range,
              "cannot assign through constant '" + std::string(owner.text) + "'");
        return;
    }
    if (symbol != nullptr)
    {
        symbol->used = true;
    }
    else
    {
        global->used = true;
    }

    const bool referenceTarget = symbol != nullptr && symbol->type == ValueType::Reference;
    IrTypeMetadata referencedType;
    if (referenceTarget)
    {
        if (symbol->referenceType >= program_.referenceTypeCount())
        {
            error(DiagnosticCode::InternalFailure,
                  owner.range,
                  "reference indexed assignment has invalid target metadata");
            return;
        }
        const IrReferenceType& reference = program_.referenceType(symbol->referenceType);
        if (reference.readOnly)
        {
            error(DiagnosticCode::AssignmentThroughConstReference,
                  owner.range,
                  "cannot assign through a const ref binding");
            return;
        }
        referencedType = reference.target;
    }
    else if (symbol != nullptr)
    {
        if (!checkDirectMutation(*symbol, root->range))
        {
            return;
        }
    }
    else if (!checkDirectMutation(*global, root->range))
    {
        return;
    }

    const IrTypeMetadata rootType =
        referenceTarget
            ? referencedType
            : IrTypeMetadata{.type = symbol != nullptr ? symbol->type : global->type,
                             .structType = symbol != nullptr ? symbol->structType : global->structType,
                             .arrayType = symbol != nullptr ? symbol->arrayType : global->arrayType,
                             .containerType = symbol != nullptr ? symbol->containerType : global->containerType};
    const bool directStorage =
        referenceTarget || global != nullptr || structFieldTarget || containsUniqueHost(rootType);

    struct StructFieldFrame
    {
        IrRegister parent = kInvalidIrRegister;
        IrStructId parentType = kInvalidIrStructId;
        std::uint32_t fieldIndex = 0;
    };

    std::vector<StructFieldFrame> fieldFrames;
    IrRegister rootRegister = kInvalidIrRegister;
    IrArrayId arrayType = kInvalidIrArrayId;
    IrRegister arrayRegister = kInvalidIrRegister;

    if (structFieldTarget)
    {
        IrStructId currentStruct =
            referenceTarget ? referencedType.structType : (symbol != nullptr ? symbol->structType : global->structType);
        if (currentStruct >= structs_.size())
        {
            error(DiagnosticCode::MemberAccessRequiresStruct,
                  root->range,
                  "array field assignment requires a struct root variable");
            return;
        }
        rootRegister = directStorage ? kInvalidIrRegister
                       : referenceTarget
                           ? dereference(
                                 TypedValue{
                                     .reg = symbol->reg,
                                     .type = ValueType::Reference,
                                     .referenceType = symbol->referenceType,
                                 },
                                 root->range)
                                 .reg
                           : (symbol != nullptr ? symbol->reg : program_.addRegister(ValueType::Struct, currentStruct));
        if (global != nullptr && !directStorage)
        {
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::LoadGlobal,
                                .range = root->range,
                                .result = rootRegister,
                                .global = global->irGlobal,
                            });
        }

        IrRegister currentRegister = rootRegister;
        fieldFrames.reserve(members.size());
        for (std::size_t pathIndex = 0; pathIndex < members.size(); ++pathIndex)
        {
            StructSymbol& structure = structs_[currentStruct];
            structure.used = true;
            const Expr& member = *members[pathIndex];
            const auto fieldIndex = structure.findFieldIndex(member.text);
            if (!fieldIndex)
            {
                error(DiagnosticCode::UnknownDataMember,
                      member.range,
                      "struct type '" + std::string(structure.name) + "' has no field named '" +
                          std::string(member.text) + "'");
                return;
            }
            const auto& field = structure.fields[*fieldIndex];
            if (editorIndex_)
            {
                editorIndex_->namedUse(member.range, member.text, field.nameRange);
            }
            fieldFrames.push_back(StructFieldFrame{
                .parent = currentRegister,
                .parentType = currentStruct,
                .fieldIndex = *fieldIndex,
            });

            if (pathIndex + 1 == members.size())
            {
                arrayType = field.arrayType;
                if (arrayType >= arrays_.size())
                {
                    error(DiagnosticCode::IndexRequiresCollection,
                          member.range,
                          "indexed assignment requires an array field");
                    return;
                }
                if (directStorage)
                {
                    break;
                }
                arrayRegister =
                    program_.addRegister(field.type, field.structType, field.arrayType, field.containerType);
                program_.append(currentBlock_,
                                IrInstruction{
                                    .opcode = IrOpcode::LoadStructField,
                                    .range = member.range,
                                    .result = arrayRegister,
                                    .first = currentRegister,
                                    .structType = currentStruct,
                                    .fieldIndex = *fieldIndex,
                                });
                break;
            }
            if (field.structType >= structs_.size())
            {
                error(DiagnosticCode::MemberChainRequiresStruct,
                      member.range,
                      "member access continues through a non-struct field");
                return;
            }
            if (directStorage)
            {
                currentStruct = field.structType;
                continue;
            }
            const IrRegister child = program_.addRegister(ValueType::Struct, field.structType);
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::LoadStructField,
                                .range = member.range,
                                .result = child,
                                .first = currentRegister,
                                .structType = currentStruct,
                                .fieldIndex = *fieldIndex,
                            });
            currentRegister = child;
            currentStruct = field.structType;
        }
    }
    else
    {
        arrayType =
            referenceTarget ? referencedType.arrayType : (symbol != nullptr ? symbol->arrayType : global->arrayType);
        if (arrayType < arrays_.size() && !directStorage)
        {
            const ArraySymbol& rootArray = arrays_[arrayType];
            arrayRegister =
                referenceTarget
                    ? dereference(
                          TypedValue{
                              .reg = symbol->reg,
                              .type = ValueType::Reference,
                              .referenceType = symbol->referenceType,
                          },
                          owner.range)
                          .reg
                    : (symbol != nullptr ? symbol->reg
                                         : program_.addRegister(rootArray.type, kInvalidIrStructId, arrayType));
            if (global != nullptr)
            {
                program_.append(currentBlock_,
                                IrInstruction{
                                    .opcode = IrOpcode::LoadGlobal,
                                    .range = owner.range,
                                    .result = arrayRegister,
                                    .global = global->irGlobal,
                                });
            }
        }
    }
    if (arrayType >= arrays_.size())
    {
        error(DiagnosticCode::IndexRequiresCollection, owner.range, "indexed assignment requires an array variable");
        return;
    }
    // Index and RHS expressions can register further array types.
    const auto element = arrays_[arrayType].element;
    const bool increment = statement.secondExpression == kInvalidExprId;
    if (increment && (!isIntegerType(element.type) && !isFloatingType(element.type)))
    {
        error(DiagnosticCode::IncrementRequiresNumeric,
              statement.range,
              "increment and decrement require a numeric array element");
        return;
    }
    if (increment && element.enumType != kInvalidIrEnumId)
    {
        error(DiagnosticCode::EnumIncrementForbidden,
              statement.range,
              "increment and decrement are not allowed for enum values");
        return;
    }
    TypedValue right;
    if (!increment)
    {
        const auto rightRange = ast_.expr(statement.secondExpression).range;
        if (isShiftAssignmentOperation(statement.operation))
        {
            right = lowerExpr(statement.secondExpression);
            dereferenceInPlace(right, rightRange);
        }
        else
        {
            right = lowerExpr(statement.secondExpression,
                              element.type,
                              element.enumType,
                              element.structType,
                              element.arrayType,
                              element.containerType);
            convertImplicitInPlace(right,
                                   element.type,
                                   statement.range,
                                   element.enumType,
                                   element.structType,
                                   element.arrayType,
                                   element.containerType);
        }
        if (right.type == ValueType::Invalid)
        {
            return;
        }
        if (right.refersToLocalStorage && expressionMayModifyStorage(target.second))
        {
            captureValue(right, rightRange);
        }
    }

    const auto indexRange = ast_.expr(target.second).range;
    TypedValue index = lowerExpr(target.second);
    dereferenceInPlace(index, indexRange);
    if (!isIntegerType(index.type) || index.enumType != kInvalidIrEnumId)
    {
        if (index.type != ValueType::Invalid)
        {
            error(DiagnosticCode::IndexOrExtentRequiresInteger, indexRange, "array index must have an integer type");
        }
        releaseBorrow(right);
        return;
    }
    if (!validateArrayIndex(arrays_[arrayType], index, indexRange))
    {
        releaseBorrow(right);
        return;
    }
    if (increment)
    {
        right = isFloatingType(element.type)        ? emitFloat(1.0, element.type, statement.range)
                : isSignedIntegerType(element.type) ? emitSignedInteger(1, element.type, statement.range)
                                                    : emitUnsignedInteger(1, element.type, statement.range);
    }

    if (!validateIntegerDivisor(statement.operation, right, statement.range))
    {
        return;
    }

    IrRegister destinationReference = kInvalidIrRegister;
    if (directStorage)
    {
        auto arrayReference = emitStorageReference(symbol, global, root->range);
        for (const auto& frame : fieldFrames)
        {
            arrayReference = emitFieldReference(arrayReference, frame.parentType, frame.fieldIndex, owner.range);
        }
        const auto referenceType = program_.addReferenceType(program_.arrayType(arrayType).element, false);
        destinationReference = program_.addRegister(
            ValueType::Reference, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, referenceType);
        program_.append(currentBlock_,
                        IrInstruction{.opcode = IrOpcode::ReferenceArrayElement,
                                      .referenceRole = ReferenceRole::Locator,
                                      .range = target.range,
                                      .result = destinationReference,
                                      .first = arrayReference,
                                      .second = index.reg,
                                      .arrayType = arrayType,
                                      .referenceType = referenceType});
    }
    IrRegister assigned = right.reg;
    IrRegister prior = kInvalidIrRegister;
    if (statement.operation != TokenKind::Equal)
    {
        if (isShiftAssignmentOperation(statement.operation) &&
            !validateShiftOperands(element.type, element.enumType, right, statement.range))
        {
            return;
        }
        if (element.enumType != kInvalidIrEnumId)
        {
            const bool bitwiseAssignment = statement.operation == TokenKind::AmpersandEqual ||
                                           statement.operation == TokenKind::PipeEqual ||
                                           statement.operation == TokenKind::CaretEqual;
            if (!enums_[element.enumType].isFlags || !bitwiseAssignment)
            {
                error(enums_[element.enumType].isFlags ? DiagnosticCode::InvalidFlagsCompoundAssignment
                                                       : DiagnosticCode::OrdinaryEnumCompoundAssignmentForbidden,
                      statement.range,
                      enums_[element.enumType].isFlags ? "flags enums support only bitwise compound assignment"
                                                       : "compound assignment is not allowed for ordinary enums");
                return;
            }
        }
        if (!isIntegerType(element.type) && !isFloatingType(element.type) && element.type != ValueType::String)
        {
            error(DiagnosticCode::InvalidCompoundAssignment,
                  statement.range,
                  "compound assignment is not valid for this element type");
            return;
        }
        IrOpcode opcode = IrOpcode::Move;
        if (element.type == ValueType::String)
        {
            if (statement.operation != TokenKind::PlusEqual)
            {
                error(DiagnosticCode::InvalidStringCompoundAssignment,
                      statement.range,
                      "only += is valid as a compound assignment for string");
                return;
            }
            opcode = IrOpcode::ConcatString;
        }
        else if (isFloatingType(element.type))
        {
            switch (statement.operation)
            {
            case TokenKind::PlusEqual:
                opcode = IrOpcode::AddFloat;
                break;
            case TokenKind::MinusEqual:
                opcode = IrOpcode::SubtractFloat;
                break;
            case TokenKind::StarEqual:
                opcode = IrOpcode::MultiplyFloat;
                break;
            case TokenKind::SlashEqual:
                opcode = IrOpcode::DivideFloat;
                break;
            default:
                error(DiagnosticCode::InvalidFloatingCompoundAssignment,
                      statement.range,
                      "this compound assignment is not valid for floating operands");
                return;
            }
        }
        else
        {
            switch (statement.operation)
            {
            case TokenKind::PlusEqual:
                opcode = IrOpcode::AddI32Checked;
                break;
            case TokenKind::MinusEqual:
                opcode = IrOpcode::SubtractI32Checked;
                break;
            case TokenKind::StarEqual:
                opcode = IrOpcode::MultiplyI32Checked;
                break;
            case TokenKind::SlashEqual:
                opcode = IrOpcode::DivideI32Checked;
                break;
            case TokenKind::PercentEqual:
                opcode = IrOpcode::RemainderI32Checked;
                break;
            case TokenKind::AmpersandEqual:
                opcode = IrOpcode::BitwiseAndI32;
                break;
            case TokenKind::PipeEqual:
                opcode = IrOpcode::BitwiseOrI32;
                break;
            case TokenKind::CaretEqual:
                opcode = IrOpcode::BitwiseXorI32;
                break;
            case TokenKind::ShiftLeftEqual:
                opcode = IrOpcode::ShiftLeftChecked;
                break;
            case TokenKind::ShiftRightEqual:
                opcode = IrOpcode::ShiftRightChecked;
                break;
            default:
                error(DiagnosticCode::InvalidCompoundAssignment,
                      statement.range,
                      "this compound assignment is not valid for integer operands");
                return;
            }
        }
        prior = program_.addRegister(element.type,
                                     element.structType,
                                     element.arrayType,
                                     element.containerType,
                                     element.referenceType,
                                     element.enumType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = directStorage ? IrOpcode::LoadReference : IrOpcode::LoadArrayElement,
                            .range = target.range,
                            .result = prior,
                            .first = directStorage ? destinationReference : arrayRegister,
                            .second = index.reg,
                            .arrayType = arrayType,
                            .referenceType = directStorage ? program_.registerReferenceType(destinationReference)
                                                           : kInvalidIrReferenceId,
                        });
        assigned = program_.addRegister(element.type,
                                        element.structType,
                                        element.arrayType,
                                        element.containerType,
                                        element.referenceType,
                                        element.enumType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = opcode,
                            .range = statement.range,
                            .result = assigned,
                            .first = prior,
                            .second = right.reg,
                        });
    }
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = directStorage ? IrOpcode::StoreReference : IrOpcode::StoreArrayElement,
                        .range = statement.range,
                        .result = directStorage ? kInvalidIrRegister : assigned,
                        .first = directStorage ? destinationReference : arrayRegister,
                        .second = directStorage ? assigned : index.reg,
                        .arrayType = arrayType,
                        .referenceType = directStorage ? program_.registerReferenceType(destinationReference)
                                                       : kInvalidIrReferenceId,
                    });
    if (!directStorage)
    {
        if (structFieldTarget)
        {
            const StructFieldFrame& destination = fieldFrames.back();
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::StoreStructField,
                                .range = statement.range,
                                .first = destination.parent,
                                .second = arrayRegister,
                                .structType = destination.parentType,
                                .fieldIndex = destination.fieldIndex,
                            });
            IrRegister updatedChild = destination.parent;
            for (std::size_t frameIndex = fieldFrames.size() - 1; frameIndex > 0; --frameIndex)
            {
                const StructFieldFrame& ancestor = fieldFrames[frameIndex - 1];
                program_.append(currentBlock_,
                                IrInstruction{
                                    .opcode = IrOpcode::StoreStructField,
                                    .range = statement.range,
                                    .first = ancestor.parent,
                                    .second = updatedChild,
                                    .structType = ancestor.parentType,
                                    .fieldIndex = ancestor.fieldIndex,
                                });
                updatedChild = ancestor.parent;
            }
            if (referenceTarget)
            {
                program_.append(currentBlock_,
                                IrInstruction{
                                    .opcode = IrOpcode::StoreReference,
                                    .range = statement.range,
                                    .first = symbol->reg,
                                    .second = rootRegister,
                                    .referenceType = symbol->referenceType,
                                });
            }
            else if (global != nullptr)
            {
                program_.append(currentBlock_,
                                IrInstruction{
                                    .opcode = IrOpcode::StoreGlobal,
                                    .range = statement.range,
                                    .first = rootRegister,
                                    .global = global->irGlobal,
                                });
            }
        }
        else if (referenceTarget)
        {
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::StoreReference,
                                .range = statement.range,
                                .first = symbol->reg,
                                .second = arrayRegister,
                                .referenceType = symbol->referenceType,
                            });
        }
        else if (global != nullptr)
        {
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::StoreGlobal,
                                .range = statement.range,
                                .first = arrayRegister,
                                .global = global->irGlobal,
                            });
        }
    }
    if (result != nullptr)
    {
        *result = TypedValue{
            .reg = returnPrior ? prior : assigned,
            .type = element.type,
            .enumType = element.enumType,
            .structType = element.structType,
            .arrayType = element.arrayType,
            .containerType = element.containerType,
        };
    }
}

void SemanticAnalyzer::lowerMapElementAssignment(const Statement& statement,
                                                 const Expr& target,
                                                 TypedValue* result,
                                                 bool returnPrior)
{
    lowerProjectedAssignment(statement, target, result, returnPrior);
}

bool SemanticAnalyzer::isDirectArrayIndex(const Expr& target)
{
    if (target.kind != ExprKind::Index || target.third != kInvalidExprId)
    {
        return false;
    }
    const auto parent = storageMetadata(target.first);
    if (!parent || (parent->type != ValueType::FixedArray && parent->type != ValueType::DynamicArray))
    {
        return false;
    }
    const auto& owner = ast_.expr(target.first);
    if (owner.kind == ExprKind::Name)
    {
        return true;
    }
    return owner.kind == ExprKind::Member && ast_.expr(owner.first).kind == ExprKind::Name &&
           findIncludedModule(ast_.expr(owner.first).text) != kInvalidModuleId;
}

void SemanticAnalyzer::lowerProjectedAssignment(const Statement& statement,
                                                const Expr& target,
                                                TypedValue* result,
                                                bool returnPrior)
{
    const auto ownerType = target.kind == ExprKind::Index ? storageMetadata(target.first) : std::nullopt;
    const bool mapEntry = ownerType && ownerType->containerType < program_.containerTypeCount() &&
                          isMapContainerKind(program_.containerType(ownerType->containerType).kind);
    const bool increment = statement.secondExpression == kInvalidExprId;
    const bool lateArrayReceiver =
        !increment && ownerType && ownerType->arrayType < program_.arrayTypeCount() && target.third == kInvalidExprId;
    TypedValue receiver;
    bool lateMapReceiver = false;
    TypedValue key;
    IrTypeMetadata element;
    if (mapEntry)
    {
        const auto map = program_.containerType(ownerType->containerType);
        if (isMultiContainerKind(map.kind) || target.third != kInvalidExprId)
        {
            error(DiagnosticCode::IndexRequiresCollection,
                  target.range,
                  "only unique maps accept one key for indexed assignment");
            return;
        }
        const auto& owner = ast_.expr(target.first);
        lateMapReceiver = owner.kind == ExprKind::Name ||
                          (owner.kind == ExprKind::Member && ast_.expr(owner.first).kind == ExprKind::Name &&
                           findIncludedModule(ast_.expr(owner.first).text) != kInvalidModuleId);
        if (!lateMapReceiver)
        {
            receiver = lowerBorrow(
                {.kind = ExprKind::Borrow, .range = target.range, .operation = TokenKind::KwRef, .first = target.first},
                false);
        }
        element = map.value;
        key = lowerExpr(target.second,
                        map.key.type,
                        map.key.enumType,
                        map.key.structType,
                        map.key.arrayType,
                        map.key.containerType);
        convertImplicitInPlace(key,
                               map.key.type,
                               target.range,
                               map.key.enumType,
                               map.key.structType,
                               map.key.arrayType,
                               map.key.containerType);
        if (key.type == ValueType::Invalid)
        {
            return;
        }
        if (expressionMayModifyStorage(statement.secondExpression))
        {
            captureValue(key, ast_.expr(target.second).range);
        }
    }
    else if (lateArrayReceiver)
    {
        element = program_.arrayType(ownerType->arrayType).element;
    }
    else
    {
        receiver = lowerBorrow({.kind = ExprKind::Borrow,
                                .range = target.range,
                                .operation = TokenKind::KwRef,
                                .first = statement.firstExpression},
                               false);
        if (receiver.type == ValueType::Reference)
        {
            element = program_.referenceType(receiver.referenceType).target;
        }
    }
    if (!lateMapReceiver && !lateArrayReceiver && receiver.type != ValueType::Reference)
    {
        releaseBorrow(key);
        return;
    }
    if (increment &&
        ((!isIntegerType(element.type) && !isFloatingType(element.type)) || element.enumType != kInvalidIrEnumId))
    {
        error(element.enumType != kInvalidIrEnumId ? DiagnosticCode::EnumIncrementForbidden
                                                   : DiagnosticCode::IncrementRequiresNumeric,
              statement.range,
              "increment and decrement require a non-enum numeric element");
        releaseBorrow(key);
        return;
    }
    TypedValue right;
    if (increment)
    {
        right = isFloatingType(element.type)        ? emitFloat(1, element.type, statement.range)
                : isSignedIntegerType(element.type) ? emitSignedInteger(1, element.type, statement.range)
                                                    : emitUnsignedInteger(1, element.type, statement.range);
    }
    else if (isShiftAssignmentOperation(statement.operation))
    {
        right = dereference(lowerExpr(statement.secondExpression), ast_.expr(statement.secondExpression).range);
    }
    else
    {
        right = lowerExpr(statement.secondExpression,
                          element.type,
                          element.enumType,
                          element.structType,
                          element.arrayType,
                          element.containerType,
                          element.referenceType);
        convertImplicitInPlace(right,
                               element.type,
                               statement.range,
                               element.enumType,
                               element.structType,
                               element.arrayType,
                               element.containerType,
                               element.referenceType);
    }
    if (right.type == ValueType::Invalid)
    {
        releaseBorrow(key);
        return;
    }
    if (lateArrayReceiver && right.refersToLocalStorage &&
        (expressionMayModifyStorage(target.first) || expressionMayModifyStorage(target.second)))
    {
        captureValue(right, ast_.expr(statement.secondExpression).range);
    }
    if (lateMapReceiver || lateArrayReceiver)
    {
        receiver = lowerBorrow({.kind = ExprKind::Borrow,
                                .range = target.range,
                                .operation = TokenKind::KwRef,
                                .first = lateMapReceiver ? target.first : statement.firstExpression},
                               false);
        if (receiver.type != ValueType::Reference)
        {
            releaseBorrow(key);
            releaseBorrow(right);
            return;
        }
    }
    auto assigned = right;
    TypedValue prior;
    if (statement.operation != TokenKind::Equal)
    {
        if (element.enumType != kInvalidIrEnumId &&
            (!enums_[element.enumType].isFlags ||
             (statement.operation != TokenKind::AmpersandEqual && statement.operation != TokenKind::PipeEqual &&
              statement.operation != TokenKind::CaretEqual)))
        {
            error(enums_[element.enumType].isFlags ? DiagnosticCode::InvalidFlagsCompoundAssignment
                                                   : DiagnosticCode::OrdinaryEnumCompoundAssignmentForbidden,
                  statement.range,
                  enums_[element.enumType].isFlags ? "flags enums support only bitwise compound assignment"
                                                   : "compound assignment is not allowed for ordinary enums");
            releaseBorrow(key);
            releaseBorrow(right);
            return;
        }
        TokenKind operation = TokenKind::Invalid;
        switch (statement.operation)
        {
        case TokenKind::PlusEqual:
            operation = TokenKind::Plus;
            break;
        case TokenKind::MinusEqual:
            operation = TokenKind::Minus;
            break;
        case TokenKind::StarEqual:
            operation = TokenKind::Star;
            break;
        case TokenKind::SlashEqual:
            operation = TokenKind::Slash;
            break;
        case TokenKind::PercentEqual:
            operation = TokenKind::Percent;
            break;
        case TokenKind::AmpersandEqual:
            operation = TokenKind::Ampersand;
            break;
        case TokenKind::PipeEqual:
            operation = TokenKind::Pipe;
            break;
        case TokenKind::CaretEqual:
            operation = TokenKind::Caret;
            break;
        case TokenKind::ShiftLeftEqual:
            operation = TokenKind::ShiftLeft;
            break;
        case TokenKind::ShiftRightEqual:
            operation = TokenKind::ShiftRight;
            break;
        default:
            break;
        }
        prior = mapEntry ? emitContainerCall(receiver, ContainerOperation::Read, std::span(&key.reg, 1), target.range)
                         : dereference(receiver, target.range);
        auto left = prior;
        if (prior.type != ValueType::Invalid)
        {
            if (isShiftAssignmentOperation(statement.operation))
            {
                assigned = lowerShift(operation, left, right, statement.range);
            }
            else
            {
                assigned =
                    lowerBinaryValues({.kind = ExprKind::Binary,
                                       .range = statement.range,
                                       .operation = operation,
                                       .first = statement.firstExpression,
                                       .second = increment ? statement.firstExpression : statement.secondExpression},
                                      left,
                                      right);
            }
        }
        else
        {
            assigned = {};
        }
    }
    if (assigned.type != ValueType::Invalid)
    {
        if (mapEntry)
        {
            const std::array arguments{key.reg, assigned.reg};
            static_cast<void>(emitContainerCall(receiver, ContainerOperation::Write, arguments, statement.range));
        }
        else
        {
            program_.append(currentBlock_,
                            IrInstruction{.opcode = IrOpcode::StoreReference,
                                          .range = statement.range,
                                          .first = receiver.reg,
                                          .second = assigned.reg,
                                          .referenceType = receiver.referenceType});
        }
        if (result != nullptr)
        {
            *result = returnPrior ? prior : assigned;
        }
    }
    releaseBorrow(key);
    releaseBorrow(right);
}

void SemanticAnalyzer::lowerIf(const Statement& statement)
{
    beginScope(statement.range);
    const auto first = static_cast<IrRegister>(program_.registerCount());
    TypedValue condition = lowerExpr(statement.firstExpression);
    if (!requireType(condition, ValueType::Bool, ast_.expr(statement.firstExpression).range))
    {
        endScope();
        return;
    }
    endTemporaryValues(first, statement.range, condition.reg);

    const IrBlockId thenBlock = program_.addBlock();
    const IrBlockId elseBlock = statement.secondBlock != kInvalidBlockId ? program_.addBlock() : kInvalidIrBlockId;
    const IrBlockId endBlock = program_.addBlock();
    const IrBlockId falseTarget = elseBlock != kInvalidIrBlockId ? elseBlock : endBlock;

    emitJumpIfFalse(condition.reg, falseTarget, statement.range);
    emitJump(thenBlock, statement.range);

    setCurrentBlock(thenBlock);
    statementFrames_.push_back(StatementFrame{
        .kind = StatementFrameKind::If, .statement = &statement, .endBlock = endBlock, .elseBlock = elseBlock});
    pushBlock(statement.firstBlock);
}

void SemanticAnalyzer::lowerWhile(const Statement& statement)
{
    beginScope(statement.range);
    const IrBlockId conditionBlock = program_.addBlock();
    const IrBlockId bodyBlock = program_.addBlock();
    const IrBlockId endBlock = program_.addBlock();
    emitJump(conditionBlock, statement.range);

    setCurrentBlock(conditionBlock);
    const auto first = static_cast<IrRegister>(program_.registerCount());
    TypedValue condition = lowerExpr(statement.firstExpression);
    if (!requireType(condition, ValueType::Bool, ast_.expr(statement.firstExpression).range))
    {
        endScope();
        return;
    }
    endTemporaryValues(first, statement.range, condition.reg);
    emitJumpIfFalse(condition.reg, endBlock, statement.range);
    emitJump(bodyBlock, statement.range);

    setCurrentBlock(bodyBlock);
    loops_.push_back(LoopTargets{.breakTarget = endBlock, .continueTarget = conditionBlock});
    statementFrames_.push_back(StatementFrame{.kind = StatementFrameKind::While,
                                              .statement = &statement,
                                              .conditionBlock = conditionBlock,
                                              .endBlock = endBlock});
    pushBlock(statement.firstBlock);
}

void SemanticAnalyzer::lowerFor(const Statement& statement)
{
    beginScope(statement.range);
    lowerStatement(ast_.statement(statement.initializer));

    const IrBlockId conditionBlock = program_.addBlock();
    const IrBlockId bodyBlock = program_.addBlock();
    const IrBlockId stepBlock = program_.addBlock();
    const IrBlockId endBlock = program_.addBlock();
    emitJump(conditionBlock, statement.range);

    setCurrentBlock(conditionBlock);
    const auto first = static_cast<IrRegister>(program_.registerCount());
    TypedValue condition = lowerExpr(statement.firstExpression);
    if (!requireType(condition, ValueType::Bool, ast_.expr(statement.firstExpression).range))
    {
        endScope();
        return;
    }
    endTemporaryValues(first, statement.range, condition.reg);
    emitJumpIfFalse(condition.reg, endBlock, statement.range);
    emitJump(bodyBlock, statement.range);

    setCurrentBlock(bodyBlock);
    loops_.push_back(LoopTargets{.breakTarget = endBlock, .continueTarget = stepBlock});
    statementFrames_.push_back(StatementFrame{.kind = StatementFrameKind::For,
                                              .statement = &statement,
                                              .conditionBlock = conditionBlock,
                                              .stepBlock = stepBlock,
                                              .endBlock = endBlock});
    pushBlock(statement.firstBlock);
}

void SemanticAnalyzer::closeActiveCursors(SourceRange range, std::size_t targetOffset)
{
    for (auto item = activeCursors_.rbegin(); item != activeCursors_.rend(); ++item)
    {
        if (targetOffset >= item->range.beginOffset && targetOffset < item->range.endOffset)
        {
            continue;
        }
        program_.append(currentBlock_,
                        IrInstruction{.opcode = IrOpcode::ContainerCursorEnd,
                                      .range = range,
                                      .first = item->cursor,
                                      .containerType = item->containerType});
    }
}

void SemanticAnalyzer::lowerContainerForeach(const Statement& statement, TypedValue source)
{
    const Expr& sourceExpr = ast_.expr(statement.firstExpression);
    const bool borrowed = source.type == ValueType::Reference;
    const IrReferenceType* reference = borrowed ? &program_.referenceType(source.referenceType) : nullptr;
    const IrContainerId type = reference ? reference->target.containerType : source.containerType;
    if (type >= program_.containerTypeCount())
    {
        error(DiagnosticCode::InternalFailure, sourceExpr.range, "container foreach has invalid type metadata");
        releaseBorrow(source);
        return;
    }
    const IrContainerType container = program_.containerType(type);
    const bool map = isMapContainerKind(container.kind);
    const bool set = isSetContainerKind(container.kind);
    if (container.kind == ContainerKind::Queue ||
        (borrowed && (sourceExpr.kind != ExprKind::Borrow || map || (set && !reference->readOnly))))
    {
        error(DiagnosticCode::InvalidForeachSource,
              sourceExpr.range,
              "container family does not support this foreach mode");
        releaseBorrow(source);
        return;
    }
    if (map == statement.secondName.empty())
    {
        error(DiagnosticCode::InvalidForeachBindingCount,
              statement.nameRange,
              map ? "map foreach requires key and value bindings" : "container foreach accepts one value binding");
        releaseBorrow(source);
        return;
    }
    if (!borrowed && containsUniqueHost(container.value))
    {
        error(DiagnosticCode::UniqueHostCopyForbidden,
              sourceExpr.range,
              "snapshot foreach cannot copy a unique-owning element");
        releaseBorrow(source);
        return;
    }
    const auto mode = !borrowed             ? ContainerIterationMode::Snapshot
                      : reference->readOnly ? ContainerIterationMode::ConstBorrow
                                            : ContainerIterationMode::MutableBorrow;
    const IrRegister cursor =
        program_.addRegister(ValueType::ContainerCursor, kInvalidIrStructId, kInvalidIrArrayId, type);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::ContainerCursorBegin,
                                  .range = statement.range,
                                  .result = cursor,
                                  .first = source.reg,
                                  .immediate = static_cast<std::int64_t>(mode),
                                  .containerType = type});
    const IrBlockId conditionBlock = program_.addBlock();
    const IrBlockId bodyBlock = program_.addBlock();
    const IrBlockId stepBlock = program_.addBlock();
    const IrBlockId endBlock = program_.addBlock();
    emitJump(conditionBlock, statement.range);
    setCurrentBlock(conditionBlock);
    const IrRegister condition = program_.addRegister(ValueType::Bool);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::ContainerCursorNext,
                                  .range = statement.range,
                                  .result = condition,
                                  .first = cursor,
                                  .containerType = type});
    emitJumpIfFalse(condition, endBlock, statement.range);
    emitJump(bodyBlock, statement.range);
    setCurrentBlock(bodyBlock);
    beginScope();
    const auto bind = [&](std::string_view name, SourceRange range, IrTypeMetadata element, std::int64_t part)
    {
        if (borrowed)
        {
            element = IrTypeMetadata{.type = ValueType::Reference,
                                     .referenceType = program_.addReferenceType(element, reference->readOnly)};
        }
        const IrRegister value = program_.addRegister(element.type,
                                                      element.structType,
                                                      element.arrayType,
                                                      element.containerType,
                                                      element.referenceType,
                                                      element.enumType);
        program_.append(
            currentBlock_,
            IrInstruction{.opcode = borrowed ? IrOpcode::ContainerCursorReference : IrOpcode::ContainerCursorRead,
                          .range = range,
                          .result = value,
                          .first = cursor,
                          .immediate = part,
                          .containerType = type,
                          .referenceType = element.referenceType});
        if (name != "_")
        {
            declareSymbol(name,
                          range,
                          element.type,
                          value,
                          false,
                          element.enumType,
                          element.structType,
                          element.arrayType,
                          element.containerType,
                          element.referenceType);
        }
    };
    bind(statement.name, statement.nameRange, map ? container.key : container.value, 0);
    if (map)
    {
        bind(statement.secondName, statement.secondNameRange, container.value, 1);
    }
    loops_.push_back(LoopTargets{.breakTarget = endBlock, .continueTarget = stepBlock});
    activeCursors_.push_back(ActiveCursor{cursor, type, statement.range});
    statementFrames_.push_back(StatementFrame{.kind = StatementFrameKind::Foreach,
                                              .statement = &statement,
                                              .conditionBlock = conditionBlock,
                                              .stepBlock = stepBlock,
                                              .endBlock = endBlock,
                                              .cursor = cursor,
                                              .containerType = type,
                                              .releaseBorrow = borrowed && retainForeachBorrow(source)});
    if (!borrowed)
    {
        releaseBorrow(source);
    }
    pushBlock(statement.firstBlock, false);
}

void SemanticAnalyzer::lowerForeach(const Statement& statement)
{
    beginScope(statement.range);
    const auto frames = statementFrames_.size();
    lowerForeachValue(statement);
    if (statementFrames_.size() == frames)
    {
        endScope();
    }
}

void SemanticAnalyzer::lowerForeachValue(const Statement& statement)
{
    const Expr& sourceExpr = ast_.expr(statement.firstExpression);
    TypedValue source = lowerOperationOperand(statement.firstExpression, CallUse::Foreach);
    if (source.operation != kInvalidIrOperationId)
    {
        lowerGeneratorForeach(statement, source.operation);
        return;
    }
    if (source.type == ValueType::Invalid)
    {
        return;
    }
    if (source.type == ValueType::Container ||
        (source.type == ValueType::Reference && source.referenceType < program_.referenceTypeCount() &&
         program_.referenceType(source.referenceType).target.type == ValueType::Container))
    {
        lowerContainerForeach(statement, source);
        return;
    }
    TypedValue collectionBorrow;

    bool referenceIteration = false;
    bool readOnlyIteration = false;
    IrArrayId referencedArrayType = kInvalidIrArrayId;
    IrRegister collectionReference = kInvalidIrRegister;
    if (source.type == ValueType::Reference)
    {
        if (sourceExpr.kind != ExprKind::Borrow || source.referenceType >= program_.referenceTypeCount())
        {
            error(DiagnosticCode::ReferenceForeachRequiresDirectBorrow,
                  sourceExpr.range,
                  "reference foreach source must use ref(array) or const ref(array) directly");
            releaseBorrow(source);
            return;
        }
        const IrReferenceType& reference = program_.referenceType(source.referenceType);
        if (reference.target.type != ValueType::FixedArray && reference.target.type != ValueType::DynamicArray)
        {
            error(DiagnosticCode::ReferenceForeachRequiresArray,
                  sourceExpr.range,
                  "reference foreach source must borrow an array");
            releaseBorrow(source);
            return;
        }
        referenceIteration = true;
        readOnlyIteration = reference.readOnly;
        referencedArrayType = reference.target.arrayType;
        collectionReference = source.reg;
        collectionBorrow = source;
    }
    if (isStringViewType(source.type))
    {
        if (!statement.secondName.empty())
        {
            error(DiagnosticCode::InvalidForeachBindingCount,
                  statement.secondNameRange,
                  "string view foreach accepts exactly one binding");
            releaseBorrow(source);
            return;
        }
        const bool cursorIteration = source.type != ValueType::StringBytesView;
        const ValueType elementType = source.type == ValueType::StringBytesView       ? ValueType::U8
                                      : source.type == ValueType::StringGraphemesView ? ValueType::String
                                                                                      : ValueType::Char;
        const IrRegister snapshot = program_.addRegister(source.type);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::Move,
                            .range = sourceExpr.range,
                            .result = snapshot,
                            .first = source.reg,
                        });
        const TypedValue zero = emitUnsignedInteger(0, ValueType::U64, statement.range);
        const TypedValue one = emitUnsignedInteger(1, ValueType::U64, statement.range);
        const IrRegister index = program_.addRegister(ValueType::U64);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::Move,
                            .range = statement.range,
                            .result = index,
                            .first = zero.reg,
                        });
        IrRegister length = kInvalidIrRegister;
        if (!cursorIteration)
        {
            length = program_.addRegister(ValueType::U64);
            program_.append(currentBlock_,
                            IrInstruction{.opcode = IrOpcode::StringViewLength,
                                          .range = sourceExpr.range,
                                          .result = length,
                                          .first = snapshot});
        }
        const IrRegister element = program_.addRegister(elementType);

        const IrBlockId conditionBlock = program_.addBlock();
        const IrBlockId bodyBlock = program_.addBlock();
        const IrBlockId stepBlock = program_.addBlock();
        const IrBlockId endBlock = program_.addBlock();
        emitJump(conditionBlock, statement.range);

        setCurrentBlock(conditionBlock);
        const IrRegister condition = program_.addRegister(ValueType::Bool);
        if (cursorIteration)
        {
            program_.append(currentBlock_,
                            IrInstruction{.opcode = source.type == ValueType::StringGraphemesView
                                                        ? IrOpcode::StringGraphemeNext
                                                        : IrOpcode::StringCodepointNext,
                                          .range = statement.range,
                                          .result = condition,
                                          .first = snapshot,
                                          .second = index,
                                          .third = element});
        }
        else
        {
            program_.append(currentBlock_,
                            IrInstruction{.opcode = IrOpcode::LessI32,
                                          .range = statement.range,
                                          .result = condition,
                                          .first = index,
                                          .second = length});
        }
        emitJumpIfFalse(condition, endBlock, statement.range);
        emitJump(bodyBlock, statement.range);

        setCurrentBlock(bodyBlock);
        beginScope();
        retainValueLifetime(element);
        if (!cursorIteration)
        {
            program_.append(currentBlock_,
                            IrInstruction{.opcode = IrOpcode::StringViewIndex,
                                          .range = statement.range,
                                          .result = element,
                                          .first = snapshot,
                                          .second = index});
        }
        if (statement.name != "_")
        {
            declareSymbol(statement.name, statement.nameRange, elementType, element);
        }
        loops_.push_back(LoopTargets{.breakTarget = endBlock, .continueTarget = stepBlock});
        statementFrames_.push_back(StatementFrame{.kind = StatementFrameKind::Foreach,
                                                  .statement = &statement,
                                                  .conditionBlock = conditionBlock,
                                                  .stepBlock = stepBlock,
                                                  .endBlock = endBlock,
                                                  .index = cursorIteration ? kInvalidIrRegister : index,
                                                  .one = one.reg,
                                                  .releaseBorrow = retainForeachBorrow(source)});
        pushBlock(statement.firstBlock, false);
        return;
    }
    if (!referenceIteration && source.type != ValueType::FixedArray && source.type != ValueType::DynamicArray)
    {
        error(source.type == ValueType::String ? DiagnosticCode::ExplicitStringViewRequired
                                               : DiagnosticCode::InvalidForeachSource,
              sourceExpr.range,
              source.type == ValueType::String ? "string iteration requires bytes, codepoints, or graphemes view"
                                               : "foreach source must be an array, map, or string unit view");
        releaseBorrow(collectionBorrow);
        return;
    }
    if (!statement.secondName.empty())
    {
        error(DiagnosticCode::InvalidForeachBindingCount,
              statement.secondNameRange,
              "two foreach bindings require a map source");
        releaseBorrow(collectionBorrow);
        return;
    }
    const IrArrayId sourceArrayType = referenceIteration ? referencedArrayType : source.arrayType;
    if (sourceArrayType >= arrays_.size())
    {
        error(DiagnosticCode::InternalFailure, sourceExpr.range, "foreach array source has invalid type metadata");
        releaseBorrow(collectionBorrow);
        return;
    }

    const ArraySymbol& array = arrays_[sourceArrayType];
    IrRegister snapshot = kInvalidIrRegister;
    if (!referenceIteration)
    {
        snapshot = program_.addRegister(source.type, kInvalidIrStructId, sourceArrayType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::Move,
                            .range = sourceExpr.range,
                            .result = snapshot,
                            .first = source.reg,
                        });
    }

    const TypedValue zero = emitUnsignedInteger(0, ValueType::U64, statement.range);
    const TypedValue one = emitUnsignedInteger(1, ValueType::U64, statement.range);
    const IrRegister index = program_.addRegister(ValueType::U64);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::Move,
                        .range = statement.range,
                        .result = index,
                        .first = zero.reg,
                    });
    const IrRegister length = program_.addRegister(ValueType::U64);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::ArrayLength,
                        .range = sourceExpr.range,
                        .result = length,
                        // Borrowed iteration captures only the length. Keeping
                        // an owning copy here would force COW on element writes.
                        // The collection loan prevents structural mutation.
                        .first = referenceIteration ? collectionReference : snapshot,
                        .arrayType = sourceArrayType,
                    });

    const IrBlockId conditionBlock = program_.addBlock();
    const IrBlockId bodyBlock = program_.addBlock();
    const IrBlockId stepBlock = program_.addBlock();
    const IrBlockId endBlock = program_.addBlock();
    emitJump(conditionBlock, statement.range);

    setCurrentBlock(conditionBlock);
    const IrRegister condition = program_.addRegister(ValueType::Bool);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::LessI32,
                        .range = statement.range,
                        .result = condition,
                        .first = index,
                        .second = length,
                    });
    emitJumpIfFalse(condition, endBlock, statement.range);
    emitJump(bodyBlock, statement.range);

    setCurrentBlock(bodyBlock);
    beginScope();
    IrRegister element = kInvalidIrRegister;
    IrReferenceId elementReferenceType = kInvalidIrReferenceId;
    if (referenceIteration)
    {
        elementReferenceType = program_.addReferenceType(array.element, readOnlyIteration);
        element = program_.addRegister(
            ValueType::Reference, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, elementReferenceType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::ReferenceArrayElement,
                            .range = statement.range,
                            .result = element,
                            .first = collectionReference,
                            .second = index,
                            .arrayType = sourceArrayType,
                            .referenceType = elementReferenceType,
                        });
    }
    else
    {
        element = program_.addRegister(array.element.type,
                                       array.element.structType,
                                       array.element.arrayType,
                                       array.element.containerType,
                                       array.element.referenceType,
                                       array.element.enumType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::LoadArrayElement,
                            .range = statement.range,
                            .result = element,
                            .first = snapshot,
                            .second = index,
                            .arrayType = sourceArrayType,
                        });
    }
    if (statement.name != "_")
    {
        declareSymbol(statement.name,
                      statement.nameRange,
                      referenceIteration ? ValueType::Reference : array.element.type,
                      element,
                      false,
                      referenceIteration ? kInvalidIrEnumId : array.element.enumType,
                      referenceIteration ? kInvalidIrStructId : array.element.structType,
                      referenceIteration ? kInvalidIrArrayId : array.element.arrayType,
                      referenceIteration ? kInvalidIrContainerId : array.element.containerType,
                      elementReferenceType);
    }
    loops_.push_back(LoopTargets{.breakTarget = endBlock, .continueTarget = stepBlock});
    statementFrames_.push_back(StatementFrame{.kind = StatementFrameKind::Foreach,
                                              .statement = &statement,
                                              .conditionBlock = conditionBlock,
                                              .stepBlock = stepBlock,
                                              .endBlock = endBlock,
                                              .index = index,
                                              .one = one.reg,
                                              .releaseBorrow = retainForeachBorrow(collectionBorrow)});
    pushBlock(statement.firstBlock, false);
}

void SemanticAnalyzer::lowerSwitch(const Statement& statement)
{
    beginScope(statement.range);
    const TypedValue control = lowerExpr(statement.firstExpression);
    if (!isIntegerType(control.type) && control.type != ValueType::Char && control.type != ValueType::String)
    {
        if (control.type != ValueType::Invalid)
        {
            error(DiagnosticCode::InvalidSwitchControlType,
                  statement.range,
                  "switch control expression must be an integer, char, or string type");
        }
        endScope();
        return;
    }

    SwitchFrame frame;
    auto& cases = frame.cases;
    const IrBlockId endBlock = program_.addBlock();
    IrBlockId defaultBlock = endBlock;
    std::size_t labelCount = 0;

    for (SwitchCaseId caseId = statement.firstSwitchCase; caseId != kInvalidSwitchCaseId;
         caseId = ast_.switchCase(caseId).next)
    {
        if (stop_.stop_requested())
        {
            endScope();
            return;
        }
        const SwitchCase& switchCase = ast_.switchCase(caseId);
        labelCount += switchCase.valueCount;
        const IrBlockId bodyBlock = program_.addBlock();
        cases.push_back(LoweredSwitchCase{.switchCase = &switchCase, .body = bodyBlock});
        if (switchCase.isDefault)
        {
            defaultBlock = bodyBlock;
        }
    }

    std::bitset<256> seenByteValues;
    constexpr std::size_t kScalarLinearLimit = 1024;
    constexpr std::size_t kStringLinearLimit = 128;
    const bool bitmap = control.type == ValueType::I8 || control.type == ValueType::U8;
    const bool strings = control.type == ValueType::String;
    SwitchCaseValues<std::uint64_t, 16> seenScalarValues(bitmap || strings ? 0 : labelCount, kScalarLinearLimit);
    SwitchCaseValues<std::string> seenStringValues(strings ? labelCount : 0, kStringLinearLimit);
    for (const LoweredSwitchCase& loweredCase : cases)
    {
        if (loweredCase.switchCase->isDefault)
        {
            continue;
        }

        ArgumentId valueId = loweredCase.switchCase->firstValue;
        while (valueId != kInvalidArgumentId)
        {
            if (stop_.stop_requested())
            {
                endScope();
                return;
            }
            const Argument& caseValue = ast_.argument(valueId);
            TypedValue value = lowerExpr(caseValue.expression, control.type);
            if (value.type == control.type && value.enumType == control.enumType)
            {
                const bool hasConstant =
                    control.type == ValueType::String
                        ? value.constantString.has_value()
                        : (control.type == ValueType::Char
                               ? value.constantChar.has_value()
                               : (isSignedIntegerType(control.type) ? value.constantSigned.has_value()
                                                                    : value.constantUnsigned.has_value()));
                if (!hasConstant)
                {
                    error(DiagnosticCode::SwitchCaseMustBeConstant,
                          caseValue.range,
                          "switch case value must be a compile-time constant expression");
                }
                else
                {
                    const bool inserted = [&]
                    {
                        switch (control.type)
                        {
                        case ValueType::I8:
                        case ValueType::U8:
                        {
                            const auto index = control.type == ValueType::I8
                                                   ? static_cast<std::uint8_t>(*value.constantSigned)
                                                   : static_cast<std::uint8_t>(*value.constantUnsigned);
                            const bool wasSet = seenByteValues[index];
                            seenByteValues[index] = true;
                            return !wasSet;
                        }
                        case ValueType::String:
                            return seenStringValues.insert(std::move(*value.constantString));
                        case ValueType::Char:
                            return seenScalarValues.insert(*value.constantChar);
                        default:
                            // All labels share the control type. The unsigned
                            // representation preserves equality for signed cases.
                            return seenScalarValues.insert(isSignedIntegerType(control.type)
                                                               ? static_cast<std::uint64_t>(*value.constantSigned)
                                                               : *value.constantUnsigned);
                        }
                    }();
                    if (!inserted)
                    {
                        error(DiagnosticCode::DuplicateSwitchCase, caseValue.range, "duplicate switch case value");
                    }
                }
            }
            else if (value.type != ValueType::Invalid)
            {
                error(DiagnosticCode::SwitchCaseTypeMismatch,
                      caseValue.range,
                      "switch case must have type " + typeDisplayName(control.type, control.enumType));
            }

            const IrRegister matches = program_.addRegister(ValueType::Bool);
            program_.append(
                currentBlock_,
                IrInstruction{
                    .opcode = control.type == ValueType::String
                                  ? IrOpcode::EqualString
                                  : (control.type == ValueType::Char ? IrOpcode::EqualChar : IrOpcode::EqualI32),
                    .range = caseValue.range,
                    .result = matches,
                    .first = control.reg,
                    .second = value.reg,
                });
            const IrBlockId nextCheck = program_.addBlock();
            emitJumpIfFalse(matches, nextCheck, caseValue.range);
            emitJump(loweredCase.body, caseValue.range);
            setCurrentBlock(nextCheck);
            valueId = caseValue.next;
        }
    }
    emitJump(defaultBlock, statement.range);

    frame.endBlock = endBlock;
    switchFrames_.push_back(std::move(frame));
    resumeSwitch();
}

void SemanticAnalyzer::scanGotoStructure(BlockId blockId, std::size_t depth)
{
    std::size_t maximumDepth = depth;
    std::size_t loopDepthHint = 0;
    std::size_t instructionHint = 0;
    const auto accountInstructions = [&](std::size_t count, std::size_t instructionsPerItem = 1)
    {
        if (count > (std::numeric_limits<std::size_t>::max() - instructionHint) / instructionsPerItem)
        {
            throw std::length_error("statement instruction capacity exceeded");
        }
        instructionHint += count * instructionsPerItem;
    };
    // A local name can reuse its register. Budget one instruction for other value expressions.
    const auto valueInstructionHint = [&](ExprId value) -> std::size_t
    {
        return value != kInvalidExprId && ast_.expr(value).kind != ExprKind::Name;
    };
    auto& pending = gotoScanFrames_;
    pending.clear();
    pending.push_back(
        GotoScanFrame{.nextStatement = ast_.block(blockId).firstStatement, .depth = depth, .body = blockId});
    while (!pending.empty())
    {
        if (stop_.stop_requested())
        {
            return;
        }
        GotoScanFrame& frame = pending.back();
        const std::size_t currentDepth = frame.depth;
        const BlockId currentBody = frame.body;
        maximumDepth = std::max(maximumDepth, currentDepth);
        if (frame.nextCase != kInvalidSwitchCaseId)
        {
            const SwitchCase& switchCase = ast_.switchCase(frame.nextCase);
            const Block& body = ast_.block(switchCase.body);
            // A trailing return supplies the case terminator and is counted when visiting the body.
            if (body.lastStatement == kInvalidStatementId ||
                ast_.statement(body.lastStatement).kind != StatementKind::Return)
            {
                accountInstructions(1);
            }
            // Each literal label emits a load, an equality test and two jumps.
            accountInstructions(switchCase.valueCount, 4);
            frame.nextCase = switchCase.next;
            pending.push_back(GotoScanFrame{
                .nextStatement = body.firstStatement, .depth = currentDepth + 1, .body = switchCase.body});
            continue;
        }
        if (frame.nextStatement == kInvalidStatementId)
        {
            pending.pop_back();
            continue;
        }
        const Statement& statement = ast_.statement(frame.nextStatement);
        frame.nextStatement = statement.next;
        switch (statement.kind)
        {
        case StatementKind::Label:
            if (labelStatement_)
            {
                error(DiagnosticCode::DuplicateGotoLabel,
                      statement.nameRange,
                      "a function may declare at most one goto target label");
            }
            else
            {
                labelStatement_ = ScopedStatement{.statement = &statement, .depth = currentDepth, .body = currentBody};
            }
            break;
        case StatementKind::Goto:
            gotoStatements_.push_back(
                ScopedStatement{.statement = &statement, .depth = currentDepth, .body = currentBody});
            break;
        case StatementKind::LocalDeclaration:
            accountInstructions(valueInstructionHint(statement.firstExpression) + (statement.name != "_"));
            [[fallthrough]];
        case StatementKind::StructInitialization:
        case StatementKind::MapInitialization:
        case StatementKind::ConstDeclaration:
            localDeclarations_.push_back(
                ScopedStatement{.statement = &statement, .depth = currentDepth, .body = currentBody});
            break;
        case StatementKind::Return:
            accountInstructions(1 + valueInstructionHint(statement.firstExpression));
            break;
        case StatementKind::If:
            accountInstructions(statement.secondBlock == kInvalidBlockId ? 3 : 4);
            break;
        case StatementKind::For:
            [[fallthrough]];
        case StatementKind::While:
            accountInstructions(4);
            [[fallthrough]];
        case StatementKind::Foreach:
            loopDepthHint = std::max<std::size_t>(loopDepthHint, currentDepth - depth + 1);
            break;
        case StatementKind::Switch:
            accountInstructions(1);
            break;
        default:
            break;
        }

        switch (statement.kind)
        {
        case StatementKind::If:
            if (statement.secondBlock != kInvalidBlockId)
            {
                pending.push_back(GotoScanFrame{.nextStatement = ast_.block(statement.secondBlock).firstStatement,
                                                .depth = currentDepth + 1,
                                                .body = statement.secondBlock});
            }
            [[fallthrough]];
        case StatementKind::While:
        case StatementKind::For:
        case StatementKind::Foreach:
            pending.push_back(GotoScanFrame{.nextStatement = ast_.block(statement.firstBlock).firstStatement,
                                            .depth = currentDepth + 1,
                                            .body = statement.firstBlock});
            break;
        case StatementKind::Switch:
            pending.push_back(
                GotoScanFrame{.nextCase = statement.firstSwitchCase, .depth = currentDepth, .body = currentBody});
            break;
        default:
            break;
        }
    }

    // Each nested body needs its block frame and its parent's continuation.
    // Reserve before emitting IR so growth does not retain dead arena buffers.
    const std::size_t maximum = statementFrames_.max_size();
    const std::size_t nesting = maximumDepth - depth;
    if (maximum == 0 || nesting > (maximum - 1) / 2)
    {
        throw std::length_error("statement traversal capacity exceeded");
    }
    const std::size_t required = nesting * 2 + 1;
    reserveTraversalCapacity(statementFrames_, required);
    // Construct state and its body have distinct lifetimes (for example, a
    // for initializer survives continue while its body values do not).
    reserveTraversalCapacity(scopeStarts_, required);
    reserveTraversalCapacity(lifetimeScopes_, required);
    reserveTraversalCapacity(loops_, loopDepthHint);
    // Normal growth handles additional expression and cleanup instructions.
    program_.reserveAdditionalInstructions(instructionHint);
}

void SemanticAnalyzer::validateGotoStructure()
{
    for (const ScopedStatement& gotoStatement : gotoStatements_)
    {
        if (!labelStatement_)
        {
            error(DiagnosticCode::MissingGotoTarget,
                  gotoStatement.statement->nameRange,
                  "goto target label does not exist in this function");
            continue;
        }
        if (gotoStatement.statement->name != labelStatement_->statement->name)
        {
            error(DiagnosticCode::MissingGotoTarget,
                  gotoStatement.statement->nameRange,
                  "goto target label does not exist in this function");
            continue;
        }
        if (gotoStatement.statement->range.beginOffset >= labelStatement_->statement->range.beginOffset)
        {
            error(DiagnosticCode::BackwardGotoForbidden,
                  gotoStatement.statement->range,
                  "goto target must appear later in the function");
        }
        if (gotoStatement.depth <= labelStatement_->depth)
        {
            error(DiagnosticCode::GotoEntersScope,
                  gotoStatement.statement->range,
                  "goto may only escape to an outer scope");
        }

        for (const ScopedStatement& declaration : localDeclarations_)
        {
            if (declaration.statement->range.beginOffset > gotoStatement.statement->range.beginOffset &&
                declaration.statement->range.beginOffset < labelStatement_->statement->range.beginOffset &&
                declaration.depth <= labelStatement_->depth)
            {
                error(DiagnosticCode::GotoSkipsInitialization,
                      gotoStatement.statement->range,
                      "goto may not skip initialization of a variable visible at its target");
                break;
            }
        }
    }
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerExpr(ExprId exprId,
                                                         ValueType expectedType,
                                                         IrEnumId expectedEnum,
                                                         IrStructId expectedStruct,
                                                         IrArrayId expectedArray,
                                                         IrContainerId expectedMap,
                                                         IrReferenceId expectedReference,
                                                         IrRegister destination)
{
    auto value = lowerExprValue(
        exprId, expectedType, expectedEnum, expectedStruct, expectedArray, expectedMap, expectedReference, destination);
    if (editorIndex_ && exprId != kInvalidExprId && value.type != ValueType::Invalid)
    {
        editorIndex_->expression(exprId,
                                 {.type = value.type,
                                  .enumType = value.enumType,
                                  .structType = value.structType,
                                  .arrayType = value.arrayType,
                                  .containerType = value.containerType,
                                  .referenceType = value.referenceType});
    }
    return value;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerExprValue(ExprId exprId,
                                                              ValueType expectedType,
                                                              IrEnumId expectedEnum,
                                                              IrStructId expectedStruct,
                                                              IrArrayId expectedArray,
                                                              IrContainerId expectedMap,
                                                              IrReferenceId expectedReference,
                                                              IrRegister destination)
{
    // Keep cold aggregate construction outside this recursive dispatch frame.
    // An unoptimized ASan build otherwise reserves each field-initialization spill here.
    const auto invalid = []
    {
        return TypedValue{};
    };
    static_cast<void>(expectedReference);
    if (exprId == kInvalidExprId)
    {
        return invalid();
    }

    const Expr& expr = ast_.expr(exprId);
    switch (expr.kind)
    {
    case ExprKind::Error:
        return invalid();
    case ExprKind::IntegerLiteral:
        return lowerIntegerLiteral(expr, expectedType);
    case ExprKind::FloatLiteral:
        return lowerFloatLiteral(expr, expectedType);
    case ExprKind::CharacterLiteral:
        return lowerCharacterLiteral(expr);
    case ExprKind::StringLiteral:
        return lowerStringLiteral(expr);
    case ExprKind::BooleanLiteral:
        return emitBool(expr.booleanValue, expr.range);
    case ExprKind::Name:
        return lowerName(expr);
    case ExprKind::Type:
        error(DiagnosticCode::TypeNameNotRuntimeValue, expr.range, "a type name is not a runtime value");
        return invalid();
    case ExprKind::Unary:
        return lowerUnary(expr, expectedType);
    case ExprKind::Borrow:
        return lowerBorrow(expr);
    case ExprKind::Binary:
        return lowerBinary(expr, expectedType);
    case ExprKind::Conditional:
        return lowerConditional(expr, expectedType, expectedEnum, expectedStruct, expectedArray, expectedMap);
    case ExprKind::Call:
        return lowerCall(expr, destination);
    case ExprKind::Index:
        return lowerIndex(expr);
    case ExprKind::Member:
        return lowerMember(expr);
    case ExprKind::ArrayLiteral:
        if (expectedMap < program_.containerTypeCount())
        {
            if (isMapContainerKind(program_.containerType(expectedMap).kind) || expr.argumentCount != 0)
            {
                error(DiagnosticCode::ArrayLiteralRequiresArrayType,
                      expr.range,
                      "non-map containers permit only an empty [] initializer");
                return {};
            }
            const auto result =
                program_.addRegister(ValueType::Container, kInvalidIrStructId, kInvalidIrArrayId, expectedMap);
            program_.append(currentBlock_,
                            IrInstruction{.opcode = IrOpcode::MakeContainer,
                                          .range = expr.range,
                                          .result = result,
                                          .containerType = expectedMap});
            return {.reg = result, .type = ValueType::Container, .containerType = expectedMap};
        }
        return lowerArrayLiteral(expr, expectedArray);
    case ExprKind::Await:
        return lowerAwait(expr.first, expr.range);
    case ExprKind::Spawn:
        return lowerOperationOperand(expr.first, CallUse::Spawn);
    }
    return invalid();
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerIntegerLiteral(const Expr& expr, ValueType expectedType)
{
    const std::optional<std::uint64_t> magnitude = parseIntegerMagnitude(expr.text);
    const ValueType type = isIntegerType(expectedType) ? expectedType : ValueType::I32;
    if (!magnitude)
    {
        error(DiagnosticCode::InvalidIntegerLiteral, expr.range, "integer literal magnitude is invalid or too large");
        return {};
    }
    if (isSignedIntegerType(type))
    {
        if (*magnitude > static_cast<std::uint64_t>(signedIntegerMaximum(type)))
        {
            error(DiagnosticCode::IntegerLiteralOutOfRange,
                  expr.range,
                  "integer literal is outside the range of " + std::string(valueTypeName(type)));
            return {};
        }
        return emitSignedInteger(static_cast<std::int64_t>(*magnitude), type, expr.range);
    }
    if (*magnitude > unsignedIntegerMaximum(type))
    {
        error(DiagnosticCode::IntegerLiteralOutOfRange,
              expr.range,
              "integer literal is outside the range of " + std::string(valueTypeName(type)));
        return {};
    }
    return emitUnsignedInteger(*magnitude, type, expr.range);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerFloatLiteral(const Expr& expr, ValueType expectedType)
{
    auto digits = expr.text;
    std::string normalized;
    const auto separator = digits.find('_');
    if (separator != std::string_view::npos)
    {
        normalized.reserve(digits.size());
        normalized.append(digits.substr(0, separator));
        for (const char character : digits.substr(separator + 1))
        {
            if (character != '_')
            {
                normalized.push_back(character);
            }
        }
        digits = normalized;
    }

    double value = 0.0;
    const auto end = digits.data() + digits.size();
    const auto parsed = std::from_chars(digits.data(), end, value, std::chars_format::general);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(value))
    {
        error(DiagnosticCode::InvalidFloatingLiteral,
              expr.range,
              "floating literal is invalid or outside the finite f64 range");
        return {};
    }

    const ValueType type = isFloatingType(expectedType) ? expectedType : ValueType::F64;
    if (type == ValueType::F32)
    {
        const float narrowed = runtime::narrowFloating(value);
        if (!std::isfinite(narrowed))
        {
            error(DiagnosticCode::FloatingLiteralOutOfRange,
                  expr.range,
                  "floating literal is outside the finite f32 range");
            return {};
        }
        value = narrowed;
    }
    return emitFloat(value, type, expr.range);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerCharacterLiteral(const Expr& expr)
{
    const std::optional<std::uint32_t> value = decodeCharacterLiteral(expr.text);
    if (!value)
    {
        if (!diagnostics_.hasErrors())
        {
            error(DiagnosticCode::InternalFailure,
                  expr.range,
                  "character literal does not contain a valid Unicode scalar");
        }
        return {};
    }
    return emitChar(*value, expr.range);
}

std::optional<DecodedStringLiteral> SemanticAnalyzer::stringLiteralValue(const Expr& expr)
{
    auto value = readStringLiteral(expr.text, expr.operation);
    if (!value)
    {
        if (!diagnostics_.hasErrors())
        {
            error(DiagnosticCode::InternalFailure, expr.range, "string literal is invalid");
        }
    }
    return value;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerFunctionArgument(ExprId id)
{
    if (editorIndex_ || id == kInvalidExprId)
    {
        return lowerExpr(id);
    }
    const Expr& expr = ast_.expr(id);
    switch (expr.kind)
    {
    case ExprKind::Name:
        return lowerName(expr);
    case ExprKind::StringLiteral:
    {
        // Overload matching and call emission need the type and register.
        // The IR constant pool owns the literal after this call returns.
        const auto body = stringLiteralContents(expr.text, expr.operation);
        if (body && (expr.operation == TokenKind::RawStringLiteral || body->find('\\') == body->npos))
        {
            return {.reg = emitStringRegister(*body, expr.range), .type = ValueType::String};
        }
        return lowerStringLiteral(expr);
    }
    default:
        return lowerExpr(id);
    }
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerStringLiteral(const Expr& expr)
{
    auto value = stringLiteralValue(expr);
    if (!value)
    {
        return {};
    }
    return emitString(std::move(*value).takeString(), expr.range);
}

bool SemanticAnalyzer::prepareLocalRead(Symbol& symbol, SourceRange range)
{
    if (editorIndex_)
    {
        editorIndex_->use(range, symbol.declarationRange);
    }
    symbol.used = true;
    if (symbol.operation != kInvalidIrOperationId)
    {
        error(DiagnosticCode::OperationHandleDirectConsumptionRequired,
              range,
              "operation handles may only be consumed directly by await or all");
        return false;
    }
    return symbol.type == ValueType::Reference || checkDirectRead(symbol, range);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerName(const Expr& expr)
{
    if (expr.text == "_")
    {
        error(DiagnosticCode::DiscardNotReadable, expr.range, "discard '_' is not readable");
        return {};
    }

    Symbol* symbol = findSymbol(expr.text);
    if (symbol != nullptr)
    {
        if (!prepareLocalRead(*symbol, expr.range))
        {
            return {};
        }
        return TypedValue{
            .reg = symbol->reg,
            .type = symbol->type,
            .enumType = symbol->enumType,
            .structType = symbol->structType,
            .arrayType = symbol->arrayType,
            .containerType = symbol->containerType,
            .referenceType = symbol->referenceType,
            .constantI32 = symbol->constantI32,
            .constantSigned = symbol->constantSigned,
            .constantUnsigned = symbol->constantUnsigned,
            .constantFloat = symbol->constantFloat,
            .constantChar = symbol->constantChar,
            .constantString = symbol->constantString,
            .constantBool = symbol->constantBool,
            .refersToLocalStorage = !symbol->immutable && symbol->type != ValueType::Reference,
        };
    }

    GlobalSymbol* global = findGlobal(expr.text, &expr.range);
    if (global == nullptr)
    {
        if (findEnum(expr.text) != nullptr)
        {
            error(DiagnosticCode::TypeNameNotRuntimeValue, expr.range, "an enum type name is not a runtime value");
            return {};
        }
        if (findStruct(expr.text) != nullptr)
        {
            error(DiagnosticCode::TypeNameNotRuntimeValue, expr.range, "a struct type name is not a runtime value");
            return {};
        }
        error(DiagnosticCode::UnknownName, expr.range, "unknown variable or constant '" + std::string(expr.text) + "'");
        return {};
    }
    return lowerGlobalValue(*global, expr.range);
}

bool SemanticAnalyzer::expressionMayModifyStorage(ExprId expression) const
{
    std::uint32_t remaining = 32;
    return expressionMayModifyStorage(expression, remaining);
}

bool SemanticAnalyzer::expressionMayModifyStorage(ExprId expression, std::uint32_t& remaining) const
{
    if (expression == kInvalidExprId)
    {
        return false;
    }
    if (remaining == 0)
    {
        return true;
    }
    --remaining;
    const Expr& expr = ast_.expr(expression);
    switch (expr.kind)
    {
    case ExprKind::Error:
    case ExprKind::IntegerLiteral:
    case ExprKind::FloatLiteral:
    case ExprKind::CharacterLiteral:
    case ExprKind::StringLiteral:
    case ExprKind::BooleanLiteral:
    case ExprKind::Name:
    case ExprKind::Type:
        return false;
    case ExprKind::Unary:
        if (expr.operation == TokenKind::PlusPlus || expr.operation == TokenKind::MinusMinus)
        {
            return true;
        }
        [[fallthrough]];
    case ExprKind::Borrow:
    case ExprKind::Member:
        return expressionMayModifyStorage(expr.first, remaining);
    case ExprKind::Binary:
        return expressionMayModifyStorage(expr.first, remaining) || expressionMayModifyStorage(expr.second, remaining);
    case ExprKind::Index:
    case ExprKind::Conditional:
        return expressionMayModifyStorage(expr.first, remaining) ||
               expressionMayModifyStorage(expr.second, remaining) || expressionMayModifyStorage(expr.third, remaining);
    case ExprKind::ArrayLiteral:
        for (auto argument = expr.firstArgument; argument != kInvalidArgumentId;)
        {
            const auto& item = ast_.argument(argument);
            if (expressionMayModifyStorage(item.expression, remaining))
            {
                return true;
            }
            argument = item.next;
        }
        return false;
    default:
        return true;
    }
}

bool SemanticAnalyzer::validateArrayIndex(const ArraySymbol& array, const TypedValue& index, SourceRange range)
{
    const auto signedIndex = index.constantSigned.value_or(index.constantI32.value_or(0));
    if (signedIndex < 0)
    {
        error(DiagnosticCode::BoundsViolation, range, "array index cannot be negative");
        return false;
    }
    if (!array.dynamic && (index.constantSigned || index.constantI32 || index.constantUnsigned) &&
        index.constantUnsigned.value_or(static_cast<std::uint64_t>(signedIndex)) >= array.length)
    {
        error(DiagnosticCode::BoundsViolation, range, "array index is outside the fixed array length");
        return false;
    }
    return true;
}

bool SemanticAnalyzer::requireNonnegativeCoordinate(const TypedValue& value, SourceRange range)
{
    if ((value.constantSigned && *value.constantSigned < 0) || (value.constantI32 && *value.constantI32 < 0))
    {
        error(DiagnosticCode::BoundsViolation, range, "container coordinate or dimension cannot be negative");
        return false;
    }
    return true;
}

void SemanticAnalyzer::captureValue(TypedValue& value, SourceRange range)
{
    if (!value.refersToLocalStorage)
    {
        return;
    }
    const auto snapshot = program_.addRegister(
        value.type, value.structType, value.arrayType, value.containerType, value.referenceType, value.enumType);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::Move, .range = range, .result = snapshot, .first = value.reg});
    value.reg = snapshot;
    value.refersToLocalStorage = false;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerGlobalValue(GlobalSymbol& global, SourceRange range)
{
    global.used = true;
    if (!checkDirectRead(global, range))
    {
        return {};
    }
    if (analyzingGlobals_ && !global.initialized)
    {
        error(DiagnosticCode::GlobalInitializerReadsUninitializedSymbol,
              range,
              "global initializer reads a symbol before it is initialized");
        return {};
    }
    if (global.immutable)
    {
        if (isSignedIntegerType(global.type) && global.constantSigned)
        {
            if (global.type == ValueType::I32)
            {
                return emitI32(static_cast<std::int32_t>(*global.constantSigned), range, global.enumType);
            }
            return emitSignedInteger(*global.constantSigned, global.type, range, global.enumType);
        }
        if (isUnsignedIntegerType(global.type) && global.constantUnsigned)
        {
            return emitUnsignedInteger(*global.constantUnsigned, global.type, range, global.enumType);
        }
        if (isFloatingType(global.type) && global.constantFloat)
        {
            return emitFloat(*global.constantFloat, global.type, range);
        }
        if (global.type == ValueType::Char && global.constantChar)
        {
            return emitChar(*global.constantChar, range);
        }
        if (global.type == ValueType::String && global.constantString)
        {
            return emitString(*global.constantString, range);
        }
        if (global.type == ValueType::Bool && global.constantBool)
        {
            return emitBool(*global.constantBool, range);
        }
        if (!diagnostics_.hasErrors())
        {
            error(DiagnosticCode::InternalFailure,
                  range,
                  "constant value is unavailable because its initializer is invalid");
        }
        return {};
    }

    const IrRegister result = program_.addRegister(
        global.type, global.structType, global.arrayType, global.containerType, global.referenceType, global.enumType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::LoadGlobal,
                        .range = range,
                        .result = result,
                        .global = global.irGlobal,
                    });
    return TypedValue{
        .reg = result,
        .type = global.type,
        .enumType = global.enumType,
        .structType = global.structType,
        .arrayType = global.arrayType,
        .containerType = global.containerType,
        .referenceType = global.referenceType,
    };
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerUnary(const Expr& expr, ValueType expectedType)
{
    if (expr.operation == TokenKind::Minus && ast_.expr(expr.first).kind == ExprKind::IntegerLiteral)
    {
        return lowerNegativeIntegerLiteral(expr, expectedType);
    }
    if (expr.operation == TokenKind::PlusPlus || expr.operation == TokenKind::MinusMinus)
    {
        return lowerIncrement(expr);
    }
    if (ast_.expr(expr.first).kind == ExprKind::Unary)
    {
        return lowerUnaryChain(expr, expectedType);
    }
    TypedValue value = lowerExpr(expr.first, expectedType);
    lowerUnaryValue(expr, value);
    return value;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerUnaryChain(const Expr& expr, ValueType expectedType)
{
    const std::size_t base = expressionChain_.size();
    const Expr* next = &expr;
    do
    {
        expressionChain_.push_back(next);
        next = &ast_.expr(next->first);
    } while (next->kind == ExprKind::Unary && next->operation != TokenKind::PlusPlus &&
             next->operation != TokenKind::MinusMinus &&
             !(next->operation == TokenKind::Minus && ast_.expr(next->first).kind == ExprKind::IntegerLiteral));
    TypedValue value = lowerExpr(expressionChain_.back()->first, expectedType);
    while (expressionChain_.size() > base)
    {
        const Expr& unary = *expressionChain_.back();
        expressionChain_.pop_back();
        lowerUnaryValue(unary, value);
    }
    return value;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerNegativeIntegerLiteral(const Expr& expr, ValueType expectedType)
{
    const Expr& literal = ast_.expr(expr.first);
    const auto magnitude = parseIntegerMagnitude(literal.text);
    const ValueType type = isIntegerType(expectedType) ? expectedType : ValueType::I32;
    if (isUnsignedIntegerType(type))
    {
        error(DiagnosticCode::NegativeUnsignedIntegerLiteral,
              expr.range,
              "negative integer literal cannot have an unsigned type");
        return {};
    }
    const std::uint64_t minimumMagnitude = static_cast<std::uint64_t>(signedIntegerMaximum(type)) + 1U;
    if (!magnitude || *magnitude > minimumMagnitude)
    {
        error(DiagnosticCode::IntegerLiteralOutOfRange,
              expr.range,
              "negative integer literal is outside the range of " + std::string(valueTypeName(type)));
        return {};
    }
    const std::int64_t value =
        *magnitude == minimumMagnitude ? signedIntegerMinimum(type) : -static_cast<std::int64_t>(*magnitude);
    return emitSignedInteger(value, type, expr.range);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerIncrement(const Expr& expr)
{
    const Expr& operand = ast_.expr(expr.first);
    if (operand.kind == ExprKind::Member || operand.kind == ExprKind::Index)
    {
        const Statement update{
            .kind = StatementKind::Assignment,
            .range = expr.range,
            .operation = expr.operation == TokenKind::PlusPlus ? TokenKind::PlusEqual : TokenKind::MinusEqual,
            .firstExpression = expr.first,
        };
        TypedValue result;
        bool indexedProjection = false;
        if (storageMetadata(expr.first, &indexedProjection) && indexedProjection && !isDirectArrayIndex(operand))
        {
            lowerProjectedAssignment(update, operand, &result, expr.postfix);
            return result;
        }
        if (operand.kind == ExprKind::Member)
        {
            const Expr& owner = ast_.expr(operand.first);
            const ModuleId module =
                owner.kind == ExprKind::Name ? findIncludedModule(owner.text, &owner.range) : kInvalidModuleId;
            if (module != kInvalidModuleId)
            {
                lowerModuleGlobalAssignment(update, operand, module, &result, expr.postfix);
            }
            else
            {
                lowerStructFieldAssignment(update, operand, &result, expr.postfix);
            }
        }
        else
        {
            const Expr& owner = ast_.expr(operand.first);
            Symbol* indexedSymbol = owner.kind == ExprKind::Name ? findSymbol(owner.text, &owner.range) : nullptr;
            GlobalSymbol* indexedGlobal = owner.kind == ExprKind::Name && indexedSymbol == nullptr
                                              ? findGlobal(owner.text, &owner.range)
                                              : nullptr;
            if (owner.kind == ExprKind::Member)
            {
                const Expr& moduleOwner = ast_.expr(owner.first);
                const ModuleId module = moduleOwner.kind == ExprKind::Name
                                            ? findIncludedModule(moduleOwner.text, &moduleOwner.range)
                                            : kInvalidModuleId;
                if (module != kInvalidModuleId)
                {
                    indexedGlobal = findGlobal(module, owner.text, true, &owner.range);
                }
            }
            IrContainerId containerType =
                indexedSymbol != nullptr
                    ? indexedSymbol->containerType
                    : (indexedGlobal != nullptr ? indexedGlobal->containerType : kInvalidIrContainerId);
            if (indexedSymbol != nullptr && indexedSymbol->type == ValueType::Reference &&
                indexedSymbol->referenceType < program_.referenceTypeCount())
            {
                containerType = program_.referenceType(indexedSymbol->referenceType).target.containerType;
            }
            if (containerType != kInvalidIrContainerId)
            {
                lowerMapElementAssignment(update, operand, &result, expr.postfix);
            }
            else
            {
                lowerArrayElementAssignment(update, operand, &result, expr.postfix);
            }
        }
        return result;
    }
    if (operand.kind != ExprKind::Name)
    {
        error(DiagnosticCode::IncrementRequiresAssignableStorage,
              expr.range,
              "increment and decrement require an assignable variable");
        return {};
    }
    Symbol* symbol = findSymbol(operand.text, &operand.range);
    GlobalSymbol* global = symbol == nullptr ? findGlobal(operand.text, &operand.range) : nullptr;
    if (symbol == nullptr && global == nullptr)
    {
        error(DiagnosticCode::UnknownName, operand.range, "unknown variable '" + std::string(operand.text) + "'");
        return {};
    }
    if (symbol != nullptr)
    {
        symbol->used = true;
    }
    else
    {
        global->used = true;
    }
    if ((symbol != nullptr && symbol->immutable) || (global != nullptr && global->immutable))
    {
        error(DiagnosticCode::AssignmentToConstant,
              expr.range,
              "cannot modify constant '" + std::string(operand.text) + "'");
        return {};
    }
    const bool referenceTarget = symbol != nullptr && symbol->type == ValueType::Reference;
    IrTypeMetadata referencedType;
    if (referenceTarget)
    {
        if (symbol->referenceType >= program_.referenceTypeCount())
        {
            error(DiagnosticCode::InternalFailure, expr.range, "reference increment has invalid target metadata");
            return {};
        }
        const IrReferenceType& reference = program_.referenceType(symbol->referenceType);
        if (reference.readOnly)
        {
            error(DiagnosticCode::AssignmentThroughConstReference,
                  expr.range,
                  "cannot assign through a const ref binding");
            return {};
        }
        referencedType = reference.target;
    }
    else if (symbol != nullptr)
    {
        if (!checkDirectMutation(*symbol, operand.range))
        {
            return {};
        }
    }
    else if (!checkDirectMutation(*global, operand.range))
    {
        return {};
    }

    const ValueType targetType =
        referenceTarget ? referencedType.type : (symbol != nullptr ? symbol->type : global->type);
    const IrEnumId targetEnumType =
        referenceTarget ? referencedType.enumType : (symbol != nullptr ? symbol->enumType : global->enumType);
    if (targetEnumType != kInvalidIrEnumId)
    {
        error(DiagnosticCode::EnumIncrementForbidden,
              expr.range,
              "increment and decrement are not allowed for enum values");
        return {};
    }
    if (!isIntegerType(targetType) && !isFloatingType(targetType))
    {
        error(
            DiagnosticCode::IncrementRequiresNumeric, expr.range, "increment and decrement require a numeric variable");
        return {};
    }

    IrRegister currentValue = referenceTarget ? dereference(
                                                    TypedValue{
                                                        .reg = symbol->reg,
                                                        .type = ValueType::Reference,
                                                        .referenceType = symbol->referenceType,
                                                    },
                                                    operand.range)
                                                    .reg
                                              : (symbol != nullptr ? symbol->reg : program_.addRegister(targetType));
    if (global != nullptr)
    {
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::LoadGlobal,
                            .range = operand.range,
                            .result = currentValue,
                            .global = global->irGlobal,
                        });
    }

    IrRegister oldValue = kInvalidIrRegister;
    if (expr.postfix)
    {
        oldValue = program_.addRegister(targetType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::Move,
                            .range = expr.range,
                            .result = oldValue,
                            .first = currentValue,
                        });
    }

    const TypedValue one = isFloatingType(targetType)
                               ? emitFloat(1.0, targetType, expr.range)
                               : (isSignedIntegerType(targetType) ? emitSignedInteger(1, targetType, expr.range)
                                                                  : emitUnsignedInteger(1, targetType, expr.range));
    const IrRegister changed = program_.addRegister(targetType);
    program_.append(
        currentBlock_,
        IrInstruction{
            .opcode =
                isFloatingType(targetType)
                    ? (expr.operation == TokenKind::PlusPlus ? IrOpcode::AddFloat : IrOpcode::SubtractFloat)
                    : (expr.operation == TokenKind::PlusPlus ? IrOpcode::AddI32Checked : IrOpcode::SubtractI32Checked),
            .range = expr.range,
            .result = changed,
            .first = currentValue,
            .second = one.reg,
        });
    if (referenceTarget)
    {
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::StoreReference,
                            .range = expr.range,
                            .first = symbol->reg,
                            .second = changed,
                            .referenceType = symbol->referenceType,
                        });
    }
    else if (symbol != nullptr)
    {
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::Move,
                            .range = expr.range,
                            .result = symbol->reg,
                            .first = changed,
                        });
    }
    else
    {
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::StoreGlobal,
                            .range = expr.range,
                            .first = changed,
                            .global = global->irGlobal,
                        });
    }
    return TypedValue{
        .reg = expr.postfix ? oldValue : changed,
        .type = targetType,
    };
}

void SemanticAnalyzer::lowerUnaryValue(const Expr& expr, TypedValue& operand)
{
    if (operand.type == ValueType::Reference)
    {
        dereferenceInPlace(operand, ast_.expr(expr.first).range);
    }
    switch (expr.operation)
    {
    case TokenKind::Plus:
    {
        if (operand.enumType != kInvalidIrEnumId)
        {
            error(DiagnosticCode::OrdinaryEnumArithmeticForbidden,
                  expr.range,
                  "arithmetic is not allowed for enum values");
            operand = {};
            return;
        }
        if (!isIntegerType(operand.type) && !isFloatingType(operand.type))
        {
            error(DiagnosticCode::UnaryPlusRequiresNumeric, expr.range, "unary plus requires a numeric operand");
            operand = {};
            return;
        }
        return;
    }

    case TokenKind::Minus:
    {
        if (operand.enumType != kInvalidIrEnumId)
        {
            error(DiagnosticCode::OrdinaryEnumArithmeticForbidden,
                  expr.range,
                  "arithmetic is not allowed for enum values");
            operand = {};
            return;
        }
        if (isFloatingType(operand.type))
        {
            const IrRegister result = program_.addRegister(operand.type);
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::NegateFloat,
                                .range = expr.range,
                                .result = result,
                                .first = operand.reg,
                            });
            operand = TypedValue{
                .reg = result,
                .type = operand.type,
                .constantFloat = operand.constantFloat ? std::optional<double>(-*operand.constantFloat) : std::nullopt,
            };
            return;
        }
        if (!isSignedIntegerType(operand.type))
        {
            error(DiagnosticCode::UnaryMinusRequiresFloatOrSigned,
                  expr.range,
                  "unary minus requires a signed integer operand");
            operand = {};
            return;
        }
        if (operand.constantSigned == signedIntegerMinimum(operand.type) &&
            program_.integerOverflowMode() == IntegerOverflowMode::Checked)
        {
            error(DiagnosticCode::CompileTimeArithmeticOverflow,
                  expr.range,
                  "compile-time " + std::string(valueTypeName(operand.type)) + " negation overflow");
            operand = {};
            return;
        }
        const IrRegister result = program_.addRegister(operand.type);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::NegateI32Checked,
                            .range = expr.range,
                            .result = result,
                            .first = operand.reg,
                        });
        const auto constant = operand.constantSigned
                                  ? std::optional<std::int64_t>(wrapSignedInteger(
                                        runtime::wrappingNegate(*operand.constantSigned), operand.type))
                                  : std::nullopt;
        operand = TypedValue{
            .reg = result,
            .type = operand.type,
            .constantI32 = operand.type == ValueType::I32 && constant
                               ? std::optional<std::int32_t>(static_cast<std::int32_t>(*constant))
                               : std::nullopt,
            .constantSigned = constant,
        };
        return;
    }

    case TokenKind::Bang:
    case TokenKind::KwNot:
    {
        if (!requireType(operand, ValueType::Bool, expr.range))
        {
            operand = {};
            return;
        }
        const IrRegister result = program_.addRegister(ValueType::Bool);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::NotBool,
                            .range = expr.range,
                            .result = result,
                            .first = operand.reg,
                        });
        operand = TypedValue{
            .reg = result,
            .type = ValueType::Bool,
            .constantBool = operand.constantBool ? std::optional<bool>(!*operand.constantBool) : std::nullopt,
        };
        return;
    }

    case TokenKind::Tilde:
    {
        if (!isIntegerType(operand.type))
        {
            error(DiagnosticCode::BitwiseComplementRequiresInteger,
                  expr.range,
                  "bitwise complement requires an integer operand");
            operand = {};
            return;
        }
        if (operand.enumType != kInvalidIrEnumId && !enums_[operand.enumType].isFlags)
        {
            error(DiagnosticCode::EnumComplementRequiresFlags,
                  expr.range,
                  "bitwise complement is allowed only for flags enums");
            operand = {};
            return;
        }
        IrRegister rawOperand = operand.reg;
        if (operand.enumType != kInvalidIrEnumId)
        {
            rawOperand = program_.addRegister(operand.type);
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::Move,
                                .range = expr.range,
                                .result = rawOperand,
                                .first = operand.reg,
                            });
        }
        const IrRegister complement = program_.addRegister(operand.type);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::BitwiseNotI32,
                            .range = expr.range,
                            .result = complement,
                            .first = rawOperand,
                        });
        IrRegister result = complement;
        if (operand.enumType != kInvalidIrEnumId)
        {
            const std::uint64_t knownBits = enums_[operand.enumType].knownBits;
            const TypedValue mask =
                isSignedIntegerType(operand.type)
                    ? emitSignedInteger(static_cast<std::int64_t>(knownBits), operand.type, expr.range)
                    : emitUnsignedInteger(knownBits, operand.type, expr.range);
            const IrRegister masked = program_.addRegister(operand.type);
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::BitwiseAndI32,
                                .range = expr.range,
                                .result = masked,
                                .first = complement,
                                .second = mask.reg,
                            });
            result = program_.addRegister(operand.type,
                                          kInvalidIrStructId,
                                          kInvalidIrArrayId,
                                          kInvalidIrContainerId,
                                          kInvalidIrReferenceId,
                                          operand.enumType);
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::ValidateEnum,
                                .range = expr.range,
                                .result = result,
                                .first = masked,
                                .enumType = operand.enumType,
                            });
        }
        operand = TypedValue{
            .reg = result,
            .type = operand.type,
            .enumType = operand.enumType,
            .constantI32 =
                operand.type == ValueType::I32 && operand.constantSigned
                    ? std::optional<std::int32_t>(
                          operand.enumType == kInvalidIrEnumId
                              ? ~static_cast<std::int32_t>(*operand.constantSigned)
                              : static_cast<std::int32_t>(~static_cast<std::uint64_t>(*operand.constantSigned) &
                                                          enums_[operand.enumType].knownBits))
                    : std::nullopt,
            .constantSigned =
                operand.constantSigned
                    ? std::optional<std::int64_t>(
                          operand.enumType == kInvalidIrEnumId
                              ? ~*operand.constantSigned
                              : static_cast<std::int64_t>(~static_cast<std::uint64_t>(*operand.constantSigned) &
                                                          enums_[operand.enumType].knownBits))
                    : std::nullopt,
            .constantUnsigned = operand.constantUnsigned
                                    ? std::optional<std::uint64_t>((~*operand.constantUnsigned) &
                                                                   (operand.enumType == kInvalidIrEnumId
                                                                        ? unsignedIntegerMaximum(operand.type)
                                                                        : enums_[operand.enumType].knownBits))
                                    : std::nullopt,
        };
        return;
    }

    default:
        error(DiagnosticCode::InternalFailure, expr.range, "unsupported unary operation");
        operand = {};
        return;
    }
}

bool SemanticAnalyzer::validateIntegerDivisor(TokenKind operation, const TypedValue& right, SourceRange range)
{
    const bool division = operation == TokenKind::Slash || operation == TokenKind::SlashEqual;
    const bool remainder = operation == TokenKind::Percent || operation == TokenKind::PercentEqual;
    if ((!division && !remainder) || !isIntegerType(right.type) || right.enumType != kInvalidIrEnumId)
    {
        return true;
    }

    // The numerator need not be constant to prove a zero-divisor fault.
    if (right.constantSigned != 0 && right.constantUnsigned != 0)
    {
        return true;
    }
    error(DiagnosticCode::CompileTimeZeroDivisor,
          range,
          division ? "compile-time integer division by zero" : "compile-time integer remainder by zero");
    return false;
}

bool SemanticAnalyzer::validateShiftOperands(ValueType leftType,
                                             IrEnumId leftEnumType,
                                             const TypedValue& right,
                                             SourceRange range)
{
    if (leftType == ValueType::Invalid || right.type == ValueType::Invalid)
    {
        return false;
    }
    if (!isIntegerType(leftType) || !isIntegerType(right.type) || leftEnumType != kInvalidIrEnumId ||
        right.enumType != kInvalidIrEnumId)
    {
        error(
            DiagnosticCode::IntegerOperatorRequiresInteger, range, "shift operators require built-in integer operands");
        return false;
    }

    const std::uint32_t width = integerBitWidth(leftType);
    const bool invalidSignedCount =
        right.constantSigned &&
        (*right.constantSigned < 0 || static_cast<std::uint64_t>(*right.constantSigned) >= width);
    const bool invalidUnsignedCount = right.constantUnsigned && *right.constantUnsigned >= width;
    if (invalidSignedCount || invalidUnsignedCount)
    {
        error(DiagnosticCode::CompileTimeShiftCountOutOfRange,
              range,
              "compile-time shift count must satisfy 0 <= count < " + std::to_string(width));
        return false;
    }
    return true;
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerShift(TokenKind operation, TypedValue left, TypedValue right, SourceRange range)
{
    if (!validateShiftOperands(left.type, left.enumType, right, range))
    {
        return {};
    }

    std::optional<std::uint32_t> constantCount;
    if (right.constantSigned)
    {
        constantCount = static_cast<std::uint32_t>(*right.constantSigned);
    }
    else if (right.constantUnsigned)
    {
        constantCount = static_cast<std::uint32_t>(*right.constantUnsigned);
    }

    std::optional<std::int32_t> constantI32;
    std::optional<std::int64_t> constantSigned;
    std::optional<std::uint64_t> constantUnsigned;
    if (constantCount && left.constantSigned)
    {
        std::int64_t calculated = 0;
        const ConstantIntegerFault fault = evaluateSignedShift(
            operation, *left.constantSigned, *constantCount, left.type, calculated, program_.integerOverflowMode());
        if (fault == ConstantIntegerFault::InvalidShiftCount)
        {
            error(DiagnosticCode::CompileTimeShiftCountOutOfRange,
                  range,
                  "compile-time shift count must satisfy 0 <= count < " + std::to_string(integerBitWidth(left.type)));
            return {};
        }
        if (fault == ConstantIntegerFault::Overflow || fault == ConstantIntegerFault::Underflow)
        {
            error(DiagnosticCode::CompileTimeArithmeticOverflow,
                  range,
                  fault == ConstantIntegerFault::Underflow
                      ? "compile-time left shift underflows " + std::string(valueTypeName(left.type))
                      : "compile-time left shift overflows " + std::string(valueTypeName(left.type)));
            return {};
        }
        constantSigned = calculated;
        if (left.type == ValueType::I32)
        {
            constantI32 = static_cast<std::int32_t>(calculated);
        }
    }
    else if (constantCount && left.constantUnsigned)
    {
        std::uint64_t calculated = 0;
        const ConstantIntegerFault fault = evaluateUnsignedShift(
            operation, *left.constantUnsigned, *constantCount, left.type, calculated, program_.integerOverflowMode());
        if (fault == ConstantIntegerFault::InvalidShiftCount)
        {
            error(DiagnosticCode::CompileTimeShiftCountOutOfRange,
                  range,
                  "compile-time shift count must satisfy 0 <= count < " + std::to_string(integerBitWidth(left.type)));
            return {};
        }
        if (fault == ConstantIntegerFault::Overflow)
        {
            error(DiagnosticCode::CompileTimeArithmeticOverflow,
                  range,
                  "compile-time left shift overflows " + std::string(valueTypeName(left.type)));
            return {};
        }
        constantUnsigned = calculated;
    }

    const IrRegister result = program_.addRegister(left.type);
    program_.append(
        currentBlock_,
        IrInstruction{
            .opcode = operation == TokenKind::ShiftLeft ? IrOpcode::ShiftLeftChecked : IrOpcode::ShiftRightChecked,
            .range = range,
            .result = result,
            .first = left.reg,
            .second = right.reg,
        });
    return TypedValue{
        .reg = result,
        .type = left.type,
        .constantI32 = constantI32,
        .constantSigned = constantSigned,
        .constantUnsigned = constantUnsigned,
    };
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerBinaryTree(const Expr& expr, ValueType expectedType)
{
    const std::size_t frameBase = binaryFrames_.size();
    const Expr* next = &expr;
    TypedValue value;
    while (true)
    {
        std::size_t instructionHint = 0;
        while (next->kind == ExprKind::Binary)
        {
            std::size_t instructionsPerNode = 2;
            switch (next->operation)
            {
            case TokenKind::AmpersandAmpersand:
            case TokenKind::KwAnd:
            case TokenKind::PipePipe:
            case TokenKind::KwOr:
                expectedType = ValueType::Invalid;
                instructionsPerNode = 0;
                break;
            case TokenKind::ShiftLeft:
            case TokenKind::ShiftRight:
                expectedType = isIntegerType(expectedType) ? expectedType : ValueType::Invalid;
                break;
            default:
                expectedType =
                    (isIntegerType(expectedType) || isFloatingType(expectedType)) ? expectedType : ValueType::Invalid;
                break;
            }
            instructionHint += instructionsPerNode;
            binaryFrames_.push_back(BinaryFrame{.expression = next, .expectedType = expectedType});
            next = &ast_.expr(next->first);
        }
        // Straight-line operators give a cheap capacity hint. Branching trees
        // retain ordinary growth because their right subtrees can differ widely.
        program_.reserveAdditionalInstructions(instructionHint);
        const ExprId operand = binaryFrames_.back().awaitingRight ? binaryFrames_.back().expression->second
                                                                  : binaryFrames_.back().expression->first;
        value = lowerExpr(operand, expectedType);

        while (true)
        {
            if (binaryFrames_.size() == frameBase)
            {
                return value;
            }
            if (resumeBinaryFrame(value))
            {
                const BinaryFrame frame = binaryFrames_.back();
                next = &ast_.expr(frame.expression->second);
                expectedType = isShiftOperation(frame.expression->operation) ? ValueType::Invalid : frame.expectedType;
                break;
            }
        }
    }
}

bool SemanticAnalyzer::resumeBinaryFrame(TypedValue& value)
{
    // Nested non-binary operands may grow the shared scratch vectors. Keep
    // indices and a small frame copy, never references across lowerExpr.
    BinaryFrame frame = binaryFrames_.back();
    const Expr& binary = *frame.expression;
    const bool logical = binary.operation == TokenKind::AmpersandAmpersand || binary.operation == TokenKind::KwAnd ||
                         binary.operation == TokenKind::PipePipe || binary.operation == TokenKind::KwOr;
    const ExprId child = frame.awaitingRight ? binary.second : binary.first;
    dereferenceInPlace(value, ast_.expr(child).range);
    if (!frame.awaitingRight)
    {
        if (logical)
        {
            if (!beginLogical(binary, value, frame.logicalResult, frame.logicalEnd))
            {
                binaryFrames_.pop_back();
                value = {};
                return false;
            }
        }
        else if (value.refersToLocalStorage && expressionMayModifyStorage(binary.second))
        {
            captureValue(value, ast_.expr(binary.first).range);
        }
        if (logical)
        {
            frame.leftConstant = value.constantBool;
        }
        else
        {
            binaryLeftValues_.push_back(std::move(value));
        }
        frame.awaitingRight = true;
        binaryFrames_.back() = frame;
        return true;
    }
    binaryFrames_.pop_back();
    if (logical)
    {
        value = finishLogical(binary, frame.leftConstant, value, frame.logicalResult, frame.logicalEnd);
    }
    else
    {
        TypedValue left = std::move(binaryLeftValues_.back());
        binaryLeftValues_.pop_back();
        value = isShiftOperation(binary.operation)
                    ? lowerShift(binary.operation, std::move(left), std::move(value), binary.range)
                    : lowerBinaryValues(binary, left, value);
    }
    return false;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerBinary(const Expr& expr, ValueType expectedType)
{
    // Shallow expressions need no traversal allocation; deeper trees use shared
    // scratch. This caps C++ recursion without imposing a source-depth limit.
    constexpr std::uint8_t kInlineBinaryDepth = 8;
    if (binaryRecursionDepth_ >= kInlineBinaryDepth)
    {
        return lowerBinaryTree(expr, expectedType);
    }
    ++binaryRecursionDepth_;

    struct DepthGuard
    {
        std::uint8_t& depth;

        ~DepthGuard()
        {
            --depth;
        }
    } guard{binaryRecursionDepth_};

    return lowerBinaryInline(expr, expectedType);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerBinaryInline(const Expr& expr, ValueType expectedType)
{

    if (expr.operation == TokenKind::AmpersandAmpersand || expr.operation == TokenKind::KwAnd ||
        expr.operation == TokenKind::PipePipe || expr.operation == TokenKind::KwOr)
    {
        return lowerLogical(expr);
    }

    if (isShiftOperation(expr.operation))
    {
        const ValueType leftExpectation = isIntegerType(expectedType) ? expectedType : ValueType::Invalid;
        TypedValue left = lowerExpr(expr.first, leftExpectation);
        dereferenceInPlace(left, ast_.expr(expr.first).range);
        if (left.refersToLocalStorage && expressionMayModifyStorage(expr.second))
        {
            captureValue(left, ast_.expr(expr.first).range);
        }
        TypedValue right = lowerExpr(expr.second);
        dereferenceInPlace(right, ast_.expr(expr.second).range);
        return lowerShift(expr.operation, left, right, expr.range);
    }

    const ValueType operandExpectation =
        (isIntegerType(expectedType) || isFloatingType(expectedType)) ? expectedType : ValueType::Invalid;
    TypedValue left = lowerExpr(expr.first, operandExpectation);
    dereferenceInPlace(left, ast_.expr(expr.first).range);
    if (left.refersToLocalStorage && expressionMayModifyStorage(expr.second))
    {
        captureValue(left, ast_.expr(expr.first).range);
    }
    TypedValue right = lowerExpr(expr.second, operandExpectation);
    dereferenceInPlace(right, ast_.expr(expr.second).range);

    return lowerBinaryValues(expr, left, right);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerBinaryValues(const Expr& expr, TypedValue& left, TypedValue& right)
{
    if (left.structType != kInvalidIrStructId || right.structType != kInvalidIrStructId)
    {
        if (left.type != ValueType::Invalid && right.type != ValueType::Invalid)
        {
            error(DiagnosticCode::AggregateOperatorForbidden,
                  expr.range,
                  "whole-struct operators, including equality, are not allowed");
        }
        return {};
    }
    if (left.arrayType != kInvalidIrArrayId || right.arrayType != kInvalidIrArrayId)
    {
        if (left.type != ValueType::Invalid && right.type != ValueType::Invalid)
        {
            error(DiagnosticCode::AggregateOperatorForbidden,
                  expr.range,
                  "whole-array operators, including equality, are not allowed");
        }
        return {};
    }

    const bool equality = expr.operation == TokenKind::EqualEqual || expr.operation == TokenKind::BangEqual;
    if (equality && left.type == ValueType::Bool && right.type == ValueType::Bool)
    {
        const IrRegister result = program_.addRegister(ValueType::Bool);
        program_.append(
            currentBlock_,
            IrInstruction{
                .opcode = expr.operation == TokenKind::EqualEqual ? IrOpcode::EqualBool : IrOpcode::NotEqualBool,
                .range = expr.range,
                .result = result,
                .first = left.reg,
                .second = right.reg,
            });
        std::optional<bool> constant;
        if (left.constantBool && right.constantBool)
        {
            constant = expr.operation == TokenKind::EqualEqual ? *left.constantBool == *right.constantBool
                                                               : *left.constantBool != *right.constantBool;
        }
        return TypedValue{.reg = result, .type = ValueType::Bool, .constantBool = constant};
    }

    if (left.type == ValueType::String || right.type == ValueType::String)
    {
        if (left.type != ValueType::String || right.type != ValueType::String)
        {
            if (left.type != ValueType::Invalid && right.type != ValueType::Invalid)
            {
                error(DiagnosticCode::StringOperandsRequired,
                      expr.range,
                      "string operators require string operands on both sides");
            }
            return {};
        }

        IrOpcode opcode;
        ValueType resultType = ValueType::Bool;
        switch (expr.operation)
        {
        case TokenKind::Plus:
            opcode = IrOpcode::ConcatString;
            resultType = ValueType::String;
            break;
        case TokenKind::EqualEqual:
            opcode = IrOpcode::EqualString;
            break;
        case TokenKind::BangEqual:
            opcode = IrOpcode::NotEqualString;
            break;
        case TokenKind::Less:
            opcode = IrOpcode::LessString;
            break;
        case TokenKind::LessEqual:
            opcode = IrOpcode::LessEqualString;
            break;
        case TokenKind::Greater:
            opcode = IrOpcode::GreaterString;
            break;
        case TokenKind::GreaterEqual:
            opcode = IrOpcode::GreaterEqualString;
            break;
        default:
            error(DiagnosticCode::StringOperatorUnsupported,
                  expr.range,
                  "this operator is not valid for string operands");
            return {};
        }

        // Keep optimizer knowledge separate from eligibility for a language constant declaration.
        if (resultType == ValueType::Bool)
        {
            const auto known = [&](const TypedValue& operand) -> std::optional<std::string_view>
            {
                return operand.constantString ? std::string_view(*operand.constantString)
                                              : reachingStringLiteral(operand.reg);
            };
            const auto lhs = known(left);
            const auto rhs = known(right);
            if (lhs && rhs)
            {
                bool comparison = false;
                switch (opcode)
                {
                case IrOpcode::EqualString:
                    comparison = *lhs == *rhs;
                    break;
                case IrOpcode::NotEqualString:
                    comparison = *lhs != *rhs;
                    break;
                case IrOpcode::LessString:
                    comparison = *lhs < *rhs;
                    break;
                case IrOpcode::LessEqualString:
                    comparison = *lhs <= *rhs;
                    break;
                case IrOpcode::GreaterString:
                    comparison = *lhs > *rhs;
                    break;
                case IrOpcode::GreaterEqualString:
                    comparison = *lhs >= *rhs;
                    break;
                default:
                    break;
                }
                auto result = emitBool(comparison, expr.range);
                if (!left.constantString || !right.constantString)
                {
                    result.constantBool.reset();
                }
                return result;
            }
        }
        std::optional<std::string> constantString;
        if (opcode == IrOpcode::ConcatString && left.constantString && right.constantString)
        {
            constantString = *left.constantString + *right.constantString;
        }

        const IrRegister result = program_.addRegister(resultType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = opcode,
                            .range = expr.range,
                            .result = result,
                            .first = left.reg,
                            .second = right.reg,
                        });
        return TypedValue{
            .reg = result,
            .type = resultType,
            .constantString = std::move(constantString),
        };
    }

    if (left.type == ValueType::Char || right.type == ValueType::Char)
    {
        if (left.type != ValueType::Char || right.type != ValueType::Char)
        {
            if (left.type != ValueType::Invalid && right.type != ValueType::Invalid)
            {
                error(DiagnosticCode::CharComparisonRequiresChar,
                      expr.range,
                      "char operands may only be compared with char operands");
            }
            return {};
        }

        IrOpcode opcode;
        switch (expr.operation)
        {
        case TokenKind::EqualEqual:
            opcode = IrOpcode::EqualChar;
            break;
        case TokenKind::BangEqual:
            opcode = IrOpcode::NotEqualChar;
            break;
        case TokenKind::Less:
            opcode = IrOpcode::LessChar;
            break;
        case TokenKind::LessEqual:
            opcode = IrOpcode::LessEqualChar;
            break;
        case TokenKind::Greater:
            opcode = IrOpcode::GreaterChar;
            break;
        case TokenKind::GreaterEqual:
            opcode = IrOpcode::GreaterEqualChar;
            break;
        default:
            error(DiagnosticCode::CharArithmeticForbidden, expr.range, "char arithmetic is not allowed");
            return {};
        }

        std::optional<bool> constantBool;
        if (left.constantChar && right.constantChar)
        {
            switch (expr.operation)
            {
            case TokenKind::EqualEqual:
                constantBool = *left.constantChar == *right.constantChar;
                break;
            case TokenKind::BangEqual:
                constantBool = *left.constantChar != *right.constantChar;
                break;
            case TokenKind::Less:
                constantBool = *left.constantChar < *right.constantChar;
                break;
            case TokenKind::LessEqual:
                constantBool = *left.constantChar <= *right.constantChar;
                break;
            case TokenKind::Greater:
                constantBool = *left.constantChar > *right.constantChar;
                break;
            case TokenKind::GreaterEqual:
                constantBool = *left.constantChar >= *right.constantChar;
                break;
            default:
                break;
            }
        }

        const IrRegister result = program_.addRegister(ValueType::Bool);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = opcode,
                            .range = expr.range,
                            .result = result,
                            .first = left.reg,
                            .second = right.reg,
                        });
        return TypedValue{
            .reg = result,
            .type = ValueType::Bool,
            .constantBool = constantBool,
        };
    }

    if (left.enumType != kInvalidIrEnumId || right.enumType != kInvalidIrEnumId)
    {
        if (left.enumType == kInvalidIrEnumId || left.enumType != right.enumType)
        {
            if (left.type != ValueType::Invalid && right.type != ValueType::Invalid)
            {
                error(
                    DiagnosticCode::EnumOperandTypeMismatch, expr.range, "enum operands must have the same enum type");
            }
            return {};
        }
        const EnumSymbol& enumType = enums_[left.enumType];
        IrOpcode opcode;
        bool comparison = false;
        switch (expr.operation)
        {
        case TokenKind::EqualEqual:
            opcode = IrOpcode::EqualI32;
            comparison = true;
            break;
        case TokenKind::BangEqual:
            opcode = IrOpcode::NotEqualI32;
            comparison = true;
            break;
        case TokenKind::Less:
            opcode = IrOpcode::LessI32;
            comparison = true;
            break;
        case TokenKind::LessEqual:
            opcode = IrOpcode::LessEqualI32;
            comparison = true;
            break;
        case TokenKind::Greater:
            opcode = IrOpcode::GreaterI32;
            comparison = true;
            break;
        case TokenKind::GreaterEqual:
            opcode = IrOpcode::GreaterEqualI32;
            comparison = true;
            break;
        case TokenKind::Ampersand:
            if (!enumType.isFlags)
            {
                error(DiagnosticCode::NonFlagsBitwiseForbidden,
                      expr.range,
                      "bitwise operations are allowed only for flags enums");
                return {};
            }
            opcode = IrOpcode::BitwiseAndI32;
            break;
        case TokenKind::Pipe:
            if (!enumType.isFlags)
            {
                error(DiagnosticCode::NonFlagsBitwiseForbidden,
                      expr.range,
                      "bitwise operations are allowed only for flags enums");
                return {};
            }
            opcode = IrOpcode::BitwiseOrI32;
            break;
        case TokenKind::Caret:
            if (!enumType.isFlags)
            {
                error(DiagnosticCode::NonFlagsBitwiseForbidden,
                      expr.range,
                      "bitwise operations are allowed only for flags enums");
                return {};
            }
            opcode = IrOpcode::BitwiseXorI32;
            break;
        default:
            error(DiagnosticCode::OrdinaryEnumArithmeticForbidden,
                  expr.range,
                  "arithmetic is not allowed for enum values");
            return {};
        }

        const IrRegister result = comparison ? program_.addRegister(ValueType::Bool)
                                             : program_.addRegister(left.type,
                                                                    kInvalidIrStructId,
                                                                    kInvalidIrArrayId,
                                                                    kInvalidIrContainerId,
                                                                    kInvalidIrReferenceId,
                                                                    left.enumType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = opcode,
                            .range = expr.range,
                            .result = result,
                            .first = left.reg,
                            .second = right.reg,
                        });

        std::optional<std::int64_t> constantSigned;
        std::optional<std::uint64_t> constantUnsigned;
        std::optional<bool> constantBool;
        if (isSignedIntegerType(left.type) && left.constantSigned && right.constantSigned)
        {
            const std::int64_t lhs = *left.constantSigned;
            const std::int64_t rhs = *right.constantSigned;
            switch (expr.operation)
            {
            case TokenKind::EqualEqual:
                constantBool = lhs == rhs;
                break;
            case TokenKind::BangEqual:
                constantBool = lhs != rhs;
                break;
            case TokenKind::Less:
                constantBool = lhs < rhs;
                break;
            case TokenKind::LessEqual:
                constantBool = lhs <= rhs;
                break;
            case TokenKind::Greater:
                constantBool = lhs > rhs;
                break;
            case TokenKind::GreaterEqual:
                constantBool = lhs >= rhs;
                break;
            case TokenKind::Ampersand:
                constantSigned = lhs & rhs;
                break;
            case TokenKind::Pipe:
                constantSigned = lhs | rhs;
                break;
            case TokenKind::Caret:
                constantSigned = lhs ^ rhs;
                break;
            default:
                break;
            }
        }
        else if (isUnsignedIntegerType(left.type) && left.constantUnsigned && right.constantUnsigned)
        {
            const std::uint64_t lhs = *left.constantUnsigned;
            const std::uint64_t rhs = *right.constantUnsigned;
            switch (expr.operation)
            {
            case TokenKind::EqualEqual:
                constantBool = lhs == rhs;
                break;
            case TokenKind::BangEqual:
                constantBool = lhs != rhs;
                break;
            case TokenKind::Less:
                constantBool = lhs < rhs;
                break;
            case TokenKind::LessEqual:
                constantBool = lhs <= rhs;
                break;
            case TokenKind::Greater:
                constantBool = lhs > rhs;
                break;
            case TokenKind::GreaterEqual:
                constantBool = lhs >= rhs;
                break;
            case TokenKind::Ampersand:
                constantUnsigned = lhs & rhs;
                break;
            case TokenKind::Pipe:
                constantUnsigned = lhs | rhs;
                break;
            case TokenKind::Caret:
                constantUnsigned = lhs ^ rhs;
                break;
            default:
                break;
            }
        }
        return TypedValue{
            .reg = result,
            .type = comparison ? ValueType::Bool : left.type,
            .enumType = comparison ? kInvalidIrEnumId : left.enumType,
            .constantSigned = constantSigned,
            .constantUnsigned = constantUnsigned,
            .constantBool = constantBool,
        };
    }

    if (isFloatingType(left.type) || isFloatingType(right.type))
    {
        if (!isFloatingType(left.type) || !isFloatingType(right.type))
        {
            if (left.type != ValueType::Invalid && right.type != ValueType::Invalid)
            {
                error(DiagnosticCode::MixedIntegerFloatRequiresConversion,
                      expr.range,
                      "integer and floating operands require an explicit conversion");
            }
            return {};
        }
        if (left.type != right.type)
        {
            convertImplicitInPlace(left, ValueType::F64, ast_.expr(expr.first).range);
            convertImplicitInPlace(right, ValueType::F64, ast_.expr(expr.second).range);
            if (left.type == ValueType::Invalid || right.type == ValueType::Invalid)
            {
                return {};
            }
        }
        IrOpcode opcode;
        ValueType resultType = left.type;
        bool negateResult = false;
        switch (expr.operation)
        {
        case TokenKind::Plus:
            opcode = IrOpcode::AddFloat;
            break;
        case TokenKind::Minus:
            opcode = IrOpcode::SubtractFloat;
            break;
        case TokenKind::Star:
            opcode = IrOpcode::MultiplyFloat;
            break;
        case TokenKind::Slash:
            opcode = IrOpcode::DivideFloat;
            break;
        case TokenKind::EqualEqual:
            opcode = IrOpcode::EqualFloat;
            resultType = ValueType::Bool;
            break;
        case TokenKind::BangEqual:
            opcode = IrOpcode::EqualFloat;
            resultType = ValueType::Bool;
            negateResult = true;
            break;
        case TokenKind::Less:
            opcode = IrOpcode::LessFloat;
            resultType = ValueType::Bool;
            break;
        case TokenKind::LessEqual:
            opcode = IrOpcode::LessEqualFloat;
            resultType = ValueType::Bool;
            break;
        case TokenKind::Greater:
            opcode = IrOpcode::GreaterFloat;
            resultType = ValueType::Bool;
            break;
        case TokenKind::GreaterEqual:
            opcode = IrOpcode::GreaterEqualFloat;
            resultType = ValueType::Bool;
            break;
        default:
            error(DiagnosticCode::FloatingOperatorUnsupported,
                  expr.range,
                  "this operator is not valid for floating operands");
            return {};
        }

        std::optional<double> constantFloat;
        std::optional<bool> constantBool;
        if (left.constantFloat && right.constantFloat)
        {
            const double lhs = *left.constantFloat;
            const double rhs = *right.constantFloat;
            if (resultType == ValueType::Bool)
            {
                switch (expr.operation)
                {
                case TokenKind::EqualEqual:
                    constantBool = lhs == rhs;
                    break;
                case TokenKind::BangEqual:
                    constantBool = lhs != rhs;
                    break;
                case TokenKind::Less:
                    constantBool = lhs < rhs;
                    break;
                case TokenKind::LessEqual:
                    constantBool = lhs <= rhs;
                    break;
                case TokenKind::Greater:
                    constantBool = lhs > rhs;
                    break;
                case TokenKind::GreaterEqual:
                    constantBool = lhs >= rhs;
                    break;
                default:
                    break;
                }
            }
            else
            {
                const auto calculate = [&](auto first, auto second, auto& result)
                {
                    switch (expr.operation)
                    {
                    case TokenKind::Plus:
                        runtime::calculateFloating<runtime::FloatingOperation::Add>(first, second, result);
                        break;
                    case TokenKind::Minus:
                        runtime::calculateFloating<runtime::FloatingOperation::Subtract>(first, second, result);
                        break;
                    case TokenKind::Star:
                        runtime::calculateFloating<runtime::FloatingOperation::Multiply>(first, second, result);
                        break;
                    case TokenKind::Slash:
                        runtime::calculateFloating<runtime::FloatingOperation::Divide>(first, second, result);
                        break;
                    default:
                        break;
                    }
                };
                double calculated = 0.0;
                if (left.type == ValueType::F32)
                {
                    volatile float calculated32 = 0.0F;
                    calculate(static_cast<float>(lhs), static_cast<float>(rhs), calculated32);
                    calculated = static_cast<double>(calculated32);
                }
                else
                {
                    calculate(lhs, rhs, calculated);
                }
                constantFloat = calculated;
            }
        }

        const IrRegister operationResult = program_.addRegister(resultType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = opcode,
                            .range = expr.range,
                            .result = operationResult,
                            .first = left.reg,
                            .second = right.reg,
                        });
        IrRegister result = operationResult;
        if (negateResult)
        {
            result = program_.addRegister(ValueType::Bool);
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::NotBool,
                                .range = expr.range,
                                .result = result,
                                .first = operationResult,
                            });
        }
        return TypedValue{
            .reg = result,
            .type = resultType,
            .constantFloat = constantFloat,
            .constantBool = constantBool,
        };
    }

    if (!isIntegerType(left.type) || !isIntegerType(right.type))
    {
        if (left.type != ValueType::Invalid && right.type != ValueType::Invalid)
        {
            error(DiagnosticCode::IntegerOperatorRequiresInteger,
                  expr.range,
                  "integer operator requires integer operands");
        }
        return {};
    }
    if (left.type != right.type)
    {
        const bool sameSignedFamily = isSignedIntegerType(left.type) && isSignedIntegerType(right.type);
        const bool sameUnsignedFamily = isUnsignedIntegerType(left.type) && isUnsignedIntegerType(right.type);
        if (!sameSignedFamily && !sameUnsignedFamily)
        {
            error(DiagnosticCode::SignednessMismatchRequiresConversion,
                  expr.range,
                  "signed and unsigned integer operands require an explicit conversion");
            return {};
        }
        const ValueType commonType = integerBitWidth(left.type) >= integerBitWidth(right.type) ? left.type : right.type;
        convertImplicitInPlace(left, commonType, ast_.expr(expr.first).range);
        convertImplicitInPlace(right, commonType, ast_.expr(expr.second).range);
        if (left.type == ValueType::Invalid || right.type == ValueType::Invalid)
        {
            return {};
        }
    }

    if (!validateIntegerDivisor(expr.operation, right, expr.range))
    {
        return {};
    }

    IrOpcode opcode;
    ValueType resultType = left.type;
    switch (expr.operation)
    {
    case TokenKind::Plus:
        opcode = IrOpcode::AddI32Checked;
        break;
    case TokenKind::Minus:
        opcode = IrOpcode::SubtractI32Checked;
        break;
    case TokenKind::Star:
        opcode = IrOpcode::MultiplyI32Checked;
        break;
    case TokenKind::Slash:
        opcode = IrOpcode::DivideI32Checked;
        break;
    case TokenKind::Percent:
        opcode = IrOpcode::RemainderI32Checked;
        break;
    case TokenKind::Ampersand:
        opcode = IrOpcode::BitwiseAndI32;
        break;
    case TokenKind::Pipe:
        opcode = IrOpcode::BitwiseOrI32;
        break;
    case TokenKind::Caret:
        opcode = IrOpcode::BitwiseXorI32;
        break;
    case TokenKind::EqualEqual:
        opcode = IrOpcode::EqualI32;
        resultType = ValueType::Bool;
        break;
    case TokenKind::BangEqual:
        opcode = IrOpcode::NotEqualI32;
        resultType = ValueType::Bool;
        break;
    case TokenKind::Less:
        opcode = IrOpcode::LessI32;
        resultType = ValueType::Bool;
        break;
    case TokenKind::LessEqual:
        opcode = IrOpcode::LessEqualI32;
        resultType = ValueType::Bool;
        break;
    case TokenKind::Greater:
        opcode = IrOpcode::GreaterI32;
        resultType = ValueType::Bool;
        break;
    case TokenKind::GreaterEqual:
        opcode = IrOpcode::GreaterEqualI32;
        resultType = ValueType::Bool;
        break;
    default:
        error(DiagnosticCode::InternalFailure, expr.range, "this operator is not valid for integer operands");
        return {};
    }

    std::optional<std::int32_t> constantI32;
    std::optional<std::int64_t> constantSigned;
    std::optional<std::uint64_t> constantUnsigned;
    std::optional<bool> constantBool;
    if (isSignedIntegerType(left.type) && left.constantSigned && right.constantSigned)
    {
        const std::int64_t lhs = *left.constantSigned;
        const std::int64_t rhs = *right.constantSigned;
        if (resultType == ValueType::Bool)
        {
            switch (expr.operation)
            {
            case TokenKind::EqualEqual:
                constantBool = lhs == rhs;
                break;
            case TokenKind::BangEqual:
                constantBool = lhs != rhs;
                break;
            case TokenKind::Less:
                constantBool = lhs < rhs;
                break;
            case TokenKind::LessEqual:
                constantBool = lhs <= rhs;
                break;
            case TokenKind::Greater:
                constantBool = lhs > rhs;
                break;
            case TokenKind::GreaterEqual:
                constantBool = lhs >= rhs;
                break;
            default:
                break;
            }
        }
        else
        {
            std::int64_t calculated = 0;
            const ConstantIntegerFault fault =
                evaluateSignedInteger(expr.operation, lhs, rhs, left.type, calculated, program_.integerOverflowMode());
            if (fault == ConstantIntegerFault::DivisionByZero)
            {
                error(DiagnosticCode::CompileTimeZeroDivisor,
                      expr.range,
                      expr.operation == TokenKind::Slash ? "compile-time integer division by zero"
                                                         : "compile-time integer remainder by zero");
                return {};
            }
            if (fault == ConstantIntegerFault::Overflow || fault == ConstantIntegerFault::Underflow)
            {
                error(DiagnosticCode::CompileTimeArithmeticOverflow,
                      expr.range,
                      "compile-time " + std::string(valueTypeName(left.type)) + " arithmetic overflow or underflow");
                return {};
            }
            constantSigned = calculated;
            if (left.type == ValueType::I32)
            {
                constantI32 = static_cast<std::int32_t>(calculated);
            }
        }
    }
    else if (isUnsignedIntegerType(left.type) && left.constantUnsigned && right.constantUnsigned)
    {
        const std::uint64_t lhs = *left.constantUnsigned;
        const std::uint64_t rhs = *right.constantUnsigned;
        if (resultType == ValueType::Bool)
        {
            switch (expr.operation)
            {
            case TokenKind::EqualEqual:
                constantBool = lhs == rhs;
                break;
            case TokenKind::BangEqual:
                constantBool = lhs != rhs;
                break;
            case TokenKind::Less:
                constantBool = lhs < rhs;
                break;
            case TokenKind::LessEqual:
                constantBool = lhs <= rhs;
                break;
            case TokenKind::Greater:
                constantBool = lhs > rhs;
                break;
            case TokenKind::GreaterEqual:
                constantBool = lhs >= rhs;
                break;
            default:
                break;
            }
        }
        else
        {
            std::uint64_t calculated = 0;
            const ConstantIntegerFault fault = evaluateUnsignedInteger(
                expr.operation, lhs, rhs, left.type, calculated, program_.integerOverflowMode());
            if (fault == ConstantIntegerFault::DivisionByZero)
            {
                error(DiagnosticCode::CompileTimeZeroDivisor,
                      expr.range,
                      expr.operation == TokenKind::Slash ? "compile-time integer division by zero"
                                                         : "compile-time integer remainder by zero");
                return {};
            }
            if (fault == ConstantIntegerFault::Overflow || fault == ConstantIntegerFault::Underflow)
            {
                error(DiagnosticCode::CompileTimeArithmeticOverflow,
                      expr.range,
                      "compile-time " + std::string(valueTypeName(left.type)) + " arithmetic overflow or underflow");
                return {};
            }
            constantUnsigned = calculated;
        }
    }

    const IrRegister result = program_.addRegister(resultType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = opcode,
                        .range = expr.range,
                        .result = result,
                        .first = left.reg,
                        .second = right.reg,
                    });
    return TypedValue{
        .reg = result,
        .type = resultType,
        .constantI32 = constantI32,
        .constantSigned = constantSigned,
        .constantUnsigned = constantUnsigned,
        .constantBool = constantBool,
    };
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerLogical(const Expr& expr)
{
    TypedValue left = lowerExpr(expr.first);
    dereferenceInPlace(left, ast_.expr(expr.first).range);
    IrRegister result = kInvalidIrRegister;
    IrBlockId endBlock = kInvalidIrBlockId;
    if (!beginLogical(expr, left, result, endBlock))
    {
        return {};
    }
    TypedValue right = lowerExpr(expr.second);
    dereferenceInPlace(right, ast_.expr(expr.second).range);
    return finishLogical(expr, left.constantBool, right, result, endBlock);
}

bool SemanticAnalyzer::beginLogical(const Expr& expr, TypedValue& left, IrRegister& result, IrBlockId& endBlock)
{
    if (!requireType(left, ValueType::Bool, ast_.expr(expr.first).range))
    {
        return false;
    }
    const bool isAnd = expr.operation == TokenKind::AmpersandAmpersand || expr.operation == TokenKind::KwAnd;
    result = program_.addRegister(ValueType::Bool);
    const IrBlockId rhsBlock = program_.addBlock();
    endBlock = program_.addBlock();

    if (isAnd)
    {
        const IrBlockId falseBlock = program_.addBlock();
        emitJumpIfFalse(left.reg, falseBlock, expr.range);
        emitJump(rhsBlock, expr.range);

        setCurrentBlock(falseBlock);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::LoadBool,
                            .range = expr.range,
                            .result = result,
                            .immediate = 0,
                        });
        emitJump(endBlock, expr.range);
    }
    else
    {
        emitJumpIfFalse(left.reg, rhsBlock, expr.range);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::LoadBool,
                            .range = expr.range,
                            .result = result,
                            .immediate = 1,
                        });
        emitJump(endBlock, expr.range);
    }

    setCurrentBlock(rhsBlock);
    return true;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::finishLogical(
    const Expr& expr, std::optional<bool> leftConstant, TypedValue& right, IrRegister result, IrBlockId endBlock)
{
    const bool isAnd = expr.operation == TokenKind::AmpersandAmpersand || expr.operation == TokenKind::KwAnd;
    if (!requireType(right, ValueType::Bool, ast_.expr(expr.second).range))
    {
        return {};
    }
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::Move,
                        .range = expr.range,
                        .result = result,
                        .first = right.reg,
                    });
    // Only this edge evaluated the right operand. Ending its scratch at the
    // merge would make an uninitialized locator look live on the skipped edge.
    endTemporaryValues(result + 1, expr.range);
    emitJump(endBlock, expr.range);

    setCurrentBlock(endBlock);
    std::optional<bool> constant;
    if (leftConstant && ((!isAnd && *leftConstant) || (isAnd && !*leftConstant)))
    {
        constant = *leftConstant;
    }
    else if (leftConstant && right.constantBool)
    {
        constant = isAnd ? *leftConstant && *right.constantBool : *leftConstant || *right.constantBool;
    }
    return TypedValue{.reg = result, .type = ValueType::Bool, .constantBool = constant};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerConditional(const Expr& expr,
                                                                ValueType expectedType,
                                                                IrEnumId expectedEnum,
                                                                IrStructId expectedStruct,
                                                                IrArrayId expectedArray,
                                                                IrContainerId expectedMap)
{
    ConditionalBranches branches;
    if (!beginConditional(expr, branches))
    {
        return {};
    }
    TypedValue trueValue =
        lowerExpr(expr.second, expectedType, expectedEnum, expectedStruct, expectedArray, expectedMap);
    if (!beginConditionalElse(expr, trueValue, branches))
    {
        return {};
    }
    TypedValue falseValue =
        lowerExpr(expr.third, expectedType, expectedEnum, expectedStruct, expectedArray, expectedMap);
    return finishConditional(expr, trueValue, falseValue, branches);
}

bool SemanticAnalyzer::beginConditional(const Expr& expr, ConditionalBranches& branches)
{
    TypedValue condition = lowerExpr(expr.first);
    if (!requireType(condition, ValueType::Bool, ast_.expr(expr.first).range))
    {
        return false;
    }

    const IrBlockId trueBlock = program_.addBlock();
    branches.falseBlock = program_.addBlock();
    branches.endBlock = program_.addBlock();
    branches.constantCondition = condition.constantBool;
    emitJumpIfFalse(condition.reg, branches.falseBlock, expr.range);
    emitJump(trueBlock, expr.range);

    setCurrentBlock(trueBlock);
    branches.firstTemporary = static_cast<IrRegister>(program_.registerCount());
    return true;
}

bool SemanticAnalyzer::beginConditionalElse(const Expr& expr,
                                            const TypedValue& trueValue,
                                            ConditionalBranches& branches)
{
    const ValueType resultType = trueValue.type;
    if (resultType == ValueType::Reference)
    {
        error(DiagnosticCode::ConditionalReferenceResultForbidden,
              expr.range,
              "conditional expressions may not produce reference values");
        return false;
    }
    // The branch result type is known only after both operands are lowered.
    // Complete this block at the join; no extra runtime block is necessary.
    branches.result = program_.addRegister(trueValue.type,
                                           trueValue.structType,
                                           trueValue.arrayType,
                                           trueValue.containerType,
                                           trueValue.referenceType,
                                           trueValue.enumType);
    branches.trueEndBlock = currentBlock_;
    setCurrentBlock(branches.falseBlock);
    return true;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::finishConditional(const Expr& expr,
                                                                 TypedValue& trueValue,
                                                                 TypedValue& falseValue,
                                                                 const ConditionalBranches& branches)
{
    const ValueType resultType = commonConditionalValueType(trueValue.type, falseValue.type);
    const IrEnumId resultEnumType = trueValue.enumType;
    const IrStructId resultStructType = trueValue.structType;
    const IrArrayId resultArrayType = trueValue.arrayType;
    const IrContainerId resultContainerType = trueValue.containerType;
    const IrBlockId endBlock = branches.endBlock;
    if (resultType == ValueType::Invalid || falseValue.enumType != resultEnumType ||
        falseValue.structType != resultStructType || falseValue.arrayType != resultArrayType ||
        falseValue.containerType != resultContainerType ||
        (resultEnumType != kInvalidIrEnumId && trueValue.type != falseValue.type))
    {
        error(DiagnosticCode::ConditionalBranchTypeMismatch,
              expr.range,
              "conditional expression branches must have compatible types");
        return {};
    }
    const IrBlockId falseEndBlock = currentBlock_;
    const IrRegister result = branches.result;
    if (trueValue.type != resultType)
    {
        program_.setRegisterType(result, resultType);
    }

    setCurrentBlock(branches.trueEndBlock);
    if (trueValue.type != resultType)
    {
        convertImplicitInPlace(trueValue, resultType, ast_.expr(expr.second).range);
    }
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::Move,
                        .range = expr.range,
                        .result = result,
                        .first = trueValue.reg,
                    });
    endTemporaryValues(branches.firstTemporary, expr.range, result, result);
    emitJump(endBlock, expr.range);

    setCurrentBlock(falseEndBlock);
    if (falseValue.type != resultType)
    {
        convertImplicitInPlace(falseValue, resultType, ast_.expr(expr.third).range);
    }
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::Move,
                        .range = expr.range,
                        .result = result,
                        .first = falseValue.reg,
                    });
    endTemporaryValues(result + 1, expr.range);
    emitJump(endBlock, expr.range);

    setCurrentBlock(endBlock);
    TypedValue lowered{
        .reg = result,
        .type = resultType,
        .enumType = resultEnumType,
        .structType = resultStructType,
        .arrayType = resultArrayType,
        .containerType = resultContainerType,
    };
    if (branches.constantCondition)
    {
        const TypedValue& selected = *branches.constantCondition ? trueValue : falseValue;
        lowered.constantI32 = selected.constantI32;
        lowered.constantSigned = selected.constantSigned;
        lowered.constantUnsigned = selected.constantUnsigned;
        lowered.constantFloat = selected.constantFloat;
        lowered.constantChar = selected.constantChar;
        lowered.constantString = selected.constantString;
        lowered.constantBool = selected.constantBool;
    }
    return lowered;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerArrayLiteral(const Expr& expr, IrArrayId expectedArray)
{
    if (expectedArray >= arrays_.size())
    {
        error(DiagnosticCode::ArrayLiteralRequiresArrayType,
              expr.range,
              "array literal requires a declared fixed or dynamic array type");
        return {};
    }
    const ArraySymbol& array = arrays_[expectedArray];
    if (!array.dynamic && expr.argumentCount != array.length)
    {
        error(DiagnosticCode::FixedArrayLiteralLengthMismatch,
              expr.range,
              "fixed array literal element count does not match its declared length");
        return {};
    }

    std::vector<IrRegister> elements;
    elements.reserve(expr.argumentCount);
    ArgumentId elementId = expr.firstArgument;
    while (elementId != kInvalidArgumentId)
    {
        const Argument& element = ast_.argument(elementId);
        TypedValue value = lowerExpr(element.expression,
                                     array.element.type,
                                     array.element.enumType,
                                     array.element.structType,
                                     array.element.arrayType);
        convertImplicitInPlace(value,
                               array.element.type,
                               element.range,
                               array.element.enumType,
                               array.element.structType,
                               array.element.arrayType);
        if (value.type == ValueType::Invalid)
        {
            return {};
        }
        captureCallArgument(expr, value, element.next, element.range);
        elements.push_back(value.reg);
        elementId = element.next;
    }
    const std::uint32_t argumentOffset = program_.appendCallArguments(elements);
    const IrRegister result = program_.addRegister(array.type, kInvalidIrStructId, expectedArray);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::MakeArray,
                        .range = expr.range,
                        .result = result,
                        .arrayType = expectedArray,
                        .argumentOffset = argumentOffset,
                        .argumentCount = static_cast<std::uint32_t>(elements.size()),
                    });
    return TypedValue{
        .reg = result,
        .type = array.type,
        .arrayType = expectedArray,
    };
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerIndex(const Expr& expr)
{
    const ExprKind ownerKind = ast_.expr(expr.first).kind;
    if (ownerKind == ExprKind::Member || ownerKind == ExprKind::Index)
    {
        return lowerProjectionChain(expr);
    }
    return lowerIndexValue(expr, lowerExpr(expr.first));
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerIndexValue(const Expr& expr, TypedValue arrayValue)
{
    dereferenceInPlace(arrayValue, ast_.expr(expr.first).range);
    if (expr.third != kInvalidExprId && arrayValue.type != ValueType::Container)
    {
        error(DiagnosticCode::IndexRequiresCollection, expr.range, "two-coordinate indexing requires a matrix");
        releaseBorrow(arrayValue);
        return {};
    }
    if (isStringViewType(arrayValue.type))
    {
        TypedValue index = lowerExpr(expr.second);
        dereferenceInPlace(index, ast_.expr(expr.second).range);
        if (!isIntegerType(index.type) || index.enumType != kInvalidIrEnumId)
        {
            if (index.type != ValueType::Invalid)
            {
                error(DiagnosticCode::IndexOrExtentRequiresInteger,
                      ast_.expr(expr.second).range,
                      "string view index must have an integer type");
            }
            releaseBorrow(arrayValue);
            releaseBorrow(index);
            return {};
        }
        const ValueType elementType = arrayValue.type == ValueType::StringBytesView       ? ValueType::U8
                                      : arrayValue.type == ValueType::StringGraphemesView ? ValueType::String
                                                                                          : ValueType::Char;
        const IrRegister result = program_.addRegister(elementType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::StringViewIndex,
                            .range = expr.range,
                            .result = result,
                            .first = arrayValue.reg,
                            .second = index.reg,
                        });
        releaseBorrow(arrayValue);
        releaseBorrow(index);
        return TypedValue{.reg = result, .type = elementType};
    }
    if (arrayValue.containerType < program_.containerTypeCount())
    {
        const auto container = program_.containerType(arrayValue.containerType);
        const auto shape = detail::containerCallShape(container.kind, ContainerOperation::Read);
        const std::uint32_t count = expr.third == kInvalidExprId ? 1U : 2U;
        if (!shape.valid || shape.count != count)
        {
            error(DiagnosticCode::IndexRequiresCollection,
                  expr.range,
                  "container indexing requires exactly the indices supported by its type");
            releaseBorrow(arrayValue);
            return {};
        }
        if (arrayValue.refersToLocalStorage &&
            (expressionMayModifyStorage(expr.second) || expressionMayModifyStorage(expr.third)))
        {
            const auto saved = program_.addRegister(
                ValueType::Container, kInvalidIrStructId, kInvalidIrArrayId, arrayValue.containerType);
            program_.append(
                currentBlock_,
                IrInstruction{.opcode = IrOpcode::Move, .range = expr.range, .result = saved, .first = arrayValue.reg});
            arrayValue.reg = saved;
            arrayValue.refersToLocalStorage = false;
        }
        std::array<TypedValue, 2> values;
        std::array<IrRegister, 2> arguments;
        for (std::uint32_t at = 0; at < count; ++at)
        {
            const auto expression = at == 0 ? expr.second : expr.third;
            auto value = isMapContainerKind(container.kind) ? lowerExpr(expression,
                                                                        container.key.type,
                                                                        container.key.enumType,
                                                                        container.key.structType,
                                                                        container.key.arrayType,
                                                                        container.key.containerType)
                                                            : lowerExpr(expression);
            if (isMapContainerKind(container.kind))
            {
                convertImplicitInPlace(value,
                                       container.key.type,
                                       ast_.expr(expression).range,
                                       container.key.enumType,
                                       container.key.structType,
                                       container.key.arrayType,
                                       container.key.containerType);
            }
            else
            {
                dereferenceInPlace(value, ast_.expr(expression).range);
                if (value.type != ValueType::Invalid &&
                    (!isIntegerType(value.type) || value.enumType != kInvalidIrEnumId))
                {
                    error(DiagnosticCode::IndexOrExtentRequiresInteger,
                          ast_.expr(expression).range,
                          "container coordinates must be integers");
                    releaseBorrow(value);
                    value = {};
                }
            }
            if (value.type != ValueType::Invalid && !isMapContainerKind(container.kind) &&
                !requireNonnegativeCoordinate(value, ast_.expr(expression).range))
            {
                releaseBorrow(value);
                value = {};
            }
            if (value.type == ValueType::Invalid)
            {
                releaseBorrow(arrayValue);
                for (std::uint32_t prior = 0; prior < at; ++prior)
                {
                    releaseBorrow(values[prior]);
                }
                return {};
            }
            if (at == 0 && count == 2 && value.refersToLocalStorage && expressionMayModifyStorage(expr.third))
            {
                const auto saved = program_.addRegister(value.type);
                program_.append(
                    currentBlock_,
                    IrInstruction{.opcode = IrOpcode::Move, .range = expr.range, .result = saved, .first = value.reg});
                value.reg = saved;
            }
            values[at] = value;
            arguments[at] = value.reg;
        }
        auto result =
            emitContainerCall(arrayValue, ContainerOperation::Read, std::span(arguments).first(count), expr.range);
        for (std::uint32_t at = 0; at < count; ++at)
        {
            releaseBorrow(values[at]);
        }
        return result;
    }
    if (expr.third != kInvalidExprId)
    {
        error(DiagnosticCode::IndexRequiresCollection, expr.range, "only matrix accepts two index coordinates");
        releaseBorrow(arrayValue);
        return {};
    }
    if (arrayValue.arrayType >= arrays_.size())
    {
        if (arrayValue.type != ValueType::Invalid)
        {
            error(DiagnosticCode::IndexRequiresCollection,
                  ast_.expr(expr.first).range,
                  "indexing requires an array or map value");
        }
        return {};
    }
    TypedValue index = lowerExpr(expr.second);
    dereferenceInPlace(index, ast_.expr(expr.second).range);
    if (!isIntegerType(index.type) || index.enumType != kInvalidIrEnumId)
    {
        if (index.type != ValueType::Invalid)
        {
            error(DiagnosticCode::IndexOrExtentRequiresInteger,
                  ast_.expr(expr.second).range,
                  "array index must have an integer type");
        }
        return {};
    }
    const ArraySymbol& array = arrays_[arrayValue.arrayType];
    if (!validateArrayIndex(array, index, ast_.expr(expr.second).range))
    {
        releaseBorrow(arrayValue);
        releaseBorrow(index);
        return {};
    }
    const IrRegister result = program_.addRegister(array.element.type,
                                                   array.element.structType,
                                                   array.element.arrayType,
                                                   array.element.containerType,
                                                   array.element.referenceType,
                                                   array.element.enumType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::LoadArrayElement,
                        .range = expr.range,
                        .result = result,
                        .first = arrayValue.reg,
                        .second = index.reg,
                        .arrayType = arrayValue.arrayType,
                    });
    return TypedValue{
        .reg = result,
        .type = array.element.type,
        .enumType = array.element.enumType,
        .structType = array.element.structType,
        .arrayType = array.element.arrayType,
    };
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerEnumMember(EnumSymbol& enumeration, std::string_view memberName, SourceRange range)
{
    for (const EnumMemberSymbol& member : enumeration.members)
    {
        if (member.name != memberName)
        {
            continue;
        }
        enumeration.used = true;
        if (editorIndex_)
        {
            editorIndex_->namedUse(range, memberName, member.nameRange);
        }
        return isSignedIntegerType(enumeration.underlyingType)
                   ? emitSignedInteger(
                         static_cast<std::int64_t>(member.value), enumeration.underlyingType, range, enumeration.irEnum)
                   : emitUnsignedInteger(member.value, enumeration.underlyingType, range, enumeration.irEnum);
    }
    error(DiagnosticCode::UnknownDataMember,
          range,
          "enum type '" + std::string(enumeration.name) + "' has no member named '" + std::string(memberName) + "'");
    return {};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerMember(const Expr& expr)
{
    const Expr& owner = ast_.expr(expr.first);
    if (owner.kind == ExprKind::Member)
    {
        const Expr& moduleOwner = ast_.expr(owner.first);
        if (moduleOwner.kind == ExprKind::StringLiteral && expr.text == "length" &&
            (owner.text == "bytes" || owner.text == "codepoints"))
        {
            const auto literal = stringLiteralValue(moduleOwner);
            if (!literal)
            {
                return {};
            }
            const bool codepoints = owner.text == "codepoints";
            if (editorIndex_)
            {
                editorIndex_->expression(owner.first, {.type = ValueType::String});
                editorIndex_->expression(
                    expr.first, {.type = codepoints ? ValueType::StringCodepointsView : ValueType::StringBytesView});
            }
            // The literal has no observable evaluation. Its decoded bytes already
            // outlive this read, so no runtime string or view needs to be created.
            auto bytes = literal->view();
            std::uint64_t length = bytes.size();
            if (codepoints)
            {
                length = 0;
                while (!bytes.empty())
                {
                    if (stop_.stop_requested())
                    {
                        return {};
                    }
                    const auto chunk = bytes.substr(0, 4096);
                    length += unicode::countUtf8Scalars(chunk);
                    bytes.remove_prefix(chunk.size());
                }
            }
            const auto value = emitUnsignedInteger(length, ValueType::U64, expr.range);
            // Folding the runtime operation does not change const-initializer eligibility.
            return {.reg = value.reg, .type = ValueType::U64};
        }
        if (moduleOwner.kind == ExprKind::Name && libraryScopeAvailable(moduleOwner.text))
        {
            for (auto& enumeration : enums_)
            {
                const auto dot = enumeration.name.find('.');
                if (enumeration.libraryKind != runtime::LibraryEnumKind::None && dot != std::string_view::npos &&
                    enumeration.name.substr(0, dot) == moduleOwner.text &&
                    enumeration.name.substr(dot + 1) == owner.text)
                {
                    return lowerEnumMember(enumeration, expr.text, expr.range);
                }
            }
        }
        const ModuleId module = moduleOwner.kind == ExprKind::Name
                                    ? findIncludedModule(moduleOwner.text, &moduleOwner.range)
                                    : kInvalidModuleId;
        if (module != kInvalidModuleId)
        {
            EnumSymbol* enumeration = findEnum(module, owner.text, false, &owner.range);
            if (enumeration != nullptr)
            {
                if (!enumeration->isGlobal)
                {
                    error(DiagnosticCode::InaccessibleModuleSymbol,
                          owner.range,
                          "included module '" + std::string(moduleOwner.text) +
                              "' has no externally visible enum named '" + std::string(owner.text) + "'");
                    return {};
                }
                return lowerEnumMember(*enumeration, expr.text, expr.range);
            }
        }
    }
    if (owner.kind == ExprKind::Name)
    {
        const ModuleId module = findIncludedModule(owner.text, &owner.range);
        if (module != kInvalidModuleId)
        {
            GlobalSymbol* global = findGlobal(module, expr.text, true, &expr.range);
            if (global != nullptr)
            {
                return lowerGlobalValue(*global, expr.range);
            }
            error(DiagnosticCode::InaccessibleModuleSymbol,
                  expr.range,
                  "included module '" + std::string(owner.text) + "' has no externally visible variable named '" +
                      std::string(expr.text) + "'");
            return {};
        }

        EnumSymbol* enumType = findEnum(owner.text, &owner.range);
        if (enumType != nullptr)
        {
            return lowerEnumMember(*enumType, expr.text, expr.range);
        }
        if (findStruct(owner.text) != nullptr && findSymbol(owner.text, &owner.range) == nullptr &&
            findGlobal(owner.text, &owner.range) == nullptr)
        {
            error(DiagnosticCode::TypeNameNotRuntimeValue, owner.range, "a struct type name is not a runtime value");
            return {};
        }
    }

    const Expr* root = &owner;
    while (root->kind == ExprKind::Member && !stop_.stop_requested())
    {
        root = &ast_.expr(root->first);
    }
    if (stop_.stop_requested())
    {
        return {};
    }
    Symbol* symbol = root->kind == ExprKind::Name ? findSymbol(root->text) : nullptr;
    if (root == &owner && symbol && symbol->type == ValueType::Struct && symbol->structType < structs_.size() &&
        owner.text != "_")
    {
        if (!prepareLocalRead(*symbol, owner.range))
        {
            return {};
        }
        if (editorIndex_)
        {
            editorIndex_->expression(expr.first, {.type = ValueType::Struct, .structType = symbol->structType});
        }
        return loadStructField(expr, symbol->reg, symbol->structType);
    }
    if (symbol && symbol->type == ValueType::Reference && symbol->referenceType < program_.referenceTypeCount())
    {
        if (auto scalar = lowerReferenceScalarProjection(expr, *root, *symbol))
        {
            return std::move(*scalar);
        }
    }
    if (owner.kind == ExprKind::Member || owner.kind == ExprKind::Index)
    {
        return lowerProjectionChain(expr);
    }
    return lowerMemberValue(expr, lowerExpr(expr.first));
}

std::optional<SemanticAnalyzer::TypedValue>
SemanticAnalyzer::lowerReferenceScalarProjection(const Expr& expr, const Expr& root, Symbol& symbol)
{
    const auto& reference = program_.referenceType(symbol.referenceType);
    if (reference.target.type != ValueType::Struct || containsUniqueHost(reference.target) ||
        findIncludedModule(root.text) != kInvalidModuleId || findEnum(root.text) != nullptr)
    {
        return std::nullopt;
    }

    // Inner member lookup still gives modules and enums precedence over a
    // same-named reference. Only a validated pure field chain emits any IR.
    scalarProjections_.clear();
    for (const Expr* projection = &expr; projection != &root && !stop_.stop_requested();
         projection = &ast_.expr(projection->first))
    {
        scalarProjections_.push_back({.expression = projection});
    }
    IrTypeMetadata selected = reference.target;
    for (auto index = scalarProjections_.size(); index > 0 && !stop_.stop_requested(); --index)
    {
        if (selected.type != ValueType::Struct || selected.structType >= structs_.size())
        {
            scalarProjections_.clear();
            return std::nullopt;
        }
        auto& structure = structs_[selected.structType];
        auto& projection = scalarProjections_[index - 1];
        const auto fieldIndex = structure.findFieldIndex(projection.expression->text);
        if (!fieldIndex)
        {
            scalarProjections_.clear();
            return std::nullopt;
        }
        projection.structType = selected.structType;
        projection.fieldIndex = *fieldIndex;
        selected =
            program_.structFieldType(program_.structType(selected.structType).fieldOffset + projection.fieldIndex);
    }
    if (stop_.stop_requested() || (selected.type != ValueType::Bool && selected.type != ValueType::Char &&
                                   !isIntegerType(selected.type) && !isFloatingType(selected.type)))
    {
        scalarProjections_.clear();
        return stop_.stop_requested() ? std::optional<TypedValue>{TypedValue{}} : std::nullopt;
    }

    if (!reference.readOnly && symbol.mutableBorrow != 0)
    {
        // Read only the selected path while another mutable descendant is
        // live. Copying the enclosing aggregate would read through that loan.
        // The ordinary projection checker rejects overlap and admits proven
        // disjoint siblings without relaxing lexical borrow lifetimes.
        for (const auto& projection : scalarProjections_)
        {
            structs_[projection.structType].used = true;
        }
        scalarProjections_.clear();
        const auto firstTemporary = static_cast<IrRegister>(program_.registerCount());
        auto scalar = dereference(borrowExpression(expr, true, expr.range, false), expr.range);
        endCallReferences(firstTemporary, expr.range);
        return scalar;
    }

    if (editorIndex_)
    {
        editorIndex_->use(root.range, symbol.declarationRange);
    }
    const auto pathOffset = static_cast<std::uint32_t>(program_.fieldPathStepCount());
    const auto pathCount = static_cast<std::uint32_t>(scalarProjections_.size());
    // A named reference cannot itself be borrowed. A read-only root cannot have
    // mutable descendants; the mutable-root fast path likewise has none after
    // the check above. Read the pure field chain without creating a locator or
    // a new loan. It cannot mutate storage or suspend, and captures the scalar
    // before any following operand can write. Retain every checked prefix range.
    for (auto index = scalarProjections_.size(); index > 0 && !stop_.stop_requested(); --index)
    {
        const auto& projection = scalarProjections_[index - 1];
        auto& structure = structs_[projection.structType];
        if (editorIndex_)
        {
            editorIndex_->namedUse(projection.expression->range,
                                   projection.expression->text,
                                   structure.fields[projection.fieldIndex].nameRange);
        }
        program_.appendFieldPathStep({projection.fieldIndex, projection.expression->range});
        structure.used = true;
    }
    scalarProjections_.clear();
    if (stop_.stop_requested())
    {
        return TypedValue{};
    }
    symbol.used = true;
    const auto result = program_.addRegister(selected.type,
                                             selected.structType,
                                             selected.arrayType,
                                             selected.containerType,
                                             selected.referenceType,
                                             selected.enumType);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::LoadReferenceFieldPath,
                                  .range = expr.range,
                                  .result = result,
                                  .first = symbol.reg,
                                  .argumentOffset = pathOffset,
                                  .argumentCount = pathCount});
    return TypedValue{.reg = result,
                      .type = selected.type,
                      .enumType = selected.enumType,
                      .structType = selected.structType,
                      .arrayType = selected.arrayType,
                      .containerType = selected.containerType};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerProjectionChain(const Expr& expr)
{
    if (hostOwnership_.hasUnique())
    {
        bool uniqueContainerProjection = false;
        const auto target = storageMetadata(expr, nullptr, &uniqueContainerProjection);
        if (target && uniqueContainerProjection && !containsUniqueHost(*target))
        {
            // Project through the borrowed aggregate before loading the selected value.
            // Loading the complete element would copy its unrelated unique fields.
            return dereference(borrowExpression(expr, true, expr.range, false), expr.range);
        }
    }
    const std::size_t base = expressionChain_.size();
    expressionChain_.push_back(&expr);
    const Expr* next = &ast_.expr(expr.first);
    while (next->kind == ExprKind::Member || next->kind == ExprKind::Index)
    {
        const Expr& owner = ast_.expr(next->first);
        if (next->kind == ExprKind::Member &&
            (owner.kind == ExprKind::Name ||
             (owner.kind == ExprKind::Member && ast_.expr(owner.first).kind == ExprKind::Name)))
        {
            break;
        }
        expressionChain_.push_back(next);
        next = &owner;
    }
    TypedValue value = lowerExpr(expressionChain_.back()->first);
    if (value.type != ValueType::Invalid && containsUniqueHost({.type = value.type,
                                                                .enumType = value.enumType,
                                                                .structType = value.structType,
                                                                .arrayType = value.arrayType,
                                                                .containerType = value.containerType,
                                                                .referenceType = value.referenceType}))
    {
        // Keep the evaluated owner register alive; only the final selected value is copied.
        // A local pointer list remains stable if evaluating an index grows expressionChain_.
        std::vector<const Expr*> projections;
        projections.reserve(expressionChain_.size() - base);
        for (auto index = expressionChain_.size(); index > base; --index)
        {
            projections.push_back(expressionChain_[index - 1]);
        }
        bool uniqueProjection = false;
        const auto selected = storageMetadata({.type = value.type,
                                               .enumType = value.enumType,
                                               .structType = value.structType,
                                               .arrayType = value.arrayType,
                                               .containerType = value.containerType,
                                               .referenceType = value.referenceType},
                                              projections,
                                              nullptr,
                                              &uniqueProjection);
        if (selected && uniqueProjection && !containsUniqueHost(*selected))
        {
            expressionChain_.resize(base);
            auto reference =
                borrowProjectedStorage(nullptr, nullptr, true, expr.range, projections, false, nullptr, &value);
            auto result = dereference(reference, expr.range);
            releaseBorrow(value);
            return result;
        }
    }
    while (expressionChain_.size() > base)
    {
        const Expr& projection = *expressionChain_.back();
        expressionChain_.pop_back();
        value = projection.kind == ExprKind::Member ? lowerMemberValue(projection, std::move(value))
                                                    : lowerIndexValue(projection, std::move(value));
    }
    return value;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerMemberValue(const Expr& expr, TypedValue structureValue)
{
    dereferenceInPlace(structureValue, ast_.expr(expr.first).range);
    if (structureValue.type == ValueType::String)
    {
        IrOpcode opcode = IrOpcode::MakeStringBytesView;
        ValueType viewType = ValueType::StringBytesView;
        if (expr.text == "bytes")
        {
            opcode = IrOpcode::MakeStringBytesView;
            viewType = ValueType::StringBytesView;
        }
        else if (expr.text == "codepoints")
        {
            opcode = IrOpcode::MakeStringCodepointsView;
            viewType = ValueType::StringCodepointsView;
        }
        else if (expr.text == "graphemes")
        {
            opcode = IrOpcode::MakeStringGraphemesView;
            viewType = ValueType::StringGraphemesView;
        }
        else
        {
            error(expr.text == "length" ? DiagnosticCode::AmbiguousStringLength : DiagnosticCode::UnknownStringProperty,
                  expr.range,
                  expr.text == "length"
                      ? "string has no ambiguous length; use bytes.length, codepoints.length, or graphemes.length"
                      : "string value has no property named '" + std::string(expr.text) + "'");
            releaseBorrow(structureValue);
            return {};
        }
        const IrRegister result = program_.addRegister(viewType);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = opcode,
                            .range = expr.range,
                            .result = result,
                            .first = structureValue.reg,
                        });
        return TypedValue{
            .reg = result,
            .type = viewType,
            .constantString = std::move(structureValue.constantString),
            .borrowedSymbol = structureValue.borrowedSymbol,
            .borrowedGlobal = structureValue.borrowedGlobal,
            .borrowedPath = structureValue.borrowedPath,
            .borrowRange = structureValue.borrowRange,
            .temporaryBorrow = structureValue.temporaryBorrow,
        };
    }
    if (isStringViewType(structureValue.type))
    {
        if (expr.text != "length")
        {
            error(DiagnosticCode::UnknownDataMember,
                  expr.range,
                  "string unit view has no property named '" + std::string(expr.text) + "'");
            releaseBorrow(structureValue);
            return {};
        }
        const IrRegister result = program_.addRegister(ValueType::U64);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::StringViewLength,
                            .range = expr.range,
                            .result = result,
                            .first = structureValue.reg,
                        });
        releaseBorrow(structureValue);
        return TypedValue{.reg = result, .type = ValueType::U64};
    }
    if (structureValue.arrayType < arrays_.size())
    {
        const ArraySymbol& array = arrays_[structureValue.arrayType];
        IrOpcode opcode = IrOpcode::ArrayLength;
        if (expr.text == "length")
        {
            opcode = IrOpcode::ArrayLength;
        }
        else if (expr.text == "capacity" && array.dynamic)
        {
            opcode = IrOpcode::ArrayCapacity;
        }
        else
        {
            error(DiagnosticCode::UnknownDataMember,
                  expr.range,
                  "array value has no property named '" + std::string(expr.text) + "'");
            return {};
        }
        const IrRegister result = program_.addRegister(ValueType::U64);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = opcode,
                            .range = expr.range,
                            .result = result,
                            .first = structureValue.reg,
                            .arrayType = structureValue.arrayType,
                        });
        return TypedValue{.reg = result, .type = ValueType::U64};
    }
    if (structureValue.containerType < program_.containerTypeCount())
    {
        const auto container = program_.containerType(structureValue.containerType);
        const auto operation = expr.text == "length"    ? ContainerOperation::Length
                               : expr.text == "rows"    ? ContainerOperation::Rows
                               : expr.text == "columns" ? ContainerOperation::Columns
                                                        : ContainerOperation::Invalid;
        if (detail::containerCallShape(container.kind, operation).valid)
        {
            return emitContainerCall(structureValue, operation, {}, expr.range);
        }
        if ((container.kind == ContainerKind::List || container.kind == ContainerKind::Deque) &&
            (expr.text == "front" || expr.text == "back"))
        {
            if (containsUniqueHost(container.value))
            {
                error(DiagnosticCode::UniqueHostCopyForbidden,
                      expr.range,
                      "reading this property requires copying a noncopyable element");
                releaseBorrow(structureValue);
                return {};
            }
            const auto ownerType = program_.addReferenceType(
                {.type = ValueType::Container, .containerType = structureValue.containerType}, true);
            const auto owner = program_.addRegister(
                ValueType::Reference, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, ownerType);
            program_.append(currentBlock_,
                            IrInstruction{.opcode = IrOpcode::MakeReference,
                                          .referenceRole = ReferenceRole::Locator,
                                          .range = expr.range,
                                          .result = owner,
                                          .first = structureValue.reg,
                                          .referenceType = ownerType});
            const auto referenceType = program_.addReferenceType(container.value, true);
            const auto reference = program_.addRegister(
                ValueType::Reference, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, referenceType);
            program_.append(
                currentBlock_,
                IrInstruction{.opcode = IrOpcode::ReferenceContainerElement,
                              .referenceRole = ReferenceRole::Locator,
                              .range = expr.range,
                              .result = reference,
                              .first = owner,
                              .immediate = static_cast<std::int64_t>(expr.text == "front" ? ContainerProjection::Front
                                                                                          : ContainerProjection::Back),
                              .containerType = structureValue.containerType,
                              .referenceType = referenceType});
            auto result = dereference({.reg = reference, .type = ValueType::Reference, .referenceType = referenceType},
                                      expr.range);
            releaseBorrow(structureValue);
            return result;
        }
        error(DiagnosticCode::UnknownDataMember,
              expr.range,
              "container has no property named '" + std::string(expr.text) + "'");
        releaseBorrow(structureValue);
        return {};
    }
    if (structureValue.structType >= structs_.size())
    {
        if (structureValue.type != ValueType::Invalid)
        {
            error(DiagnosticCode::MemberAccessRequiresStruct, expr.range, "member access requires a struct value");
        }
        return {};
    }
    return loadStructField(expr, structureValue.reg, structureValue.structType);
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::loadStructField(const Expr& expr, IrRegister receiver, IrStructId structType)
{
    StructSymbol& structure = structs_[structType];
    structure.used = true;
    const auto fieldIndex = structure.findFieldIndex(expr.text);
    if (!fieldIndex)
    {
        error(DiagnosticCode::UnknownDataMember,
              expr.range,
              "struct type '" + std::string(structure.name) + "' has no field named '" + std::string(expr.text) + "'");
        return {};
    }
    const auto& field = structure.fields[*fieldIndex];
    if (editorIndex_)
    {
        editorIndex_->namedUse(expr.range, expr.text, field.nameRange);
    }
    const IrRegister result = program_.addRegister(
        field.type, field.structType, field.arrayType, field.containerType, kInvalidIrReferenceId, field.enumType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::LoadStructField,
                        .range = expr.range,
                        .result = result,
                        .first = receiver,
                        .structType = structType,
                        .fieldIndex = *fieldIndex,
                    });
    return TypedValue{
        .reg = result,
        .type = field.type,
        .enumType = field.enumType,
        .structType = field.structType,
        .arrayType = field.arrayType,
        .containerType = field.containerType,
    };
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerFlagsQuery(const Expr& call, const Expr& member, std::optional<TypedValue> evaluatedReceiver)
{
    const auto* method = findBuiltinMethod<BuiltinScope::Flags>(member.text);
    if (method == nullptr)
    {
        error(DiagnosticCode::UnknownMethod, member.range, "unknown enum method '" + std::string(member.text) + "'");
        return {};
    }
    TypedValue receiver = evaluatedReceiver ? std::move(*evaluatedReceiver) : lowerExpr(member.first);
    dereferenceInPlace(receiver, ast_.expr(member.first).range);
    if (receiver.enumType >= enums_.size() || !enums_[receiver.enumType].isFlags)
    {
        if (receiver.type != ValueType::Invalid)
        {
            error(DiagnosticCode::InvalidMethodReceiver,
                  member.range,
                  "contains/containsAny require a flags enum receiver");
        }
        return {};
    }
    if (call.argumentCount != method->argumentCount)
    {
        error(DiagnosticCode::ArgumentCountMismatch, call.range, "flags contains queries require exactly one mask");
        return {};
    }
    const Argument& argument = ast_.argument(call.firstArgument);
    if (!argument.bindingName.empty())
    {
        error(DiagnosticCode::NamedArgumentForbidden,
              argument.bindingNameRange,
              "named bindings are not allowed for flags queries");
    }
    TypedValue mask = lowerExpr(argument.expression, receiver.type);
    convertImplicitInPlace(mask, receiver.type, argument.range, receiver.enumType);
    if (mask.type == ValueType::Invalid)
    {
        return {};
    }

    const IrRegister intersection = program_.addRegister(receiver.type,
                                                         kInvalidIrStructId,
                                                         kInvalidIrArrayId,
                                                         kInvalidIrContainerId,
                                                         kInvalidIrReferenceId,
                                                         receiver.enumType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::BitwiseAndI32,
                        .range = call.range,
                        .result = intersection,
                        .first = receiver.reg,
                        .second = mask.reg,
                    });

    IrRegister comparison = mask.reg;
    if (method->opcode == IrOpcode::NotEqualI32)
    {
        comparison = isSignedIntegerType(receiver.type)
                         ? emitSignedInteger(0, receiver.type, call.range, receiver.enumType).reg
                         : emitUnsignedInteger(0, receiver.type, call.range, receiver.enumType).reg;
    }
    const IrRegister result = program_.addRegister(ValueType::Bool);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = method->opcode,
                        .range = call.range,
                        .result = result,
                        .first = intersection,
                        .second = comparison,
                    });

    std::optional<bool> constant;
    const std::optional<std::uint64_t> receiverValue =
        receiver.constantSigned ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(*receiver.constantSigned))
                                : receiver.constantUnsigned;
    const std::optional<std::uint64_t> maskValue =
        mask.constantSigned ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(*mask.constantSigned))
                            : mask.constantUnsigned;
    if (receiverValue && maskValue)
    {
        constant = method->opcode == IrOpcode::EqualI32 ? ((*receiverValue & *maskValue) == *maskValue)
                                                        : ((*receiverValue & *maskValue) != 0);
    }
    return TypedValue{
        .reg = result,
        .type = ValueType::Bool,
        .constantBool = constant,
    };
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerArrayMethodCall(const Expr& call, const Expr& member, GlobalSymbol* externalGlobal)
{
    if (const auto operation = runtime::findLibraryOperation("array", member.text);
        operation != runtime::LibraryOperation::Count)
    {
        if (runtime::librarySignature(static_cast<std::uint32_t>(operation))->arguments ==
            runtime::LibraryArguments::ArrayTransfer)
        {
            return lowerArrayTransferCall(call, member, externalGlobal);
        }
        return lowerArrayAlgorithmCall(call, member, externalGlobal);
    }
    const Expr& owner = ast_.expr(member.first);

    Symbol* symbol =
        externalGlobal == nullptr && owner.kind == ExprKind::Name ? findSymbol(owner.text, &owner.range) : nullptr;
    GlobalSymbol* global = externalGlobal != nullptr
                               ? externalGlobal
                               : (symbol == nullptr ? findGlobal(owner.text, &owner.range) : nullptr);
    TypedValue projectedReceiver;
    if (symbol == nullptr && global == nullptr)
    {
        const auto metadata = storageMetadata(member.first);
        if (!metadata || metadata->type != ValueType::DynamicArray)
        {
            error(DiagnosticCode::RootedStorageRequired,
                  owner.range,
                  "array method receiver must be rooted in a named live variable");
            return {};
        }
        Expr borrow;
        borrow.kind = ExprKind::Borrow;
        borrow.range = owner.range;
        borrow.operation = TokenKind::KwRef;
        borrow.first = member.first;
        projectedReceiver = lowerBorrow(borrow, false);
        if (projectedReceiver.type == ValueType::Invalid)
        {
            return {};
        }
    }
    if (symbol != nullptr)
    {
        symbol->used = true;
    }
    else if (global != nullptr)
    {
        global->used = true;
    }

    const bool referenceTarget =
        projectedReceiver.type == ValueType::Reference || (symbol != nullptr && symbol->type == ValueType::Reference);
    IrReferenceId referenceType = kInvalidIrReferenceId;
    IrArrayId arrayType = symbol != nullptr   ? symbol->arrayType
                          : global != nullptr ? global->arrayType
                                              : kInvalidIrArrayId;
    if (referenceTarget)
    {
        referenceType =
            projectedReceiver.type == ValueType::Reference ? projectedReceiver.referenceType : symbol->referenceType;
        if (referenceType >= program_.referenceTypeCount())
        {
            error(DiagnosticCode::InternalFailure, owner.range, "array method receiver has invalid reference metadata");
            return {};
        }
        const IrReferenceType& reference = program_.referenceType(referenceType);
        if (reference.readOnly)
        {
            error(DiagnosticCode::AssignmentThroughConstReference,
                  owner.range,
                  "cannot mutate an array through a const ref binding");
            return {};
        }
        arrayType = reference.target.arrayType;
    }
    if (arrayType >= arrays_.size() || !arrays_[arrayType].dynamic)
    {
        error(DiagnosticCode::InvalidMethodReceiver,
              member.range,
              "dynamic array operation requires a dynamic array receiver");
        return {};
    }
    if ((symbol != nullptr && symbol->immutable) || (global != nullptr && global->immutable))
    {
        error(DiagnosticCode::AssignmentToConstant,
              owner.range,
              "cannot mutate constant '" + std::string(owner.text) + "'");
        return {};
    }

    const auto symbolIndex = symbol ? static_cast<std::size_t>(symbol - symbols_.data()) : static_cast<std::size_t>(-1);
    const auto globalIndex = global ? static_cast<std::size_t>(global - globals_.data()) : static_cast<std::size_t>(-1);
    CallArguments buffer(spareCallArguments_, call.argumentCount);
    auto& arguments = buffer.values;
    ArgumentId argumentId = call.firstArgument;
    while (argumentId != kInvalidArgumentId)
    {
        const Argument& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for array operations");
        }
        arguments.push_back(lowerExpr(argument.expression));
        buffer.capture(*this, call, argument);
        argumentId = argument.next;
    }
    const auto releaseArguments = [&]()
    {
        for (const TypedValue& argument : arguments)
        {
            releaseBorrow(argument);
        }
    };
    const auto requireCount = [&](std::size_t expected) -> bool
    {
        if (arguments.size() == expected)
        {
            return true;
        }
        error(DiagnosticCode::ArgumentCountMismatch,
              call.range,
              "array operation '" + std::string(member.text) + "' requires " + std::to_string(expected) +
                  (expected == 1 ? " argument" : " arguments"));
        return false;
    };

    symbol = symbolIndex < symbols_.size() ? &symbols_[symbolIndex] : nullptr;
    global = globalIndex < globals_.size() ? &globals_[globalIndex] : nullptr;
    const ArraySymbol array = arrays_[arrayType];
    const auto* method = findBuiltinMethod<BuiltinScope::DynamicArray>(member.text);
    if (method == nullptr)
    {
        error(DiagnosticCode::UnknownMethod,
              member.range,
              "unknown dynamic array method '" + std::string(member.text) + "'");
        releaseArguments();
        return {};
    }
    if (!requireCount(method->argumentCount))
    {
        releaseArguments();
        return {};
    }
    const IrOpcode opcode = method->opcode;
    const ValueType resultType = method->result == BuiltinTypeRule::Element ? array.element.type : ValueType::Void;
    const IrTypeMetadata resultMetadata = method->result == BuiltinTypeRule::Element ? array.element : IrTypeMetadata{};
    // Only opcodes with a validated nonempty argument list read the first node.
    const auto firstArgument = [&]() -> const Argument&
    {
        return ast_.argument(call.firstArgument);
    };
    switch (opcode)
    {
    case IrOpcode::ArrayPush:
        arguments[0] = convertImplicit(arguments[0],
                                       array.element.type,
                                       firstArgument().range,
                                       array.element.enumType,
                                       array.element.structType,
                                       array.element.arrayType,
                                       array.element.containerType);
        break;
    case IrOpcode::ArrayRemove:
    {
        const auto range = firstArgument().range;
        arguments[0] = dereference(arguments[0], range);
        if (!isIntegerType(arguments[0].type) || arguments[0].enumType != kInvalidIrEnumId)
        {
            if (arguments[0].type != ValueType::Invalid)
            {
                error(DiagnosticCode::IndexOrExtentRequiresInteger,
                      range,
                      "array remove index must have an integer type");
            }
            releaseArguments();
            return {};
        }
        break;
    }
    case IrOpcode::ArrayResize:
    {
        const auto& length = firstArgument();
        arguments[0] = dereference(arguments[0], length.range);
        if (!isIntegerType(arguments[0].type) || arguments[0].enumType != kInvalidIrEnumId)
        {
            if (arguments[0].type != ValueType::Invalid)
            {
                error(DiagnosticCode::IndexOrExtentRequiresInteger,
                      length.range,
                      "array resize length must have an integer type");
            }
            releaseArguments();
            return {};
        }
        arguments[1] = convertImplicit(arguments[1],
                                       array.element.type,
                                       ast_.argument(length.next).range,
                                       array.element.enumType,
                                       array.element.structType,
                                       array.element.arrayType,
                                       array.element.containerType);
        break;
    }
    case IrOpcode::ArrayReserve:
    {
        const auto range = firstArgument().range;
        arguments[0] = dereference(arguments[0], range);
        if (!isIntegerType(arguments[0].type) || arguments[0].enumType != kInvalidIrEnumId)
        {
            if (arguments[0].type != ValueType::Invalid)
            {
                error(DiagnosticCode::IndexOrExtentRequiresInteger,
                      range,
                      "array reserve capacity must have an integer type");
            }
            releaseArguments();
            return {};
        }
        break;
    }
    default:
        break;
    }
    for (const TypedValue& argument : arguments)
    {
        if (argument.type == ValueType::Invalid)
        {
            releaseArguments();
            return {};
        }
    }

    if (!referenceTarget)
    {
        if (symbol != nullptr)
        {
            if (!checkDirectMutation(*symbol, owner.range))
            {
                releaseArguments();
                return {};
            }
        }
        else if (!checkDirectMutation(*global, owner.range))
        {
            releaseArguments();
            return {};
        }
    }

    const bool directGlobal =
        global != nullptr && containsUniqueHost({.type = ValueType::DynamicArray, .arrayType = arrayType});
    IrRegister arrayRegister =
        directGlobal ? emitStorageReference(nullptr, global, owner.range)
        : referenceTarget
            ? (projectedReceiver.type == ValueType::Reference ? projectedReceiver.reg : symbol->reg)
            : (symbol != nullptr ? symbol->reg
                                 : program_.addRegister(ValueType::DynamicArray, kInvalidIrStructId, arrayType));
    if (global != nullptr && !directGlobal)
    {
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::LoadGlobal,
                            .range = owner.range,
                            .result = arrayRegister,
                            .global = global->irGlobal,
                        });
    }

    IrRegister result = kInvalidIrRegister;
    if (resultType != ValueType::Void)
    {
        result = program_.addRegister(resultType,
                                      resultMetadata.structType,
                                      resultMetadata.arrayType,
                                      resultMetadata.containerType,
                                      resultMetadata.referenceType,
                                      resultMetadata.enumType);
    }
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = opcode,
                        .range = call.range,
                        .result = result,
                        .first = arrayRegister,
                        .second = arguments.empty() ? kInvalidIrRegister : arguments[0].reg,
                        .third = arguments.size() < 2 ? kInvalidIrRegister : arguments[1].reg,
                        .arrayType = arrayType,
                    });

    if (global != nullptr && !directGlobal)
    {
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = IrOpcode::StoreGlobal,
                            .range = call.range,
                            .first = arrayRegister,
                            .global = global->irGlobal,
                        });
    }
    releaseArguments();
    return TypedValue{
        .reg = result,
        .type = resultType,
        .enumType = resultMetadata.enumType,
        .structType = resultMetadata.structType,
        .arrayType = resultMetadata.arrayType,
        .containerType = resultMetadata.containerType,
    };
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::emitContainerCall(TypedValue receiver,
                                                                 ContainerOperation operation,
                                                                 std::span<const IrRegister> arguments,
                                                                 SourceRange range)
{
    const auto containerType = receiver.type == ValueType::Reference
                                   ? program_.referenceType(receiver.referenceType).target.containerType
                                   : receiver.containerType;
    if (containerType >= program_.containerTypeCount())
    {
        releaseBorrow(receiver);
        return {};
    }
    const auto container = program_.containerType(containerType);
    const auto shape = detail::containerCallShape(container.kind, operation);
    if (!shape.valid || arguments.size() != shape.count)
    {
        error(DiagnosticCode::InvalidMethodReceiver, range, "operation is not available for this container type");
        releaseBorrow(receiver);
        return {};
    }
    if (shape.copiesElement && containsUniqueHost(container.value))
    {
        error(DiagnosticCode::UniqueHostCopyForbidden,
              range,
              "this operation would copy a unique host object in a container element");
        releaseBorrow(receiver);
        return {};
    }
    IrTypeMetadata resultType{.type = ValueType::Void};
    switch (shape.result)
    {
    case detail::ContainerResult::Void:
        break;
    case detail::ContainerResult::Bool:
        resultType.type = ValueType::Bool;
        break;
    case detail::ContainerResult::Length:
        resultType.type = ValueType::U64;
        break;
    case detail::ContainerResult::Element:
        resultType = container.value;
        break;
    case detail::ContainerResult::Array:
    {
        auto arrayType = kInvalidIrArrayId;
        for (const auto& array : arrays_)
        {
            if (array.dynamic && array.element == container.value)
            {
                arrayType = array.irArray;
                break;
            }
        }
        if (arrayType == kInvalidIrArrayId)
        {
            arrayType = program_.addArrayType(container.value, 0, true);
            arrays_.push_back(
                {.irArray = arrayType, .type = ValueType::DynamicArray, .element = container.value, .dynamic = true});
        }
        resultType = {.type = ValueType::DynamicArray, .arrayType = arrayType};
        break;
    }
    }
    const auto result = resultType.type == ValueType::Void ? kInvalidIrRegister
                                                           : program_.addRegister(resultType.type,
                                                                                  resultType.structType,
                                                                                  resultType.arrayType,
                                                                                  resultType.containerType,
                                                                                  resultType.referenceType,
                                                                                  resultType.enumType);
    const auto argumentOffset = program_.appendCallArguments(arguments);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::ContainerCall,
                                  .range = range,
                                  .result = result,
                                  .first = receiver.reg,
                                  .unsignedImmediate = static_cast<std::uint64_t>(operation),
                                  .containerType = containerType,
                                  .argumentOffset = argumentOffset,
                                  .argumentCount = static_cast<std::uint32_t>(arguments.size())});
    releaseBorrow(receiver);
    return {.reg = result,
            .type = resultType.type,
            .enumType = resultType.enumType,
            .structType = resultType.structType,
            .arrayType = resultType.arrayType,
            .containerType = resultType.containerType,
            .referenceType = resultType.referenceType};
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerMapMethodCall(const Expr& call, const Expr& member, GlobalSymbol* externalGlobal)
{
    const auto& owner = ast_.expr(member.first);
    Symbol* symbol =
        externalGlobal == nullptr && owner.kind == ExprKind::Name ? findSymbol(owner.text, &owner.range) : nullptr;
    GlobalSymbol* global = externalGlobal != nullptr                           ? externalGlobal
                           : symbol == nullptr && owner.kind == ExprKind::Name ? findGlobal(owner.text, &owner.range)
                                                                               : nullptr;
    const auto projectedType = symbol == nullptr && global == nullptr ? storageMetadata(member.first) : std::nullopt;
    const bool projected = projectedType && projectedType->containerType < program_.containerTypeCount();
    if (symbol == nullptr && global == nullptr && !projected)
    {
        error(DiagnosticCode::RootedStorageRequired,
              owner.range,
              "container method receiver must be rooted in live storage");
        return {};
    }
    const auto symbolIndex = symbol != nullptr ? static_cast<std::size_t>(symbol - symbols_.data())
                                               : std::numeric_limits<std::size_t>::max();
    const auto globalIndex = global != nullptr ? static_cast<std::size_t>(global - globals_.data())
                                               : std::numeric_limits<std::size_t>::max();
    const bool referenceTarget = symbol != nullptr && symbol->type == ValueType::Reference;
    const auto referenceType = referenceTarget ? symbol->referenceType : kInvalidIrReferenceId;
    const auto containerType = referenceTarget     ? program_.referenceType(referenceType).target.containerType
                               : projected         ? projectedType->containerType
                               : symbol != nullptr ? symbol->containerType
                                                   : global->containerType;
    if (containerType >= program_.containerTypeCount())
    {
        error(DiagnosticCode::InvalidMethodReceiver, owner.range, "container method requires a container receiver");
        return {};
    }
    const auto container = program_.containerType(containerType);

    struct MethodName
    {
        std::string_view name;
        ContainerOperation operation;
    };

    static constexpr MethodName kMethods[] = {
        {"clear", ContainerOperation::Clear},
        {"pushFront", ContainerOperation::PushFront},
        {"pushBack", ContainerOperation::PushBack},
        {"popFront", ContainerOperation::PopFront},
        {"popBack", ContainerOperation::PopBack},
        {"tryFront", ContainerOperation::TryFront},
        {"tryBack", ContainerOperation::TryBack},
        {"tryPopFront", ContainerOperation::TryPopFront},
        {"tryPopBack", ContainerOperation::TryPopBack},
        {"peek", ContainerOperation::Peek},
        {"tryPeek", ContainerOperation::TryPeek},
        {"contains", ContainerOperation::Contains},
        {"tryGet", ContainerOperation::TryGet},
        {"tryAdd", ContainerOperation::TryAdd},
        {"add", ContainerOperation::Add},
        {"remove", ContainerOperation::Remove},
        {"tryRemove", ContainerOperation::TryRemove},
        {"count", ContainerOperation::Count},
        {"getFirst", ContainerOperation::GetFirst},
        {"tryGetFirst", ContainerOperation::TryGetFirst},
        {"getAll", ContainerOperation::GetAll},
        {"removeFirst", ContainerOperation::RemoveFirst},
        {"tryRemoveFirst", ContainerOperation::TryRemoveFirst},
        {"removeAll", ContainerOperation::RemoveAll},
        {"resize", ContainerOperation::Resize},
    };
    auto operation = ContainerOperation::Invalid;
    for (const auto& method : kMethods)
    {
        if (method.name == member.text)
        {
            operation = method.operation;
            break;
        }
    }
    if (container.kind == ContainerKind::Queue)
    {
        if (member.text == "push")
        {
            operation = ContainerOperation::PushBack;
        }
        else if (member.text == "pop")
        {
            operation = ContainerOperation::PopFront;
        }
        else if (member.text == "tryPop")
        {
            operation = ContainerOperation::TryPopFront;
        }
        else if (member.text == "pushBack" || member.text == "popFront" || member.text == "tryPopFront")
        {
            operation = ContainerOperation::Invalid;
        }
    }
    const auto shape = detail::containerCallShape(container.kind, operation);
    if (!shape.valid)
    {
        error(DiagnosticCode::UnknownMethod,
              member.range,
              "unknown " + std::string(containerKindName(container.kind)) + " method '" + std::string(member.text) +
                  "'");
        return {};
    }
    if (call.argumentCount != shape.count)
    {
        error(DiagnosticCode::ArgumentCountMismatch,
              call.range,
              "container operation '" + std::string(member.text) + "' requires " + std::to_string(shape.count) +
                  (shape.count == 1 ? " argument" : " arguments"));
        return {};
    }
    if (shape.mutates && referenceTarget && program_.referenceType(referenceType).readOnly)
    {
        error(DiagnosticCode::AssignmentThroughConstReference,
              owner.range,
              container.kind == ContainerKind::FlatMap ? "cannot mutate a map through a const ref binding"
                                                       : "cannot mutate a container through a const ref binding");
        return {};
    }
    if (shape.mutates && !projected && (symbol != nullptr ? symbol->immutable : global->immutable))
    {
        error(DiagnosticCode::AssignmentToConstant, owner.range, "cannot mutate a constant container");
        return {};
    }
    TypedValue projectedReceiver;
    if (projected)
    {
        projectedReceiver = lowerBorrow({.kind = ExprKind::Borrow,
                                         .range = owner.range,
                                         .operation = shape.mutates ? TokenKind::KwRef : TokenKind::KwConst,
                                         .first = member.first},
                                        false);
        if (projectedReceiver.type == ValueType::Invalid)
        {
            return {};
        }
    }
    std::array<TypedValue, 3> values;
    std::array<IrRegister, 3> arguments;
    const auto releaseArguments = [&]()
    {
        for (std::size_t index = 0; index < shape.count; ++index)
        {
            releaseBorrow(values[index]);
        }
    };
    auto argumentId = call.firstArgument;
    for (std::size_t index = 0; index < shape.count; ++index)
    {
        const auto& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for container operations");
        }
        auto expected = shape.arguments[index] == detail::ContainerArgument::Key
                            ? (isMapContainerKind(container.kind) ? container.key : container.value)
                            : container.value;
        if (shape.arguments[index] == detail::ContainerArgument::Output)
        {
            expected = {.type = ValueType::Reference,
                        .referenceType = program_.addReferenceType(container.value, false)};
        }
        auto value = shape.arguments[index] == detail::ContainerArgument::Index ? lowerExpr(argument.expression)
                                                                                : lowerExpr(argument.expression,
                                                                                            expected.type,
                                                                                            expected.enumType,
                                                                                            expected.structType,
                                                                                            expected.arrayType,
                                                                                            expected.containerType,
                                                                                            expected.referenceType);
        if (shape.arguments[index] == detail::ContainerArgument::Index)
        {
            dereferenceInPlace(value, argument.range);
            if (value.type != ValueType::Invalid && (!isIntegerType(value.type) || value.enumType != kInvalidIrEnumId))
            {
                error(DiagnosticCode::IndexOrExtentRequiresInteger,
                      argument.range,
                      "container coordinates and dimensions require an integer");
                releaseBorrow(value);
                value = {};
            }
        }
        else
        {
            convertImplicitInPlace(value,
                                   expected.type,
                                   argument.range,
                                   expected.enumType,
                                   expected.structType,
                                   expected.arrayType,
                                   expected.containerType,
                                   expected.referenceType);
        }
        if (value.type != ValueType::Invalid && shape.arguments[index] == detail::ContainerArgument::Index &&
            operation != ContainerOperation::TryGet && !requireNonnegativeCoordinate(value, argument.range))
        {
            releaseBorrow(value);
            value = {};
        }
        values[index] = value;
        if (value.type == ValueType::Invalid)
        {
            releaseArguments();
            return {};
        }
        captureCallArgument(call, values[index], argument.next, argument.range);
        arguments[index] = values[index].reg;
        argumentId = argument.next;
    }
    if (operation == ContainerOperation::Resize)
    {
        const auto constant = [](const TypedValue& value) -> std::optional<std::uint64_t>
        {
            if (value.constantUnsigned)
            {
                return value.constantUnsigned;
            }
            if (value.constantSigned && *value.constantSigned >= 0)
            {
                return static_cast<std::uint64_t>(*value.constantSigned);
            }
            return std::nullopt;
        };
        const auto rows = constant(values[0]);
        const auto columns = constant(values[1]);
        if (rows && columns && *columns != 0 && *rows > std::numeric_limits<std::uint64_t>::max() / *columns)
        {
            error(DiagnosticCode::BoundsViolation, call.range, "matrix dimensions overflow its element count");
            releaseArguments();
            return {};
        }
    }
    symbol = symbolIndex < symbols_.size() ? &symbols_[symbolIndex] : nullptr;
    global = globalIndex < globals_.size() ? &globals_[globalIndex] : nullptr;
    if (symbol != nullptr)
    {
        symbol->used = true;
    }
    else if (global != nullptr)
    {
        global->used = true;
    }
    if (!referenceTarget && !projected)
    {
        const auto accessible = shape.mutates ? (symbol != nullptr ? checkDirectMutation(*symbol, owner.range)
                                                                   : checkDirectMutation(*global, owner.range))
                                              : (symbol != nullptr ? checkDirectRead(*symbol, owner.range)
                                                                   : checkDirectRead(*global, owner.range));
        if (!accessible)
        {
            releaseArguments();
            return {};
        }
    }
    TypedValue receiver;
    if (projected)
    {
        receiver = projectedReceiver;
    }
    else if (referenceTarget)
    {
        receiver = {.reg = symbol->reg, .type = ValueType::Reference, .referenceType = referenceType};
    }
    else if (shape.mutates)
    {
        const auto reg = emitStorageReference(symbol, global, owner.range);
        receiver = {.reg = reg, .type = ValueType::Reference, .referenceType = program_.registerReferenceType(reg)};
    }
    else if (global != nullptr)
    {
        receiver = borrowStorage(nullptr, global, true, owner.range);
    }
    else
    {
        receiver = {.reg = symbol->reg, .type = ValueType::Container, .containerType = containerType};
    }
    auto result = emitContainerCall(receiver, operation, std::span(arguments).first(shape.count), call.range);
    releaseArguments();
    return result;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerStringMethodCall(const Expr& call,
                                                                     const Expr& member,
                                                                     std::optional<TypedValue> evaluatedReceiver)
{
    TypedValue receiver = evaluatedReceiver ? std::move(*evaluatedReceiver) : lowerExpr(member.first);
    dereferenceInPlace(receiver, ast_.expr(member.first).range);
    if (receiver.type != ValueType::String)
    {
        if (receiver.type != ValueType::Invalid)
        {
            error(DiagnosticCode::InvalidMethodReceiver, member.range, "string operation requires a string receiver");
        }
        releaseBorrow(receiver);
        return {};
    }
    const auto* method = findBuiltinMethod<BuiltinScope::String>(member.text);
    if (method == nullptr)
    {
        error(DiagnosticCode::UnknownMethod, member.range, "unknown string method '" + std::string(member.text) + "'");
        releaseBorrow(receiver);
        return {};
    }
    const IrOpcode opcode = method->opcode;
    if (opcode == IrOpcode::StringReplace || opcode == IrOpcode::StringReplaceFirst)
    {
        return lowerStringReplaceCall(call, receiver, opcode == IrOpcode::StringReplaceFirst);
    }
    if (opcode == IrOpcode::StringSplit)
    {
        return lowerStringSplitCall(call, receiver);
    }
    const std::uint32_t expectedArguments = method->argumentCount;
    const ValueType resultType = method->result == BuiltinTypeRule::Bool ? ValueType::Bool : ValueType::String;
    if (call.argumentCount != expectedArguments)
    {
        error(DiagnosticCode::ArgumentCountMismatch,
              call.range,
              "string operation '" + std::string(member.text) + "' requires " + std::to_string(expectedArguments) +
                  (expectedArguments == 1 ? " argument" : " arguments"));
        releaseBorrow(receiver);
        return {};
    }

    TypedValue pattern;
    if (expectedArguments == 1)
    {
        const auto saved = program_.addRegister(ValueType::String);
        program_.append(
            currentBlock_,
            IrInstruction{.opcode = IrOpcode::Move, .range = call.range, .result = saved, .first = receiver.reg});
        releaseBorrow(receiver);
        receiver = TypedValue{.reg = saved, .type = ValueType::String};
        const Argument& argument = ast_.argument(call.firstArgument);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for string operations");
        }
        pattern = lowerExpr(argument.expression, ValueType::String);
        convertImplicitInPlace(pattern, ValueType::String, argument.range);
        if (pattern.type == ValueType::Invalid)
        {
            releaseBorrow(receiver);
            releaseBorrow(pattern);
            return {};
        }
    }

    const IrRegister result = program_.addRegister(resultType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = opcode,
                        .range = call.range,
                        .result = result,
                        .first = receiver.reg,
                        .second = expectedArguments == 1 ? pattern.reg : kInvalidIrRegister,
                    });
    releaseBorrow(receiver);
    if (expectedArguments == 1)
    {
        releaseBorrow(pattern);
    }
    return TypedValue{.reg = result, .type = resultType};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerFloatMethodCall(const Expr& call,
                                                                    const Expr& member,
                                                                    std::optional<TypedValue> evaluatedReceiver)
{
    TypedValue receiver = evaluatedReceiver ? std::move(*evaluatedReceiver) : lowerExpr(member.first);
    dereferenceInPlace(receiver, ast_.expr(member.first).range);
    if (!isFloatingType(receiver.type))
    {
        if (receiver.type != ValueType::Invalid)
        {
            error(DiagnosticCode::InvalidMethodReceiver,
                  member.range,
                  "floating operation requires an f32 or f64 receiver");
        }
        releaseBorrow(receiver);
        return {};
    }

    const auto* method = findBuiltinMethod<BuiltinScope::Float>(member.text);
    if (method == nullptr)
    {
        error(
            DiagnosticCode::UnknownMethod, member.range, "unknown floating method '" + std::string(member.text) + "'");
        releaseBorrow(receiver);
        return {};
    }
    if (method->opcode == IrOpcode::FloatApproxEqual)
    {
        return lowerFloatApproxEqualCall(call, receiver);
    }
    if (method->kind == BuiltinMethodKind::Renamed)
    {
        error(DiagnosticCode::RenamedBuiltinMethod,
              member.range,
              "floating method 'roundAwayFromZero' was renamed to "
              "'roundTiesAwayFromZero'");
        releaseBorrow(receiver);
        return {};
    }
    if (method->kind == BuiltinMethodKind::Removed)
    {
        error(DiagnosticCode::RemovedBuiltinMethod,
              member.range,
              "floating method 'equalsExact' was removed; use '==' for IEEE 754 equality");
        releaseBorrow(receiver);
        return {};
    }
    const IrOpcode opcode = method->opcode;
    const std::uint32_t expectedArguments = method->argumentCount;
    const ValueType resultType = method->result == BuiltinTypeRule::Bool ? ValueType::Bool : receiver.type;
    if (call.argumentCount != expectedArguments)
    {
        error(DiagnosticCode::ArgumentCountMismatch,
              call.range,
              "floating operation '" + std::string(member.text) + "' requires " + std::to_string(expectedArguments) +
                  (expectedArguments == 1 ? " argument" : " arguments"));
        releaseBorrow(receiver);
        return {};
    }

    TypedValue argument;
    if (expectedArguments == 1)
    {
        const Argument& sourceArgument = ast_.argument(call.firstArgument);
        if (!sourceArgument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  sourceArgument.bindingNameRange,
                  "named bindings are not allowed for floating operations");
        }
        argument = lowerExpr(sourceArgument.expression, receiver.type);
        dereferenceInPlace(argument, sourceArgument.range);
        convertImplicitInPlace(argument, receiver.type, sourceArgument.range);
        if (argument.type == ValueType::Invalid)
        {
            releaseBorrow(receiver);
            releaseBorrow(argument);
            return {};
        }
    }

    const IrRegister result = program_.addRegister(resultType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = opcode,
                        .range = call.range,
                        .result = result,
                        .first = receiver.reg,
                        .second = expectedArguments == 1 ? argument.reg : kInvalidIrRegister,
                    });

    std::optional<bool> constantBool;
    if (receiver.constantFloat)
    {
        if (opcode == IrOpcode::FloatIsNaN)
        {
            constantBool = std::isnan(*receiver.constantFloat);
        }
        else if (opcode == IrOpcode::FloatIsFinite)
        {
            constantBool = std::isfinite(*receiver.constantFloat);
        }
        else if (opcode == IrOpcode::FloatIsInfinity)
        {
            constantBool = std::isinf(*receiver.constantFloat);
        }
    }

    releaseBorrow(receiver);
    if (expectedArguments == 1)
    {
        releaseBorrow(argument);
    }
    return TypedValue{
        .reg = result,
        .type = resultType,
        .constantBool = constantBool,
    };
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerFloatTryFromExactCall(const Expr& call, const Expr& member)
{
    const Expr& owner = ast_.expr(member.first);
    const ValueType destinationType = owner.operation == TokenKind::KwF32   ? ValueType::F32
                                      : owner.operation == TokenKind::KwF64 ? ValueType::F64
                                                                            : ValueType::Invalid;
    if (destinationType == ValueType::Invalid || member.text != "tryFromExact")
    {
        error(DiagnosticCode::UnknownMethod,
              member.range,
              "unknown floating type method '" + std::string(member.text) + "'");
        return {};
    }
    if (call.argumentCount != 2)
    {
        error(DiagnosticCode::ArgumentCountMismatch,
              call.range,
              "floating operation 'tryFromExact' requires 2 arguments");
        return {};
    }

    const Argument& inputArgument = ast_.argument(call.firstArgument);
    const Argument& outputArgument = ast_.argument(inputArgument.next);
    if (!inputArgument.bindingName.empty())
    {
        error(DiagnosticCode::NamedArgumentForbidden,
              inputArgument.bindingNameRange,
              "named bindings are not allowed for floating operations");
    }
    if (!outputArgument.bindingName.empty())
    {
        error(DiagnosticCode::NamedArgumentForbidden,
              outputArgument.bindingNameRange,
              "named bindings are not allowed for floating operations");
    }

    TypedValue input = lowerExpr(inputArgument.expression);
    dereferenceInPlace(input, inputArgument.range);
    TypedValue output = lowerExpr(outputArgument.expression);
    if (!isIntegerType(input.type) || input.enumType != kInvalidIrEnumId)
    {
        if (input.type != ValueType::Invalid)
        {
            error(DiagnosticCode::TryFromExactInputType,
                  inputArgument.range,
                  "tryFromExact input must have a built-in integer type");
        }
        releaseBorrow(input);
        releaseBorrow(output);
        return {};
    }
    if (output.type != ValueType::Reference || output.referenceType >= program_.referenceTypeCount())
    {
        if (output.type != ValueType::Invalid)
        {
            error(DiagnosticCode::TryFromExactOutputReference,
                  outputArgument.range,
                  "tryFromExact output must be a mutable ref to the destination floating type");
        }
        releaseBorrow(input);
        releaseBorrow(output);
        return {};
    }
    const IrReferenceType& outputType = program_.referenceType(output.referenceType);
    if (outputType.readOnly || outputType.target.type != destinationType)
    {
        error(DiagnosticCode::TryFromExactOutputTypeMismatch,
              outputArgument.range,
              "tryFromExact output must be a mutable ref to " + std::string(valueTypeName(destinationType)));
        releaseBorrow(input);
        releaseBorrow(output);
        return {};
    }

    const IrRegister result = program_.addRegister(ValueType::Bool);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::FloatTryFromIntegerExact,
                        .range = call.range,
                        .result = result,
                        .first = input.reg,
                        .second = output.reg,
                        .referenceType = output.referenceType,
                    });
    releaseBorrow(input);
    releaseBorrow(output);
    return TypedValue{.reg = result, .type = ValueType::Bool};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerValueMethodChain(const Expr& call, const Expr& member)
{
    const std::size_t chainBase = expressionChain_.size();
    expressionChain_.push_back(&call);
    ExprId receiver = member.first;
    while (true)
    {
        const Expr& nestedCall = ast_.expr(receiver);
        if (nestedCall.kind != ExprKind::Call)
        {
            break;
        }
        const Expr& nestedMember = ast_.expr(nestedCall.first);
        if (nestedMember.kind != ExprKind::Member || ast_.expr(nestedMember.first).kind != ExprKind::Call ||
            !isValueReceiverMethodName(nestedMember.text))
        {
            break;
        }
        expressionChain_.push_back(&nestedCall);
        receiver = nestedMember.first;
    }
    program_.reserveAdditionalInstructions(expressionChain_.size() - chainBase + 1);
    TypedValue value = lowerExpr(receiver);
    while (expressionChain_.size() != chainBase)
    {
        const Expr& nextCall = *expressionChain_.back();
        expressionChain_.pop_back();
        value = lowerEvaluatedValueMethod(nextCall, ast_.expr(nextCall.first), std::move(value));
    }
    return value;
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerEvaluatedValueMethod(const Expr& call, const Expr& member, TypedValue receiver)
{
    if (isFloatMethodName(member.text))
    {
        return lowerFloatMethodCall(call, member, std::move(receiver));
    }
    if (member.text == "contains")
    {
        dereferenceInPlace(receiver, ast_.expr(member.first).range);
        if (receiver.type != ValueType::String)
        {
            return lowerFlagsQuery(call, member, std::move(receiver));
        }
    }
    if (member.text == "substring" || member.text == "tryIndexOf" || member.text == "tryLastIndexOf")
    {
        return lowerStringViewMethodCall(call, member, std::move(receiver));
    }
    return lowerStringMethodCall(call, member, std::move(receiver));
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::lowerMethodCall(const Expr& call, const Expr& member, IrRegister destination)
{
    const Expr& owner = ast_.expr(member.first);
    const auto projectedOwner =
        owner.kind == ExprKind::Member || owner.kind == ExprKind::Index ? storageMetadata(member.first) : std::nullopt;
    const auto libraryOwner = projectedOwner ? projectedOwner : storageMetadata(member.first);
    if (libraryOwner && libraryOwner->type == ValueType::Struct &&
        libraryOwner->structType < program_.structTypeCount())
    {
        const auto kind = program_.structType(libraryOwner->structType).libraryKind;
        if (kind == runtime::LibraryStructKind::RegexPattern || kind == runtime::LibraryStructKind::JsonValue)
        {
            return lowerClosedTextCall(call, member, dereference(lowerExpr(member.first), owner.range));
        }
    }
    if (owner.kind == ExprKind::Member && owner.text == "Pattern")
    {
        const auto& scope = ast_.expr(owner.first);
        if (scope.kind == ExprKind::Name && scope.text == "regex" && libraryScopeAvailable(scope.text))
        {
            return lowerClosedTextCall(call, member, {});
        }
    }
    bool projectedStruct = projectedOwner && projectedOwner->type == ValueType::Struct;
    if (owner.kind == ExprKind::Member || owner.kind == ExprKind::Index)
    {
        const auto& type = projectedOwner;
        if (type && type->containerType < program_.containerTypeCount())
        {
            return lowerMapMethodCall(call, member);
        }
        if (type && (type->type == ValueType::DynamicArray || type->type == ValueType::FixedArray))
        {
            return lowerArrayMethodCall(call, member);
        }
    }
    const BuiltinMethod* typeMethod = nullptr;
    if (owner.kind == ExprKind::Type)
    {
        const auto* integerMethod = findBuiltinMethod<BuiltinScope::IntegerType>(member.text);
        if (integerMethod && integerMethod->kind == BuiltinMethodKind::IntegerConstant)
        {
            return lowerIntegerConstant(call, member);
        }
        typeMethod = findBuiltinMethod<BuiltinScope::FloatType>(member.text);
    }
    if (typeMethod && typeMethod->kind == BuiltinMethodKind::FloatConstant)
    {
        return lowerMathConstant(call, member);
    }
    if (typeMethod &&
        (typeMethod->kind == BuiltinMethodKind::FloatNaN || typeMethod->kind == BuiltinMethodKind::FloatInfinity))
    {
        const ValueType type = owner.operation == TokenKind::KwF32   ? ValueType::F32
                               : owner.operation == TokenKind::KwF64 ? ValueType::F64
                                                                     : ValueType::Invalid;
        if (type == ValueType::Invalid)
        {
            error(DiagnosticCode::InvalidMethodReceiver, member.range, "special floating values require f32 or f64");
            return {};
        }
        if (call.argumentCount != 0)
        {
            error(DiagnosticCode::ArgumentCountMismatch,
                  call.range,
                  "floating operation '" + std::string(member.text) + "' requires 0 arguments");
            return {};
        }
        // Reuse the verified constant path in all backends. No runtime call,
        // division-by-zero trick or new bytecode operation is necessary.
        return emitFloat(typeMethod->kind == BuiltinMethodKind::FloatNaN ? std::numeric_limits<double>::quiet_NaN()
                                                                         : std::numeric_limits<double>::infinity(),
                         type,
                         call.range);
    }
    if (owner.kind == ExprKind::Type && owner.operation == TokenKind::KwString)
    {
        const auto* stringMethod = findBuiltinMethod<BuiltinScope::StringType>(member.text);
        if (stringMethod != nullptr)
        {
            return lowerStringFormat(call);
        }
    }
    if (owner.kind == ExprKind::Type &&
        (member.text == "tryParseHex" || member.text == "tryParsePrefix" || member.text == "tryParseNumberPrefix"))
    {
        return lowerNumericTextCall(call, member);
    }
    if (owner.kind == ExprKind::Type && member.text == "tryParse")
    {
        return lowerSystemLibraryCall(call, member);
    }
    if (typeMethod && typeMethod->opcode == IrOpcode::FloatTryFromIntegerExact &&
        (owner.operation == TokenKind::KwF32 || owner.operation == TokenKind::KwF64))
    {
        return lowerFloatTryFromExactCall(call, member);
    }
    if (owner.kind == ExprKind::Type && member.text == "tryFromExact")
    {
        return lowerIntegerConversionCall(call, member);
    }
    if (owner.kind == ExprKind::Name)
    {
        const ModuleId module = findIncludedModule(owner.text, &owner.range);
        if (module != kInvalidModuleId)
        {
            return lowerModuleCall(call, member, module);
        }
        if (owner.text == "complex" && libraryScopeAvailable(owner.text))
        {
            return lowerComplexCall(call, member);
        }
        const auto matchedOperation = runtime::findLibraryOperation(owner.text, member.text, call.argumentCount);
        const auto* matchedSignature = runtime::librarySignature(static_cast<std::uint32_t>(matchedOperation));
        if (matchedSignature && runtime::extendedLibraryArguments(matchedSignature->arguments) &&
            libraryScopeAvailable(owner.text))
        {
            return lowerClosedTextCall(call, member, {}, matchedOperation);
        }
        if ((owner.text == "time" || owner.text == "random") && libraryScopeAvailable(owner.text))
        {
            const auto operation = runtime::findLibraryOperation(owner.text, member.text);
            const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
            if (signature && signature->arguments == runtime::LibraryArguments::TimeUtility)
            {
                return lowerClosedTextCall(call, member, {});
            }
            return lowerClosedNumericCall(call, member);
        }
        if (owner.text == "text" && libraryScopeAvailable(owner.text))
        {
            const auto operation = runtime::findLibraryOperation("text", member.text);
            const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
            if (signature && signature->arguments == runtime::LibraryArguments::NumericText)
            {
                return lowerNumericTextCall(call, member);
            }
        }
        if ((owner.text == "regex" || owner.text == "json" || owner.text == "csv" || owner.text == "text" ||
             owner.text == "binary" || owner.text == "ascii") &&
            libraryScopeAvailable(owner.text))
        {
            return lowerClosedTextCall(call, member, {});
        }
        if (owner.text == "unicode" && findSymbol(owner.text, &owner.range) == nullptr &&
            findGlobal(owner.text, &owner.range) == nullptr && findStruct(owner.text) == nullptr &&
            findEnum(owner.text) == nullptr)
        {
            const auto operation = runtime::findLibraryOperation("unicode", member.text);
            const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
            if (signature && signature->arguments == runtime::LibraryArguments::Character)
            {
                return lowerClosedTextCall(call, member, {});
            }
            return lowerUnicodeCall(call, member);
        }
        if (owner.text == "file" && libraryScopeAvailable(owner.text))
        {
            const auto operation = runtime::findLibraryOperation("file", member.text);
            const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
            if (signature && signature->arguments == runtime::LibraryArguments::FileStream)
            {
                return lowerFileStreamCall(call, member);
            }
        }
        if ((owner.text == "io" || owner.text == "file" || owner.text == "path" || owner.text == "directory" ||
             owner.text == "environment") &&
            findSymbol(owner.text, &owner.range) == nullptr && findGlobal(owner.text, &owner.range) == nullptr &&
            findStruct(owner.text) == nullptr && findEnum(owner.text) == nullptr)
        {
            return lowerSystemLibraryCall(call, member);
        }
        if ((owner.text == "bits" || owner.text == "math") && findSymbol(owner.text, &owner.range) == nullptr &&
            findGlobal(owner.text, &owner.range) == nullptr && findStruct(owner.text) == nullptr &&
            findEnum(owner.text) == nullptr)
        {
            // A known name with the wrong arity must still reach its argument-count diagnostic.
            const auto operation = matchedOperation == runtime::LibraryOperation::Count && call.argumentCount != 0
                                       ? runtime::findLibraryOperation(owner.text, member.text)
                                       : matchedOperation;
            return owner.text == "math" ? lowerMathCall(call, member, operation, destination)
                                        : lowerScalarLibraryCall(call, member, operation, destination);
        }
    }
    if (!projectedStruct && owner.kind != ExprKind::Name && isFloatMethodName(member.text))
    {
        return lowerFloatMethodCall(call, member);
    }
    if (!projectedStruct && owner.kind != ExprKind::Name && member.text == "contains")
    {
        auto receiver = lowerExpr(member.first);
        dereferenceInPlace(receiver, owner.range);
        if (receiver.type == ValueType::String)
        {
            return lowerStringMethodCall(call, member, std::move(receiver));
        }
        return lowerFlagsQuery(call, member, std::move(receiver));
    }
    if (!projectedStruct && owner.kind != ExprKind::Name &&
        (member.text == "split" || member.text == "replace" || member.text == "replaceFirst" ||
         member.text == "startsWith" || member.text == "endsWith" || member.text == "trim" ||
         member.text == "trimStart" || member.text == "trimEnd"))
    {
        return lowerStringMethodCall(call, member);
    }
    Symbol* receiverSymbol = owner.kind == ExprKind::Name ? findSymbol(owner.text, &owner.range) : nullptr;
    GlobalSymbol* receiverGlobal =
        owner.kind == ExprKind::Name && receiverSymbol == nullptr ? findGlobal(owner.text, &owner.range) : nullptr;
    GlobalSymbol* externalReceiverGlobal = nullptr;
    StructSymbol* externalStaticOwner = nullptr;
    if (owner.kind == ExprKind::Member)
    {
        const Expr& moduleOwner = ast_.expr(owner.first);
        const ModuleId module = moduleOwner.kind == ExprKind::Name
                                    ? findIncludedModule(moduleOwner.text, &moduleOwner.range)
                                    : kInvalidModuleId;
        if (module != kInvalidModuleId)
        {
            externalStaticOwner = findStruct(module, owner.text, &owner.range);
            if (externalStaticOwner == nullptr)
            {
                externalReceiverGlobal = findGlobal(module, owner.text, true, &owner.range);
                receiverGlobal = externalReceiverGlobal;
                if (receiverGlobal == nullptr)
                {
                    error(DiagnosticCode::InaccessibleModuleSymbol,
                          owner.range,
                          "included module has no externally visible variable or method owner named '" +
                              std::string(owner.text) + "'");
                    return {};
                }
                // Module qualification identifies the storage root itself; it
                // does not create a field projection for deferred self access.
                projectedStruct = false;
            }
        }
    }
    if (!projectedStruct && owner.kind != ExprKind::Name && externalReceiverGlobal == nullptr &&
        externalStaticOwner == nullptr && (member.text == "toUpper" || member.text == "toLower"))
    {
        return lowerStringMethodCall(call, member);
    }
    if (!projectedStruct && owner.kind != ExprKind::Name && externalReceiverGlobal == nullptr &&
        externalStaticOwner == nullptr &&
        (member.text == "substring" || member.text == "tryIndexOf" || member.text == "tryLastIndexOf"))
    {
        return lowerStringViewMethodCall(call, member);
    }
    if (receiverSymbol != nullptr || receiverGlobal != nullptr)
    {
        ValueType receiverValueType = receiverSymbol != nullptr ? receiverSymbol->type : receiverGlobal->type;
        if (receiverSymbol != nullptr && receiverValueType == ValueType::Reference &&
            receiverSymbol->referenceType < program_.referenceTypeCount())
        {
            receiverValueType = program_.referenceType(receiverSymbol->referenceType).target.type;
        }
        if (receiverValueType == ValueType::String)
        {
            return lowerStringMethodCall(call, member);
        }
        if (isStringViewType(receiverValueType))
        {
            return lowerStringViewMethodCall(call, member);
        }
        if (isFloatingType(receiverValueType))
        {
            return lowerFloatMethodCall(call, member);
        }
        IrArrayId receiverArray = receiverSymbol != nullptr ? receiverSymbol->arrayType : receiverGlobal->arrayType;
        if (receiverSymbol != nullptr && receiverSymbol->type == ValueType::Reference &&
            receiverSymbol->referenceType < program_.referenceTypeCount())
        {
            receiverArray = program_.referenceType(receiverSymbol->referenceType).target.arrayType;
        }
        if (receiverArray != kInvalidIrArrayId)
        {
            return lowerArrayMethodCall(call, member, externalReceiverGlobal);
        }
        IrContainerId receiverMap =
            receiverSymbol != nullptr ? receiverSymbol->containerType : receiverGlobal->containerType;
        if (receiverSymbol != nullptr && receiverSymbol->type == ValueType::Reference &&
            receiverSymbol->referenceType < program_.referenceTypeCount())
        {
            receiverMap = program_.referenceType(receiverSymbol->referenceType).target.containerType;
        }
        if (receiverMap != kInvalidIrContainerId)
        {
            return lowerMapMethodCall(call, member, externalReceiverGlobal);
        }
    }
    StructSymbol* staticOwner = externalStaticOwner != nullptr ? externalStaticOwner
                                : owner.kind == ExprKind::Name && receiverSymbol == nullptr && receiverGlobal == nullptr
                                    ? findStruct(owner.text, &owner.range)
                                    : nullptr;

    bool staticCall = staticOwner != nullptr;
    IrStructId ownerStruct = staticCall ? staticOwner->irStruct : kInvalidIrStructId;
    TypedValue receiver;
    DeferredBorrow deferredReceiver;
    bool receiverReadOnly = false;
    if (!staticCall)
    {
        if (projectedStruct)
        {
            Expr borrow;
            borrow.kind = ExprKind::Borrow;
            borrow.range = owner.range;
            borrow.operation = TokenKind::KwConst;
            borrow.first = member.first;
            receiver = lowerBorrow(borrow, false, &deferredReceiver);
            if (receiver.type == ValueType::Invalid)
            {
                return {};
            }
            ownerStruct = projectedOwner->structType;
        }
        else
        {
            if (owner.kind != ExprKind::Name && externalReceiverGlobal == nullptr)
            {
                if (member.text == "contains" || member.text == "containsAny")
                {
                    return lowerFlagsQuery(call, member);
                }
                error(DiagnosticCode::RootedStorageRequired,
                      owner.range,
                      "instance method receiver must be a named live variable");
                return {};
            }
            if (receiverSymbol == nullptr && receiverGlobal == nullptr)
            {
                if (findEnum(owner.text) != nullptr)
                {
                    return lowerFlagsQuery(call, member);
                }
                error(DiagnosticCode::UnknownName,
                      owner.range,
                      "unknown method receiver '" + std::string(owner.text) + "'");
                return {};
            }

            const ValueType receiverType = receiverSymbol != nullptr ? receiverSymbol->type : receiverGlobal->type;
            const IrEnumId receiverEnum =
                receiverSymbol != nullptr ? receiverSymbol->enumType : receiverGlobal->enumType;
            if (receiverEnum != kInvalidIrEnumId)
            {
                return lowerFlagsQuery(call, member);
            }

            if (receiverType == ValueType::Reference)
            {
                const IrReferenceId referenceType =
                    receiverSymbol != nullptr ? receiverSymbol->referenceType : receiverGlobal->referenceType;
                if (referenceType >= program_.referenceTypeCount())
                {
                    error(
                        DiagnosticCode::InternalFailure, owner.range, "method receiver has invalid reference metadata");
                    return {};
                }
                const IrReferenceType& reference = program_.referenceType(referenceType);
                if (reference.target.enumType != kInvalidIrEnumId)
                {
                    return lowerFlagsQuery(call, member);
                }
                ownerStruct = reference.target.structType;
                receiverReadOnly = reference.readOnly;
                receiver = TypedValue{
                    .reg = receiverSymbol != nullptr ? receiverSymbol->reg : kInvalidIrRegister,
                    .type = ValueType::Reference,
                    .referenceType = referenceType,
                };
            }
            else
            {
                ownerStruct = receiverSymbol != nullptr ? receiverSymbol->structType : receiverGlobal->structType;
            }
        }
        if (ownerStruct >= structs_.size())
        {
            error(DiagnosticCode::MemberAccessRequiresStruct, member.range, "method receiver must have a struct type");
            return {};
        }
    }

    const auto receiverSymbolIndex = receiverSymbol ? static_cast<std::size_t>(receiverSymbol - symbols_.data())
                                                    : std::numeric_limits<std::size_t>::max();
    const auto receiverGlobalIndex = receiverGlobal ? static_cast<std::size_t>(receiverGlobal - globals_.data())
                                                    : std::numeric_limits<std::size_t>::max();
    CallArguments buffer(spareCallArguments_, call.argumentCount);
    auto& arguments = buffer.values;
    ArgumentId argumentId = call.firstArgument;
    while (argumentId != kInvalidArgumentId)
    {
        const Argument& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for ordinary method calls");
        }
        arguments.push_back(lowerFunctionArgument(argument.expression));
        buffer.capture(*this, call, argument);
        argumentId = argument.next;
    }
    const auto releaseBorrows = [&]()
    {
        releaseBorrow(receiver);
        for (const TypedValue& argument : arguments)
        {
            releaseBorrow(argument);
        }
    };

    receiverSymbol = receiverSymbolIndex < symbols_.size() ? &symbols_[receiverSymbolIndex] : nullptr;
    receiverGlobal = receiverGlobalIndex < globals_.size() ? &globals_[receiverGlobalIndex] : nullptr;
    FunctionSignature* function = resolveMethod(ownerStruct, member.text, staticCall, arguments, member.range);
    if (function == nullptr)
    {
        releaseBorrows();
        return {};
    }
    if (projectedStruct && !finalizeDeferredBorrow(receiver, deferredReceiver, function->isConstMethod, owner.range))
    {
        releaseBorrows();
        return {};
    }
    if (!staticCall && receiverReadOnly && !function->isConstMethod)
    {
        error(DiagnosticCode::AssignmentThroughConstReference,
              member.range,
              "a mutable method cannot be called through const ref");
        releaseBorrows();
        return {};
    }

    if (!convertCallArguments(call, *function, arguments))
    {
        releaseBorrows();
        return {};
    }

    if (!staticCall && receiver.type != ValueType::Reference)
    {
        receiver = borrowStorage(receiverSymbol, receiverGlobal, function->isConstMethod, owner.range);
        if (receiver.type == ValueType::Invalid)
        {
            releaseBorrows();
            return {};
        }
    }

    function->used = true;
    const auto result =
        emitResolvedCall(call, *function, arguments, staticCall ? std::nullopt : std::optional{receiver.reg});
    releaseBorrows();
    return result;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerModuleCall(const Expr& call, const Expr& member, ModuleId module)
{
    EnumSymbol* conversionEnum = findEnum(module, member.text, false, &member.range);
    if (conversionEnum != nullptr && !conversionEnum->isGlobal)
    {
        error(DiagnosticCode::InaccessibleModuleSymbol,
              member.range,
              "included module has no externally visible enum named '" + std::string(member.text) + "'");
        return {};
    }
    const auto conversionType = conversionEnum != nullptr ? conversionEnum->underlyingType : ValueType::Invalid;
    CallArguments buffer(spareCallArguments_, call.argumentCount);
    auto& arguments = buffer.values;
    ArgumentId argumentId = call.firstArgument;
    while (argumentId != kInvalidArgumentId)
    {
        const Argument& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for ordinary function calls");
        }
        arguments.push_back(conversionEnum ? lowerExpr(argument.expression, conversionType)
                                           : lowerFunctionArgument(argument.expression));
        buffer.capture(*this, call, argument);
        argumentId = argument.next;
    }
    if (conversionEnum != nullptr)
    {
        return lowerCallValues(call, conversionType, kInvalidIrArrayId, conversionEnum, arguments);
    }
    const auto releaseArgumentBorrows = [&]()
    {
        for (const TypedValue& argument : arguments)
        {
            releaseBorrow(argument);
        }
    };

    FunctionSignature* function = resolveFunction(member.text, arguments, member.range, module, true);
    if (function == nullptr)
    {
        releaseArgumentBorrows();
        return {};
    }
    function->used = true;
    if (!convertCallArguments(call, *function, arguments))
    {
        releaseArgumentBorrows();
        return {};
    }

    const auto result = emitResolvedCall(call, *function, arguments);
    releaseArgumentBorrows();
    return result;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerCall(const Expr& expr, IrRegister destination)
{
    const auto first = static_cast<IrRegister>(program_.registerCount());
    auto result = lowerCallValue(expr, destination);
    if (result.operation == kInvalidIrOperationId)
    {
        endCallReferences(first, expr.range);
    }
    return result;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerCallValue(const Expr& expr, IrRegister destination)
{
    const Expr& callee = ast_.expr(expr.first);
    if (callee.kind == ExprKind::Name && (callee.text == "await" || callee.text == "spawn" || callee.text == "all") &&
        !hasNamedFunction(callee.text))
    {
        return lowerContextualCall(expr);
    }
    // Keep Native result storage out of ordinary recursive calls. The syntax
    // prefilter also avoids allocating paths for unrelated member calls.
    if (!nativeImports_.empty() && callee.kind == ExprKind::Member)
    {
        const Expr* owner = &callee;
        while (owner->kind == ExprKind::Member)
        {
            owner = &ast_.expr(owner->first);
        }
        if (owner->kind == ExprKind::Name && (owner->text == "native" || findNativeAlias(owner->text)))
        {
            return lowerCallWithNativeImports(expr);
        }
    }
    return lowerNamedCall(expr, destination);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerContextualCall(const Expr& expr)
{
    const auto name = ast_.expr(expr.first).text;
    if (name != "all")
    {
        if (editorIndex_)
        {
            editorIndex_->keyword(ast_.expr(expr.first).range,
                                  name == "await" ? EditorKeywordKind::Await : EditorKeywordKind::Spawn);
        }
        if (expr.argumentCount != 1 || !ast_.argument(expr.firstArgument).bindingName.empty())
        {
            error(
                DiagnosticCode::AsyncOperationOperandShape, expr.range, "await and spawn require one unnamed operand");
            return {};
        }
        const auto operand = ast_.argument(expr.firstArgument).expression;
        return name == "await" ? lowerAwait(operand, expr.range) : lowerOperationOperand(operand, CallUse::Spawn);
    }
    error(DiagnosticCode::AllRequiresAwait, expr.range, "all is valid only as the direct operand of await");
    return {};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerCallWithNativeImports(const Expr& expr)
{
    if (auto native = lowerNativeCall(expr))
    {
        return std::move(*native);
    }
    return lowerNamedCall(expr);
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerNamedCall(const Expr& expr, IrRegister destination)
{
    const Expr& calleeExpr = ast_.expr(expr.first);
    if (calleeExpr.kind == ExprKind::Member)
    {
        if (ast_.expr(calleeExpr.first).kind == ExprKind::Call && isValueReceiverMethodName(calleeExpr.text))
        {
            return lowerValueMethodChain(expr, calleeExpr);
        }
        return lowerMethodCall(expr, calleeExpr, destination);
    }
    if (calleeExpr.kind != ExprKind::Name && calleeExpr.kind != ExprKind::Type)
    {
        error(DiagnosticCode::InvalidCallTarget, calleeExpr.range, "call target must be a named function");
        return {};
    }

    ValueType conversionDestination = ValueType::Invalid;
    IrArrayId conversionArray = kInvalidIrArrayId;
    EnumSymbol* conversionEnum = calleeExpr.kind == ExprKind::Name ? findEnum(calleeExpr.text) : nullptr;
    if (calleeExpr.kind == ExprKind::Type)
    {
        conversionArray = arrayFromSyntax(calleeExpr.typeSyntax);
        if (conversionArray < arrays_.size())
        {
            conversionDestination = arrays_[conversionArray].type;
        }
        switch (calleeExpr.operation)
        {
        case TokenKind::KwI8:
            conversionDestination = ValueType::I8;
            break;
        case TokenKind::KwI16:
            conversionDestination = ValueType::I16;
            break;
        case TokenKind::KwI32:
            conversionDestination = ValueType::I32;
            break;
        case TokenKind::KwI64:
            conversionDestination = ValueType::I64;
            break;
        case TokenKind::KwU8:
            conversionDestination = ValueType::U8;
            break;
        case TokenKind::KwU16:
            conversionDestination = ValueType::U16;
            break;
        case TokenKind::KwU32:
            conversionDestination = ValueType::U32;
            break;
        case TokenKind::KwU64:
            conversionDestination = ValueType::U64;
            break;
        case TokenKind::KwF32:
            conversionDestination = ValueType::F32;
            break;
        case TokenKind::KwF64:
            conversionDestination = ValueType::F64;
            break;
        case TokenKind::KwChar:
            conversionDestination = ValueType::Char;
            break;
        case TokenKind::KwString:
            conversionDestination = ValueType::String;
            break;
        case TokenKind::KwBool:
            conversionDestination = ValueType::Bool;
            break;
        default:
            break;
        }
    }
    else if (conversionEnum != nullptr)
    {
        conversionDestination = conversionEnum->underlyingType;
    }

    if (calleeExpr.kind == ExprKind::Name && conversionEnum == nullptr && expr.argumentCount != 0 &&
        expr.firstArgument != kInvalidArgumentId && ast_.argument(expr.firstArgument).expression != kInvalidExprId &&
        ast_.expr(ast_.argument(expr.firstArgument).expression).kind == ExprKind::Name)
    {
        std::uint32_t offset;
        if (auto* target = prepareExactLocalCall(expr, calleeExpr.text, offset))
        {
            return emitOrdinaryCall(expr, *target, offset, expr.argumentCount, destination);
        }
    }

    CallArguments buffer(spareCallArguments_, expr.argumentCount);
    auto& arguments = buffer.values;
    ArgumentId argumentId = expr.firstArgument;
    while (argumentId != kInvalidArgumentId)
    {
        const Argument& argument = ast_.argument(argumentId);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for ordinary function calls");
        }
        if (calleeExpr.kind == ExprKind::Name && conversionEnum == nullptr)
        {
            arguments.push_back(lowerFunctionArgument(argument.expression));
        }
        else
        {
            arguments.push_back(lowerExpr(
                argument.expression, conversionDestination, kInvalidIrEnumId, kInvalidIrStructId, conversionArray));
        }
        buffer.capture(*this, expr, argument);
        argumentId = argument.next;
    }
    return lowerCallValues(expr, conversionDestination, conversionArray, conversionEnum, arguments);
}

SemanticAnalyzer::FunctionSignature*
SemanticAnalyzer::prepareExactLocalCall(const Expr& call, std::string_view name, std::uint32_t& offset)
{
    // The ordinary capture path already proves this many bare local reads
    // need no snapshots. Longer calls retain its bounded lookahead behavior.
    if (call.argumentCount > kMaxExactLocalCallArguments || editorIndex_ || operationCall_ == &call ||
        findBuiltinMethod<BuiltinScope::Global>(name))
    {
        return nullptr;
    }

    // Reject mixed argument lists before looking up any functions or local symbols.
    std::array<const Expr*, kMaxExactLocalCallArguments> values;
    const auto operandsToCheck = call.repeatedNameArguments ? 1U : call.argumentCount;
    auto id = call.firstArgument;
    for (std::size_t i = 0; i < operandsToCheck; ++i)
    {
        if (id == kInvalidArgumentId)
        {
            return nullptr;
        }
        const auto& argument = ast_.argument(id);
        if (!argument.bindingName.empty() || argument.expression == kInvalidExprId)
        {
            return nullptr;
        }
        const auto& value = ast_.expr(argument.expression);
        if (value.kind != ExprKind::Name)
        {
            return nullptr;
        }
        values[i] = &value;
        id = argument.next;
    }
    if (!call.repeatedNameArguments && id != kInvalidArgumentId)
    {
        return nullptr;
    }

    FunctionSignature* target = nullptr;
    for (auto& function : functions_)
    {
        if (function.module == currentModule_ && function.ownerStruct == kInvalidIrStructId &&
            function.parameters.size() == call.argumentCount && function.name == name)
        {
            if (target || function.kind != FunctionKind::Ordinary)
            {
                return nullptr;
            }
            target = &function;
        }
    }
    if (!target)
    {
        return nullptr;
    }

    std::array<IrRegister, kMaxExactLocalCallArguments> registers;
    Symbol* local = nullptr;
    IrTypeMetadata type;
    for (std::size_t i = 0; i < operandsToCheck; ++i)
    {
        const auto& value = *values[i];
        if (!local || local->name != value.text)
        {
            local = findSymbol(value.text);
            if (!local || local->name == "_" || local->operation != kInvalidIrOperationId || local->mutableBorrow ||
                local->type == ValueType::Reference || local->type == ValueType::Invalid)
            {
                return nullptr;
            }
            // A successful local read marks the declaration used even when a
            // later operand returns this call to the general lowering path.
            local->used = true;
            type = {local->type,
                    local->enumType,
                    local->structType,
                    local->arrayType,
                    local->containerType,
                    local->referenceType};
        }
        if (target->parameters[i] != type)
        {
            return nullptr;
        }
        registers[i] = local->reg;
    }
    if (call.repeatedNameArguments)
    {
        if (!target->uniformParameterTypes)
        {
            return nullptr;
        }
        std::fill_n(registers.begin() + 1, call.argumentCount - 1, registers.front());
    }
    target->used = true;
    offset = program_.appendCallArguments(std::span(registers).first(call.argumentCount));
    return target;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerCallValues(const Expr& expr,
                                                               ValueType conversionDestination,
                                                               IrArrayId conversionArray,
                                                               EnumSymbol* conversionEnum,
                                                               std::vector<TypedValue>& arguments)
{
    const Expr& calleeExpr = ast_.expr(expr.first);
    const auto releaseArgumentBorrows = [&]()
    {
        for (const TypedValue& argument : arguments)
        {
            releaseBorrow(argument);
        }
    };

    if (calleeExpr.kind == ExprKind::Type || conversionEnum != nullptr)
    {
        if (arguments.size() != 1)
        {
            error(
                DiagnosticCode::ArgumentCountMismatch, expr.range, "explicit conversion requires exactly one argument");
            return {};
        }
        const ValueType destination = conversionDestination;
        TypedValue source = arguments.front();
        if (source.type == ValueType::Reference)
        {
            error(
                DiagnosticCode::ReferenceConversionForbidden, expr.range, "references cannot be explicitly converted");
            releaseArgumentBorrows();
            return {};
        }
        if (conversionArray < arrays_.size())
        {
            if (source.arrayType >= arrays_.size())
            {
                error(DiagnosticCode::ArrayConversionRequiresArray,
                      expr.range,
                      "array conversion requires an array value");
                return {};
            }
            if (source.arrayType == conversionArray)
            {
                return source;
            }
            const ArraySymbol& sourceType = arrays_[source.arrayType];
            const ArraySymbol& destinationType = arrays_[conversionArray];
            if (sourceType.dynamic == destinationType.dynamic ||
                sourceType.element.type != destinationType.element.type ||
                sourceType.element.enumType != destinationType.element.enumType ||
                sourceType.element.structType != destinationType.element.structType ||
                sourceType.element.arrayType != destinationType.element.arrayType)
            {
                error(DiagnosticCode::IncompatibleArrayConversion,
                      expr.range,
                      "array conversion requires compatible fixed and dynamic element types");
                return {};
            }
            const IrRegister converted =
                program_.addRegister(destinationType.type, kInvalidIrStructId, conversionArray);
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::ConvertArray,
                                .range = expr.range,
                                .result = converted,
                                .first = source.reg,
                                .arrayType = conversionArray,
                            });
            return TypedValue{
                .reg = converted,
                .type = destinationType.type,
                .arrayType = conversionArray,
            };
        }
        if (conversionEnum != nullptr)
        {
            conversionEnum->used = true;
            if (source.enumType == conversionEnum->irEnum)
            {
                return source;
            }
            if (source.enumType != kInvalidIrEnumId || !isIntegerType(source.type))
            {
                error(DiagnosticCode::EnumConversionRequiresInteger,
                      expr.range,
                      "enum conversion requires an integer value");
                return {};
            }

            if (source.type != destination)
            {
                if (source.constantSigned)
                {
                    const std::int64_t value = *source.constantSigned;
                    if (isSignedIntegerType(destination))
                    {
                        if (value < signedIntegerMinimum(destination) || value > signedIntegerMaximum(destination))
                        {
                            error(DiagnosticCode::EnumValueOutOfRange,
                                  expr.range,
                                  "enum conversion value is outside the underlying range");
                            return {};
                        }
                        source = emitSignedInteger(value, destination, expr.range);
                    }
                    else
                    {
                        if (value < 0 || static_cast<std::uint64_t>(value) > unsignedIntegerMaximum(destination))
                        {
                            error(DiagnosticCode::EnumValueOutOfRange,
                                  expr.range,
                                  "enum conversion value is outside the underlying range");
                            return {};
                        }
                        source = emitUnsignedInteger(static_cast<std::uint64_t>(value), destination, expr.range);
                    }
                }
                else if (source.constantUnsigned)
                {
                    const std::uint64_t value = *source.constantUnsigned;
                    if (isSignedIntegerType(destination))
                    {
                        if (value > static_cast<std::uint64_t>(signedIntegerMaximum(destination)))
                        {
                            error(DiagnosticCode::EnumValueOutOfRange,
                                  expr.range,
                                  "enum conversion value is outside the underlying range");
                            return {};
                        }
                        source = emitSignedInteger(static_cast<std::int64_t>(value), destination, expr.range);
                    }
                    else
                    {
                        if (value > unsignedIntegerMaximum(destination))
                        {
                            error(DiagnosticCode::EnumValueOutOfRange,
                                  expr.range,
                                  "enum conversion value is outside the underlying range");
                            return {};
                        }
                        source = emitUnsignedInteger(value, destination, expr.range);
                    }
                }
                else
                {
                    const IrRegister converted = program_.addRegister(destination);
                    program_.append(currentBlock_,
                                    IrInstruction{
                                        .opcode = IrOpcode::ConvertIntegerChecked,
                                        .range = expr.range,
                                        .result = converted,
                                        .first = source.reg,
                                    });
                    source = TypedValue{.reg = converted, .type = destination};
                }
            }

            const std::optional<std::uint64_t> constant =
                source.constantSigned ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(*source.constantSigned))
                                      : source.constantUnsigned;
            if (constant)
            {
                if (!isValidEnumValue(*conversionEnum, *constant))
                {
                    error(conversionEnum->isFlags ? DiagnosticCode::InvalidConvertedFlagsBits
                                                  : DiagnosticCode::InvalidConvertedEnumValue,
                          expr.range,
                          conversionEnum->isFlags ? "constant integer contains bits not declared by the flags enum"
                                                  : "constant integer does not match a declared enum member");
                    return {};
                }
                if (isSignedIntegerType(destination))
                {
                    const std::int64_t signedValue =
                        source.constantSigned ? *source.constantSigned : static_cast<std::int64_t>(*constant);
                    return emitSignedInteger(signedValue, destination, expr.range, conversionEnum->irEnum);
                }
                return emitUnsignedInteger(*constant, destination, expr.range, conversionEnum->irEnum);
            }

            const IrRegister validated = program_.addRegister(destination,
                                                              kInvalidIrStructId,
                                                              kInvalidIrArrayId,
                                                              kInvalidIrContainerId,
                                                              kInvalidIrReferenceId,
                                                              conversionEnum->irEnum);
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::ValidateEnum,
                                .range = expr.range,
                                .result = validated,
                                .first = source.reg,
                                .enumType = conversionEnum->irEnum,
                            });
            return TypedValue{
                .reg = validated,
                .type = destination,
                .enumType = conversionEnum->irEnum,
            };
        }

        if (destination == ValueType::String)
        {
            return lowerStringConversion(source, expr.range);
        }

        if (source.enumType != kInvalidIrEnumId)
        {
            if (!isIntegerType(destination))
            {
                error(DiagnosticCode::EnumConversionDestinationMustBeInteger,
                      expr.range,
                      "enum values may be explicitly converted only to integers");
                return {};
            }
            const IrRegister erased = program_.addRegister(source.type);
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::Move,
                                .range = expr.range,
                                .result = erased,
                                .first = source.reg,
                            });
            source.reg = erased;
            source.enumType = kInvalidIrEnumId;
        }
        if (destination == ValueType::String || source.type == ValueType::String)
        {
            if (destination == source.type)
            {
                return source;
            }
            error(
                DiagnosticCode::UnsupportedStringConversion, expr.range, "this type has no defined string conversion");
            return {};
        }
        if (destination == ValueType::Bool || source.type == ValueType::Bool)
        {
            error(DiagnosticCode::BoolNumericConversionForbidden,
                  expr.range,
                  "bool and numeric types cannot be converted to each other");
            return {};
        }
        if (destination == ValueType::Char || source.type == ValueType::Char)
        {
            if (destination == source.type)
            {
                return source;
            }
            const bool integerToChar = destination == ValueType::Char && isIntegerType(source.type);
            const bool charToInteger = source.type == ValueType::Char && isIntegerType(destination);
            if (!integerToChar && !charToInteger)
            {
                error(DiagnosticCode::CharIntegerConversionOnly,
                      expr.range,
                      "char may be explicitly converted only to or from an integer");
                return {};
            }

            if (integerToChar && source.constantSigned)
            {
                const std::int64_t value = *source.constantSigned;
                if (value < 0 || !unicode::isScalar(static_cast<std::uint64_t>(value)))
                {
                    error(DiagnosticCode::InvalidUnicodeScalarConversion,
                          expr.range,
                          "constant integer is not a valid Unicode scalar");
                    return {};
                }
                return emitChar(static_cast<std::uint32_t>(value), expr.range);
            }
            if (integerToChar && source.constantUnsigned)
            {
                const std::uint64_t value = *source.constantUnsigned;
                if (!unicode::isScalar(value))
                {
                    error(DiagnosticCode::InvalidUnicodeScalarConversion,
                          expr.range,
                          "constant integer is not a valid Unicode scalar");
                    return {};
                }
                return emitChar(static_cast<std::uint32_t>(value), expr.range);
            }
            if (charToInteger && source.constantChar)
            {
                const std::uint64_t value = *source.constantChar;
                if (isSignedIntegerType(destination))
                {
                    if (value > static_cast<std::uint64_t>(signedIntegerMaximum(destination)))
                    {
                        error(DiagnosticCode::CharacterCodePointOutOfRange,
                              expr.range,
                              "character code point is outside the destination range");
                        return {};
                    }
                    return emitSignedInteger(static_cast<std::int64_t>(value), destination, expr.range);
                }
                if (value > unsignedIntegerMaximum(destination))
                {
                    error(DiagnosticCode::CharacterCodePointOutOfRange,
                          expr.range,
                          "character code point is outside the destination range");
                    return {};
                }
                return emitUnsignedInteger(value, destination, expr.range);
            }

            const IrRegister result = program_.addRegister(destination);
            program_.append(currentBlock_,
                            IrInstruction{
                                .opcode = IrOpcode::ConvertCharChecked,
                                .range = expr.range,
                                .result = result,
                                .first = source.reg,
                            });
            return TypedValue{.reg = result, .type = destination};
        }
        const bool destinationNumeric = isIntegerType(destination) || isFloatingType(destination);
        const bool sourceNumeric = isIntegerType(source.type) || isFloatingType(source.type);
        if (!destinationNumeric || !sourceNumeric)
        {
            error(DiagnosticCode::UnsupportedNumericConversion,
                  expr.range,
                  "explicit conversion requires supported numeric types");
            return {};
        }
        if (destination == source.type)
        {
            return source;
        }

        if (source.constantSigned)
        {
            const std::int64_t value = *source.constantSigned;
            if (isFloatingType(destination))
            {
                const double converted = destination == ValueType::F32 ? runtime::integerToFloating<float>(value)
                                                                       : runtime::integerToFloating<double>(value);
                return emitFloat(converted, destination, expr.range);
            }
            if (isSignedIntegerType(destination))
            {
                if (value < signedIntegerMinimum(destination) || value > signedIntegerMaximum(destination))
                {
                    error(DiagnosticCode::IntegerConversionOutOfRange,
                          expr.range,
                          "constant integer conversion is outside the destination range");
                    return {};
                }
                return emitSignedInteger(value, destination, expr.range);
            }
            if (value < 0 || static_cast<std::uint64_t>(value) > unsignedIntegerMaximum(destination))
            {
                error(DiagnosticCode::IntegerConversionOutOfRange,
                      expr.range,
                      "constant integer conversion is outside the destination range");
                return {};
            }
            return emitUnsignedInteger(static_cast<std::uint64_t>(value), destination, expr.range);
        }
        if (source.constantUnsigned)
        {
            const std::uint64_t value = *source.constantUnsigned;
            if (isFloatingType(destination))
            {
                const double converted = destination == ValueType::F32 ? runtime::integerToFloating<float>(value)
                                                                       : runtime::integerToFloating<double>(value);
                return emitFloat(converted, destination, expr.range);
            }
            if (isSignedIntegerType(destination))
            {
                if (value > static_cast<std::uint64_t>(signedIntegerMaximum(destination)))
                {
                    error(DiagnosticCode::IntegerConversionOutOfRange,
                          expr.range,
                          "constant integer conversion is outside the destination range");
                    return {};
                }
                return emitSignedInteger(static_cast<std::int64_t>(value), destination, expr.range);
            }
            if (value > unsignedIntegerMaximum(destination))
            {
                error(DiagnosticCode::IntegerConversionOutOfRange,
                      expr.range,
                      "constant integer conversion is outside the destination range");
                return {};
            }
            return emitUnsignedInteger(value, destination, expr.range);
        }
        if (source.constantFloat)
        {
            const double value = *source.constantFloat;
            if (isFloatingType(destination))
            {
                const double converted =
                    destination == ValueType::F32 ? static_cast<double>(runtime::narrowFloating(value)) : value;
                return emitFloat(converted, destination, expr.range);
            }

            if (!std::isfinite(value) || std::trunc(value) != value)
            {
                error(DiagnosticCode::FloatingToIntegerRequiresFiniteIntegral,
                      expr.range,
                      "constant floating-to-integer conversion requires a finite integral value");
                return {};
            }
            const bool signedDestination = isSignedIntegerType(destination);
            const double upperExclusive = runtime::integerUpperExclusive(integerBitWidth(destination) -
                                                                         static_cast<std::uint32_t>(signedDestination));
            if (isSignedIntegerType(destination))
            {
                if (value < -upperExclusive || value >= upperExclusive)
                {
                    error(DiagnosticCode::FloatingToIntegerOutOfRange,
                          expr.range,
                          "constant floating-to-integer conversion is outside the destination range");
                    return {};
                }
                return emitSignedInteger(static_cast<std::int64_t>(value), destination, expr.range);
            }

            if (value < 0.0 || value >= upperExclusive)
            {
                error(DiagnosticCode::FloatingToIntegerOutOfRange,
                      expr.range,
                      "constant floating-to-integer conversion is outside the destination range");
                return {};
            }
            return emitUnsignedInteger(runtime::finiteIntegralToUnsigned(value), destination, expr.range);
        }

        const IrRegister result = program_.addRegister(destination);
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = isIntegerType(source.type) && isIntegerType(destination)
                                          ? IrOpcode::ConvertIntegerChecked
                                          : IrOpcode::ConvertNumericChecked,
                            .range = expr.range,
                            .result = result,
                            .first = source.reg,
                        });
        return TypedValue{.reg = result, .type = destination};
    }

    const auto* builtin = findBuiltinMethod<BuiltinScope::Global>(calleeExpr.text);
    if (builtin != nullptr)
    {
        if (arguments.size() != builtin->argumentCount)
        {
            error(DiagnosticCode::ArgumentCountMismatch, expr.range, "assert requires exactly one bool argument");
            return {};
        }
        if (!requireType(arguments.front(), ValueType::Bool, expr.range))
        {
            releaseArgumentBorrows();
            return {};
        }
        program_.append(currentBlock_,
                        IrInstruction{
                            .opcode = builtin->opcode,
                            .range = expr.range,
                            .first = arguments.front().reg,
                        });
        releaseArgumentBorrows();
        return TypedValue{.type = ValueType::Void};
    }

    FunctionSignature* function = resolveFunction(calleeExpr.text, arguments, calleeExpr.range, currentModule_);
    if (function == nullptr)
    {
        releaseArgumentBorrows();
        return {};
    }
    function->used = true;

    if (!convertCallArguments(expr, *function, arguments))
    {
        releaseArgumentBorrows();
        return {};
    }

    const auto result = emitResolvedCall(expr, *function, arguments);
    releaseArgumentBorrows();
    return result;
}

bool SemanticAnalyzer::convertCallArguments(const Expr& call,
                                            const FunctionSignature& function,
                                            std::span<TypedValue> arguments)
{
    auto id = call.firstArgument;
    for (std::size_t index = 0; index < arguments.size(); ++index)
    {
        const Argument& source = ast_.argument(id);
        convertImplicitInPlace(arguments[index],
                               function.parameters[index].type,
                               source.range,
                               function.parameters[index].enumType,
                               function.parameters[index].structType,
                               function.parameters[index].arrayType,
                               function.parameters[index].containerType,
                               function.parameters[index].referenceType);
        if (arguments[index].type == ValueType::Invalid)
        {
            return false;
        }
        id = source.next;
    }
    return true;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::emitI32(std::int32_t value, SourceRange range, IrEnumId enumType)
{
    TypedValue result = emitSignedInteger(value, ValueType::I32, range, enumType);
    result.constantI32 = value;
    return result;
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::emitSignedInteger(std::int64_t value, ValueType type, SourceRange range, IrEnumId enumType)
{
    const IrRegister result = program_.addRegister(
        type, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, kInvalidIrReferenceId, enumType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::LoadI32,
                        .range = range,
                        .result = result,
                        .immediate = value,
                    });
    return TypedValue{
        .reg = result,
        .type = type,
        .enumType = enumType,
        .constantSigned = value,
    };
}

SemanticAnalyzer::TypedValue
SemanticAnalyzer::emitUnsignedInteger(std::uint64_t value, ValueType type, SourceRange range, IrEnumId enumType)
{
    const IrRegister result = program_.addRegister(
        type, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, kInvalidIrReferenceId, enumType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::LoadI32,
                        .range = range,
                        .result = result,
                        .unsignedImmediate = value,
                    });
    return TypedValue{
        .reg = result,
        .type = type,
        .enumType = enumType,
        .constantUnsigned = value,
    };
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::emitFloat(double value, ValueType type, SourceRange range)
{
    const IrRegister result = program_.addRegister(type);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::LoadFloat,
                        .range = range,
                        .result = result,
                        .floatImmediate = value,
                    });
    return TypedValue{.reg = result, .type = type, .constantFloat = value};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::emitChar(std::uint32_t value, SourceRange range)
{
    const IrRegister result = program_.addRegister(ValueType::Char);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::LoadChar,
                        .range = range,
                        .result = result,
                        .unsignedImmediate = value,
                    });
    return TypedValue{
        .reg = result,
        .type = ValueType::Char,
        .constantChar = value,
    };
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::emitString(std::string value, SourceRange range)
{
    return TypedValue{
        .reg = emitStringRegister(value, range),
        .type = ValueType::String,
        .constantString = std::move(value),
    };
}

IrRegister SemanticAnalyzer::emitStringRegister(std::string_view value, SourceRange range)
{
    const IrRegister result = program_.addRegister(ValueType::String);
    loadStringConstant(result, value, range);
    return result;
}

void SemanticAnalyzer::loadStringConstant(IrRegister destination, std::string_view value, SourceRange range)
{
    const IrStringId constant = program_.addStringConstant(value);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::LoadString,
                        .range = range,
                        .result = destination,
                        .stringConstant = constant,
                    });
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::emitBool(bool value, SourceRange range)
{
    const IrRegister result = program_.addRegister(ValueType::Bool);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::LoadBool,
                        .range = range,
                        .result = result,
                        .immediate = value ? 1 : 0,
                    });
    return TypedValue{.reg = result, .type = ValueType::Bool, .constantBool = value};
}

void SemanticAnalyzer::emitJump(IrBlockId target, SourceRange range)
{
    program_.markReachable(target);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::Jump,
                        .range = range,
                        .target = target,
                    });
}

void SemanticAnalyzer::emitJumpIfFalse(IrRegister condition, IrBlockId target, SourceRange range)
{
    program_.markReachable(target);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::JumpIfFalse,
                        .range = range,
                        .first = condition,
                        .target = target,
                    });
}

void SemanticAnalyzer::beginScope(SourceRange range)
{
    collectValueLifetimes();
    if (lifetimeScopes_.empty())
    {
        firstLifetimeRegister_ = static_cast<IrRegister>(program_.registerCount());
        nextLifetimeInstruction_ = static_cast<IrInstructionId>(program_.instructionCount());
        valueLifetimes_.clear();
        lifetimeLinks_.clear();
        pendingCallReferences_.clear();
    }
    scopeStarts_.push_back(symbols_.size());
    lifetimeScopes_.push_back({.range = range});
}

void SemanticAnalyzer::endScope()
{
    const std::size_t start = scopeStarts_.back();
    if (currentBlockReachable() && !currentBlockTerminated())
    {
        emitScopeExit(scopeStarts_.size() - 1, lifetimeScopes_.back().range);
    }
    collectValueLifetimes();
    for (std::size_t index = symbols_.size(); index > start; --index)
    {
        releaseSymbolBorrow(symbols_[index - 1]);
    }
    for (std::size_t index = start; index < symbols_.size(); ++index)
    {
        if (!symbols_[index].used)
        {
            diagnostics_.warning(
                symbols_[index].parameter ? DiagnosticCode::UnusedParameter : DiagnosticCode::UnusedLocalVariable,
                symbols_[index].declarationRange,
                std::string(symbols_[index].parameter ? "unused parameter '" : "unused local variable '") +
                    std::string(symbols_[index].name) + "'");
        }
    }
    if (start == 0)
    {
        symbolIndex_.reset();
    }
    else if (symbolIndex_)
    {
        auto& names = symbolIndex_->names;
        while (names.size() > start)
        {
            names.erase(symbols_[names.size() - 1].name);
        }
    }
    symbols_.resize(start);
    scopeStarts_.pop_back();
    const auto scope = lifetimeScopes_.size() - 1;
    for (auto index = lifetimeScopes_.back().last; index != std::numeric_limits<std::size_t>::max();
         index = lifetimeLinks_[index].previous)
    {
        auto& value = valueLifetimes_[lifetimeLinks_[index].reg - firstLifetimeRegister_];
        if (value.scope == scope)
        {
            value.retired = true;
        }
    }
    lifetimeScopes_.pop_back();
}

bool SemanticAnalyzer::needsValueLifetimeEnd(IrRegister reg) const
{
    switch (program_.registerType(reg))
    {
    case ValueType::String:
    case ValueType::StringBytesView:
    case ValueType::StringCodepointsView:
    case ValueType::StringGraphemesView:
    case ValueType::Struct:
    case ValueType::FixedArray:
    case ValueType::DynamicArray:
    case ValueType::Container:
    case ValueType::Reference:
        return true;
    case ValueType::Invalid:
    case ValueType::Void:
    case ValueType::ContainerCursor:
        return false;
    default:
        return valueLifetimes_[reg - firstLifetimeRegister_].addressTaken;
    }
}

void SemanticAnalyzer::linkValueLifetime(IrRegister reg, std::size_t scope, bool oldest)
{
    auto& lifetime = lifetimeScopes_[scope];
    const auto index = lifetimeLinks_.size();
    const auto previous = oldest ? std::numeric_limits<std::size_t>::max() : lifetime.last;
    lifetimeLinks_.push_back({reg, previous});
    if (lifetime.first == std::numeric_limits<std::size_t>::max())
    {
        lifetime.first = lifetime.last = index;
    }
    else if (oldest)
    {
        lifetimeLinks_[lifetime.first].previous = index;
        lifetime.first = index;
    }
    else
    {
        lifetime.last = index;
    }
}

void SemanticAnalyzer::collectValueLifetimes()
{
    if (lifetimeScopes_.empty())
    {
        return;
    }
    const auto registerCount = program_.registerCount();
    while (firstLifetimeRegister_ + valueLifetimes_.size() < registerCount)
    {
        const auto reg = static_cast<IrRegister>(firstLifetimeRegister_ + valueLifetimes_.size());
        const auto scope = lifetimeScopes_.size() - 1;
        valueLifetimes_.push_back({.scope = scope});
        if (program_.registerType(reg) == ValueType::Reference)
        {
            pendingCallReferences_.push_back(reg);
        }
        if (needsValueLifetimeEnd(reg))
        {
            linkValueLifetime(reg, scope);
        }
    }
    // Include registers allocated by the separate borrow/concurrency lowerers.
    // Each new register and instruction is visited once, not once per ancestor.
    const auto instructions = program_.instructions();
    while (nextLifetimeInstruction_ < instructions.size())
    {
        const auto& instruction = instructions[nextLifetimeInstruction_++];
        if (instruction.opcode != IrOpcode::MakeReference || instruction.first < firstLifetimeRegister_ ||
            instruction.first - firstLifetimeRegister_ >= valueLifetimes_.size())
        {
            continue;
        }
        auto& value = valueLifetimes_[instruction.first - firstLifetimeRegister_];
        if (!needsValueLifetimeEnd(instruction.first) && value.scope < lifetimeScopes_.size())
        {
            value.addressTaken = true;
            // Scalar roots are discovered after their first reference's link.
            // They have no owned cleanup; end them after all references in the
            // same scope without rescanning or sorting its lifetime links.
            linkValueLifetime(instruction.first, value.scope, true);
        }
    }
}

void SemanticAnalyzer::retainValueLifetime(IrRegister reg)
{
    if (reg == kInvalidIrRegister || lifetimeScopes_.empty())
    {
        return;
    }
    collectValueLifetimes();
    auto& value = valueLifetimes_[reg - firstLifetimeRegister_];
    const auto scope = lifetimeScopes_.size() - 1;
    if (value.scope != scope)
    {
        // Iteration output slots are allocated in the condition but belong to
        // the body. Old links remain intact and are skipped by their scope ID.
        value.scope = scope;
        if (needsValueLifetimeEnd(reg))
        {
            linkValueLifetime(reg, scope);
        }
    }
    value.retained = true;
}

void SemanticAnalyzer::endCallReferences(IrRegister first, SourceRange range)
{
    // A call can only create temporary references in newly allocated registers.
    // Scope transitions collect other pending lifetime information independently.
    if (first == program_.registerCount() || lifetimeScopes_.empty() || !currentBlockReachable() ||
        currentBlockTerminated())
    {
        return;
    }
    collectValueLifetimes();
    // Call-created locators end with the call, not its containing statement.
    // Pop each reference once; nested calls never rescan scalar registers or
    // consume an enclosing call's earlier arguments and named lexical loans.
    while (!pendingCallReferences_.empty() && pendingCallReferences_.back() >= first)
    {
        const auto reg = pendingCallReferences_.back();
        pendingCallReferences_.pop_back();
        auto& value = valueLifetimes_[reg - firstLifetimeRegister_];
        if (!value.retained && !value.retired)
        {
            program_.append(currentBlock_,
                            IrInstruction{.opcode = IrOpcode::EndValueLifetime, .range = range, .first = reg});
            value.retired = true;
        }
    }
}

void SemanticAnalyzer::endTemporaryValues(IrRegister first,
                                          SourceRange range,
                                          IrRegister protectedResult,
                                          IrRegister last)
{
    if (lifetimeScopes_.empty() || !currentBlockReachable() || currentBlockTerminated())
    {
        return;
    }
    collectValueLifetimes();
    const auto end = last == kInvalidIrRegister ? static_cast<IrRegister>(program_.registerCount()) : last;
    bool retainedReference = false;
    for (auto reg = first; reg < end; ++reg)
    {
        retainedReference |= program_.registerType(reg) == ValueType::Reference &&
                             valueLifetimes_[reg - firstLifetimeRegister_].retained;
    }
    for (auto index = end; index > first; --index)
    {
        const auto reg = static_cast<IrRegister>(index - 1);
        auto& value = valueLifetimes_[reg - firstLifetimeRegister_];
        // A named projected reference may use the initializer's locator chain.
        // Keep that chain until the reference binding's lexical scope ends.
        if (value.retained || value.retired || reg == protectedResult ||
            (retainedReference && program_.registerType(reg) == ValueType::Reference))
        {
            continue;
        }
        if (needsValueLifetimeEnd(reg))
        {
            program_.append(currentBlock_,
                            IrInstruction{.opcode = IrOpcode::EndValueLifetime, .range = range, .first = reg});
        }
        value.retired = true;
    }
}

void SemanticAnalyzer::captureUniqueTransfer(TypedValue& value, SourceRange range)
{
    if (!containsUniqueHost({.type = value.type,
                             .enumType = value.enumType,
                             .structType = value.structType,
                             .arrayType = value.arrayType,
                             .containerType = value.containerType,
                             .referenceType = value.referenceType}))
    {
        return;
    }
    // Validate and capture the ownership transfer before ending any origin.
    // A borrowed unique value must be rejected as a transfer, not mistaken for
    // an already ended value after its reference or aggregate is unwound.
    const auto result = program_.addRegister(
        value.type, value.structType, value.arrayType, value.containerType, value.referenceType, value.enumType);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::Move, .range = range, .result = result, .first = value.reg});
    value.reg = result;
}

void SemanticAnalyzer::emitScopeExit(std::size_t retainedScopes, SourceRange range, IrRegister protectedResult)
{
    collectValueLifetimes();
    for (auto depth = lifetimeScopes_.size(); depth > retainedScopes; --depth)
    {
        const auto scope = depth - 1;
        const auto symbolEnd = depth == scopeStarts_.size() ? symbols_.size() : scopeStarts_[depth];
        for (auto index = symbolEnd; index > scopeStarts_[scope]; --index)
        {
            const auto& symbol = symbols_[index - 1];
            if (symbol.operation != kInvalidIrOperationId)
            {
                program_.append(currentBlock_,
                                IrInstruction{.opcode = IrOpcode::OperationScopeEnd,
                                              .range = symbol.declarationRange,
                                              .operation = symbol.operation});
            }
        }
        for (auto index = lifetimeScopes_[scope].last; index != std::numeric_limits<std::size_t>::max();
             index = lifetimeLinks_[index].previous)
        {
            const auto reg = lifetimeLinks_[index].reg;
            const auto& value = valueLifetimes_[reg - firstLifetimeRegister_];
            if (value.scope == scope && !value.retired && reg != protectedResult)
            {
                program_.append(currentBlock_,
                                IrInstruction{.opcode = IrOpcode::EndValueLifetime, .range = range, .first = reg});
            }
        }
    }
}

bool SemanticAnalyzer::checkDirectRead(Symbol& symbol, SourceRange range)
{
    if (!symbol.mutableBorrow)
    {
        return true;
    }
    error(DiagnosticCode::AccessDuringMutableBorrow,
          range,
          "cannot directly access '" + std::string(symbol.name) +
              "' while its mutable borrow is active for the lexical scope");
    return false;
}

bool SemanticAnalyzer::checkDirectRead(GlobalSymbol& global, SourceRange range)
{
    if (!global.mutableBorrow)
    {
        return true;
    }
    error(DiagnosticCode::AccessDuringMutableBorrow,
          range,
          "cannot directly access '" + std::string(global.name) +
              "' while its mutable borrow is active for the lexical scope");
    return false;
}

bool SemanticAnalyzer::checkDirectMutation(Symbol& symbol, SourceRange range)
{
    if (!symbol.mutableBorrow && symbol.readOnlyBorrowCount == 0)
    {
        return true;
    }
    error(DiagnosticCode::MutationDuringBorrow,
          range,
          "cannot mutate '" + std::string(symbol.name) + "' while a borrow is active for the lexical scope");
    return false;
}

bool SemanticAnalyzer::checkDirectMutation(GlobalSymbol& global, SourceRange range)
{
    if (!global.mutableBorrow && global.readOnlyBorrowCount == 0)
    {
        return true;
    }
    error(DiagnosticCode::MutationDuringBorrow,
          range,
          "cannot mutate '" + std::string(global.name) + "' while a borrow is active for the lexical scope");
    return false;
}

bool SemanticAnalyzer::containsUniqueHost(IrTypeMetadata type) const noexcept
{
    if (!hostOwnership_.hasUnique())
    {
        return false;
    }
    switch (type.type)
    {
    case ValueType::Struct:
        return hostOwnership_.containsUnique(type);
    case ValueType::FixedArray:
    case ValueType::DynamicArray:
        return type.arrayType < program_.arrayTypeCount() &&
               containsUniqueHost(program_.arrayType(type.arrayType).element);
    case ValueType::Container:
        return type.containerType < program_.containerTypeCount() &&
               containsUniqueHost(program_.containerType(type.containerType).value);
    default:
        return false;
    }
}

IrRegister SemanticAnalyzer::emitStorageReference(Symbol* symbol, GlobalSymbol* global, SourceRange range)
{
    if (symbol != nullptr && symbol->type == ValueType::Reference)
    {
        return symbol->reg;
    }
    const IrTypeMetadata type{.type = symbol != nullptr ? symbol->type : global->type,
                              .enumType = symbol != nullptr ? symbol->enumType : global->enumType,
                              .structType = symbol != nullptr ? symbol->structType : global->structType,
                              .arrayType = symbol != nullptr ? symbol->arrayType : global->arrayType,
                              .containerType = symbol != nullptr ? symbol->containerType : global->containerType};
    const auto referenceType = program_.addReferenceType(type, false);
    const auto result = program_.addRegister(
        ValueType::Reference, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, referenceType);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::MakeReference,
                                  .referenceRole = ReferenceRole::Locator,
                                  .range = range,
                                  .result = result,
                                  .first = symbol != nullptr ? symbol->reg : kInvalidIrRegister,
                                  .referenceType = referenceType,
                                  .global = global != nullptr ? global->irGlobal : kInvalidIrGlobalId});
    return result;
}

IrRegister
SemanticAnalyzer::emitFieldReference(IrRegister parent, IrStructId type, std::uint32_t field, SourceRange range)
{
    const auto& structure = program_.structType(type);
    const auto referenceType =
        program_.addReferenceType(program_.structFieldType(structure.fieldOffset + field), false);
    const auto result = program_.addRegister(
        ValueType::Reference, kInvalidIrStructId, kInvalidIrArrayId, kInvalidIrContainerId, referenceType);
    program_.append(currentBlock_,
                    IrInstruction{.opcode = IrOpcode::ReferenceStructField,
                                  .referenceRole = ReferenceRole::Locator,
                                  .range = range,
                                  .result = result,
                                  .first = parent,
                                  .structType = type,
                                  .referenceType = referenceType,
                                  .fieldIndex = field});
    return result;
}

SemanticAnalyzer::Symbol* SemanticAnalyzer::findSymbol(std::string_view name, const SourceRange* use)
{
    constexpr std::size_t kIndexedSymbolCount = 64;
    Symbol* symbol = nullptr;
    if (symbols_.size() >= kIndexedSymbolCount)
    {
        if (!symbolIndex_)
        {
            symbolIndex_.emplace().names.reserve(symbols_.size());
        }
        // Successful declarations have unique visible names. IDs survive vector relocation.
        auto& names = symbolIndex_->names;
        for (auto i = names.size(); i < symbols_.size(); ++i)
        {
            names.emplace(symbols_[i].name, i);
        }
        const auto found = names.find(name);
        if (found != names.end())
        {
            symbol = &symbols_[found->second];
        }
    }
    else
    {
        for (auto it = symbols_.rbegin(); it != symbols_.rend(); ++it)
        {
            if (it->name == name)
            {
                symbol = &*it;
                break;
            }
        }
    }
    if (symbol && editorIndex_ && use)
    {
        editorIndex_->use(*use, symbol->declarationRange);
    }
    return symbol;
}

SemanticAnalyzer::GlobalSymbol* SemanticAnalyzer::findGlobal(std::string_view name, const SourceRange* use)
{
    return findGlobal(currentModule_, name, false, use);
}

SemanticAnalyzer::GlobalSymbol*
SemanticAnalyzer::findGlobal(ModuleId module, std::string_view name, bool externalOnly, const SourceRange* use)
{
    for (GlobalSymbol& global : globals_)
    {
        if (global.module == module && global.name == name && (!externalOnly || global.isGlobal))
        {
            if (editorIndex_ && use)
            {
                editorIndex_->namedUse(*use, name, global.nameRange);
            }
            return &global;
        }
    }
    return nullptr;
}

SemanticAnalyzer::EnumSymbol* SemanticAnalyzer::findEnum(std::string_view name, const SourceRange* use)
{
    for (EnumSymbol& enumType : enums_)
    {
        if (enumType.module == currentModule_ && enumType.name == name)
        {
            if (editorIndex_ && use)
            {
                editorIndex_->namedUse(*use, name, enumType.nameRange);
            }
            return &enumType;
        }
    }
    return nullptr;
}

SemanticAnalyzer::EnumSymbol*
SemanticAnalyzer::findEnum(ModuleId module, std::string_view name, bool externalOnly, const SourceRange* use)
{
    for (EnumSymbol& enumType : enums_)
    {
        if (enumType.module == module && enumType.name == name && (!externalOnly || enumType.isGlobal))
        {
            if (editorIndex_ && use)
            {
                editorIndex_->namedUse(*use, name, enumType.nameRange);
            }
            return &enumType;
        }
    }
    return nullptr;
}

const SemanticAnalyzer::EnumSymbol* SemanticAnalyzer::findEnum(std::string_view name) const
{
    for (const EnumSymbol& enumType : enums_)
    {
        if (enumType.module == currentModule_ && enumType.name == name)
        {
            return &enumType;
        }
    }
    return nullptr;
}

SemanticAnalyzer::StructSymbol* SemanticAnalyzer::findStruct(std::string_view name, const SourceRange* use)
{
    for (StructSymbol& structure : structs_)
    {
        if (structure.module == currentModule_ && structure.name == name)
        {
            if (editorIndex_ && use)
            {
                editorIndex_->namedUse(*use, name, structure.nameRange);
            }
            return &structure;
        }
    }
    return nullptr;
}

SemanticAnalyzer::StructSymbol*
SemanticAnalyzer::findStruct(ModuleId module, std::string_view name, const SourceRange* use)
{
    for (StructSymbol& structure : structs_)
    {
        if (structure.module == module && structure.name == name && (module == currentModule_ || structure.isGlobal))
        {
            if (editorIndex_ && use)
            {
                editorIndex_->namedUse(*use, name, structure.nameRange);
            }
            return &structure;
        }
    }
    return nullptr;
}

const SemanticAnalyzer::StructSymbol* SemanticAnalyzer::findStruct(std::string_view name) const
{
    for (const StructSymbol& structure : structs_)
    {
        if (structure.module == currentModule_ && structure.name == name)
        {
            return &structure;
        }
    }
    return nullptr;
}

ModuleId SemanticAnalyzer::findIncludedModule(std::string_view accessName, const SourceRange* use) const
{
    for (const IncludeDecl& include : ast_.includes())
    {
        if (include.module == currentModule_ && include.finalName == accessName)
        {
            if (editorIndex_ && use)
            {
                SourceRange name;
                for (auto component = include.firstComponent; component != kInvalidModulePathComponentId;)
                {
                    if (stop_.stop_requested())
                    {
                        return include.resolvedModule;
                    }
                    const auto& value = ast_.modulePathComponent(component);
                    name = value.range;
                    component = value.next;
                }
                editorIndex_->namedUse(*use, accessName, name);
            }
            return include.resolvedModule;
        }
    }
    return kInvalidModuleId;
}

const SemanticAnalyzer::EnumSymbol* SemanticAnalyzer::findEnum(const TypeSyntax& type) const
{
    const auto module = type.moduleAccess.empty() ? currentModule_ : findIncludedModule(type.moduleAccess);
    if (module == kInvalidModuleId)
    {
        if (!type.moduleAccess.empty() && libraryScopeAvailable(type.moduleAccess))
        {
            for (const auto& enumeration : enums_)
            {
                const auto dot = enumeration.name.find('.');
                if (enumeration.libraryKind != runtime::LibraryEnumKind::None && dot != std::string_view::npos &&
                    enumeration.name.substr(0, dot) == type.moduleAccess &&
                    enumeration.name.substr(dot + 1) == type.name)
                {
                    return &enumeration;
                }
            }
        }
        return nullptr;
    }
    for (const auto& enumeration : enums_)
    {
        if (enumeration.module == module && (type.moduleAccess.empty() || enumeration.isGlobal) &&
            enumeration.name == type.name)
        {
            if (editorIndex_)
            {
                editorIndex_->namedUse(type.range, type.name, enumeration.nameRange);
            }
            return &enumeration;
        }
    }
    return nullptr;
}

const SemanticAnalyzer::StructSymbol* SemanticAnalyzer::findStruct(const TypeSyntax& type) const
{
    const auto module = type.moduleAccess.empty() ? currentModule_ : findIncludedModule(type.moduleAccess);
    if (module == kInvalidModuleId)
    {
        if (!type.moduleAccess.empty() && libraryScopeAvailable(type.moduleAccess))
        {
            for (const auto& structure : structs_)
            {
                const auto dot = structure.name.find('.');
                if (structure.libraryKind != runtime::LibraryStructKind::None && dot != std::string_view::npos &&
                    structure.name.substr(0, dot) == type.moduleAccess && structure.name.substr(dot + 1) == type.name)
                {
                    return &structure;
                }
            }
        }
        return nullptr;
    }
    for (const auto& structure : structs_)
    {
        if (structure.module == module && (type.moduleAccess.empty() || structure.isGlobal) &&
            structure.name == type.name)
        {
            if (editorIndex_)
            {
                editorIndex_->namedUse(type.range, type.name, structure.nameRange);
            }
            return &structure;
        }
    }
    return nullptr;
}

SemanticAnalyzer::Symbol* SemanticAnalyzer::declareSymbol(std::string_view name,
                                                          SourceRange range,
                                                          ValueType type,
                                                          IrRegister reg,
                                                          bool parameter,
                                                          IrEnumId enumType,
                                                          IrStructId structType,
                                                          IrArrayId arrayType,
                                                          IrContainerId containerType,
                                                          IrReferenceId referenceType)
{
    if (findSymbol(name) != nullptr || findGlobal(name) != nullptr || findIncludedModule(name) != kInvalidModuleId ||
        findNativeAlias(name) != nullptr)
    {
        error(DiagnosticCode::IllegalShadowing,
              range,
              "local declaration shadows a still-visible identifier '" + std::string(name) + "'");
        return nullptr;
    }
    retainValueLifetime(reg);
    symbols_.push_back(Symbol{
        .name = name,
        .declarationRange = range,
        .type = type,
        .enumType = enumType,
        .structType = structType,
        .arrayType = arrayType,
        .containerType = containerType,
        .referenceType = referenceType,
        .reg = reg,
        .parameter = parameter,
    });
    if (editorIndex_ && name != "self" && name != "_")
    {
        editorIndex_->declare(range,
                              {.type = type,
                               .enumType = enumType,
                               .structType = structType,
                               .arrayType = arrayType,
                               .containerType = containerType,
                               .referenceType = referenceType},
                              parameter,
                              EditorBindingKind::Local,
                              std::numeric_limits<std::uint32_t>::max(),
                              currentModule_);
    }
    if (reg != kInvalidIrRegister)
    {
        program_.addDebugVariable(reg,
                                  name,
                                  range,
                                  IrTypeMetadata{
                                      .type = type,
                                      .enumType = enumType,
                                      .structType = structType,
                                      .arrayType = arrayType,
                                      .containerType = containerType,
                                      .referenceType = referenceType,
                                  },
                                  parameter);
    }
    return &symbols_.back();
}

SemanticAnalyzer::FunctionSignature* SemanticAnalyzer::resolveFunction(std::string_view name,
                                                                       const std::vector<TypedValue>& arguments,
                                                                       SourceRange range,
                                                                       ModuleId module,
                                                                       bool externalOnly)
{
    FunctionSignature* match = nullptr;
    std::uint32_t bestCost = std::numeric_limits<std::uint32_t>::max();
    for (FunctionSignature& function : functions_)
    {
        if (function.module != module || (externalOnly && !function.isGlobal) ||
            function.ownerStruct != kInvalidIrStructId || function.name != name ||
            function.parameters.size() != arguments.size())
        {
            continue;
        }

        bool compatible = true;
        std::uint32_t cost = 0;
        for (std::size_t index = 0; index < arguments.size(); ++index)
        {
            const ValueType source = arguments[index].type;
            const ValueType destination = function.parameters[index].type;
            const IrEnumId sourceEnum = arguments[index].enumType;
            const IrEnumId destinationEnum = function.parameters[index].enumType;
            const IrStructId sourceStruct = arguments[index].structType;
            const IrStructId destinationStruct = function.parameters[index].structType;
            const IrArrayId sourceArray = arguments[index].arrayType;
            const IrArrayId destinationArray = function.parameters[index].arrayType;
            const IrContainerId sourceMap = arguments[index].containerType;
            const IrContainerId destinationMap = function.parameters[index].containerType;
            const IrReferenceId sourceReference = arguments[index].referenceType;
            const IrReferenceId destinationReference = function.parameters[index].referenceType;
            if (sourceEnum != destinationEnum || sourceStruct != destinationStruct || sourceArray != destinationArray ||
                sourceMap != destinationMap || sourceReference != destinationReference)
            {
                compatible = false;
                break;
            }
            if (source == destination)
            {
                continue;
            }
            const bool integerWidening = ((isSignedIntegerType(source) && isSignedIntegerType(destination)) ||
                                          (isUnsignedIntegerType(source) && isUnsignedIntegerType(destination))) &&
                                         integerBitWidth(source) < integerBitWidth(destination);
            const bool floatingWidening = source == ValueType::F32 && destination == ValueType::F64;
            if (!integerWidening && !floatingWidening)
            {
                compatible = false;
                break;
            }
            cost += floatingWidening ? 32U : integerBitWidth(destination) - integerBitWidth(source);
        }
        if (!compatible)
        {
            continue;
        }

        if (cost < bestCost)
        {
            match = &function;
            bestCost = cost;
        }
        else if (cost == bestCost)
        {
            error(DiagnosticCode::AmbiguousOverload,
                  range,
                  "ambiguous call to overloaded function '" + std::string(name) + "'");
            return nullptr;
        }
    }

    if (match == nullptr)
    {
        error(
            DiagnosticCode::NoMatchingOverload, range, "no matching function overload for '" + std::string(name) + "'");
    }
    return match;
}

SemanticAnalyzer::FunctionSignature* SemanticAnalyzer::resolveMethod(IrStructId ownerStruct,
                                                                     std::string_view name,
                                                                     bool staticCall,
                                                                     const std::vector<TypedValue>& arguments,
                                                                     SourceRange range)
{
    FunctionSignature* match = nullptr;
    std::uint32_t bestCost = std::numeric_limits<std::uint32_t>::max();
    const ModuleId ownerModule = ownerStruct < structs_.size() ? structs_[ownerStruct].module : kInvalidModuleId;
    const bool externalOnly = ownerModule != currentModule_;
    for (FunctionSignature& function : functions_)
    {
        if (function.ownerStruct != ownerStruct || function.module != ownerModule ||
            (externalOnly && !function.isGlobal) || function.name != name || function.isStaticMethod != staticCall ||
            function.parameters.size() != arguments.size())
        {
            continue;
        }

        bool compatible = true;
        std::uint32_t cost = 0;
        for (std::size_t index = 0; index < arguments.size(); ++index)
        {
            const ValueType source = arguments[index].type;
            const ValueType destination = function.parameters[index].type;
            if (arguments[index].enumType != function.parameters[index].enumType ||
                arguments[index].structType != function.parameters[index].structType ||
                arguments[index].arrayType != function.parameters[index].arrayType ||
                arguments[index].containerType != function.parameters[index].containerType ||
                arguments[index].referenceType != function.parameters[index].referenceType)
            {
                compatible = false;
                break;
            }
            if (source == destination)
            {
                continue;
            }
            const bool integerWidening = ((isSignedIntegerType(source) && isSignedIntegerType(destination)) ||
                                          (isUnsignedIntegerType(source) && isUnsignedIntegerType(destination))) &&
                                         integerBitWidth(source) < integerBitWidth(destination);
            const bool floatingWidening = source == ValueType::F32 && destination == ValueType::F64;
            if (!integerWidening && !floatingWidening)
            {
                compatible = false;
                break;
            }
            cost += floatingWidening ? 32U : integerBitWidth(destination) - integerBitWidth(source);
        }
        if (!compatible)
        {
            continue;
        }

        if (cost < bestCost)
        {
            match = &function;
            bestCost = cost;
        }
        else if (cost == bestCost)
        {
            error(DiagnosticCode::AmbiguousOverload,
                  range,
                  "ambiguous call to overloaded method '" + std::string(name) + "'");
            return nullptr;
        }
    }

    if (match == nullptr)
    {
        error(DiagnosticCode::NoMatchingOverload, range, "no matching method overload for '" + std::string(name) + "'");
    }
    return match;
}

ValueType SemanticAnalyzer::typeFromSyntax(TypeSyntaxId typeId) const noexcept
{
    if (typeId == kInvalidTypeSyntaxId)
    {
        return ValueType::Invalid;
    }
    const TypeSyntax& type = ast_.type(typeId);
    switch (type.kind)
    {
    case TypeSyntaxKind::Void:
        return ValueType::Void;
    case TypeSyntaxKind::FixedArray:
        return ValueType::FixedArray;
    case TypeSyntaxKind::DynamicArray:
        return ValueType::DynamicArray;
    case TypeSyntaxKind::Map:
    case TypeSyntaxKind::Container:
        return ValueType::Container;
    case TypeSyntaxKind::Ref:
        return ValueType::Reference;
    case TypeSyntaxKind::Named:
    {
        const EnumSymbol* enumType = findEnum(type);
        if (enumType != nullptr)
        {
            return enumType->underlyingType;
        }
        return findStruct(type) == nullptr ? ValueType::Invalid : ValueType::Struct;
    }
    case TypeSyntaxKind::Primitive:
        break;
    default:
        return ValueType::Invalid;
    }
    switch (type.primitive)
    {
    case TokenKind::KwBool:
        return ValueType::Bool;
    case TokenKind::KwI8:
        return ValueType::I8;
    case TokenKind::KwI16:
        return ValueType::I16;
    case TokenKind::KwI32:
        return ValueType::I32;
    case TokenKind::KwI64:
        return ValueType::I64;
    case TokenKind::KwU8:
        return ValueType::U8;
    case TokenKind::KwU16:
        return ValueType::U16;
    case TokenKind::KwU32:
        return ValueType::U32;
    case TokenKind::KwU64:
        return ValueType::U64;
    case TokenKind::KwF32:
        return ValueType::F32;
    case TokenKind::KwF64:
        return ValueType::F64;
    case TokenKind::KwChar:
        return ValueType::Char;
    case TokenKind::KwString:
        return ValueType::String;
    case TokenKind::KwVoid:
        return ValueType::Void;
    default:
        return ValueType::Invalid;
    }
}

IrEnumId SemanticAnalyzer::enumFromSyntax(TypeSyntaxId typeId) const noexcept
{
    if (typeId == kInvalidTypeSyntaxId)
    {
        return kInvalidIrEnumId;
    }
    const TypeSyntax& syntax = ast_.type(typeId);
    if (syntax.kind != TypeSyntaxKind::Named)
    {
        return kInvalidIrEnumId;
    }
    const EnumSymbol* enumType = findEnum(syntax);
    return enumType == nullptr ? kInvalidIrEnumId : enumType->irEnum;
}

IrStructId SemanticAnalyzer::structFromSyntax(TypeSyntaxId typeId) const noexcept
{
    if (typeId == kInvalidTypeSyntaxId)
    {
        return kInvalidIrStructId;
    }
    const TypeSyntax& syntax = ast_.type(typeId);
    if (syntax.kind != TypeSyntaxKind::Named)
    {
        return kInvalidIrStructId;
    }
    const StructSymbol* structure = findStruct(syntax);
    return structure == nullptr ? kInvalidIrStructId : structure->irStruct;
}

std::optional<SemanticAnalyzer::ConstantIntegerValue> SemanticAnalyzer::evaluateArrayLengthConstant(ExprId expression)
{
    if (expression == kInvalidExprId)
    {
        return std::nullopt;
    }
    const std::size_t frameBase = arrayLengthFrames_.size();
    ExprId next = expression;
    std::optional<ConstantIntegerValue> value;
    while (true)
    {
        while (constantOperandCount(ast_.expr(next), ast_, false) != 0)
        {
            const Expr& expr = ast_.expr(next);
            arrayLengthFrames_.push_back(ConstantFrame<ConstantIntegerValue>{.expression = &expr});
            next = expr.first;
        }
        value = evaluateArrayLengthConstantValue(ast_.expr(next));
        while (arrayLengthFrames_.size() != frameBase)
        {
            const auto frame = arrayLengthFrames_.back();
            if (frame.expression->kind == ExprKind::Unary)
            {
                arrayLengthFrames_.pop_back();
                value = evaluateArrayLengthConstantValue(*frame.expression, value);
                continue;
            }
            if (!frame.awaitingRight)
            {
                arrayLengthFrames_.back().left = value;
                arrayLengthFrames_.back().awaitingRight = true;
                next = frame.expression->second;
                break;
            }
            arrayLengthFrames_.pop_back();
            value = evaluateArrayLengthConstantValue(*frame.expression, frame.left, value);
        }
        if (arrayLengthFrames_.size() == frameBase)
        {
            return value;
        }
    }
}

std::optional<SemanticAnalyzer::ConstantIntegerValue> SemanticAnalyzer::evaluateArrayLengthConstantValue(
    const Expr& expr, std::optional<ConstantIntegerValue> leftOperand, std::optional<ConstantIntegerValue> rightOperand)
{
    if (expr.kind == ExprKind::IntegerLiteral)
    {
        const auto magnitude = parseIntegerMagnitude(expr.text);
        if (!magnitude)
        {
            error(
                DiagnosticCode::InvalidIntegerLiteral, expr.range, "integer literal magnitude is invalid or too large");
            return std::nullopt;
        }
        if (*magnitude > static_cast<std::uint64_t>(signedIntegerMaximum(ValueType::I32)))
        {
            error(DiagnosticCode::IntegerLiteralOutOfRange, expr.range, "integer literal is outside the range of i32");
            return std::nullopt;
        }
        return ConstantIntegerValue{
            .type = ValueType::I32,
            .signedValue = static_cast<std::int64_t>(*magnitude),
        };
    }

    if (expr.kind == ExprKind::Unary)
    {
        if (expr.operation != TokenKind::Plus && expr.operation != TokenKind::Minus &&
            expr.operation != TokenKind::Tilde)
        {
            error(DiagnosticCode::InvalidFixedArrayLength,
                  expr.range,
                  "fixed array length uses an unsupported integer operator");
            return std::nullopt;
        }

        if (expr.operation == TokenKind::Minus && ast_.expr(expr.first).kind == ExprKind::IntegerLiteral)
        {
            const auto magnitude = parseIntegerMagnitude(ast_.expr(expr.first).text);
            const std::uint64_t minimumMagnitude =
                static_cast<std::uint64_t>(signedIntegerMaximum(ValueType::I32)) + 1U;
            if (!magnitude || *magnitude > minimumMagnitude)
            {
                error(DiagnosticCode::IntegerLiteralOutOfRange,
                      expr.range,
                      "negative integer literal is outside the range of i32");
                return std::nullopt;
            }
            return ConstantIntegerValue{
                .type = ValueType::I32,
                .signedValue = *magnitude == minimumMagnitude ? signedIntegerMinimum(ValueType::I32)
                                                              : -static_cast<std::int64_t>(*magnitude),
            };
        }

        auto operand = leftOperand;
        if (!operand)
        {
            return std::nullopt;
        }
        if (expr.operation == TokenKind::Plus)
        {
            return operand;
        }
        if (expr.operation == TokenKind::Tilde)
        {
            if (isSignedIntegerType(operand->type))
            {
                operand->signedValue = ~operand->signedValue;
            }
            else
            {
                operand->unsignedValue = (~operand->unsignedValue) & unsignedIntegerMaximum(operand->type);
            }
            return operand;
        }
        if (!isSignedIntegerType(operand->type))
        {
            error(DiagnosticCode::UnaryMinusRequiresFloatOrSigned,
                  expr.range,
                  "negative integer value cannot have an unsigned type");
            return std::nullopt;
        }
        if (operand->signedValue == signedIntegerMinimum(operand->type) &&
            program_.integerOverflowMode() == IntegerOverflowMode::Checked)
        {
            error(DiagnosticCode::CompileTimeArithmeticOverflow,
                  expr.range,
                  "compile-time integer negation overflows " + std::string(valueTypeName(operand->type)));
            return std::nullopt;
        }
        operand->signedValue = wrapSignedInteger(runtime::wrappingNegate(operand->signedValue), operand->type);
        return operand;
    }

    if (expr.kind != ExprKind::Binary)
    {
        return std::nullopt;
    }
    if (expr.operation != TokenKind::Plus && expr.operation != TokenKind::Minus && expr.operation != TokenKind::Star &&
        expr.operation != TokenKind::Slash && expr.operation != TokenKind::Percent &&
        expr.operation != TokenKind::Ampersand && expr.operation != TokenKind::Pipe &&
        expr.operation != TokenKind::Caret && expr.operation != TokenKind::ShiftLeft &&
        expr.operation != TokenKind::ShiftRight)
    {
        error(DiagnosticCode::InvalidFixedArrayLength,
              expr.range,
              "fixed array length uses an unsupported integer operator");
        return std::nullopt;
    }

    auto left = leftOperand;
    auto right = rightOperand;
    if (!left || !right)
    {
        return std::nullopt;
    }

    if (isShiftOperation(expr.operation))
    {
        const std::uint32_t width = integerBitWidth(left->type);
        std::optional<std::uint32_t> count;
        if (isSignedIntegerType(right->type))
        {
            if (right->signedValue >= 0 && static_cast<std::uint64_t>(right->signedValue) < width)
            {
                count = static_cast<std::uint32_t>(right->signedValue);
            }
        }
        else if (right->unsignedValue < width)
        {
            count = static_cast<std::uint32_t>(right->unsignedValue);
        }
        if (!count)
        {
            error(DiagnosticCode::CompileTimeShiftCountOutOfRange,
                  expr.range,
                  "compile-time shift count must satisfy 0 <= count < " + std::to_string(width));
            return std::nullopt;
        }

        ConstantIntegerFault fault = ConstantIntegerFault::None;
        ConstantIntegerValue result{.type = left->type};
        if (isSignedIntegerType(left->type))
        {
            fault = evaluateSignedShift(expr.operation,
                                        left->signedValue,
                                        *count,
                                        left->type,
                                        result.signedValue,
                                        program_.integerOverflowMode());
        }
        else
        {
            fault = evaluateUnsignedShift(expr.operation,
                                          left->unsignedValue,
                                          *count,
                                          left->type,
                                          result.unsignedValue,
                                          program_.integerOverflowMode());
        }
        if (fault == ConstantIntegerFault::Overflow || fault == ConstantIntegerFault::Underflow)
        {
            error(DiagnosticCode::CompileTimeArithmeticOverflow,
                  expr.range,
                  fault == ConstantIntegerFault::Underflow
                      ? "compile-time left shift underflows " + std::string(valueTypeName(left->type))
                      : "compile-time left shift overflows " + std::string(valueTypeName(left->type)));
            return std::nullopt;
        }
        return result;
    }

    if (left->type != right->type)
    {
        const bool sameSignedFamily = isSignedIntegerType(left->type) && isSignedIntegerType(right->type);
        const bool sameUnsignedFamily = isUnsignedIntegerType(left->type) && isUnsignedIntegerType(right->type);
        if (!sameSignedFamily && !sameUnsignedFamily)
        {
            error(DiagnosticCode::SignednessMismatchRequiresConversion,
                  expr.range,
                  "signed and unsigned integer operands require an explicit conversion");
            return std::nullopt;
        }
        const ValueType commonType =
            integerBitWidth(left->type) >= integerBitWidth(right->type) ? left->type : right->type;
        left->type = commonType;
        right->type = commonType;
    }

    ConstantIntegerFault fault = ConstantIntegerFault::None;
    ConstantIntegerValue result{.type = left->type};
    if (isSignedIntegerType(left->type))
    {
        fault = evaluateSignedInteger(expr.operation,
                                      left->signedValue,
                                      right->signedValue,
                                      left->type,
                                      result.signedValue,
                                      program_.integerOverflowMode());
    }
    else
    {
        fault = evaluateUnsignedInteger(expr.operation,
                                        left->unsignedValue,
                                        right->unsignedValue,
                                        left->type,
                                        result.unsignedValue,
                                        program_.integerOverflowMode());
    }
    if (fault == ConstantIntegerFault::DivisionByZero)
    {
        error(DiagnosticCode::CompileTimeZeroDivisor,
              expr.range,
              expr.operation == TokenKind::Slash ? "compile-time integer division by zero"
                                                 : "compile-time integer remainder by zero");
        return std::nullopt;
    }
    if (fault == ConstantIntegerFault::Overflow || fault == ConstantIntegerFault::Underflow)
    {
        error(DiagnosticCode::CompileTimeArithmeticOverflow,
              expr.range,
              "compile-time " + std::string(valueTypeName(left->type)) + " arithmetic overflow or underflow");
        return std::nullopt;
    }
    return result;
}

std::optional<std::uint64_t> SemanticAnalyzer::evaluateArrayLength(ExprId expression)
{
    const auto value = evaluateArrayLengthConstant(expression);
    if (!value)
    {
        return std::nullopt;
    }
    if (isSignedIntegerType(value->type))
    {
        if (value->signedValue < 0)
        {
            error(DiagnosticCode::InvalidFixedArrayLength,
                  ast_.expr(expression).range,
                  "fixed array length must be non-negative");
            return std::nullopt;
        }
        return static_cast<std::uint64_t>(value->signedValue);
    }
    return value->unsignedValue;
}

IrArrayId SemanticAnalyzer::arrayFromSyntax(TypeSyntaxId typeId)
{
    if (typeId == kInvalidTypeSyntaxId)
    {
        return kInvalidIrArrayId;
    }
    const TypeSyntax& syntax = ast_.type(typeId);
    if (syntax.kind != TypeSyntaxKind::FixedArray && syntax.kind != TypeSyntaxKind::DynamicArray)
    {
        return kInvalidIrArrayId;
    }

    const ValueType elementType = typeFromSyntax(syntax.first);
    const IrEnumId elementEnum = enumFromSyntax(syntax.first);
    const IrStructId elementStruct = structFromSyntax(syntax.first);
    const IrArrayId elementArray = arrayFromSyntax(syntax.first);
    const IrContainerId elementMap = containerFromSyntax(syntax.first);
    const IrReferenceId elementReference = referenceFromSyntax(syntax.first);
    if (elementType == ValueType::Invalid || elementType == ValueType::Void || elementType == ValueType::Reference)
    {
        error(DiagnosticCode::InvalidArrayElementType,
              syntax.range,
              "array element type is unknown, invalid, or a reference");
        return kInvalidIrArrayId;
    }

    const bool dynamic = syntax.kind == TypeSyntaxKind::DynamicArray;
    std::uint64_t length = 0;
    if (!dynamic)
    {
        const std::size_t priorErrorCount = diagnostics_.errorCount();
        const auto evaluated = evaluateArrayLength(syntax.lengthExpression);
        if (!evaluated)
        {
            if (diagnostics_.errorCount() == priorErrorCount)
            {
                error(DiagnosticCode::InvalidFixedArrayLength,
                      syntax.range,
                      "fixed array length must be a non-negative compile-time integer expression");
            }
            return kInvalidIrArrayId;
        }
        length = *evaluated;
    }
    const IrTypeMetadata element{
        .type = elementType,
        .enumType = elementEnum,
        .structType = elementStruct,
        .arrayType = elementArray,
        .containerType = elementMap,
        .referenceType = elementReference,
    };
    for (const ArraySymbol& array : arrays_)
    {
        if (array.type == (dynamic ? ValueType::DynamicArray : ValueType::FixedArray) &&
            array.element.type == element.type && array.element.enumType == element.enumType &&
            array.element.structType == element.structType && array.element.arrayType == element.arrayType &&
            array.element.containerType == element.containerType &&
            array.element.referenceType == element.referenceType && array.length == length)
        {
            return array.irArray;
        }
    }
    const IrArrayId id = program_.addArrayType(element, length, dynamic);
    arrays_.push_back(ArraySymbol{
        .irArray = id,
        .type = dynamic ? ValueType::DynamicArray : ValueType::FixedArray,
        .element = element,
        .length = length,
        .dynamic = dynamic,
    });
    return id;
}

IrContainerId SemanticAnalyzer::containerFromSyntax(TypeSyntaxId typeId)
{
    if (typeId == kInvalidTypeSyntaxId)
    {
        return kInvalidIrContainerId;
    }
    const TypeSyntax& syntax = ast_.type(typeId);
    if (syntax.kind != TypeSyntaxKind::Map && syntax.kind != TypeSyntaxKind::Container)
    {
        return kInvalidIrContainerId;
    }

    const auto kind = syntax.kind == TypeSyntaxKind::Map ? ContainerKind::FlatMap : syntax.containerKind;
    const bool map = isMapContainerKind(kind);
    const auto elementSyntax = map ? syntax.second : syntax.first;
    const IrTypeMetadata key = map ? metadataFromSyntax(syntax.first) : IrTypeMetadata{};
    const IrTypeMetadata value = metadataFromSyntax(elementSyntax);
    const auto& keyType = map ? key : value;

    const bool validKey =
        isIntegerType(keyType.type) || keyType.type == ValueType::Char || keyType.type == ValueType::String;
    if ((map || isSetContainerKind(kind)) &&
        (!validKey || keyType.type == ValueType::Bool || keyType.structType != kInvalidIrStructId ||
         keyType.arrayType != kInvalidIrArrayId || keyType.containerType != kInvalidIrContainerId))
    {
        error(DiagnosticCode::InvalidMapKeyType,
              ast_.type(syntax.first).range,
              kind == ContainerKind::FlatMap ? "map key type must be an integer, char, string, or enum type"
                                             : "map and set keys must be an integer, char, string, or enum type");
        return kInvalidIrContainerId;
    }
    if (value.type == ValueType::Invalid || value.type == ValueType::Void || value.type == ValueType::Container ||
        value.type == ValueType::DynamicArray || value.type == ValueType::Reference)
    {
        error(
            DiagnosticCode::InvalidMapValueType,
            ast_.type(elementSyntax).range,
            kind == ContainerKind::FlatMap
                ? "map value type may not be void, a map, or a dynamic array; references are also forbidden"
                : "container element type may not be void, a container, or a dynamic array; references are also forbidden");
        return kInvalidIrContainerId;
    }

    return internContainerType(kind, key, value);
}

IrContainerId
SemanticAnalyzer::internContainerType(ContainerKind kind, const IrTypeMetadata& key, const IrTypeMetadata& value)
{
    for (std::size_t index = 0; index < program_.containerTypeCount(); ++index)
    {
        const auto id = static_cast<IrContainerId>(index);
        const auto& container = program_.containerType(id);
        if (container.kind == kind && container.key == key && container.value == value)
        {
            return id;
        }
    }
    return program_.addContainerType(kind, key, value);
}

IrReferenceId SemanticAnalyzer::referenceFromSyntax(TypeSyntaxId typeId)
{
    if (typeId == kInvalidTypeSyntaxId)
    {
        return kInvalidIrReferenceId;
    }
    const TypeSyntax& syntax = ast_.type(typeId);
    if (syntax.kind != TypeSyntaxKind::Ref)
    {
        return kInvalidIrReferenceId;
    }
    const IrTypeMetadata target = metadataFromSyntax(syntax.first);
    if (target.type == ValueType::Invalid || target.type == ValueType::Void || target.type == ValueType::Reference)
    {
        error(DiagnosticCode::InvalidReferenceTargetType,
              syntax.range,
              "reference target type is unknown, void, or another reference");
        return kInvalidIrReferenceId;
    }
    return program_.addReferenceType(target, syntax.constRef);
}

IrTypeMetadata SemanticAnalyzer::metadataFromSyntax(TypeSyntaxId typeId)
{
    return IrTypeMetadata{
        .type = typeFromSyntax(typeId),
        .enumType = enumFromSyntax(typeId),
        .structType = structFromSyntax(typeId),
        .arrayType = arrayFromSyntax(typeId),
        .containerType = containerFromSyntax(typeId),
        .referenceType = referenceFromSyntax(typeId),
    };
}

bool SemanticAnalyzer::isValidEnumValue(const EnumSymbol& enumType, std::uint64_t value) const
{
    if (enumType.isFlags)
    {
        return (value & ~enumType.knownBits) == 0;
    }
    return std::any_of(enumType.members.begin(),
                       enumType.members.end(),
                       [&](const EnumMemberSymbol& member)
                       {
                           return member.value == value;
                       });
}

std::string SemanticAnalyzer::typeDisplayName(ValueType type,
                                              IrEnumId enumType,
                                              IrStructId structType,
                                              IrArrayId arrayType,
                                              IrContainerId containerType,
                                              IrReferenceId referenceType) const
{
    if (enumType < enums_.size())
    {
        return std::string(enums_[enumType].name);
    }
    if (structType < structs_.size())
    {
        return std::string(structs_[structType].name);
    }
    if (arrayType < arrays_.size())
    {
        const ArraySymbol& array = arrays_[arrayType];
        std::string elementName = typeDisplayName(array.element.type,
                                                  array.element.enumType,
                                                  array.element.structType,
                                                  array.element.arrayType,
                                                  array.element.containerType,
                                                  array.element.referenceType);
        if (array.dynamic)
        {
            return elementName + "[]";
        }
        return elementName + "[" + std::to_string(array.length) + "]";
    }
    if (containerType < program_.containerTypeCount())
    {
        const IrContainerType& container = program_.containerType(containerType);
        std::string result(containerKindName(container.kind));
        result += ' ';
        if (isMapContainerKind(container.kind))
        {
            result += typeDisplayName(container.key.type,
                                      container.key.enumType,
                                      container.key.structType,
                                      container.key.arrayType,
                                      container.key.containerType,
                                      container.key.referenceType);
            result += " -> ";
        }
        const auto& element = container.value;
        result += typeDisplayName(element.type,
                                  element.enumType,
                                  element.structType,
                                  element.arrayType,
                                  element.containerType,
                                  element.referenceType);
        return result;
    }
    if (referenceType < program_.referenceTypeCount())
    {
        const IrReferenceType& reference = program_.referenceType(referenceType);
        return std::string(reference.readOnly ? "const ref " : "ref ") +
               typeDisplayName(reference.target.type,
                               reference.target.enumType,
                               reference.target.structType,
                               reference.target.arrayType,
                               reference.target.containerType,
                               reference.target.referenceType);
    }
    return std::string(valueTypeName(type));
}

bool SemanticAnalyzer::requireType(TypedValue& value, ValueType expected, SourceRange range)
{
    if (value.type == ValueType::Reference && expected != ValueType::Reference)
    {
        dereferenceInPlace(value, range);
    }
    if (value.type == expected)
    {
        return true;
    }
    if (value.type != ValueType::Invalid)
    {
        error(DiagnosticCode::TypeMismatch,
              range,
              "expected " + std::string(valueTypeName(expected)) + " but found " +
                  std::string(valueTypeName(value.type)));
    }
    return false;
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::convertImplicit(TypedValue value,
                                                               ValueType destination,
                                                               SourceRange range,
                                                               IrEnumId destinationEnum,
                                                               IrStructId destinationStruct,
                                                               IrArrayId destinationArray,
                                                               IrContainerId destinationMap,
                                                               IrReferenceId destinationReference)
{
    convertImplicitInPlace(value,
                           destination,
                           range,
                           destinationEnum,
                           destinationStruct,
                           destinationArray,
                           destinationMap,
                           destinationReference);
    return value;
}

void SemanticAnalyzer::convertDifferentTypeInPlace(TypedValue& value,
                                                   ValueType destination,
                                                   SourceRange range,
                                                   IrEnumId destinationEnum,
                                                   IrStructId destinationStruct,
                                                   IrArrayId destinationArray,
                                                   IrContainerId destinationMap,
                                                   IrReferenceId destinationReference)
{
    if (value.type == ValueType::Reference && destination != ValueType::Reference)
    {
        loadReferenceInPlace(value, range);
    }
    if (value.enumType != destinationEnum || value.structType != destinationStruct ||
        value.arrayType != destinationArray || value.containerType != destinationMap ||
        value.referenceType != destinationReference)
    {
        if (value.type != ValueType::Invalid)
        {
            error((value.enumType != destinationEnum || value.structType != destinationStruct ||
                   value.arrayType != destinationArray || value.containerType != destinationMap)
                      ? DiagnosticCode::ImplicitNominalConversionForbidden
                      : DiagnosticCode::TypeMismatch,
                  range,
                  "expected " +
                      typeDisplayName(destination,
                                      destinationEnum,
                                      destinationStruct,
                                      destinationArray,
                                      destinationMap,
                                      destinationReference) +
                      " but found " +
                      typeDisplayName(value.type,
                                      value.enumType,
                                      value.structType,
                                      value.arrayType,
                                      value.containerType,
                                      value.referenceType));
        }
        releaseBorrow(value);
        value = {};
        return;
    }
    if (value.type == destination)
    {
        return;
    }
    if (destinationEnum != kInvalidIrEnumId || destinationStruct != kInvalidIrStructId ||
        destinationArray != kInvalidIrArrayId || destinationMap != kInvalidIrContainerId)
    {
        error(DiagnosticCode::ImplicitNominalConversionForbidden,
              range,
              "nominal enum, struct, array, and map values do not undergo implicit conversion");
        value = {};
        return;
    }
    const bool signedWidening = isSignedIntegerType(value.type) && isSignedIntegerType(destination) &&
                                integerBitWidth(value.type) < integerBitWidth(destination);
    const bool unsignedWidening = isUnsignedIntegerType(value.type) && isUnsignedIntegerType(destination) &&
                                  integerBitWidth(value.type) < integerBitWidth(destination);
    const bool floatingWidening = value.type == ValueType::F32 && destination == ValueType::F64;
    if (!signedWidening && !unsignedWidening && !floatingWidening)
    {
        if (value.type != ValueType::Invalid)
        {
            error(DiagnosticCode::TypeMismatch,
                  range,
                  "expected " + std::string(valueTypeName(destination)) + " but found " +
                      std::string(valueTypeName(value.type)));
        }
        value = {};
        return;
    }

    if (value.constantSigned)
    {
        value = emitSignedInteger(*value.constantSigned, destination, range);
        return;
    }
    if (value.constantUnsigned)
    {
        value = emitUnsignedInteger(*value.constantUnsigned, destination, range);
        return;
    }
    if (value.constantFloat)
    {
        value = emitFloat(*value.constantFloat, destination, range);
        return;
    }

    const IrRegister result = program_.addRegister(destination);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = floatingWidening ? IrOpcode::ConvertNumericChecked : IrOpcode::ConvertIntegerChecked,
                        .range = range,
                        .result = result,
                        .first = value.reg,
                    });
    value = TypedValue{.reg = result, .type = destination};
}

SemanticAnalyzer::TypedValue SemanticAnalyzer::dereference(TypedValue value, SourceRange range)
{
    dereferenceInPlace(value, range);
    return value;
}

void SemanticAnalyzer::loadReferenceInPlace(TypedValue& value, SourceRange range)
{
    if (value.referenceType >= program_.referenceTypeCount())
    {
        error(DiagnosticCode::InternalFailure, range, "reference value has invalid target metadata");
        releaseBorrow(value);
        value = {};
        return;
    }
    const IrReferenceType& reference = program_.referenceType(value.referenceType);
    const IrTypeMetadata target = reference.target;
    const IrRegister result = program_.addRegister(
        target.type, target.structType, target.arrayType, target.containerType, target.referenceType, target.enumType);
    program_.append(currentBlock_,
                    IrInstruction{
                        .opcode = IrOpcode::LoadReference,
                        .range = range,
                        .result = result,
                        .first = value.reg,
                        .referenceType = value.referenceType,
                    });
    value = TypedValue{
        .reg = result,
        .type = target.type,
        .enumType = target.enumType,
        .structType = target.structType,
        .arrayType = target.arrayType,
        .containerType = target.containerType,
        .referenceType = target.referenceType,
        .borrowedSymbol = value.borrowedSymbol,
        .borrowedGlobal = value.borrowedGlobal,
        .borrowedPath = value.borrowedPath,
        .borrowRange = value.borrowRange,
        .temporaryBorrow = value.temporaryBorrow,
    };
}

bool SemanticAnalyzer::currentBlockTerminated() const
{
    return program_.block(currentBlock_).terminated;
}

bool SemanticAnalyzer::currentBlockReachable() const
{
    return program_.block(currentBlock_).reachable;
}

void SemanticAnalyzer::setCurrentBlock(IrBlockId blockId)
{
    currentBlock_ = blockId;
}

std::vector<ModuleId> SemanticAnalyzer::moduleInitializationOrder() const
{
    ModuleId largestModule = entryModule_;
    for (const GlobalDecl& global : ast_.globals())
    {
        largestModule = std::max(largestModule, global.module);
    }
    for (const IncludeDecl& include : ast_.includes())
    {
        largestModule = std::max(largestModule, include.module);
        if (include.resolvedModule != kInvalidModuleId)
        {
            largestModule = std::max(largestModule, include.resolvedModule);
        }
    }
    std::vector<std::uint8_t> visited(static_cast<std::size_t>(largestModule) + 1U, 0);
    std::vector<ModuleId> order;
    const auto visit = [&](auto&& self, ModuleId module) -> void
    {
        if (module >= visited.size() || visited[module] != 0)
        {
            return;
        }
        visited[module] = 1;
        for (const IncludeDecl& include : ast_.includes())
        {
            if (include.module == module && include.resolvedModule != kInvalidModuleId)
            {
                self(self, include.resolvedModule);
            }
        }
        visited[module] = 2;
        order.push_back(module);
    };
    visit(visit, entryModule_);
    for (ModuleId module = 0; module <= largestModule; ++module)
    {
        visit(visit, module);
    }
    return order;
}

std::optional<std::uint64_t> SemanticAnalyzer::parseIntegerMagnitude(std::string_view text) const
{
    return detail::integerLiteralMagnitude(text);
}

void SemanticAnalyzer::error(DiagnosticCode code, SourceRange range, std::string message)
{
    if (stop_.stop_requested())
    {
        return;
    }
    diagnostics_.error(code, range, std::move(message));
}

} // namespace litrity
