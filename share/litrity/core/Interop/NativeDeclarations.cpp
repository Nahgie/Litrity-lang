#include "Interop/NativeDeclarations.h"
#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <array>
#include <bit>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>
#include <cstdint>
#include <limits>

namespace litrity::interop
{
namespace
{
std::unexpected<NativeHeaderError> validationFailure(NativeHeaderErrorKind kind)
{
    return std::unexpected(NativeHeaderError{.kind = kind, .detail = {}});
}

bool validDeclarationFlags(const NativeDeclaration& declaration) noexcept
{
    if (declaration.kind == NativeDeclarationKind::Function && declaration.externalLinkage &&
        declaration.languageLinkage != NativeLanguageLinkage::C &&
        declaration.languageLinkage != NativeLanguageLinkage::Cpp)
    {
        return false;
    }
    return (!declaration.isUnion || declaration.kind == NativeDeclarationKind::Record) &&
           (!declaration.isBitField || declaration.kind == NativeDeclarationKind::Field) &&
           (!(declaration.isStaticMethod || declaration.isConstMethod) ||
            declaration.kind == NativeDeclarationKind::Method);
}

bool validReference(const NativeTypeDescription& type, std::span<const NativeTypeShape> shapes) noexcept
{
    if (type.shape == kInvalidNativeTypeShape)
    {
        return true;
    }
    if (type.shape >= shapes.size())
    {
        return false;
    }
    const auto kind = shapes[type.shape].kind;
    switch (type.kind)
    {
    case NativeTypeKind::Pointer:
    case NativeTypeKind::LValueReference:
    case NativeTypeKind::RValueReference:
        return kind == NativeTypeShapeKind::Indirection;
    case NativeTypeKind::Array:
        return kind == NativeTypeShapeKind::Array;
    case NativeTypeKind::Enum:
        return kind == NativeTypeShapeKind::Enum;
    case NativeTypeKind::Function:
        return kind == NativeTypeShapeKind::Function;
    default:
        return false;
    }
}

std::expected<void, NativeHeaderError> validateShapes(std::span<const NativeTypeShape> shapes)
{
    if (shapes.empty())
    {
        return {};
    }
    if (shapes.size() > kMaximumNativeTypeShapes)
    {
        return validationFailure(NativeHeaderErrorKind::ResourceLimitExceeded);
    }
    for (const auto& shape : shapes)
    {
        if (shape.kind > NativeTypeShapeKind::Function ||
            (shape.kind != NativeTypeShapeKind::Array &&
             shape.arrayExtent != std::numeric_limits<std::uint64_t>::max()) ||
            (shape.kind != NativeTypeShapeKind::Function &&
             (shape.callingConvention != 0 || shape.variadic || !shape.parameters.empty())))
        {
            return validationFailure(NativeHeaderErrorKind::InvalidConfiguration);
        }
        if (shape.parameters.size() > kMaximumNativeParameters)
        {
            return validationFailure(NativeHeaderErrorKind::ResourceLimitExceeded);
        }
        if (!validReference(shape.element, shapes) || !std::ranges::all_of(shape.parameters,
                                                                           [&](const auto& parameter)
                                                                           {
                                                                               return validReference(parameter, shapes);
                                                                           }))
        {
            return validationFailure(NativeHeaderErrorKind::InvalidConfiguration);
        }
    }
    // Iterative, memoized longest-path validation. Shared subgraphs cannot hide
    // excessive depth by having been visited earlier through a shorter path.
    // Zero is unseen, UINT8_MAX is active, and 1..64 is a completed depth.
    std::vector<std::uint8_t> depths(shapes.size());

    struct Frame
    {
        std::uint32_t node;
        std::uint32_t next = 0;
        std::uint8_t depth = 1;
    };

    std::array<Frame, kMaximumNativeTypeDepth> frames{};
    for (std::uint32_t node = 0; node < shapes.size(); ++node)
    {
        if (depths[node] != 0)
        {
            continue;
        }
        std::size_t active = 1;
        frames[0] = {node};
        depths[node] = (+std::numeric_limits<std::uint8_t>::max());
        while (active != 0)
        {
            auto& frame = frames[active - 1];
            const auto& shape = shapes[frame.node];
            if (frame.next > shape.parameters.size())
            {
                depths[frame.node] = frame.depth;
                --active;
                if (active != 0)
                {
                    frames[active - 1].depth =
                        std::max(frames[active - 1].depth, static_cast<std::uint8_t>(frame.depth + 1));
                }
            }
            else
            {
                const auto child = frame.next == 0 ? shape.element.shape : shape.parameters[frame.next - 1].shape;
                ++frame.next;
                if (child == kInvalidNativeTypeShape)
                {
                    continue;
                }
                switch (depths[child])
                {
                case (+std::numeric_limits<std::uint8_t>::max()):
                    return validationFailure(NativeHeaderErrorKind::InvalidConfiguration);
                case 0:
                    if (active == frames.size())
                    {
                        return validationFailure(NativeHeaderErrorKind::ResourceLimitExceeded);
                    }
                    depths[child] = (+std::numeric_limits<std::uint8_t>::max());
                    frames[active++] = {child};
                    break;
                default:
                    frame.depth = std::max(frame.depth, static_cast<std::uint8_t>(depths[child] + 1));
                    break;
                }
            }
            if (active != 0 && frames[active - 1].depth > kMaximumNativeTypeDepth)
            {
                return validationFailure(NativeHeaderErrorKind::ResourceLimitExceeded);
            }
        }
    }
    return {};
}

class DeclarationValidator
{
public:
    explicit DeclarationValidator(std::span<const NativeTypeShape> shapes) noexcept
        : shapes_(shapes)
    {
    }

