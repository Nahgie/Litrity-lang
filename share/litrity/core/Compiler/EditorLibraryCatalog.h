#pragma once

#include "Compiler/BinaryValidation.h"
#include "Compiler/CharacterValidation.h"
#include "Compiler/ExtendedLibraryValidation.h"
#include "Compiler/FileStreamValidation.h"
#include "Compiler/LibraryNominalCatalog.h"
#include "Compiler/TextSetValidation.h"
#include "Compiler/TextUtilityValidation.h"
#include "Compiler/TimeUtilityValidation.h"
#include "Runtime/ArrayAlgorithmOperation.h"
#include "Runtime/FixedMathSignature.h"

#include <array>
#include <optional>
#include <span>
#include <string_view>

namespace litrity
{
// Presentation rules for the compiler's operation catalog. Exact closed shapes
// come from the same descriptors as lowering and independent IR verification.
// Polymorphic shapes retain descriptive categories, as BuiltinMethods does;
// successful calls still supply their exact instantiated editor signature.
struct EditorLibraryType
{
    detail::ClosedTextType type;
    std::string_view category;

    EditorLibraryType() = default;

    constexpr EditorLibraryType(ValueType value)
        : type{.type = value}
    {
    }

    constexpr EditorLibraryType(detail::ClosedTextType value)
        : type(value)
    {
    }

    constexpr EditorLibraryType(std::string_view value)
        : category(value)
    {
    }

    template <std::size_t Size>
    constexpr EditorLibraryType(const char (&value)[Size])
        : category(value, Size - 1)
    {
    }
};

struct EditorLibraryDescriptor
{
    EditorLibraryType result;
    std::array<EditorLibraryType, runtime::kMaxLibraryArity> arguments{};
    std::uint32_t count = 0;
    bool receiver = false;
};

[[nodiscard]] inline EditorLibraryType editorLibraryReference(EditorLibraryType type, bool readOnly = false)
{
    type.type.reference = true;
    type.type.readOnly = readOnly;
    return type;
}

[[nodiscard]] inline std::optional<detail::ClosedTextDescriptor>
editorClosedLibraryDescriptor(runtime::LibraryOperation operation)
{
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature)
    {
        return std::nullopt;
    }
    if (runtime::extendedLibraryArguments(signature->arguments))
    {
        return detail::extendedLibraryDescriptor(operation);
    }
    switch (signature->arguments)
    {
    case runtime::LibraryArguments::ClosedText:
        return detail::closedTextDescriptor(operation);
    case runtime::LibraryArguments::FileStream:
        return detail::fileStreamDescriptor(operation);
    case runtime::LibraryArguments::TextUtility:
        return detail::textUtilityDescriptor(operation);
    case runtime::LibraryArguments::TextSet:
        return detail::textSetDescriptor(operation);
    case runtime::LibraryArguments::TimeUtility:
        return detail::timeUtilityDescriptor(operation);
    case runtime::LibraryArguments::Binary:
        return detail::binaryDescriptor(operation);
    case runtime::LibraryArguments::Character:
        return detail::characterDescriptor(operation);
    default:
        return std::nullopt;
    }
}

