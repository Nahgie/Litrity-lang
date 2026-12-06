#pragma once

#include "Cpp/ClosedNumericRuntime.h"
#include "Runtime/StandardLibrary/File.h"
#include "Runtime/StandardLibrary/CppAdapter.h"

#include <tuple>

namespace litrity::cpp_runtime
{
template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
streamControl(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    namespace library = runtime::stdlib;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            if constexpr (Operation == runtime::LibraryOperation::IoTryFlush)
            {
                result = library::standardStreams().tryFlush(checkpoint);
            }
            else
            {
                const auto args = std::forward_as_tuple(arguments...);
                if constexpr (Operation == runtime::LibraryOperation::IoTryWriteBuffered)
                {
                    result =
                        library::standardStreams().tryWrite<false>(std::get<0>(args).view(), false, false, checkpoint);
                }
                else
                {
                    static_assert(Operation == runtime::LibraryOperation::FileReadTextStatus);
                    library::FileLoadStatus status;
                    const auto published = system_detail::stringOutput(
                        memory,
                        std::get<1>(args),
                        [&](std::pmr::string& text)
                        {
                            status = library::readTextStatus(std::get<0>(args).view(), text, checkpoint);
                            return status == library::FileLoadStatus::Complete;
                        });
                    if (!published)
                    {
                        return std::unexpected(published.error());
                    }
                    result = static_cast<Result>(status);
                }
            }
            return {};
        });
}

template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
streamResult(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    using runtime::LibraryOperation;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            try
            {
                const auto args = std::forward_as_tuple(arguments...);
                using Status = std::remove_cvref_t<decltype(**result.template field<0>())>;
                Result prepared;
                const auto initialized = prepared.initializeScalars(static_cast<Status>(1), std::uint64_t{0}, true);
                if (!initialized)
                {
                    return std::unexpected(initialized.error());
                }
                const auto status = prepared.template field<0>();
                const auto count = prepared.template field<1>();
                const auto exact = prepared.template field<2>();
                if (!status || !count || !exact)
                {
                    return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
                }
                const auto written = [&]() -> std::expected<runtime::stdlib::WriteResult, DiagnosticCode>
                {
                    if constexpr (Operation == LibraryOperation::FileWriteTextResult ||
                                  Operation == LibraryOperation::FileWriteChunkResult)
                    {
                        const auto owner = closed_numeric_detail::pointer<true>(memory, std::get<0>(args));
                        if (!owner)
                        {
                            return std::unexpected(owner.error());
                        }
                        const auto value = (*owner)->get();
                        if (!value)
                        {
                            return std::unexpected(value.error());
                        }
                        if constexpr (Operation == LibraryOperation::FileWriteTextResult)
                        {
                            return (*value)->writeTextResult(std::get<1>(args).view(), checkpoint);
                        }
                        else
                        {
                            const auto bytes = closed_numeric_detail::pointer<false>(memory, std::get<1>(args));
                            if (!bytes)
                            {
                                return std::unexpected(bytes.error());
                            }
                            return (*value)->writeElementsResult((*bytes)->size(),
                                                                 [&](std::size_t index)
                                                                 {
                                                                     return **(*bytes)->element(index);
                                                                 },
                                                                 checkpoint);
                        }
                    }
                    else if constexpr (Operation == LibraryOperation::IoWriteChunkResult)
                    {
                        const auto bytes = closed_numeric_detail::pointer<false>(memory, std::get<0>(args));
                        if (!bytes)
                        {
                            return std::unexpected(bytes.error());
                        }
                        return runtime::stdlib::standardStreams().writeElementsResult((*bytes)->size(),
                                                                                      [&](std::size_t index)
                                                                                      {
                                                                                          return **(*bytes)->element(
                                                                                              index);
                                                                                      },
                                                                                      checkpoint);
                    }
                    else
                    {
                        static_assert(Operation == LibraryOperation::IoWriteTextResult ||
                                      Operation == LibraryOperation::IoWriteErrorResult);
                        return runtime::stdlib::standardStreams().writeTextResult(
                            std::get<0>(args).view(), Operation == LibraryOperation::IoWriteErrorResult, checkpoint);
                    }
                }();
                if (!written)
                {
                    return std::unexpected(written.error());
                }
                **status = static_cast<Status>(written->status);
                **count = written->confirmedBytes;
                **exact = written->exact;
                // A fully initialized three-scalar aggregate moves without allocation
                // or user code; all preparation precedes the external write.
                return result.moveFrom(prepared);
            }
            catch (runtime::stdlib::FileStreamArgumentError)
            {
                return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
            }
        });
}
} // namespace litrity::cpp_runtime
