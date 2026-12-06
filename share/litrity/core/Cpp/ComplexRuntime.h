#pragma once

#include "Diagnostics/DiagnosticCatalog.h"
#include "Cpp/MemoryDomain.h"
#include "Runtime/ComplexClassification.h"
#include "Runtime/ComplexFunctions.h"

#include <expected>
#include <type_traits>
#include <utility>

namespace litrity::cpp_runtime
{
namespace complex_detail
{
template <class Complex>
using Scalar = std::remove_cv_t<
    std::remove_pointer_t<typename decltype(std::declval<const Complex&>().template field<0>())::value_type>>;

template <class Complex>
[[nodiscard]] std::expected<runtime::ComplexValue<Scalar<Complex>>, DiagnosticCode> read(const Complex& value) noexcept
{
    const auto real = value.template field<0>();
    const auto imaginary = value.template field<1>();
    if (!real || !imaginary)
    {
        return std::unexpected(!real ? real.error() : imaginary.error());
    }
    return runtime::ComplexValue<Scalar<Complex>>{**real, **imaginary};
}

template <class Output, class Result>
[[nodiscard]] std::expected<void, DiagnosticCode> publish(Output& output, const Result& result) noexcept
{
    if constexpr (std::is_floating_point_v<Result>)
    {
        static_assert(std::is_same_v<Output, Result>);
        output = result;
        return {};
    }
    else
    {
        return output.initializeScalars(result.real, result.imaginary);
    }
}
} // namespace complex_detail

// Generated structs keep both components inline. Read input fields before
// publishing, so unary and binary operations need no allocation or owner copy.
template <runtime::ComplexFunction Function, class Output, class Complex>
[[nodiscard]] std::expected<void, DiagnosticCode> complexEvaluate(Output& output, const Complex& first) noexcept
{
    const auto input = complex_detail::read(first);
    if (!input)
    {
        return std::unexpected(input.error());
    }
    if (runtime::complexFailure<Function>(*input) != runtime::ComplexFailure::None)
    {
        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
    }
    return complex_detail::publish(output, runtime::complexFunction<Function>(*input));
}

template <runtime::ComplexFunction Function, class Output, class Complex>
[[nodiscard]] std::expected<void, DiagnosticCode>
complexEvaluate(Output& output, const Complex& first, const Complex& second) noexcept
{
    const auto left = complex_detail::read(first);
    const auto right = complex_detail::read(second);
    if (!left || !right)
    {
        return std::unexpected(!left ? left.error() : right.error());
    }
    if (runtime::complexFailure<Function>(*left, *right) != runtime::ComplexFailure::None)
    {
        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
    }
    return complex_detail::publish(output, runtime::complexFunction<Function>(*left, *right));
}

template <runtime::ComplexFunction Function, class Memory, class Complex, class Target>
[[nodiscard]] std::expected<bool, DiagnosticCode>
complexTryEvaluate(Memory&& memory, const Complex& first, const Complex& second, const Target& output) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            const auto left = complex_detail::read(first);
            const auto right = [&]() -> decltype(left)
            {
                if constexpr (Function == runtime::ComplexFunction::Pow)
                {
                    return complex_detail::read(second);
                }
                else
                {
                    return runtime::ComplexValue<complex_detail::Scalar<Complex>>{};
                }
            }();
            if (!left || !right)
            {
                return std::unexpected(!left ? left.error() : right.error());
            }
            if (runtime::complexFailure<Function>(*left, *right) != runtime::ComplexFailure::None)
            {
                return false;
            }
            const auto value = runtime::complexFunction<Function>(*left, *right);
            Complex prepared;
            const auto initialized = prepared.initializeScalars(value.real, value.imaginary);
            if (!initialized)
            {
                return std::unexpected(initialized.error());
            }
            // Resolve mutable storage only after numerical success. A failed
            // predicate neither detaches shared arrays nor changes partial fields.
            const auto destination = [&]()
            {
                if constexpr (std::is_pointer_v<Target>)
                {
                    return output ? std::expected<Target, DiagnosticCode>{output}
                                  : std::expected<Target, DiagnosticCode>{
                                        std::unexpected(DiagnosticCode::InvalidReferenceAccess)};
                }
                else
                {
                    return output.writePointer(memory);
                }
            }();
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            const auto stored = (*destination)->copyFrom(prepared);
            return stored ? std::expected<bool, DiagnosticCode>{true}
                          : std::expected<bool, DiagnosticCode>{std::unexpected(stored.error())};
        });
}

template <runtime::ComplexFunction Function, class Memory, class Complex, class Target>
[[nodiscard]] std::expected<bool, DiagnosticCode>
complexTryEvaluate(Memory&& memory, const Complex& input, const Target& output) noexcept
{
    return complexTryEvaluate<Function>(memory, input, input, output);
}
} // namespace litrity::cpp_runtime
