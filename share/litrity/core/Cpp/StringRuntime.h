#pragma once

#include <array>
#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include "Cpp/StringValue.h"
#include "Runtime/ScalarText.h"
#include "Runtime/StringFind.h"
#include "Runtime/StringRange.h"
#include "Runtime/StringReplace.h"
#include "Runtime/UnicodeCore.h"

namespace litrity::cpp_runtime
{

[[nodiscard]] inline std::expected<String, DiagnosticCode> concatenate(MemoryDomain& memory,
                                                                       std::span<const String* const> parts) noexcept
{
    std::size_t size = 0;
    const String* only = nullptr;
    std::size_t nonempty = 0;
    for (const auto* part : parts)
    {
        const auto length = part->view().size();
        if (length > std::numeric_limits<std::size_t>::max() - size)
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        size += length;
        if (length != 0)
        {
            only = part;
            ++nonempty;
        }
    }
    if (nonempty == 1)
    {
        return only->clone();
    }
    return String::create(memory,
                          size,
                          [parts](std::span<char> output) noexcept
                          {
                              auto cursor = output.begin();
                              for (const auto* part : parts)
                              {
                                  cursor = std::ranges::copy(part->view(), cursor).out;
                              }
                          });
}

template <std::size_t Count>
[[nodiscard]] inline std::expected<String, DiagnosticCode>
concatenate(MemoryDomain& memory, const std::array<const String*, Count>& parts) noexcept
{
    if constexpr (Count < 2 || Count > 8)
    {
        return concatenate(memory, std::span<const String* const>(parts.data(), parts.size()));
    }
    else
    {
        if constexpr (Count == 2)
        {
            if (auto extended = parts[0]->appendIntoPadding(memory, *parts[1]))
            {
                return std::move(*extended);
            }
        }
        // Preserve the emitter's bounded arity without copying its pointer array.
        // The fill still rereads each source after any allocation callback.
        const auto partSpan = std::span<const String* const, Count>(parts);
        std::size_t size = 0;
        const String* only = nullptr;
        std::size_t nonempty = 0;
        for (const auto* part : partSpan)
        {
            const auto length = part->view().size();
            if (length > std::numeric_limits<std::size_t>::max() - size)
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            size += length;
            if (length != 0)
            {
                only = part;
                ++nonempty;
            }
        }
        if (nonempty == 1)
        {
            return only->clone();
        }
        return String::create(memory,
                              size,
                              [partSpan](std::span<char> output) noexcept
                              {
                                  auto cursor = output.begin();
                                  for (const auto* part : partSpan)
                                  {
                                      cursor = std::ranges::copy(part->view(), cursor).out;
                                  }
                              });
    }
}

// The generated plan indexes a small set of captured owners. Measure each
// owner once; resolve its byte view again after allocating the result.
template <std::size_t Fields, std::size_t Count>
[[nodiscard]] consteval auto concatOccurrences(const std::array<std::uint8_t, Count>& order)
{
    std::array<std::size_t, Fields> counts{};
    for (const auto index : order)
    {
        ++counts.at(index);
    }
    return counts;
}

struct ConcatCopy
{
    // end == 0 selects a field. Otherwise [first, end) names completed copies.
    std::uint8_t first;
    std::uint8_t end;
};

// The plan copies from a captured field or a completed prefix, both disjoint
// from the destination. The two stores may overlap each other. They write the
// same bytes in the overlap and never extend beyond the piece.
template <std::size_t Width>
void copyConcatEnds(char* destination, std::string_view bytes) noexcept
{
    const auto tail = bytes.size() - Width;
    std::memcpy(destination, bytes.data(), Width);
    std::memcpy(destination + tail, bytes.data() + tail, Width);
}

inline void copyConcatPiece(char* destination, std::string_view bytes) noexcept
{
    const auto size = bytes.size();
    if (size > 128)
    {
        std::memcpy(destination, bytes.data(), size);
    }
    else if (size >= 64)
    {
        copyConcatEnds<64>(destination, bytes);
    }
    else if (size >= 32)
    {
        copyConcatEnds<32>(destination, bytes);
    }
    else if (size >= 16)
    {
        copyConcatEnds<16>(destination, bytes);
    }
    else if (size >= 8)
    {
        copyConcatEnds<8>(destination, bytes);
    }
    else if (size >= 4)
    {
        copyConcatEnds<4>(destination, bytes);
    }
    else if (size >= 2)
    {
        copyConcatEnds<2>(destination, bytes);
    }
    else if (size == 1)
    {
        *destination = bytes.front();
    }
}

template <std::size_t Count, std::size_t Fields>
void copyIndexed(std::span<char> output,
                 const std::array<std::string_view, Fields>& views,
                 const std::array<ConcatCopy, Count>& copies) noexcept
{
    std::array<char*, Count> starts;
    auto* cursor = output.data();
    for (std::size_t i = 0; i < Count; ++i)
    {
        starts[i] = cursor;
        const auto [first, end] = copies[i];
        const auto bytes = end == 0 ? views[first] : std::string_view(starts[first], starts[end]);
        copyConcatPiece(cursor, bytes);
        cursor += bytes.size();
    }
}

template <std::size_t Count, std::size_t Fields>
void copyIndexed(std::span<char> output,
                 const std::array<std::string_view, Fields>& views,
                 const std::array<std::uint8_t, Count>& order) noexcept
{
    auto* cursor = output.data();
    for (const auto index : order)
    {
        const auto bytes = views[index];
        std::char_traits<char>::copy(cursor, bytes.data(), bytes.size());
        cursor += bytes.size();
    }
}

template <std::size_t Fields, std::size_t Count, typename Step>
[[nodiscard]] std::expected<String, DiagnosticCode>
concatenateIndexed(MemoryDomain& memory,
                   const std::array<const String*, Fields>& fields,
                   const std::array<Step, Count>& order,
                   const std::array<std::size_t, Fields>& occurrences) noexcept
{
    std::size_t size = 0;
    std::size_t nonempty = 0;
    const String* only = nullptr;
    for (std::size_t index = 0; index < Fields; ++index)
    {
        const auto length = fields[index]->view().size();
        if (length != 0 && occurrences[index] != 0)
        {
            // If all three operands are below 2^k, the product plus the
            // running size is at most (2^k - 1) * 2^k and fits in 2k bits.
            constexpr auto shortLimit = std::size_t{1} << (std::numeric_limits<std::size_t>::digits / 2);
            if ((size | length | occurrences[index]) >= shortLimit &&
                length > (std::numeric_limits<std::size_t>::max() - size) / occurrences[index])
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            size += length * occurrences[index];
            nonempty += occurrences[index];
            only = fields[index];
        }
    }
    if (nonempty == 1)
    {
        return only->clone();
    }
    return String::createReusingBuffer(memory,
                                       size,
                                       [&](std::span<char> output) noexcept
                                       {
                                           if (output.empty())
                                           {
                                               return;
                                           }
                                           std::array<std::string_view, Fields> views;
                                           std::ranges::transform(fields,
                                                                  views.begin(),
                                                                  [](const String* field)
                                                                  {
                                                                      const auto view = field->view();
                                                                      return view.empty() ? std::string_view("") : view;
                                                                  });
                                           copyIndexed(output, views, order);
                                       });
}

// A single nonempty field can outlive the join by sharing its literal bytes.
class PrintLiteral
{
public:
    template <std::size_t Size>
    explicit consteval PrintLiteral(const char (&text)[Size]) noexcept
        : bytes_(text, Size - (text[Size - 1] == '\0'))
    {
    }

