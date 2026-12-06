#pragma once

#include "Cpp/MapValue.h"
#include "Runtime/StringFormat.h"

namespace litrity::cpp_runtime
{

[[nodiscard]] inline std::expected<String, DiagnosticCode>
stringFormat(MemoryDomain& memory, const String& text, const Map<String, String>& bindings) noexcept
{
    if (bindings.size() == 0 && text.view().find_first_of("{}") == std::string_view::npos)
    {
        return text.clone();
    }
    return containAllocation(
        [&]() -> std::expected<String, DiagnosticCode>
        {
            const auto resolve = [&](std::string_view name) -> std::optional<runtime::FormatBinding>
            {
                const auto found = bindings.lookup(name);
                if (!found)
                {
                    const auto kind = found.error() == DiagnosticCode::OutOfMemory
                                          ? runtime::OperationFailureKind::OutOfMemory
                                      : found.error() == DiagnosticCode::ResourceLimitExceeded
                                          ? runtime::OperationFailureKind::ResourceLimit
                                          : runtime::OperationFailureKind::InternalFailure;
                    throw runtime::OperationFailure{kind, "format binding lookup failed"};
                }
                if (found->value == nullptr)
                {
                    return std::nullopt;
                }
                return runtime::FormatBinding{found->index, found->value->view()};
            };
            auto formatted = runtime::formatString(
                text.view(), bindings.size(), resolve, std::pmr::polymorphic_allocator<char>(&memory));
            if (!formatted)
            {
                return std::unexpected(DiagnosticCode::FormatError);
            }
            return String::adopt(memory, std::move(*formatted));
        });
}

}
