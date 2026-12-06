#pragma once

#include "Cpp/StringValue.h"
#include "Runtime/StringGrapheme.h"

namespace litrity::cpp_runtime
{

[[nodiscard]] inline DiagnosticCode graphemeFailure(runtime::GraphemeError error) noexcept
{
    switch (error)
    {
    case runtime::GraphemeError::Overflow:
        return DiagnosticCode::IntegerOverflow;
    case runtime::GraphemeError::Bounds:
        return DiagnosticCode::BoundsViolation;
    default:
        return DiagnosticCode::InternalFailure;
    }
}

[[nodiscard]] inline std::expected<std::uint64_t, DiagnosticCode> stringGraphemeLength(const String& text) noexcept
{
    const auto length = runtime::graphemeLength<false>(text.view());
    if (!length)
    {
        return std::unexpected(graphemeFailure(length.error()));
    }
    return *length;
}

[[nodiscard]] inline std::expected<String, DiagnosticCode>
stringGraphemeSubstring(MemoryDomain& memory, const String& text, std::uint64_t start, std::uint64_t count) noexcept
{
    const auto selected = runtime::graphemeRange<false>(text.view(), start, count);
    if (!selected)
    {
        return std::unexpected(graphemeFailure(selected.error()));
    }
    if (selected->size() == text.view().size())
    {
        return text.clone();
    }
    return String::copy(memory, *selected);
}

template <Integer Index>
[[nodiscard]] std::expected<String, DiagnosticCode>
stringGraphemeIndex(MemoryDomain& memory, const String& text, Index index) noexcept
{
    if constexpr (std::is_signed_v<Index>)
    {
        if (index < 0)
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
    }
    const auto position = static_cast<std::uint64_t>(index);
    if (position >= text.view().size())
    {
        return std::unexpected(DiagnosticCode::BoundsViolation);
    }
    return stringGraphemeSubstring(memory, text, position, 1);
}

[[nodiscard]] inline std::expected<bool, DiagnosticCode> stringGraphemeFind(
    MemoryDomain& memory, const String& text, const String& pattern, std::uint64_t& output, bool last) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            const auto found = runtime::findGrapheme<false>(text.view(), pattern.view(), last, &memory);
            if (!found)
            {
                return std::unexpected(graphemeFailure(found.error()));
            }
            if (*found)
            {
                output = **found;
            }
            return found->has_value();
        });
}

[[nodiscard]] inline std::expected<bool, DiagnosticCode>
stringGraphemeNext(MemoryDomain& memory, const String& text, std::uint64_t& cursor, String& output) noexcept
{
    const auto bytes = text.view();
    if (cursor > bytes.size())
    {
        return std::unexpected(DiagnosticCode::BoundsViolation);
    }
    const auto start = static_cast<std::size_t>(cursor);
    const auto next = unicode::grapheme::nextExtendedGraphemeBoundary(bytes, start);
    if (!next)
    {
        return std::unexpected(DiagnosticCode::BoundsViolation);
    }
    auto piece = String::copy(memory, bytes.substr(start, *next - start));
    if (!piece)
    {
        return std::unexpected(piece.error());
    }
    // Commit both cursor outputs after constructing the complete owned result.
    output = std::move(*piece);
    cursor = *next;
    return start != bytes.size();
}

}