    [[nodiscard]] constexpr std::string_view view() const noexcept
    {
        return bytes_;
    }

private:
    std::string_view bytes_;
};

namespace print_field_detail
{
template <class T> [[nodiscard]] decltype(auto) prepare(const T& field) noexcept
{
    if constexpr (Integer<T>)
    {
        return String::DecimalBuffer(field);
    }
    else
    {
        return (field);
    }
}

[[nodiscard]] inline const String& owner(const String& field) noexcept
{
    return field;
}

[[nodiscard]] inline String owner(PrintLiteral literal) noexcept
{
    return String::literal(literal.view());
}

[[nodiscard]] inline String owner(const String::DecimalBuffer& digits) noexcept
{
    return String(std::in_place_type<std::string_view>, digits.view());
}

template <class First, class... Tail>
[[nodiscard]] std::expected<void, DiagnosticCode>
joinPrepared(MemoryDomain& memory, String& result, const First& first, const Tail&... tail) noexcept
{
    const auto join = [&](const auto&... owners)
    {
        return concatenate(memory, std::array{&owners...});
    };
    const auto fallback = [&](const auto& prefix) -> std::expected<void, DiagnosticCode>
    {
        auto value = join(owner(prefix), owner(tail)...);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        result = std::move(*value);
        return {};
    };
    if constexpr (Integer<First>)
    {
        if (result.tryJoinBoundedDecimal(first, tail.view()...))
        {
            return {};
        }
        const String::DecimalBuffer digits(first);
        if constexpr (sizeof...(Tail) == 1)
        {
            return result.assignDecimalSuffix(memory, digits, owner(tail)...);
        }
        else
        {
            return fallback(digits);
        }
    }
    else
    {
        if (result.tryJoinInline(first.view(), tail.view()...))
        {
            return {};
        }
        return fallback(first);
    }
}
}

template <class T>
concept PrintField = std::same_as<T, String> || std::same_as<T, PrintLiteral> || Integer<T>;

template <PrintField First, PrintField... Fields>
[[nodiscard]] std::expected<void, DiagnosticCode>
joinPrintFields(MemoryDomain& memory, String& result, const First& first, const Fields&... fields) noexcept
{
    return print_field_detail::joinPrepared(memory, result, first, print_field_detail::prepare(fields)...);
}

struct StringAppendFailure
{
    DiagnosticCode code;
    bool atAssignment;
};

// The scratch and the destination are distinct verified registers. Preserve
// the original retirement points even when an allocation or retain fails.
[[nodiscard]] inline std::expected<void, StringAppendFailure>
completeStringAppend(MemoryDomain& memory, String& left, const String& right, String& scratch) noexcept
{
    if (scratch.view().empty())
    {
        const auto grown = left.tryGrowForAppend(memory, right);
        if (!grown)
        {
            return std::unexpected(StringAppendFailure{grown.error(), false});
        }
        if (*grown)
        {
            return {};
        }
    }
    auto value = concatenate(memory, std::array<const String*, 2>{&left, &right});
    if (!value)
    {
        return std::unexpected(StringAppendFailure{value.error(), false});
    }
    scratch = std::move(*value);
    auto assigned = scratch.clone();
    if (!assigned)
    {
        return std::unexpected(StringAppendFailure{assigned.error(), true});
    }
    left = std::move(*assigned);
    return {};
}

[[nodiscard]] inline std::expected<bool, DiagnosticCode>
stringContains(MemoryDomain& memory, const String& text, const String& pattern) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            return runtime::containsExact(text.view(), pattern.view(), &memory);
        });
}

