#include "Interop/HostSignature.h"

#include "Runtime/OperationFailure.h"
#include "Runtime/LibraryType.h"

#include <algorithm>
#include <array>
#include <new>
#include <stdexcept>
#include <string_view>
#include <cstdint>
#include <limits>

namespace litrity
{
namespace
{
[[nodiscard]] bool identifier(std::string_view value) noexcept
{
    if (value.empty())
    {
        return false;
    }
    const auto start = [](std::uint8_t c)
    {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
    };
    const auto rest = [&](std::uint8_t c)
    {
        return start(c) || (c >= '0' && c <= '9');
    };
    if (!start(static_cast<std::uint8_t>(value.front())))
    {
        return false;
    }
    for (const std::uint8_t c : value.substr(1))
    {
        if (!rest(c))
        {
            return false;
        }
    }
    if (value == "_")
    {
        return false;
    }
    constexpr std::array<std::string_view, 48> kKeywords{
        "and",
        "break",
        "case",
        "const",
        "continue",
        "default",
        "else",
        "elseif",
        "end",
        "entry",
        "enum",
        "false",
        "flags",
        "fn",
        "for",
        "foreach",
        "global",
        "goto",
        "if",
        "in",
        "include",
        "local",
        "map",
        "not",
        "null",
        "or",
        "ref",
        "return",
        "self",
        "static",
        "struct",
        "switch",
        "true",
        "void",
        "while",
        "bool",
        "i8",
        "i16",
        "i32",
        "i64",
        "u8",
        "u16",
        "u32",
        "u64",
        "f32",
        "f64",
        "char",
        "string",
    };
    return std::ranges::find(kKeywords, value) == kKeywords.end();
}

[[nodiscard]] bool providerName(std::string_view value) noexcept
{
    if (value.empty())
    {
        return false;
    }
    const auto alpha = [](std::uint8_t c)
    {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    };
    const std::uint8_t first = static_cast<std::uint8_t>(value.front());
    if (!alpha(first) && (first < '0' || first > '9'))
    {
        return false;
    }
    for (const std::uint8_t c : value.substr(1))
    {
        if (!alpha(c) && (c < '0' || c > '9') && c != '_' && c != '-')
        {
            return false;
        }
    }
    return true;
}

class SignatureReader
{
public:
    explicit SignatureReader(std::string_view text,
                             interop::ParsedHostSignature* output = nullptr,
                             interop::HostSignatureLimits limits = {},
                             bool moduleContainers = false) noexcept
        : text_(text)
        , output_(output)
        , limits_(limits)
        , moduleContainers_(moduleContainers)
    {
    }

    [[nodiscard]] bool resourceLimit() const noexcept
    {
        return resourceLimit_;
    }

    bool parse()
    {
        if (text_.size() > std::uint64_t{1024} * 1024)
        {
            return false;
        }
        const auto separator = text_.find("::");
        const auto open = text_.find('(');
        if (separator == std::string_view::npos || open == std::string_view::npos || open <= separator + 2)
        {
            return false;
        }
        std::string_view module = text_.substr(0, separator);
        for (;;)
        {
            const auto dot = module.find('.');
            if (!identifier(module.substr(0, dot)))
            {
                return false;
            }
            if (dot == std::string_view::npos)
            {
                break;
            }
            module.remove_prefix(dot + 1);
        }
        const auto callable = text_.substr(separator + 2, open - separator - 2);
        const auto dot = callable.find('.');
        if (dot == std::string_view::npos
                ? !identifier(callable)
                : (!identifier(callable.substr(0, dot)) || !identifier(callable.substr(dot + 1))))
        {
            return false;
        }
        if (output_)
        {
            output_->moduleEnd = static_cast<std::uint32_t>(separator);
            output_->callableBegin = static_cast<std::uint32_t>(separator + 2);
            output_->callableEnd = static_cast<std::uint32_t>(open);
        }
        position_ = open + 1;
        if (!consume(")"))
        {
            std::uint32_t count = 0;
            for (;;)
            {
                if (count >= limits_.maximumArguments)
                {
                    resourceLimit_ = true;
                    return false;
                }
                if (++count > 1024)
                {
                    return false;
                }
                auto mode = interop::HostArgumentMode::Value;
                if (consume("cref_"))
                {
                    mode = interop::HostArgumentMode::ConstReference;
                }
                else if (consume("ref_"))
                {
                    mode = interop::HostArgumentMode::MutableReference;
                }
                if (!type(0))
                {
                    return false;
                }
                if (output_)
                {
                    output_->arguments.push_back({mode, lastType_});
                }
                if (consume(")"))
                {
                    break;
                }
                if (!consume(","))
                {
                    return false;
                }
            }
        }
        if (!consume("->"))
        {
            return false;
        }
        const auto begin = position_;
        if (consume("v"))
        {
            if (!emit({.scalar = ValueType::Void}, begin))
            {
                return false;
            }
        }
        else if (!type(0))
        {
            return false;
        }
        if (output_)
        {
            output_->result = lastType_;
        }
        return position_ == text_.size();
    }

private:
    bool consume(std::string_view prefix) noexcept
    {
        if (!text_.substr(position_).starts_with(prefix))
        {
            return false;
        }
        position_ += prefix.size();
        return true;
    }

