#pragma once

#include "Runtime/UnicodeComponent.h"

#include "Runtime/UnicodeCasing.h"
#include "Runtime/UnicodeNormalization.h"
#include "Runtime/UnicodeGrapheme.h"
#include "Runtime/StringGrapheme.h"

#include <limits>
#include <memory_resource>
#include <new>
#include <stdexcept>
#include <string_view>

namespace litrity::unicode::component
{
namespace detail
{

class HostResource final : public std::pmr::memory_resource
{
public:
    explicit HostResource(const Host& host) noexcept
        : host_(host)
    {
    }

private:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        if (auto* result = host_.allocate(host_.state, bytes, alignment))
        {
            return result;
        }
        throw std::bad_alloc{};
    }

    void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override
    {
        host_.deallocate(host_.state, pointer, bytes, alignment);
    }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
    {
        return this == &other;
    }

    const Host& host_;
};

template <Kind kind> Status invoke(const Request* request, const Host* host, Scalars* scalar) noexcept
{
    static_assert(kind == Kind::Casing || kind == Kind::Normalization || kind == Kind::Grapheme);
    if (!request)
    {
        return Status::InvalidInput;
    }
    const auto [operation, input, size, argument, count, pattern, patternSize] = *request;
    if (kindFor(operation) != kind)
    {
        return Status::Unsupported;
    }
    if ((!input && size != 0) || (!pattern && patternSize != 0) || !host || !host->allocate || !host->deallocate ||
        !host->write || !scalar)
    {
        return Status::InvalidInput;
    }
    try
    {
        const std::string_view text(input ? input : "", size);
        HostResource resource(*host);
        if constexpr (kind == Kind::Casing)
        {
            static_cast<void>(argument);
            const auto result = casing::mapDefaultCaseUtf8Owned(
                text,
                operation == Operation::Upper ? casing::DefaultCaseMapping::Upper : casing::DefaultCaseMapping::Lower,
                &resource);
            if (!result)
            {
                switch (result.error())
                {
                case casing::CasingError::OutOfMemory:
                    return Status::OutOfMemory;
                case casing::CasingError::InputTooLarge:
                    return Status::InputTooLarge;
                default:
                    return Status::InvalidInput;
                }
            }
            if (!host->write(host->state, result->data(), result->size()))
            {
                return Status::OutOfMemory;
            }
        }
        else if constexpr (kind == Kind::Normalization)
        {
            static_cast<void>(argument);
            const auto form = operation == Operation::NormalizeNfc || operation == Operation::IsNormalizedNfc
                                  ? normalization::CanonicalNormalizationForm::Nfc
                                  : normalization::CanonicalNormalizationForm::Nfd;
            const auto errorStatus = [](normalization::NormalizationError error)
            {
                switch (error)
                {
                case normalization::NormalizationError::OutOfMemory:
                    return Status::OutOfMemory;
                case normalization::NormalizationError::InputTooLarge:
                    return Status::InputTooLarge;
                default:
                    return Status::InvalidInput;
                }
            };
            if (operation == Operation::IsNormalizedNfc || operation == Operation::IsNormalizedNfd)
            {
                const auto result = normalization::isCanonicalNormalizedUtf8(text, form, &resource);
                if (!result)
                {
                    return errorStatus(result.error());
                }
                scalar->first = *result ? 1 : 0;
                return Status::Ok;
            }
            const auto result = normalization::normalizeCanonicalUtf8Owned(text, form, &resource);
            if (!result)
            {
                return errorStatus(result.error());
            }
            if (!host->write(host->state, result->data(), result->size()))
            {
                return Status::OutOfMemory;
            }
        }
        else
        {
            const auto errorStatus = [](runtime::GraphemeError error)
            {
                switch (error)
                {
                case runtime::GraphemeError::Bounds:
                    return Status::Bounds;
                case runtime::GraphemeError::Overflow:
                    return Status::Overflow;
                default:
                    return Status::InvalidInput;
                }
            };
            if (operation == Operation::GraphemeLength)
            {
                const auto result = runtime::graphemeLength(text);
                if (!result)
                {
                    return errorStatus(result.error());
                }
                scalar->first = *result;
                return Status::Ok;
            }
            if (operation == Operation::GraphemeRange)
            {
                const auto result = runtime::graphemeRange(text, argument, count);
                if (!result)
                {
                    return errorStatus(result.error());
                }
                scalar->first = static_cast<std::uint64_t>(result->data() - text.data());
                scalar->second = result->size();
                return Status::Ok;
            }
            if (operation == Operation::GraphemeFindFirst || operation == Operation::GraphemeFindLast)
            {
                const auto result = runtime::findGrapheme(text,
                                                          std::string_view(pattern ? pattern : "", patternSize),
                                                          operation == Operation::GraphemeFindLast,
                                                          &resource);
                if (!result)
                {
                    return errorStatus(result.error());
                }
                scalar->first = result->value_or(0);
                scalar->second = result->has_value() ? 1 : 0;
                return Status::Ok;
            }
            if (argument > std::numeric_limits<std::size_t>::max())
            {
                return Status::InvalidInput;
            }
            const auto result = grapheme::nextExtendedGraphemeBoundary(text, static_cast<std::size_t>(argument));
            if (!result)
            {
                return Status::InvalidInput;
            }
            scalar->first = *result;
            return Status::Ok;
        }
        if constexpr (kind != Kind::Grapheme)
        {
            scalar->first = 0;
            return Status::Ok;
        }
    }
    catch (const std::bad_alloc&)
    {
        return Status::OutOfMemory;
    }
    catch (const std::length_error&)
    {
        return Status::InputTooLarge;
    }
    catch (...)
    {
        return Status::InternalFailure;
    }
}

template <Kind kind> inline constexpr Api kApi{sizeof(Api), kAbiVersion, kUnicodeVersion, kind, invoke<kind>};
}
}