[[nodiscard]] inline std::expected<bool, DiagnosticCode> stringFind(MemoryDomain& memory,
                                                                    const String& text,
                                                                    const String& pattern,
                                                                    std::uint64_t& output,
                                                                    bool codepoints,
                                                                    bool last) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            const auto found = runtime::findString(text.view(), pattern.view(), codepoints, last, &memory);
            if (found)
            {
                output = *found;
            }
            return found.has_value();
        });
}

[[nodiscard]] inline std::expected<String, DiagnosticCode> stringSubstring(
    MemoryDomain& memory, const String& text, std::uint64_t start, std::uint64_t count, bool codepoints) noexcept
{
    const auto selected = runtime::stringRange(text.view(), start, count, codepoints);
    if (!selected)
    {
        return std::unexpected(selected.error() == runtime::StringRangeError::Overflow
                                   ? DiagnosticCode::IntegerOverflow
                                   : DiagnosticCode::BoundsViolation);
    }
    if (selected->size() == text.view().size())
    {
        return text.clone();
    }
    // A compact independent slice does not retain a potentially huge source.
    return String::copy(memory, *selected);
}

[[nodiscard]] inline std::uint64_t stringLength(const String& text, bool codepoints) noexcept
{
    const auto bytes = text.view();
    if (!codepoints)
    {
        return static_cast<std::uint64_t>(bytes.size());
    }
    return unicode::countUtf8Scalars(bytes);
}

template <bool Codepoints, Integer Index>
[[nodiscard]] std::expected<std::conditional_t<Codepoints, std::uint32_t, std::uint8_t>, DiagnosticCode>
stringIndex(std::string_view bytes, Index index) noexcept
{
    if constexpr (std::is_signed_v<Index>)
    {
        if (index < 0)
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
    }
    const auto position = static_cast<std::uint64_t>(index);
    if (position >= bytes.size())
    {
        return std::unexpected(DiagnosticCode::BoundsViolation);
    }
    if constexpr (!Codepoints)
    {
        return static_cast<std::uint8_t>(bytes[static_cast<std::size_t>(position)]);
    }
    else
    {
        std::size_t cursor = 0;
        for (std::uint64_t count = 0; cursor < bytes.size(); ++count)
        {
            const auto decoded = unicode::decodeUtf8(bytes, cursor);
            if (!decoded)
            {
                return std::unexpected(DiagnosticCode::InternalFailure);
            }
            if (count == position)
            {
                return decoded->scalar;
            }
            cursor += decoded->width;
        }
        return std::unexpected(DiagnosticCode::BoundsViolation);
    }
}

