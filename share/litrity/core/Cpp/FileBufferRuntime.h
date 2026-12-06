#pragma once

#include "Cpp/ClosedNumericRuntime.h"
#include "Runtime/StandardLibrary/FileStream.h"

#include <tuple>

namespace litrity::cpp_runtime
{
template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
fileBuffer(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    using runtime::LibraryOperation;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            try
            {
                const auto args = std::forward_as_tuple(arguments...);
                constexpr bool kWrite = Operation == LibraryOperation::FileTrySetBufferCapacity;
                const auto owner = closed_numeric_detail::pointer<kWrite>(memory, std::get<0>(args));
                if (!owner)
                {
                    return std::unexpected(owner.error());
                }
                const auto value = (*owner)->get();
                if (!value)
                {
                    return std::unexpected(value.error());
                }
                if constexpr (kWrite)
                {
                    result = (*value)->trySetBufferCapacity(std::get<1>(args), checkpoint);
                }
                else
                {
                    static_assert(Operation == LibraryOperation::FileBufferCapacity);
                    result = (*value)->bufferCapacity();
                }
                return {};
            }
            catch (runtime::stdlib::FileStreamArgumentError)
            {
                return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
            }
        });
}
} // namespace litrity::cpp_runtime
