#pragma once

#include "Cpp/ArrayValue.h"
#include "Runtime/UnicodeCore.h"

namespace litrity::cpp_runtime
{

[[nodiscard]] inline std::expected<DynamicArray<String>, DiagnosticCode>
copyEntryArguments(MemoryDomain& memory, std::span<const std::string_view> arguments) noexcept
{
    return DynamicArray<String>::create(memory,
                                        arguments.size(),
                                        [&](auto& elements) noexcept
                                        {
                                            return containAllocation(
                                                [&]() -> std::expected<void, DiagnosticCode>
                                                {
                                                    for (const auto argument : arguments)
                                                    {
                                                        if (!unicode::isValidUtf8(argument))
                                                        {
                                                            return std::unexpected(
                                                                DiagnosticCode::InvalidRuntimeInvocationArgument);
                                                        }
                                                        // Host input can be mutated or released after the call.
                                                        // Copy once into the final owned element, preserving NULs.
                                                        auto value = String::copy(memory, argument);
                                                        if (!value)
                                                        {
                                                            return std::unexpected(value.error());
                                                        }
                                                        elements.emplace_back(std::move(*value));
                                                    }
                                                    return {};
                                                });
                                        });
}

}
