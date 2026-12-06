#pragma once

#include "Cpp/FailureTrace.h"
#include "Cpp/ScalarRuntime.h"
#include "Runtime/UnicodeCore.h"
#include "Support/DiagnosticOutput.h"
#include "Support/ProgramInvocation.h"

#include <algorithm>
#include <array>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace litrity::cpp_runtime
{
inline int writeExecutableFailure(Failure failure,
                                  std::span<const std::string_view> functions,
                                  const std::int32_t* hostStatus = nullptr) noexcept
{
    const auto code = diagnosticCodeText(failure.code);
    const auto reason = diagnosticConditionText(failure.code);
    support::DiagnosticOutput output;
    output.write(code.data());
    output.write(": ");
    output.write(reason);
    if (failure.location.source != std::numeric_limits<std::uint32_t>::max())
    {
        output.write(" (source ");
        output.write(failure.location.source);
        output.write(", bytes ");
        output.write(failure.location.begin);
        output.write("..");
        output.write(failure.location.end);
        output.write(", function ");
        if (failure.function < functions.size())
        {
            const auto name = functions[failure.function];
            output.write(name);
            output.write(" [");
            output.write(failure.function);
            output.write("]");
        }
        else
        {
            output.write(failure.function);
        }
    }
    else
    {
        output.write(" (source unavailable");
    }
    if (hostStatus != nullptr)
    {
        output.write(", foreign status ");
        output.write(*hostStatus);
    }
    output.write(")\n");
    output.flush();
    return 4;
}

inline int reportExecutableFailure(Failure failure, std::span<const std::string_view> functions = {}) noexcept
{
    return writeExecutableFailure(failure, functions);
}

template <typename ForeignFailure>
    requires requires(ForeignFailure failure) { failure.hostStatus; }
inline int reportExecutableFailure(const ForeignFailure& failure,
                                   std::span<const std::string_view> functions = {}) noexcept
{
    return writeExecutableFailure({failure.code, failure.location, failure.function}, functions, &failure.hostStatus);
}

template <bool WithArguments, typename Invoke>
int executeProgram(int argc, char* argv[], Invoke invoke, std::span<const std::string_view> functions = {}) noexcept
{
    std::optional<support::ProgramInvocation> invocation;
    FailureTrace trace(functions);
    const auto report = [&](Failure failure, const std::int32_t* foreignStatus = nullptr, bool internal = false)
    {
        if (!invocation)
        {
            return writeExecutableFailure(failure, functions, foreignStatus);
        }
        support::ProgramInvocationFailure detail{
            .code = failure.code,
            .message = diagnosticConditionText(failure.code),
            .function = failure.function < functions.size() ? functions[failure.function] : std::string_view{},
            .begin = failure.location.begin,
            .end = failure.location.end,
            .source = failure.location.source,
            .internal = internal,
            .callers = trace.callers(),
            .traceIncomplete = trace.incomplete()};
        if (foreignStatus != nullptr)
        {
            detail.foreignStatus = *foreignStatus;
        }
        if (!support::writeProgramFailure(*invocation, detail))
        {
            return reportExecutableFailure({DiagnosticCode::InternalFailure, {}, 0});
        }
        return 4;
    };
    try
    {
        invocation = support::readProgramInvocation(argc, argv);
        const FailureTrace::Scope traceScope(invocation ? &trace : nullptr);
        constexpr std::size_t kInlineArguments = WithArguments ? 8 : 0;
        std::optional<std::array<std::string_view, kInlineArguments>> inlineArguments;
        std::vector<std::string_view> overflowArguments;
        std::span<std::string_view> arguments;
        if constexpr (WithArguments)
        {
            // The bytes remain owned by argv or the broker invocation until
            // the runtime makes its language snapshots. Only store the views.
            const auto count = invocation ? invocation->arguments.size()
                               : argc > 1 ? static_cast<std::size_t>(argc - 1)
                                          : 0;
            if (count > kInlineArguments)
            {
                overflowArguments.resize(count);
                arguments = overflowArguments;
            }
            else if (count != 0)
            {
                arguments = std::span(inlineArguments.emplace()).first(count);
            }
        }

        if (invocation)
        {
            if constexpr (WithArguments)
            {
                std::ranges::copy(invocation->arguments, arguments.begin());
            }
        }
        else
        {
            for (int index = 1; index < argc; ++index)
            {
                const std::string_view value(argv[index]);
                if (!unicode::isValidUtf8(value))
                {
                    return report({DiagnosticCode::InvalidCommandLineEncoding, {}, 0});
                }
                if constexpr (WithArguments)
                {
                    arguments[static_cast<std::size_t>(index - 1)] = value;
                }
            }
        }

        const auto result = invoke(std::span<const std::string_view>(arguments));
        if (!result)
        {
            const auto& failure = result.error();
            if constexpr (requires { failure.hostStatus; })
            {
                return report({failure.code, failure.location, failure.function}, &failure.hostStatus);
            }
            else
            {
                return report(failure);
            }
        }
        if (invocation)
        {
            return support::writeProgramReturn(*invocation, *result)
                       ? 0
                       : reportExecutableFailure({DiagnosticCode::InternalFailure, {}, 0});
        }
        return static_cast<int>(*result);
    }
    catch (const std::bad_alloc&)
    {
        return report({DiagnosticCode::OutOfMemory, {}, 0}, nullptr, true);
    }
    catch (const std::length_error&)
    {
        return report({DiagnosticCode::ResourceLimitExceeded, {}, 0}, nullptr, true);
    }
    catch (...)
    {
        return report({DiagnosticCode::InternalFailure, {}, 0}, nullptr, true);
    }
}
}