[[nodiscard]] inline std::optional<EditorLibraryDescriptor>
editorLibraryDescriptor(runtime::LibraryOperation operation, ValueType selectedType = ValueType::Invalid)
{
    using runtime::LibraryArguments;
    using runtime::LibraryOperation;
    using runtime::LibraryResult;
    using runtime::LibraryStructKind;
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature)
    {
        return std::nullopt;
    }
    if (const auto closed = editorClosedLibraryDescriptor(operation))
    {
        EditorLibraryDescriptor result{.result = closed->result, .count = closed->count, .receiver = closed->receiver};
        for (std::uint32_t index = 0; index < closed->count; ++index)
        {
            result.arguments[index] = closed->arguments[index];
        }
        return result;
    }
    const EditorLibraryType text(ValueType::String), boolean(ValueType::Bool), index(ValueType::U64);
    const EditorLibraryType numeric("numeric value"), integer("integer value"), floating("floating value");
    const EditorLibraryType unsignedValue("unsigned integer value"), element("element value"), array("array");
    const EditorLibraryType complex("complex.Complex32 or complex.Complex64");
    const auto ref = [](EditorLibraryType type, bool readOnly = false)
    {
        return editorLibraryReference(type, readOnly);
    };
    const auto structure = [](LibraryStructKind kind)
    {
        return EditorLibraryType(detail::ClosedTextType{.type = ValueType::Struct, .structure = kind});
    };
    const auto arrayOf = [](ValueType value)
    {
        return EditorLibraryType(detail::ClosedTextType{.type = ValueType::DynamicArray, .element = value});
    };
    const auto selected = [&](EditorLibraryType fallback)
    {
        return selectedType == ValueType::Invalid ? fallback : EditorLibraryType(selectedType);
    };
    EditorLibraryDescriptor result{.result = {}, .count = signature->argumentCount};
    switch (signature->result)
    {
    case LibraryResult::Bool:
        result.result = boolean;
        break;
    case LibraryResult::U32:
        result.result = ValueType::U32;
        break;
    case LibraryResult::U64:
        result.result = index;
        break;
    case LibraryResult::I32:
        result.result = ValueType::I32;
        break;
    case LibraryResult::I64:
        result.result = ValueType::I64;
        break;
    case LibraryResult::F32:
        result.result = ValueType::F32;
        break;
    case LibraryResult::F64:
        result.result = ValueType::F64;
        break;
    case LibraryResult::String:
        result.result = text;
        break;
    case LibraryResult::Void:
        result.result = ValueType::Void;
        break;
    case LibraryResult::Element:
        result.result = element;
        break;
    case LibraryResult::Array:
        result.result = "element[]";
        break;
    default:
        break;
    }
    switch (signature->arguments)
    {
    case LibraryArguments::Numeric:
    case LibraryArguments::Integer:
    case LibraryArguments::Floating:
    case LibraryArguments::Unsigned:
    case LibraryArguments::Rotate:
    case LibraryArguments::TryMath:
    {
        const auto category = signature->arguments == LibraryArguments::Numeric    ? numeric
                              : signature->arguments == LibraryArguments::Integer  ? integer
                              : signature->arguments == LibraryArguments::Floating ? floating
                              : signature->arguments != LibraryArguments::TryMath  ? unsignedValue
                              : operation == LibraryOperation::MathTryAbs          ? numeric
                              : operation == LibraryOperation::MathTryGcd || operation == LibraryOperation::MathTryLcm
                                  ? integer
                                  : floating;
        result.arguments.fill(category);
        if (signature->arguments == LibraryArguments::Rotate)
        {
            result.arguments[1] = ValueType::U32;
        }
        if (signature->arguments == LibraryArguments::TryMath)
        {
            result.arguments[result.count - 1] = ref(category);
        }
        if (signature->result == LibraryResult::Same)
        {
            result.result = category;
        }
        break;
    }
    case LibraryArguments::System:
        result.arguments.fill(text);
        switch (operation)
        {
        case LibraryOperation::IntegerTryParse:
            result.arguments[1] = ValueType::U32;
            result.arguments[2] = ref(selected(integer));
            break;
        case LibraryOperation::FloatTryParse:
            result.arguments[1] = ref(selected(floating));
            break;
        case LibraryOperation::IoReadLine:
        case LibraryOperation::IoReadToken:
            result.arguments[0] = ref(text);
            break;
        case LibraryOperation::IoReadByte:
            result.arguments[0] = ref(ValueType::U8);
            break;
        case LibraryOperation::IoReadChar:
            result.arguments[0] = ref(ValueType::Char);
            break;
        case LibraryOperation::IoReadChunk:
            result.arguments[0] = index;
            result.arguments[1] = ref(arrayOf(ValueType::U8));
            break;
        case LibraryOperation::IoWriteByte:
            result.arguments[0] = ValueType::U8;
            break;
        case LibraryOperation::IoWriteChunk:
        case LibraryOperation::IoTryWriteChunkBuffered:
            result.arguments[0] = ref(arrayOf(ValueType::U8), true);
            break;
        case LibraryOperation::FileReadText:
        case LibraryOperation::EnvironmentGet:
            result.arguments[1] = ref(text);
            break;
        case LibraryOperation::PathJoin:
            result.arguments[2] = ref(text);
            break;
        case LibraryOperation::FileReadBytes:
            result.arguments[1] = ref(arrayOf(ValueType::U8));
            break;
        case LibraryOperation::FileWriteBytes:
            result.arguments[1] = ref(arrayOf(ValueType::U8), true);
            break;
        case LibraryOperation::DirectoryList:
            result.arguments[1] = ref(arrayOf(ValueType::String));
            break;
        case LibraryOperation::IoWrite:
        case LibraryOperation::IoWriteLine:
        case LibraryOperation::IoWriteError:
        case LibraryOperation::IoPrint:
        case LibraryOperation::IoPrintln:
        case LibraryOperation::FileWriteText:
            break;
        default:
            return std::nullopt;
        }
        break;
    case LibraryArguments::ClosedNumeric:
        switch (operation)
        {
        case LibraryOperation::TimeMonotonicNanoseconds:
            break;
        case LibraryOperation::TimeTryUnixMilliseconds:
            result.arguments[0] = ref(ValueType::I64);
            break;
        case LibraryOperation::TimeTryConvert:
            result.arguments = {
                ValueType::I64,
                detail::ClosedTextType{.type = ValueType::U32, .enumeration = runtime::LibraryEnumKind::TimeUnit},
                detail::ClosedTextType{.type = ValueType::U32, .enumeration = runtime::LibraryEnumKind::TimeUnit},
                ref(ValueType::I64)};
            break;
        case LibraryOperation::TimeTryFromUnixMilliseconds:
            result.arguments = {ValueType::I64, ValueType::I32, ref(structure(LibraryStructKind::DateTime))};
            break;
        case LibraryOperation::TimeTryToUnixMilliseconds:
            result.arguments = {ref(structure(LibraryStructKind::DateTime), true), ValueType::I32, ref(ValueType::I64)};
            break;
        case LibraryOperation::TimeTryNormalizeCalendar:
            result.arguments.fill(ValueType::I32);
            result.arguments[7] = ref(structure(LibraryStructKind::DateTime));
            break;
        case LibraryOperation::RandomSeed:
            result.arguments[0] = index;
            result.result = structure(LibraryStructKind::RandomState);
            break;
        case LibraryOperation::RandomNextU64:
        case LibraryOperation::RandomUniformU64:
        case LibraryOperation::RandomUniformI64:
        case LibraryOperation::RandomUniformF32:
        case LibraryOperation::RandomUniformF64:
            result.arguments.fill(result.result);
            result.arguments[0] = ref(structure(LibraryStructKind::RandomState));
            break;
        case LibraryOperation::ArrayShuffle:
            result.arguments = {ref(array), ref(structure(LibraryStructKind::RandomState))};
            result.receiver = true;
            break;
        default:
            return std::nullopt;
        }
        break;
    case LibraryArguments::C99Numeric:
        result.arguments.fill(floating);
        if (signature->result == LibraryResult::Same)
        {
            result.result = floating;
        }
        if (runtime::fixedMathOperation(operation))
        {
            for (unsigned i = 0; i < signature->argumentCount; ++i)
            {
                const auto kind = runtime::fixedMathArgument(operation, i);
                auto type = selected(floating);
                switch (kind)
                {
                case runtime::FixedMathType::Direction:
                    type = ValueType::F64;
                    break;
                case runtime::FixedMathType::U32:
                case runtime::FixedMathType::U32Output:
                    type = ValueType::U32;
                    break;
                case runtime::FixedMathType::U64:
                case runtime::FixedMathType::U64Output:
                    type = ValueType::U64;
                    break;
                case runtime::FixedMathType::BoolOutput:
                    type = ValueType::Bool;
                    break;
                default:
                    break;
                }
                result.arguments[i] = runtime::fixedMathOutput(kind) ? ref(type) : type;
            }
            break;
        }
        switch (operation)
        {
        case LibraryOperation::MathLdexp:
        case LibraryOperation::MathScalbn:
            result.arguments[1] = ValueType::I32;
            break;
        case LibraryOperation::MathScalbln:
            result.arguments[1] = ValueType::I64;
            break;
        case LibraryOperation::MathFrexp:
        case LibraryOperation::MathTryIlogb:
            result.arguments[1] = ref(ValueType::I32);
            break;
        case LibraryOperation::MathModf:
            result.arguments[1] = ref(floating);
            break;
        case LibraryOperation::MathRemquo:
            result.arguments[2] = ref(ValueType::I32);
            break;
        case LibraryOperation::MathIlogb:
            break;
        default:
            return std::nullopt;
        }
        break;
    case LibraryArguments::NumericText:
        if (signature->scope == "text")
        {
            result.arguments[0] = operation == LibraryOperation::TextFormatInteger ? integer : floating;
            result.arguments[1] = ValueType::U32;
        }
        else
        {
            result.arguments[0] = text;
            const bool integral = signature->scope == "integer";
            const bool radix = operation == LibraryOperation::IntegerTryParsePrefix;
            if (radix)
            {
                result.arguments[1] = ValueType::U32;
            }
            result.arguments[radix ? 2 : 1] = ref(selected(integral ? integer : floating));
            if (operation != LibraryOperation::FloatTryParseHex)
            {
                result.arguments[result.count - 1] = ref(index);
            }
        }
        break;
    case LibraryArguments::IntegerConversion:
        result.arguments = {numeric, ref(selected(integer))};
        break;
    case LibraryArguments::Complex:
        result.arguments.fill(complex);
        if (signature->result == LibraryResult::Bool)
        {
            result.arguments[result.count - 1] = ref(complex);
        }
        else
        {
            result.result = signature->result == LibraryResult::Same ? floating : complex;
        }
        break;
    case LibraryArguments::Array:
        result.receiver = true;
        result.arguments.fill(element);
        result.arguments[0] = ref(array, !runtime::arrayAlgorithmMutates(operation));
        if (const auto output = runtime::arrayAlgorithmOutput(operation))
        {
            result.arguments[output] = ref(operation == LibraryOperation::ArrayTryIndexOf ||
                                                   operation == LibraryOperation::ArrayTryBinarySearch
                                               ? index
                                               : element);
        }
        if (operation == LibraryOperation::ArrayDot)
        {
            result.arguments[1] = ref("element[]", true);
        }
        break;
    case LibraryArguments::ArrayTransfer:
        result.receiver = true;
        result.arguments.fill(index);
        result.arguments[0] = ref(array);
        if (operation == LibraryOperation::ArrayInsert)
        {
            result.arguments[2] = element;
        }
        if (operation == LibraryOperation::ArrayCopyFrom)
        {
            result.arguments[1] = ref(array, true);
        }
        break;
    default:
        return std::nullopt;
    }
    return result;
}

