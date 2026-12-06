#pragma once

#include "Cpp/StringValue.h"
#include "Runtime/UnicodeNormalization.h"

namespace litrity::cpp_runtime
{

[[nodiscard]] inline DiagnosticCode normalizationFailure(unicode::normalization::NormalizationError error) noexcept
{
    switch (error)
    {
    case unicode::normalization::NormalizationError::OutOfMemory:
        return DiagnosticCode::OutOfMemory;
    case unicode::normalization::NormalizationError::InputTooLarge:
        return DiagnosticCode::ResourceLimitExceeded;
    default:
        return DiagnosticCode::InternalFailure;
    }
}

[[nodiscard]] inline std::expected<String, DiagnosticCode>
stringNormalize(MemoryDomain& memory, const String& text, bool composed) noexcept
{
    return containAllocation(
        [&]() -> std::expected<String, DiagnosticCode>
        {
            using namespace unicode::normalization;
            auto normalized = normalizeCanonicalUtf8Owned(
                text.view(), composed ? CanonicalNormalizationForm::Nfc : CanonicalNormalizationForm::Nfd, &memory);
            if (!normalized)
            {
                return std::unexpected(normalizationFailure(normalized.error()));
            }
            return String::adopt(memory, std::move(*normalized));
        });
}

[[nodiscard]] inline std::expected<bool, DiagnosticCode>
stringIsNormalized(MemoryDomain& memory, const String& text, bool composed) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            using namespace unicode::normalization;
            const auto normalized = isCanonicalNormalizedUtf8(
                text.view(), composed ? CanonicalNormalizationForm::Nfc : CanonicalNormalizationForm::Nfd, &memory);
            if (!normalized)
            {
                return std::unexpected(normalizationFailure(normalized.error()));
            }
            return *normalized;
        });
}

}
