#pragma once

#include "Cpp/StringValue.h"
#include "Runtime/UnicodeCasing.h"

namespace litrity::cpp_runtime
{

[[nodiscard]] inline std::expected<String, DiagnosticCode>
stringCase(MemoryDomain& memory, const String& text, bool upper) noexcept
{
    return containAllocation(
        [&]() -> std::expected<String, DiagnosticCode>
        {
            using namespace unicode::casing;
            auto mapped = mapDefaultCaseUtf8Owned(
                text.view(), upper ? DefaultCaseMapping::Upper : DefaultCaseMapping::Lower, &memory);
            if (!mapped)
            {
                switch (mapped.error())
                {
                case CasingError::OutOfMemory:
                    return std::unexpected(DiagnosticCode::OutOfMemory);
                case CasingError::InputTooLarge:
                    return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                default:
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
            }
            return String::adopt(memory, std::move(*mapped));
        });
}

}
