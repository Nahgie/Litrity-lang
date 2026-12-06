#pragma once

#include "Cpp/LibraryWork.h"
#include "Cpp/MemoryDomain.h"
#include "Cpp/ScalarLibraryRuntime.h"

namespace litrity::cpp_runtime
{
// Merely constructing this context allocates nothing. The adaptive kernel asks
// for the invocation's tracked resource only when its inline precision spills.
template <bool Metered, typename State>
[[nodiscard]] runtime::MathEvaluationContext mathEvaluationContext(State& state) noexcept
{
    return {&state,
            [](void* address) -> std::pmr::memory_resource*
            {
                return &static_cast<State*>(address)->memory;
            },
            [](void* address, std::uint64_t amount)
            {
                libraryCheckpoint<Metered>(*static_cast<State*>(address), amount);
            }};
}

template <bool Metered, typename State, typename Number>
[[nodiscard]] std::expected<Number, DiagnosticCode> scalarPower(State& state, Number first, Number second) noexcept
{
    return containAllocation(
        [&]() -> std::expected<Number, DiagnosticCode>
        {
            const auto value = runtime::scalarLibraryCallWithContext<runtime::LibraryOperation::MathPow, false>(
                mathEvaluationContext<Metered>(state), first, second);
            if (!value)
            {
                return std::unexpected(libraryDiagnostic(value.error()));
            }
            return *value;
        });
}
} // namespace litrity::cpp_runtime
