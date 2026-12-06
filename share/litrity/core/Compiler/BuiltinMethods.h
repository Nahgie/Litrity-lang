#pragma once

#include "Compiler/TypedIR.h"

#include <array>
#include <algorithm>
#include <span>
#include <string_view>
#include <utility>

namespace litrity
{

// Private dispatch and signature patterns shared by lowering and the optional
// editor index. Patterns describe existing checks; they do not create IR types.
enum class BuiltinScope : std::uint8_t
{
    Float,
    String,
    StringView,
    DynamicArray,
    Map,
    Math,
    Unicode,
    FloatType,
    IntegerType,
    StringType,
    Flags,
    Global,
};

enum class BuiltinTypeRule : std::uint8_t
{
    Void,
    Bool,
    String,
    U64,
    Receiver,
    Element,
    MapKey,
    MapValueRef,
    ReceiverRef,
    U64Ref,
    Integer,
    Numeric,
    Ordered,
    StringArray,
    FormatArguments,
};

enum class BuiltinMethodKind : std::uint8_t
{
    Opcode,
    MathAbs,
    MathMin,
    MathMax,
    FloatConstant,
    IntegerConstant,
    FloatNaN,
    FloatInfinity,
    Renamed,
    Removed,
};

struct BuiltinMethod
{
    std::string_view name;
    IrOpcode opcode = IrOpcode::Count;
    BuiltinTypeRule result = BuiltinTypeRule::Void;
    std::array<BuiltinTypeRule, 3> parameters{};
    std::uint8_t argumentCount = 0;
    bool mutatesReceiver = false;
    BuiltinMethodKind kind = BuiltinMethodKind::Opcode;
};

struct BuiltinFloatConstant
{
    std::string_view name;
    std::uint32_t single;
    std::uint64_t dual;
};

// Rounded binary32/binary64 constants; no host libm or intermediate rounding.
inline constexpr BuiltinFloatConstant kBuiltinFloatConstants[] = {
    {"pi", 0x40490fdbU, 0x400921fb54442d18ULL},
    {"tau", 0x40c90fdbU, 0x401921fb54442d18ULL},
    {"e", 0x402df854U, 0x4005bf0a8b145769ULL},
    {"sqrt2", 0x3fb504f3U, 0x3ff6a09e667f3bcdULL},
    {"minNormal", 0x00800000U, 0x0010000000000000ULL},
    {"minSubnormal", 0x00000001U, 0x0000000000000001ULL},
    {"maxFinite", 0x7f7fffffU, 0x7fefffffffffffffULL},
    {"epsilon", 0x34000000U, 0x3cb0000000000000ULL},
};

namespace builtinDetails
{
using Type = BuiltinTypeRule;
using Kind = BuiltinMethodKind;

struct ScopedMethod
{
    BuiltinScope scope;
    BuiltinMethod method;
};

// Scope tags are constant-evaluation input; only method records are retained.
[[nodiscard]] consteval auto methodCatalog()
{
    return std::to_array<ScopedMethod>({
        {BuiltinScope::Float,
         {"approxEqual", IrOpcode::FloatApproxEqual, Type::Bool, {Type::Receiver, Type::Receiver, Type::Receiver}, 3}},
        {BuiltinScope::Float, {"floor", IrOpcode::FloatFloor, Type::Receiver}},
        {BuiltinScope::Float, {"ceil", IrOpcode::FloatCeil, Type::Receiver}},
        {BuiltinScope::Float, {"truncate", IrOpcode::FloatTruncate, Type::Receiver}},
        {BuiltinScope::Float, {"roundTiesToEven", IrOpcode::FloatRoundTiesToEven, Type::Receiver}},
        {BuiltinScope::Float, {"roundTiesAwayFromZero", IrOpcode::FloatRoundTiesAwayFromZero, Type::Receiver}},
        {BuiltinScope::Float, {"roundAwayFromZero", IrOpcode::Count, Type::Void, {}, 0, false, Kind::Renamed}},
        {BuiltinScope::Float, {"equalsExact", IrOpcode::Count, Type::Void, {}, 0, false, Kind::Removed}},
        {BuiltinScope::Float, {"isNaN", IrOpcode::FloatIsNaN, Type::Bool}},
        {BuiltinScope::Float, {"isFinite", IrOpcode::FloatIsFinite, Type::Bool}},
        {BuiltinScope::Float, {"isInfinity", IrOpcode::FloatIsInfinity, Type::Bool}},
        {BuiltinScope::String, {"replace", IrOpcode::StringReplace, Type::String, {Type::String, Type::String}, 2}},
        {BuiltinScope::String,
         {"replaceFirst", IrOpcode::StringReplaceFirst, Type::String, {Type::String, Type::String}, 2}},
        {BuiltinScope::String, {"split", IrOpcode::StringSplit, Type::StringArray, {Type::String}, 1}},
        {BuiltinScope::String, {"contains", IrOpcode::StringContains, Type::Bool, {Type::String}, 1}},
        {BuiltinScope::String, {"startsWith", IrOpcode::StringStartsWith, Type::Bool, {Type::String}, 1}},
        {BuiltinScope::String, {"endsWith", IrOpcode::StringEndsWith, Type::Bool, {Type::String}, 1}},
        {BuiltinScope::String, {"trim", IrOpcode::StringTrim, Type::String}},
        {BuiltinScope::String, {"trimStart", IrOpcode::StringTrimStart, Type::String}},
        {BuiltinScope::String, {"trimEnd", IrOpcode::StringTrimEnd, Type::String}},
        {BuiltinScope::String, {"toUpper", IrOpcode::StringToUpper, Type::String}},
        {BuiltinScope::String, {"toLower", IrOpcode::StringToLower, Type::String}},
        {BuiltinScope::StringView,
         {"substring", IrOpcode::StringViewSubstring, Type::String, {Type::U64, Type::U64}, 2}},
        {BuiltinScope::StringView,
         {"tryIndexOf", IrOpcode::StringViewFind, Type::Bool, {Type::String, Type::U64Ref}, 2}},
        {BuiltinScope::StringView,
         {"tryLastIndexOf", IrOpcode::StringViewFindLast, Type::Bool, {Type::String, Type::U64Ref}, 2}},
        {BuiltinScope::DynamicArray, {"push", IrOpcode::ArrayPush, Type::Void, {Type::Element}, 1, true}},
        {BuiltinScope::DynamicArray, {"pop", IrOpcode::ArrayPop, Type::Element, {}, 0, true}},
        {BuiltinScope::DynamicArray, {"remove", IrOpcode::ArrayRemove, Type::Element, {Type::Integer}, 1, true}},
        {BuiltinScope::DynamicArray,
         {"resize", IrOpcode::ArrayResize, Type::Void, {Type::Integer, Type::Element}, 2, true}},
        {BuiltinScope::DynamicArray, {"reserve", IrOpcode::ArrayReserve, Type::Void, {Type::Integer}, 1, true}},
        {BuiltinScope::DynamicArray, {"clear", IrOpcode::ArrayClear, Type::Void, {}, 0, true}},
        {BuiltinScope::Map, {"remove", IrOpcode::MapRemove, Type::Void, {Type::MapKey}, 1, true}},
        {BuiltinScope::Map, {"clear", IrOpcode::MapClear, Type::Void, {}, 0, true}},
        {BuiltinScope::Map, {"contains", IrOpcode::MapContains, Type::Bool, {Type::MapKey}, 1}},
        {BuiltinScope::Map, {"tryGet", IrOpcode::MapTryGet, Type::Bool, {Type::MapKey, Type::MapValueRef}, 2}},
        {BuiltinScope::Flags, {"contains", IrOpcode::EqualI32, Type::Bool, {Type::Receiver}, 1}},
        {BuiltinScope::Flags, {"containsAny", IrOpcode::NotEqualI32, Type::Bool, {Type::Receiver}, 1}},
        {BuiltinScope::Math, {"abs", IrOpcode::Count, Type::Numeric, {Type::Numeric}, 1, false, Kind::MathAbs}},
        {BuiltinScope::Math,
         {"min", IrOpcode::Count, Type::Ordered, {Type::Ordered, Type::Ordered}, 2, false, Kind::MathMin}},
        {BuiltinScope::Math,
         {"max", IrOpcode::Count, Type::Ordered, {Type::Ordered, Type::Ordered}, 2, false, Kind::MathMax}},
        {BuiltinScope::Unicode, {"normalizeNfc", IrOpcode::UnicodeNormalizeNfc, Type::String, {Type::String}, 1}},
        {BuiltinScope::Unicode, {"normalizeNfd", IrOpcode::UnicodeNormalizeNfd, Type::String, {Type::String}, 1}},
        {BuiltinScope::Unicode, {"isNormalizedNfc", IrOpcode::UnicodeIsNormalizedNfc, Type::Bool, {Type::String}, 1}},
        {BuiltinScope::Unicode, {"isNormalizedNfd", IrOpcode::UnicodeIsNormalizedNfd, Type::Bool, {Type::String}, 1}},
        {BuiltinScope::Global, {"assert", IrOpcode::Assert, Type::Void, {Type::Bool}, 1}},
        {BuiltinScope::StringType,
         {"format", IrOpcode::StringFormat, Type::String, {Type::String, Type::FormatArguments}, 1}},
        {BuiltinScope::FloatType,
         {kBuiltinFloatConstants[0].name, IrOpcode::Count, Type::Receiver, {}, 0, false, Kind::FloatConstant}},
        {BuiltinScope::FloatType,
         {kBuiltinFloatConstants[1].name, IrOpcode::Count, Type::Receiver, {}, 0, false, Kind::FloatConstant}},
        {BuiltinScope::FloatType,
         {kBuiltinFloatConstants[2].name, IrOpcode::Count, Type::Receiver, {}, 0, false, Kind::FloatConstant}},
        {BuiltinScope::FloatType,
         {kBuiltinFloatConstants[3].name, IrOpcode::Count, Type::Receiver, {}, 0, false, Kind::FloatConstant}},
        {BuiltinScope::FloatType,
         {kBuiltinFloatConstants[4].name, IrOpcode::Count, Type::Receiver, {}, 0, false, Kind::FloatConstant}},
        {BuiltinScope::FloatType,
         {kBuiltinFloatConstants[5].name, IrOpcode::Count, Type::Receiver, {}, 0, false, Kind::FloatConstant}},
        {BuiltinScope::FloatType,
         {kBuiltinFloatConstants[6].name, IrOpcode::Count, Type::Receiver, {}, 0, false, Kind::FloatConstant}},
        {BuiltinScope::FloatType,
         {kBuiltinFloatConstants[7].name, IrOpcode::Count, Type::Receiver, {}, 0, false, Kind::FloatConstant}},
        {BuiltinScope::FloatType, {"nan", IrOpcode::Count, Type::Receiver, {}, 0, false, Kind::FloatNaN}},
        {BuiltinScope::FloatType, {"infinity", IrOpcode::Count, Type::Receiver, {}, 0, false, Kind::FloatInfinity}},
        {BuiltinScope::FloatType,
         {"tryFromExact", IrOpcode::FloatTryFromIntegerExact, Type::Bool, {Type::Integer, Type::ReceiverRef}, 2}},
        {BuiltinScope::IntegerType, {"minValue", IrOpcode::Count, Type::Receiver, {}, 0, false, Kind::IntegerConstant}},
        {BuiltinScope::IntegerType, {"maxValue", IrOpcode::Count, Type::Receiver, {}, 0, false, Kind::IntegerConstant}},
        {BuiltinScope::IntegerType,
         {"tryFromExact", IrOpcode::LibraryCall, Type::Bool, {Type::Numeric, Type::ReceiverRef}, 2}},
    });
}

inline constexpr auto kMethods = []() consteval
{
    constexpr auto kCatalog = methodCatalog();
    std::array<BuiltinMethod, kCatalog.size()> methods{};
    for (std::size_t index = 0; index < methods.size(); ++index)
    {
        methods[index] = kCatalog[index].method;
    }
    return methods;
}();

inline constexpr auto kGroups = []() consteval
{
    constexpr auto kCatalog = methodCatalog();
    constexpr auto kScopeCount = static_cast<std::size_t>(BuiltinScope::Global) + 1;
    std::array<std::span<const BuiltinMethod>, kScopeCount> groups{};
    std::size_t start = 0;
    while (start != kCatalog.size())
    {
        std::size_t end = start + 1;
        while (end != kCatalog.size() && kCatalog[end].scope == kCatalog[start].scope)
        {
            ++end;
        }
        groups[static_cast<std::size_t>(kCatalog[start].scope)] = {kMethods.data() + start, end - start};
        start = end;
    }
    return groups;
}();

static_assert(
    []() consteval
    {
        std::size_t count = 0;
        for (const auto group : kGroups)
        {
            count += group.size();
            for (std::size_t index = 0; index < group.size(); ++index)
            {
                if (group[index].name.empty() || group[index].argumentCount > group[index].parameters.size())
                {
                    return false;
                }
                for (std::size_t prior = 0; prior < index; ++prior)
                {
                    if (group[index].name == group[prior].name)
                    {
                        return false;
                    }
                }
            }
        }
        return count == kMethods.size();
    }());
} // namespace builtinDetails

[[nodiscard]] constexpr std::span<const BuiltinMethod> builtinMethods(BuiltinScope scope) noexcept
{
    const auto index = static_cast<std::size_t>(scope);
    return index < builtinDetails::kGroups.size() ? builtinDetails::kGroups[index] : std::span<const BuiltinMethod>{};
}

namespace builtinDetails
{
template <BuiltinScope Scope>
inline constexpr auto kNameLengths = []() consteval
{
    constexpr auto kScopeMethods = builtinMethods(Scope);
    struct Lengths
    {
        std::array<std::size_t, builtinMethods(Scope).size()> values{};
        std::size_t count = 0;
    };
    Lengths lengths;
    for (std::size_t index = 0; index < kScopeMethods.size(); ++index)
    {
        lengths.values[index] = kScopeMethods[index].name.size();
    }
    std::ranges::sort(lengths.values);
    const auto duplicates = std::ranges::unique(lengths.values);
    lengths.count = static_cast<std::size_t>(duplicates.begin() - lengths.values.begin());
    std::ranges::fill(duplicates, std::size_t{0});
    return lengths;
}();

template <BuiltinScope Scope, std::size_t Length, std::size_t Index = 0>
[[nodiscard]] constexpr const BuiltinMethod* findSizedMethod(std::string_view name) noexcept
{
    constexpr auto kScopeMethods = builtinMethods(Scope);
    if constexpr (Index != kScopeMethods.size())
    {
        constexpr auto* kMethod = &kScopeMethods[Index];
        if constexpr (kMethod->name.size() == Length)
        {
            if (name == kMethod->name)
            {
                return kMethod;
            }
        }
        return findSizedMethod<Scope, Length, Index + 1>(name);
    }
    else
    {
        return nullptr;
    }
}

template <BuiltinScope Scope, std::size_t Begin, std::size_t End>
[[nodiscard]] constexpr const BuiltinMethod* findMethodByLength(std::string_view name) noexcept
{
    if constexpr (Begin == End)
    {
        return nullptr;
    }
    else if constexpr (Begin + 1 == End)
    {
        constexpr auto kLength = kNameLengths<Scope>.values[Begin];
        return name.size() == kLength ? findSizedMethod<Scope, kLength>(name) : nullptr;
    }
    else
    {
        constexpr auto kMiddle = Begin + (End - Begin) / 2;
        if (name.size() < kNameLengths<Scope>.values[kMiddle])
        {
            return findMethodByLength<Scope, Begin, kMiddle>(name);
        }
        return findMethodByLength<Scope, kMiddle, End>(name);
    }
}
} // namespace builtinDetails

// Fixed scope and name lengths specialize bounded comparisons. Equal-length
// names retain catalog order; lookup never scans a runtime table or allocates.
template <BuiltinScope Scope>
[[nodiscard]] constexpr const BuiltinMethod* findBuiltinMethod(std::string_view name) noexcept
{
    return builtinDetails::findMethodByLength<Scope, 0, builtinDetails::kNameLengths<Scope>.count>(name);
}

static_assert(findBuiltinMethod<BuiltinScope::FloatType>("pi")->kind == BuiltinMethodKind::FloatConstant);
static_assert(findBuiltinMethod<BuiltinScope::Math>("abs")->kind == BuiltinMethodKind::MathAbs);
static_assert(findBuiltinMethod<BuiltinScope::Float>("missing") == nullptr);
static_assert(findBuiltinMethod<static_cast<BuiltinScope>(255)>("floor") == nullptr);

} // namespace litrity