    [[nodiscard]] bool charge(std::size_t count) noexcept
    {
        if (count > kMaximumNativeDeclarationBytes - bytes_)
        {
            return limitExceeded();
        }
        bytes_ += count;
        return true;
    }

    [[nodiscard]] bool text(std::string_view value) noexcept
    {
        if (value.size() > kMaximumNativeStringBytes)
        {
            return limitExceeded();
        }
        return charge(value.size()) && value.find('\0') == std::string_view::npos && unicode::isValidUtf8(value);
    }

    [[nodiscard]] bool type(const NativeTypeDescription& type) noexcept
    {
        return type.kind <= NativeTypeKind::WideCharacter &&
               (!type.isPlainData || type.kind == NativeTypeKind::Record) &&
               (type.alignment == 0 || std::has_single_bit(type.alignment)) && charge(32) &&
               validReference(type, shapes_) && text(type.spelling) && text(type.declarationIdentity) &&
               text(type.pointeeSpelling);
    }

    [[nodiscard]] NativeHeaderErrorKind error() const noexcept
    {
        return error_;
    }

private:
    bool limitExceeded() noexcept
    {
        error_ = NativeHeaderErrorKind::ResourceLimitExceeded;
        return false;
    }

    std::span<const NativeTypeShape> shapes_;
    std::size_t bytes_ = 0;
    NativeHeaderErrorKind error_ = NativeHeaderErrorKind::InvalidConfiguration;
};
} // namespace

std::expected<void, NativeHeaderError> validateNativeDeclarations(const NativeDeclarationSet& set) noexcept
{
    try
    {
        if (set.declarations.size() > kMaximumNativeDeclarations)
        {
            return validationFailure(NativeHeaderErrorKind::ResourceLimitExceeded);
        }
        if (auto result = validateShapes(set.shapes); !result)
        {
            return result;
        }
        DeclarationValidator validator(set.shapes);
        for (const auto& declaration : set.declarations)
        {
            if (declaration.kind > NativeDeclarationKind::Field || declaration.access > NativeMemberAccess::Private ||
                !validDeclarationFlags(declaration) || !validator.charge(64) ||
                !validator.text(declaration.canonicalIdentity) || !validator.text(declaration.qualifiedName) ||
                !validator.text(declaration.mangledName) || !validator.type(declaration.type) ||
                !validator.type(declaration.result))
            {
                return validationFailure(validator.error());
            }
            if (declaration.parameters.size() > kMaximumNativeParameters)
            {
                return validationFailure(NativeHeaderErrorKind::ResourceLimitExceeded);
            }
            for (const auto& parameter : declaration.parameters)
            {
                if (!validator.type(parameter))
                {
                    return validationFailure(validator.error());
                }
            }
        }
        for (const auto& shape : set.shapes)
        {
            if (!validator.charge(32) || !validator.type(shape.element))
            {
                return validationFailure(validator.error());
            }
            for (const auto& parameter : shape.parameters)
            {
                if (!validator.type(parameter))
                {
                    return validationFailure(validator.error());
                }
            }
        }
        return {};
    }
    catch (const std::length_error&)
    {
        return validationFailure(NativeHeaderErrorKind::ResourceLimitExceeded);
    }
    catch (const std::bad_alloc&)
    {
        return validationFailure(NativeHeaderErrorKind::OutOfMemory);
    }
    catch (...)
    {
        return validationFailure(NativeHeaderErrorKind::InternalFailure);
    }
}

} // namespace litrity::interop