// The frontend formats arguments before the single-string output operation.
// Completion lists each name once; signature help presents its source overloads.
[[nodiscard]] inline std::span<const EditorLibraryDescriptor>
editorLibraryCallForms(runtime::LibraryOperation operation, const EditorLibraryDescriptor& lowered, bool completion)
{
    using runtime::LibraryOperation;
    if (operation != LibraryOperation::IoPrint && operation != LibraryOperation::IoPrintln)
    {
        return {&lowered, 1};
    }
    static constexpr EditorLibraryDescriptor forms[]{
        {.result = ValueType::Bool, .arguments = {"format: string literal", "values..."}, .count = 2},
        {.result = ValueType::Bool, .arguments = {ValueType::String}, .count = 1},
        {.result = ValueType::Bool, .arguments = {ValueType::String, "map string -> string"}, .count = 2},
        {.result = ValueType::Bool}};
    if (completion)
    {
        return std::span(forms).first(1);
    }
    return std::span(forms).first(operation == LibraryOperation::IoPrint ? 3U : 4U);
}

[[nodiscard]] inline std::span<const std::uint32_t> editorLibraryOperations(const std::string_view& scope) noexcept
{
    return runtime::libraryOperationsInScope(scope);
}

[[nodiscard]] inline ValueType editorLibraryNumericType(std::string_view scope) noexcept
{
    constexpr ValueType types[]{ValueType::I8,
                                ValueType::I16,
                                ValueType::I32,
                                ValueType::I64,
                                ValueType::U8,
                                ValueType::U16,
                                ValueType::U32,
                                ValueType::U64,
                                ValueType::F32,
                                ValueType::F64};
    for (const auto type : types)
    {
        if (valueTypeName(type) == scope)
        {
            return type;
        }
    }
    return ValueType::Invalid;
}

[[nodiscard]] inline std::string_view editorLibraryScope(std::string_view scope) noexcept
{
    const auto type = editorLibraryNumericType(scope);
    return isIntegerType(type) ? "integer" : isFloatingType(type) ? "floating" : scope;
}

[[nodiscard]] inline bool editorLibraryHasFunction(std::string_view scope, std::string_view name)
{
    if (scope == "array" || scope == "integer" || scope == "floating")
    {
        return false;
    }
    for (const auto index : editorLibraryOperations(editorLibraryScope(scope)))
    {
        if (runtime::kLibrarySignatures[index].name != name)
        {
            continue;
        }
        const auto descriptor = editorLibraryDescriptor(static_cast<runtime::LibraryOperation>(index));
        if (descriptor && !descriptor->receiver)
        {
            return true;
        }
    }
    return false;
}
}