    bool positive(std::uint64_t& value) noexcept
    {
        value = 0;
        if (position_ == text_.size() || text_[position_] < '1' || text_[position_] > '9')
        {
            return false;
        }
        while (position_ < text_.size() && text_[position_] >= '0' && text_[position_] <= '9')
        {
            const auto digit = static_cast<std::uint64_t>(text_[position_] - '0');
            if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10)
            {
                return false;
            }
            value = value * 10 + digit;
            ++position_;
        }
        return true;
    }

    bool named(bool provider) noexcept
    {
        std::uint64_t length = 0;
        if (!positive(length) || !consume("_") || length > text_.size() - position_)
        {
            return false;
        }
        const auto name = text_.substr(position_, static_cast<std::size_t>(length));
        if (provider ? !providerName(name) : !identifier(name))
        {
            return false;
        }
        position_ += static_cast<std::size_t>(length);
        return true;
    }

    bool emit(interop::HostSignatureType node, std::size_t begin)
    {
        if (typeCount_ >= limits_.maximumTypes)
        {
            resourceLimit_ = true;
            return false;
        }
        if (output_)
        {
            node.begin = static_cast<std::uint32_t>(begin);
            node.end = static_cast<std::uint32_t>(position_);
            lastType_ = typeCount_;
            output_->types.push_back(node);
        }
        ++typeCount_;
        return true;
    }

    bool type(std::uint32_t depth)
    {
        using interop::HostTypeKind;
        const auto begin = position_;
        if (depth > 128)
        {
            return false;
        }
        if (moduleContainers_ && output_ == nullptr && consume("lib_"))
        {
            const bool structure = consume("s");
            if (!structure && !consume("e"))
            {
                return false;
            }
            std::uint64_t kind = 0;
            if (!positive(kind) || kind >= (structure ? static_cast<std::uint64_t>(runtime::LibraryStructKind::Count)
                                                      : static_cast<std::uint64_t>(runtime::LibraryEnumKind::Count)))
            {
                return false;
            }
            return emit({}, begin);
        }
        if (consume("dyn_"))
        {
            if (!type(depth + 1))
            {
                return false;
            }
            return emit({.kind = HostTypeKind::DynamicArray, .first = lastType_}, begin);
        }
        if (consume("fix"))
        {
            std::uint64_t length = 0;
            if (!positive(length) || !consume("_") || !type(depth + 1))
            {
                return false;
            }
            return emit({.kind = HostTypeKind::FixedArray, .first = lastType_, .length = length}, begin);
        }
        if (consume("map_"))
        {
            if (!type(depth + 1))
            {
                return false;
            }
            const auto first = lastType_;
            if (!consume("_") || !type(depth + 1))
            {
                return false;
            }
            return emit({.kind = HostTypeKind::Map, .first = first, .second = lastType_}, begin);
        }
        if (moduleContainers_ && output_ == nullptr && consume("con"))
        {
            std::uint64_t discriminant = 0;
            if (!positive(discriminant) || discriminant > static_cast<std::uint64_t>(ContainerKind::Matrix) ||
                discriminant == static_cast<std::uint64_t>(ContainerKind::FlatMap) || !consume("_") || !type(depth + 1))
            {
                return false;
            }
            const auto kind = static_cast<ContainerKind>(discriminant);
            if (isMapContainerKind(kind) && (!consume("_") || !type(depth + 1)))
            {
                return false;
            }
            return emit({}, begin);
        }
        if (consume("nom_p"))
        {
            std::uint64_t components = 0;
            if (!named(true) || !consume("_m") || !positive(components) || components > text_.size() - position_)
            {
                return false;
            }
            for (std::uint64_t i = 0; i < components; ++i)
            {
                if (!consume("_n") || !named(false))
                {
                    return false;
                }
            }
            if (!consume("_n") || !named(false))
            {
                return false;
            }
            return emit({.kind = HostTypeKind::Nominal}, begin);
        }
        constexpr std::pair<std::string_view, ValueType> tokens[]{{"b8", ValueType::Bool},
                                                                  {"i8", ValueType::I8},
                                                                  {"i16", ValueType::I16},
                                                                  {"i32", ValueType::I32},
                                                                  {"i64", ValueType::I64},
                                                                  {"u8", ValueType::U8},
                                                                  {"u16", ValueType::U16},
                                                                  {"u32", ValueType::U32},
                                                                  {"u64", ValueType::U64},
                                                                  {"f32", ValueType::F32},
                                                                  {"f64", ValueType::F64},
                                                                  {"c32", ValueType::Char},
                                                                  {"str", ValueType::String}};
        for (auto [token, valueType] : tokens)
        {
            if (consume(token))
            {
                return emit({.scalar = valueType}, begin);
            }
        }
        return false;
    }

