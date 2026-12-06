#pragma once

#include "Cpp/MathEvaluationRuntime.h"
#include "Runtime/ScalarLibrary.h"

#include <expected>
#include <type_traits>
#include <utility>

namespace litrity::cpp_runtime
{
template <runtime::LibraryOperation Operation, typename Memory, typename Number, typename Target>
[[nodiscard]] std::expected<bool, DiagnosticCode> tryMath(Memory&& memory,
                                                          Number first,
                                                          Number second,
                                                          const Target& target,
                                                          runtime::MathEvaluationContext evaluation = {}) noexcept
{
    static_assert(runtime::kLibrarySignatures[static_cast<std::uint32_t>(Operation)].arguments ==
                  runtime::LibraryArguments::TryMath);
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            constexpr auto function = runtime::libraryMathFunction(Operation);
            const auto result = [&]
            {
                if constexpr (function == runtime::MathFunction::Lgamma)
                {
                    return runtime::standardMath::call<function>(first, second);
                }
                else
                {
                    return runtime::standardMath::call(function, first, second, Number{}, false, evaluation);
                }
            }();
            if (!result)
            {
                switch (result.error())
                {
                case runtime::MathError::IntegerOverflow:
                case runtime::MathError::Domain:
                case runtime::MathError::Pole:
                    return false;
                case runtime::MathError::InvalidArgument:
                case runtime::MathError::InvalidOperation:
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                return std::unexpected(DiagnosticCode::InternalFailure);
            }
            // Publication follows success. In particular, failed predicates do not ask
            // a projected array reference to detach its shared backing allocation.
            if constexpr (std::is_pointer_v<Target>)
            {
                if (target == nullptr)
                {
                    return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
                }
                *target = *result;
            }
            else
            {
                const auto stored = target.store(memory, *result);
                if (!stored)
                {
                    return std::unexpected(stored.error());
                }
            }
            return true;
        });
}

template <runtime::LibraryOperation Operation, typename Memory, typename Number, typename Target>
[[nodiscard]] std::expected<bool, DiagnosticCode>
tryMath(Memory&& memory, Number first, const Target& target, runtime::MathEvaluationContext evaluation = {}) noexcept
{
    return tryMath<Operation>(memory, first, Number{}, target, evaluation);
}
} // namespace litrity::cpp_runtime
