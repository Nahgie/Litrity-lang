#pragma once

#include "Interop/TextCodec.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace litrity::interop
{

// Source-only C++ connection helper, not a Litrity ownership type or binary ABI.
// Owns validated immutable UTF-8. A borrowed view must not outlive/move its owner.
class Utf8Text
{
public:
    Utf8Text(const Utf8Text&) = default;
    Utf8Text& operator=(const Utf8Text&) = default;

    Utf8Text(Utf8Text&& other) noexcept
        : bytes_(std::move(other.bytes_))
    {
        other.bytes_.clear();
    }

    Utf8Text& operator=(Utf8Text&& other) noexcept
    {
        if (this != &other)
        {
            bytes_ = std::move(other.bytes_);
            other.bytes_.clear();
        }
        return *this;
    }

    [[nodiscard]] static std::expected<Utf8Text, litrity_text_status>
    fromUtf8(std::string_view input, std::uint64_t maximumBytes = kMaximumBytes) noexcept
    {
        return fromEncoded<litrity_text_copy_utf8>(input.data(), input.size(), maximumBytes);
    }

    [[nodiscard]] static std::expected<Utf8Text, litrity_text_status>
    fromUtf8(std::u8string_view input, std::uint64_t maximumBytes = kMaximumBytes) noexcept
    {
        return fromEncoded<litrity_text_copy_utf8>(input.data(), input.size(), maximumBytes);
    }

    [[nodiscard]] static std::expected<Utf8Text, litrity_text_status>
    fromUtf16(std::u16string_view input, std::uint64_t maximumBytes = kMaximumBytes) noexcept
    {
        static_assert(sizeof(char16_t) == 2);
        return fromEncoded<litrity_text_utf16_to_utf8>(input.data(), input.size(), maximumBytes);
    }

    [[nodiscard]] static std::expected<Utf8Text, litrity_text_status>
    fromCp949(std::string_view input, std::uint64_t maximumBytes = kMaximumBytes) noexcept
    {
        return fromEncoded<litrity_text_cp949_to_utf8>(input.data(), input.size(), maximumBytes);
    }

    [[nodiscard]] std::string_view view() const& noexcept
    {
        return bytes_;
    }

    std::string_view view() const&& = delete;

    [[nodiscard]] std::expected<std::u16string, litrity_text_status> toUtf16() const noexcept
    {
        return convert<std::u16string, litrity_text_utf8_to_utf16>(bytes_.data(), bytes_.size(), kMaximumBytes / 2);
    }

    [[nodiscard]] std::expected<std::string, litrity_text_status> toCp949() const noexcept
    {
        return convert<std::string, litrity_text_utf8_to_cp949>(bytes_.data(), bytes_.size(), kMaximumBytes);
    }

private:
    static constexpr std::uint64_t kMaximumBytes =
        static_cast<std::uint64_t>(std::numeric_limits<std::ptrdiff_t>::max());
    using Converter =
        litrity_text_status (*)(const void*, std::uint64_t, void*, std::uint64_t, std::uint64_t*) noexcept;

    explicit Utf8Text(std::string bytes) noexcept
        : bytes_(std::move(bytes))
    {
    }

    template <typename String, Converter converter>
    static std::expected<String, litrity_text_status>
    convert(const void* input, std::uint64_t length, std::uint64_t maximum) noexcept
    {
        try
        {
            std::uint64_t required = 0;
            auto status = converter(input, length, nullptr, 0, &required);
            if (status != LITRITY_TEXT_OK)
            {
                return std::unexpected(status);
            }
            // The string constructor reports its own capacity limit through length_error.
            if (required > maximum || !std::in_range<std::size_t>(required))
            {
                return std::unexpected(LITRITY_TEXT_RESOURCE_LIMIT);
            }
            if constexpr (converter == litrity_text_copy_utf8)
            {
                // The sizing call validated the original bytes. Copy them directly into the owned string.
                const auto* bytes = required == 0 ? "" : static_cast<const char*>(input);
                return std::expected<String, litrity_text_status>(
                    std::in_place, bytes, static_cast<std::size_t>(required));
            }
            else
            {
                String result(static_cast<std::size_t>(required), typename String::value_type{});
                status = converter(input, length, result.data(), required, &required);
                if (status != LITRITY_TEXT_OK)
                {
                    return std::unexpected(status);
                }
                return result;
            }
        }
        catch (const std::bad_alloc&)
        {
            return std::unexpected(LITRITY_TEXT_OUT_OF_MEMORY);
        }
        catch (const std::length_error&)
        {
            return std::unexpected(LITRITY_TEXT_RESOURCE_LIMIT);
        }
        catch (...)
        {
            return std::unexpected(LITRITY_TEXT_INTERNAL_ERROR);
        }
    }

    template <Converter converter>
    static std::expected<Utf8Text, litrity_text_status>
    fromEncoded(const void* input, std::uint64_t length, std::uint64_t maximum) noexcept
    {
        // Each supported inbound encoding produces at least one UTF-8 byte
        // per input byte (UTF-8/CP949) or per input unit (UTF-16).
        if (length > maximum)
        {
            return std::unexpected(LITRITY_TEXT_RESOURCE_LIMIT);
        }
        auto result = convert<std::string, converter>(input, length, maximum);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        return Utf8Text(std::move(*result));
    }

    std::string bytes_;
};

} // namespace litrity::interop
