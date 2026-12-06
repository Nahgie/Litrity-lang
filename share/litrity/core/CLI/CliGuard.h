#pragma once

#include <cstdint>
#include <cstdio>
#include <new>
#include <stdexcept>

namespace litrity::cli
{

inline constexpr int kInternalFailureExitCode = 101;

enum class InternalFailureReason : std::uint8_t
{
    InternalFailure,
    OutOfMemory,
    ResourceLimitExceeded,
};

[[nodiscard]] inline int
reportInternalFailure(InternalFailureReason reason = InternalFailureReason::InternalFailure) noexcept
{
    switch (reason)
    {
    case InternalFailureReason::OutOfMemory:
        std::fputs("error LTR9999: internal compiler/runtime failure: out of memory\n", stderr);
        break;
    case InternalFailureReason::ResourceLimitExceeded:
        std::fputs("error LTR9999: internal compiler/runtime failure: resource limit exceeded\n", stderr);
        break;
    case InternalFailureReason::InternalFailure:
        std::fputs("error LTR9999: internal compiler/runtime failure\n", stderr);
        break;
    }
    return kInternalFailureExitCode;
}

using CliOperation = int (*)(int argumentCount, char** arguments);

[[nodiscard]] inline int runGuarded(int argumentCount, char** arguments, CliOperation operation) noexcept
{
    try
    {
        if (operation == nullptr)
        {
            return reportInternalFailure();
        }
        return operation(argumentCount, arguments);
    }
    catch (const std::bad_alloc&)
    {
        return reportInternalFailure(InternalFailureReason::OutOfMemory);
    }
    catch (const std::length_error&)
    {
        return reportInternalFailure(InternalFailureReason::ResourceLimitExceeded);
    }
    catch (...)
    {
        return reportInternalFailure();
    }
}

} // namespace litrity::cli