template <bool Codepoints, Integer Index>
[[nodiscard]] std::expected<std::conditional_t<Codepoints, std::uint32_t, std::uint8_t>, DiagnosticCode>
stringIndex(const String& text, Index index) noexcept
{
    if constexpr (std::is_signed_v<Index>)
    {
        if (index < 0)
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
    }
    return stringIndex<Codepoints>(text.view(), static_cast<std::uint64_t>(index));
}

[[nodiscard]] inline std::expected<bool, DiagnosticCode>
stringNext(const String& text, std::uint64_t& cursor, std::uint32_t& scalar) noexcept
{
    const auto step = runtime::advanceCodepoint(text.view(), cursor);
    if (step.status < 0)
    {
        return std::unexpected(DiagnosticCode::BoundsViolation);
    }
    cursor = step.next;
    scalar = step.scalar;
    return step.status != 0;
}

[[nodiscard]] inline std::expected<String, DiagnosticCode>
stringTrim(MemoryDomain& memory, const String& input, bool start, bool end) noexcept
{
    const auto text = input.view();
    std::size_t first = 0;
    std::size_t last = text.size();
    if (start)
    {
        while (first < last)
        {
            const auto decoded = unicode::decodeUtf8(text, first);
            if (!decoded)
            {
                return std::unexpected(DiagnosticCode::InternalFailure);
            }
            if (!unicode::isWhiteSpace(decoded->scalar))
            {
                break;
            }
            first += decoded->width;
        }
    }
    if (end)
    {
        while (last > first)
        {
            auto previous = last - 1;
            while (previous > first && (static_cast<std::uint8_t>(text[previous]) & 0xc0U) == 0x80U)
            {
                --previous;
            }
            const auto decoded = unicode::decodeUtf8(text, previous);
            if (!decoded || decoded->width != last - previous)
            {
                return std::unexpected(DiagnosticCode::InternalFailure);
            }
            if (!unicode::isWhiteSpace(decoded->scalar))
            {
                break;
            }
            last = previous;
        }
    }
    if (first == 0 && last == text.size())
    {
        return input.clone();
    }
    return String::copy(memory, text.substr(first, last - first));
}

[[nodiscard]] inline std::expected<String, DiagnosticCode> stringReplace(
    MemoryDomain& memory, const String& input, const String& search, const String& replacement, bool firstOnly) noexcept
{
    const auto text = input.view();
    const auto pattern = search.view();
    const auto with = replacement.view();
    if (pattern.empty())
    {
        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
    }
    if (pattern.size() > text.size() || pattern == with)
    {
        return input.clone();
    }
    if (pattern.size() == 1 && with.size() == 1)
    {
        const auto first = text.find(pattern.front());
        if (first == std::string_view::npos)
        {
            return input.clone();
        }
        return String::createReusingBuffer(
            memory,
            text.size(),
            [&](std::span<char> output) noexcept
            {
                runtime::copyReplacingByte(output.data(), text, first, pattern.front(), with.front(), firstOnly);
            });
    }
    return containAllocation(
        [&]() -> std::expected<String, DiagnosticCode>
        {
            const runtime::BytePattern prepared(pattern, &memory);
            const auto first = prepared.find(text);
            if (first == std::string_view::npos)
            {
                return input.clone();
            }
            auto size = text.size();
            if (with.size() != pattern.size())
            {
                for (auto match = first; match != std::string_view::npos;
                     match = prepared.find(text, match + pattern.size()))
                {
                    if (with.size() > pattern.size())
                    {
                        const auto growth = with.size() - pattern.size();
                        if (growth > std::numeric_limits<std::size_t>::max() - size)
                        {
                            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                        }
                        size += growth;
                    }
                    else
                    {
                        size -= pattern.size() - with.size();
                    }
                    if (firstOnly)
                    {
                        break;
                    }
                }
            }
            // Reuse the prepared pattern to fill the final buffer.
            return String::create(
                memory,
                size,
                [&](std::span<char> output) noexcept
                {
                    std::size_t cursor = 0;
                    auto destination = output.begin();
                    for (auto match = first; match != std::string_view::npos; match = prepared.find(text, cursor))
                    {
                        destination = std::ranges::copy(text.substr(cursor, match - cursor), destination).out;
                        destination = std::ranges::copy(with, destination).out;
                        cursor = match + pattern.size();
                        if (firstOnly)
                        {
                            break;
                        }
                    }
                    std::ranges::copy(text.substr(cursor), destination);
                });
        });
}

[[nodiscard]] inline std::expected<String, DiagnosticCode>
scalarString(MemoryDomain& memory, std::uint64_t bits, runtime::ScalarTextKind kind) noexcept
{
    const auto text = runtime::scalarText(bits, kind);
    if (!text)
    {
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    return String::copy(memory, text->view());
}

}