    std::string_view text_;
    interop::ParsedHostSignature* output_;
    interop::HostSignatureLimits limits_;
    std::size_t position_ = 0;
    interop::HostTypeId lastType_ = interop::kInvalidHostType;
    std::uint32_t typeCount_ = 0;
    bool resourceLimit_ = false;
    bool moduleContainers_ = false;
};

}

bool interop::isCanonicalHostIdentifier(std::string_view value) noexcept
{
    return identifier(value);
}

bool interop::isCanonicalHostProvider(std::string_view provider) noexcept
{
    return providerName(provider);
}

bool isCanonicalHostSignature(std::string_view signature) noexcept
{
    return SignatureReader(signature, nullptr, {.maximumTypes = std::numeric_limits<std::uint32_t>::max()}).parse();
}

std::expected<void, interop::HostSignatureError> interop::validateHostSignature(std::string_view signature,
                                                                                HostSignatureLimits limits) noexcept
{
    if (!limits.memoryResource)
    {
        return std::unexpected(HostSignatureError::InvalidSignature);
    }
    if (signature.size() > std::min<std::uintmax_t>(limits.maximumBytes, std::uint64_t{1024} * 1024U))
    {
        return std::unexpected(HostSignatureError::ResourceLimit);
    }
    SignatureReader reader(signature, nullptr, limits);
    if (!reader.parse())
    {
        return std::unexpected(reader.resourceLimit() ? HostSignatureError::ResourceLimit
                                                      : HostSignatureError::InvalidSignature);
    }
    return {};
}

std::expected<void, interop::HostSignatureError> interop::validateModuleSignature(std::string_view signature,
                                                                                  HostSignatureLimits limits) noexcept
{
    if (!limits.memoryResource)
    {
        return std::unexpected(HostSignatureError::InvalidSignature);
    }
    if (signature.size() > std::min<std::uintmax_t>(limits.maximumBytes, std::uint64_t{1024} * 1024U))
    {
        return std::unexpected(HostSignatureError::ResourceLimit);
    }
    SignatureReader reader(signature, nullptr, limits, true);
    if (!reader.parse())
    {
        return std::unexpected(reader.resourceLimit() ? HostSignatureError::ResourceLimit
                                                      : HostSignatureError::InvalidSignature);
    }
    return {};
}

std::expected<interop::ParsedHostSignature, interop::HostSignatureError>
interop::parseHostSignature(std::string_view signature, HostSignatureLimits limits) noexcept
{
    if (!limits.memoryResource)
    {
        return std::unexpected(HostSignatureError::InvalidSignature);
    }
    if (signature.size() > std::min<std::uintmax_t>(limits.maximumBytes, std::uint64_t{1024} * 1024U))
    {
        return std::unexpected(HostSignatureError::ResourceLimit);
    }
    try
    {
        ParsedHostSignature result(limits.memoryResource);
        SignatureReader reader(signature, &result, limits);
        if (!reader.parse())
        {
            return std::unexpected(reader.resourceLimit() ? HostSignatureError::ResourceLimit
                                                          : HostSignatureError::InvalidSignature);
        }
        result.text.assign(signature);
        return result;
    }
    catch (const runtime::OperationFailure& cause)
    {
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(HostSignatureError::OutOfMemory);
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(HostSignatureError::ResourceLimit);
        default:
            return std::unexpected(HostSignatureError::InternalFailure);
        }
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(HostSignatureError::OutOfMemory);
    }
    catch (const std::length_error&)
    {
        return std::unexpected(HostSignatureError::ResourceLimit);
    }
    catch (...)
    {
        return std::unexpected(HostSignatureError::InternalFailure);
    }
}

}
