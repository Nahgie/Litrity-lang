#pragma once

#include "Cpp/ArrayAlgorithmRuntime.h"
#include "Runtime/StandardLibrary/CharacterDescriptor.h"
#include "Runtime/StandardLibrary/CppAdapter.h"

#include <tuple>

namespace litrity::cpp_runtime
{
template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
characterDescriptor(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    using runtime::LibraryOperation;
    namespace text = runtime::stdlib;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            const auto args = std::forward_as_tuple(arguments...);
            if constexpr (Operation == LibraryOperation::UnicodeTryProperty ||
                          Operation == LibraryOperation::UnicodeTryMapping)
            {
                const auto found = [&]
                {
                    if constexpr (Operation == LibraryOperation::UnicodeTryProperty)
                    {
                        return text::findCharacterProperty(std::get<0>(args).view(), checkpoint);
                    }
                    else
                    {
                        return text::findCharacterMapping(std::get<0>(args).view(), checkpoint);
                    }
                }();
                if (!found)
                {
                    result = false;
                    return {};
                }
                using Pointer =
                    typename decltype(array_algorithm_detail::pointer<true>(memory, std::get<1>(args)))::value_type;
                using Value = std::remove_pointer_t<Pointer>;
                const auto stored = system_detail::store(memory, std::get<1>(args), static_cast<Value>(*found));
                if (!stored)
                {
                    return std::unexpected(stored.error());
                }
                result = true;
                return {};
            }
            else
            {
                const auto scalar = static_cast<std::uint32_t>(std::get<0>(args));
                const auto descriptor = static_cast<std::uint32_t>(std::get<1>(args));
                const auto value = [&]
                {
                    if constexpr (Operation == LibraryOperation::UnicodeTest ||
                                  Operation == LibraryOperation::AsciiTest)
                    {
                        return text::testCharacterDescriptor(
                            scalar, descriptor, Operation == LibraryOperation::AsciiTest);
                    }
                    else
                    {
                        static_assert(Operation == LibraryOperation::UnicodeMap ||
                                      Operation == LibraryOperation::AsciiMap);
                        return text::mapCharacterDescriptor(
                            scalar, descriptor, Operation == LibraryOperation::AsciiMap);
                    }
                }();
                if (!value)
                {
                    return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                }
                result = static_cast<Result>(*value);
                return {};
            }
        });
}
} // namespace litrity::cpp_runtime
