#pragma once

#include "Diagnostics/DiagnosticCatalog.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>

namespace litrity
{

inline constexpr std::size_t kDiagnosticRegistryEntryCount = diagnosticDetails::kRegistry.size();

[[nodiscard]] constexpr std::uint32_t diagnosticCodeValue(DiagnosticCode code) noexcept
{
    return static_cast<std::uint32_t>(code);
}

// Returns seven display bytes plus a trailing NUL. None and values outside the
// public four-decimal-digit space render as LTR???? and cannot masquerade as an
// emitted stable identifier.
[[nodiscard]] constexpr std::array<char, 8> diagnosticCodeText(DiagnosticCode code) noexcept
{
    const std::uint32_t value = diagnosticCodeValue(code);
    std::array<char, 8> text{'L', 'T', 'R', '?', '?', '?', '?', '\0'};
    if (value == 0 || value > 9'999U)
    {
        return text;
    }

    text[3] = static_cast<char>('0' + ((value / 1'000U) % 10U));
    text[4] = static_cast<char>('0' + ((value / 100U) % 10U));
    text[5] = static_cast<char>('0' + ((value / 10U) % 10U));
    text[6] = static_cast<char>('0' + (value % 10U));
    return text;
}

namespace diagnosticDetails
{

consteval bool registryIsValid()
{
    std::uint32_t previous = 0;
    for (const auto& descriptor : kRegistry)
    {
        const auto value = diagnosticCodeValue(descriptor.code);
        if (value == 0 || value > 9'999U || value <= previous || descriptor.canonicalCondition.empty() ||
            descriptor.firstToolVersion.empty() || descriptor.firstLanguageVersion.empty())
        {
            return false;
        }
        previous = value;
    }
    return true;
}

static_assert(registryIsValid(), "diagnostic assignments must be unique, sorted and complete");
static_assert(kRegistry.size() < std::numeric_limits<std::uint16_t>::max());

inline constexpr std::size_t kPageWidth = 100;
inline constexpr std::size_t kPageDirectorySize = 100;
inline constexpr auto kPageCount = []() consteval
{
    std::array<bool, kPageDirectorySize> used{};
    std::size_t count = 0;
    for (const auto& descriptor : kRegistry)
    {
        const auto page = diagnosticCodeValue(descriptor.code) / kPageWidth;
        if (!used[page])
        {
            used[page] = true;
            ++count;
        }
    }
    return count;
}();

// A compact two-level constexpr index keeps runtime lookup constant-time without
// allocating a full 10,000-entry pointer table or initializing mutable state.
class RegistryIndex final
{
public:
    consteval RegistryIndex()
    {
        pages_.fill(kNoPage);
        std::uint8_t nextPage = 0;
        for (std::size_t index = 0; index < kRegistry.size(); ++index)
        {
            const auto code = diagnosticCodeValue(kRegistry[index].code);
            auto& page = pages_[code / kPageWidth];
            if (page == kNoPage)
            {
                page = nextPage++;
            }
            entries_[page][code % kPageWidth] = static_cast<std::uint16_t>(index + 1);
        }
    }

    [[nodiscard]] constexpr std::size_t findIndex(DiagnosticCode code) const noexcept
    {
        const auto value = diagnosticCodeValue(code);
        if (value > 9'999U)
        {
            return kRegistry.size();
        }
        const auto page = pages_[value / kPageWidth];
        if (page == kNoPage)
        {
            return kRegistry.size();
        }
        const auto entry = entries_[page][value % kPageWidth];
        return entry == 0 ? kRegistry.size() : entry - 1;
    }

    [[nodiscard]] constexpr const DiagnosticDescriptor* find(DiagnosticCode code) const noexcept
    {
        const auto index = findIndex(code);
        return index == kRegistry.size() ? nullptr : &kRegistry[index];
    }

private:
    static constexpr auto kNoPage = std::numeric_limits<std::uint8_t>::max();
    static_assert(kPageCount < kNoPage);
    std::array<std::uint8_t, kPageDirectorySize> pages_{};
    std::array<std::array<std::uint16_t, kPageWidth>, kPageCount> entries_{};
};

inline constexpr RegistryIndex kIndex{};
// Standalone failure text does not retain the compiler-only version/status table.
inline constexpr auto kConditions = []() consteval
{
    std::array<std::string_view, kRegistry.size()> conditions{};
    for (std::size_t index = 0; index < kRegistry.size(); ++index)
    {
        conditions[index] = kRegistry[index].canonicalCondition;
    }
    return conditions;
}();
static_assert(
    []() consteval
    {
        for (const auto& descriptor : kRegistry)
        {
            if (kIndex.find(descriptor.code) != &descriptor)
            {
                return false;
            }
        }
        return kIndex.find(DiagnosticCode::None) == nullptr &&
               kIndex.find(static_cast<DiagnosticCode>(10'000)) == nullptr &&
               kIndex.find(static_cast<DiagnosticCode>(std::numeric_limits<std::uint32_t>::max())) == nullptr;
    }());

} // namespace diagnosticDetails

// Generated runtimes share the exact constexpr catalog without compiler linkage.
[[nodiscard]] constexpr std::string_view diagnosticConditionText(DiagnosticCode code) noexcept
{
    const auto index = diagnosticDetails::kIndex.findIndex(code);
    return index == diagnosticDetails::kConditions.size() ? "unregistered diagnostic condition"
                                                          : diagnosticDetails::kConditions[index];
}

[[nodiscard]] std::span<const DiagnosticDescriptor> diagnosticRegistry() noexcept;
[[nodiscard]] const DiagnosticDescriptor* findDiagnosticDescriptor(DiagnosticCode code) noexcept;

} // namespace litrity
