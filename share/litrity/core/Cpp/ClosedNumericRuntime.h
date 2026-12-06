#pragma once

#include "Cpp/ClosedLibraryValue.h"
#include "Cpp/ArrayAlgorithmRuntime.h"
#include "Cpp/LibraryWork.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/Time.h"

#include <expected>
#include <type_traits>

namespace litrity::cpp_runtime
{
namespace closed_numeric_detail
{
template <bool Mutable, typename Memory, typename Reference>
[[nodiscard]] auto pointer(Memory&& memory, const Reference& reference) noexcept
{
    if constexpr (std::is_pointer_v<Reference>)
    {
        return reference
                   ? std::expected<Reference, DiagnosticCode>{reference}
                   : std::expected<Reference, DiagnosticCode>{std::unexpected(DiagnosticCode::InvalidReferenceAccess)};
    }
    else if constexpr (Mutable)
    {
        return reference.writePointer(memory);
    }
    else
    {
        return reference.readPointer();
    }
}

template <typename Memory, typename Reference>
[[nodiscard]] std::expected<bool, DiagnosticCode>
publish(Memory&& memory, const Reference& reference, std::int64_t value) noexcept
{
    const auto destination = pointer<true>(memory, reference);
    if (!destination)
    {
        return std::unexpected(destination.error());
    }
    **destination = value;
    return true;
}

template <typename Date>
[[nodiscard]] std::expected<runtime::stdlib::DateTime, DiagnosticCode> readDate(const Date& value) noexcept
{
    const auto year = value.template field<0>();
    const auto month = value.template field<1>();
    const auto day = value.template field<2>();
    const auto hour = value.template field<3>();
    const auto minute = value.template field<4>();
    const auto second = value.template field<5>();
    const auto millisecond = value.template field<6>();
    if (!year || !month || !day || !hour || !minute || !second || !millisecond)
    {
        return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
    }
    return runtime::stdlib::DateTime{**year, **month, **day, **hour, **minute, **second, **millisecond};
}

template <runtime::LibraryOperation Operation>
using RandomResult = std::conditional_t<
    Operation == runtime::LibraryOperation::RandomUniformI64,
    std::int64_t,
    std::conditional_t<
        Operation == runtime::LibraryOperation::RandomUniformF32,
        float,
        std::conditional_t<Operation == runtime::LibraryOperation::RandomUniformF64, double, std::uint64_t>>>;
} // namespace closed_numeric_detail

[[nodiscard]] inline std::expected<std::uint64_t, DiagnosticCode>
closedMonotonic(runtime::stdlib::MonotonicClock& clock) noexcept
{
    return containAllocation(
        [&]() -> std::expected<std::uint64_t, DiagnosticCode>
        {
            const auto value = clock.nanoseconds();
            if (!value)
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            return *value;
        });
}

template <typename Memory, typename Reference>
[[nodiscard]] std::expected<bool, DiagnosticCode> closedUnixMilliseconds(Memory&& memory,
                                                                         const Reference& output) noexcept
{
    std::int64_t value = 0;
    return runtime::stdlib::tryUnixMilliseconds(value) ? closed_numeric_detail::publish(memory, output, value)
                                                       : std::expected<bool, DiagnosticCode>{false};
}

template <typename Memory, typename Unit, typename Reference>
[[nodiscard]] std::expected<bool, DiagnosticCode>
closedConvertTime(Memory&& memory, std::int64_t input, Unit from, Unit to, const Reference& output) noexcept
{
    std::int64_t value = 0;
    if (!runtime::stdlib::tryConvertTime(
            input, static_cast<runtime::stdlib::TimeUnit>(from), static_cast<runtime::stdlib::TimeUnit>(to), value))
    {
        return false;
    }
    return closed_numeric_detail::publish(memory, output, value);
}

namespace closed_numeric_detail
{
template <typename Reference>
[[nodiscard]] std::expected<bool, DiagnosticCode>
publishDate(MemoryDomain& memory, const Reference& output, const runtime::stdlib::DateTime& value) noexcept
{
    using Pointer = typename decltype(pointer<false>(memory, output))::value_type;
    using Date = std::remove_cv_t<std::remove_pointer_t<Pointer>>;
    Date prepared;
    const auto initialized = prepared.initializeScalars(
        value.year, value.month, value.day, value.hour, value.minute, value.second, value.millisecond);
    if (!initialized)
    {
        return std::unexpected(initialized.error());
    }
    const auto destination = pointer<true>(memory, output);
    if (!destination)
    {
        return std::unexpected(destination.error());
    }
    const auto stored = (*destination)->copyFrom(prepared);
    return stored ? std::expected<bool, DiagnosticCode>{true}
                  : std::expected<bool, DiagnosticCode>{std::unexpected(stored.error())};
}
}

template <typename Reference>
[[nodiscard]] std::expected<bool, DiagnosticCode> closedFromUnixMilliseconds(MemoryDomain& memory,
                                                                             std::int64_t input,
                                                                             std::int32_t offset,
                                                                             const Reference& output) noexcept
{
    runtime::stdlib::DateTime value;
    if (!runtime::stdlib::tryFromUnixMilliseconds(input, offset, value))
    {
        return false;
    }
    return closed_numeric_detail::publishDate(memory, output, value);
}

template <typename Reference>
[[nodiscard]] std::expected<bool, DiagnosticCode> closedNormalizeCalendar(MemoryDomain& memory,
                                                                          std::int32_t year,
                                                                          std::int32_t month,
                                                                          std::int32_t day,
                                                                          std::int32_t hour,
                                                                          std::int32_t minute,
                                                                          std::int32_t second,
                                                                          std::int32_t millisecond,
                                                                          const Reference& output) noexcept
{
    runtime::stdlib::DateTime value;
    if (!runtime::stdlib::tryNormalizeCalendar(year, month, day, hour, minute, second, millisecond, value))
    {
        return false;
    }
    return closed_numeric_detail::publishDate(memory, output, value);
}

template <typename Input, typename Output>
[[nodiscard]] std::expected<bool, DiagnosticCode>
closedToUnixMilliseconds(MemoryDomain& memory, const Input& input, std::int32_t offset, const Output& output) noexcept
{
    const auto source = closed_numeric_detail::pointer<false>(memory, input);
    if (!source)
    {
        return std::unexpected(source.error());
    }
    const auto date = closed_numeric_detail::readDate(**source);
    if (!date)
    {
        return std::unexpected(date.error());
    }
    std::int64_t value = 0;
    return runtime::stdlib::tryToUnixMilliseconds(*date, offset, value)
               ? closed_numeric_detail::publish(memory, output, value)
               : std::expected<bool, DiagnosticCode>{false};
}

template <runtime::LibraryOperation Operation, typename Reference, typename Checkpoint, typename Number = std::uint64_t>
[[nodiscard]] std::expected<closed_numeric_detail::RandomResult<Operation>, DiagnosticCode>
closedRandom(MemoryDomain& memory,
             const Reference& reference,
             Checkpoint checkpoint,
             Number lower = {},
             Number upper = {}) noexcept
{
    using Result = closed_numeric_detail::RandomResult<Operation>;
    using runtime::LibraryOperation;
    return containAllocation(
        [&]() -> std::expected<Result, DiagnosticCode>
        {
            const auto source = closed_numeric_detail::pointer<false>(memory, reference);
            if (!source)
            {
                return std::unexpected(source.error());
            }
            const auto initialized = (*source)->get();
            if (!initialized)
            {
                return std::unexpected(initialized.error());
            }
            if constexpr (Operation == LibraryOperation::RandomUniformU64 ||
                          Operation == LibraryOperation::RandomUniformI64)
            {
                if (lower > upper)
                {
                    return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                }
                if (lower == upper)
                {
                    return lower;
                }
            }
            const auto destination = closed_numeric_detail::pointer<true>(memory, reference);
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            const auto state = (*destination)->get();
            if (!state)
            {
                return std::unexpected(state.error());
            }
            if constexpr (Operation == LibraryOperation::RandomUniformU64 ||
                          Operation == LibraryOperation::RandomUniformI64)
            {
                const auto value = [&]
                {
                    if constexpr (Operation == LibraryOperation::RandomUniformU64)
                    {
                        return (*state)->uniformU64(lower, upper, checkpoint);
                    }
                    else
                    {
                        return (*state)->uniformI64(lower, upper, checkpoint);
                    }
                }();
                return value ? std::expected<Result, DiagnosticCode>{*value}
                             : std::expected<Result, DiagnosticCode>{std::unexpected(DiagnosticCode::InternalFailure)};
            }
            else
            {
                checkpoint(1);
                if constexpr (Operation == LibraryOperation::RandomNextU64)
                {
                    return (*state)->nextU64();
                }
                else if constexpr (Operation == LibraryOperation::RandomUniformF32)
                {
                    return (*state)->uniformF32();
                }
                else
                {
                    static_assert(Operation == LibraryOperation::RandomUniformF64);
                    return (*state)->uniformF64();
                }
            }
        });
}

template <typename ArrayReference, typename StateReference, typename Checkpoint>
[[nodiscard]] std::expected<void, DiagnosticCode> closedShuffle(MemoryDomain& memory,
                                                                const ArrayReference& arrayReference,
                                                                const StateReference& stateReference,
                                                                Checkpoint checkpoint) noexcept
{
    using Pointer = typename decltype(closed_numeric_detail::pointer<true>(memory, arrayReference))::value_type;
    using Array = std::remove_pointer_t<Pointer>;
    using Access = ArrayAlgorithmAccess<Array>;
    using Element = typename Access::Element;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            const auto input = closed_numeric_detail::pointer<false>(memory, arrayReference);
            const auto random = closed_numeric_detail::pointer<false>(memory, stateReference);
            if (!input || !random)
            {
                return std::unexpected(!input ? input.error() : random.error());
            }
            const auto valid = Access::validate(**input);
            const auto randomValid = (*random)->get();
            if (!valid || !randomValid)
            {
                return std::unexpected(!valid ? valid.error() : randomValid.error());
            }
            if ((*input)->size() < 2)
            {
                return {};
            }
            const auto destination = closed_numeric_detail::pointer<true>(memory, arrayReference);
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            auto& array = **destination;
            const auto prepared = Access::prepare(array, memory);
            if (!prepared)
            {
                return std::unexpected(prepared.error());
            }
            const auto randomDestination = closed_numeric_detail::pointer<true>(memory, stateReference);
            if (!randomDestination)
            {
                return std::unexpected(randomDestination.error());
            }
            const auto state = (*randomDestination)->get();
            if (!state)
            {
                return std::unexpected(state.error());
            }
            const auto run = [&](auto swap) -> std::expected<void, DiagnosticCode>
            {
                for (std::size_t count = array.size(); count > 1; --count)
                {
                    const auto selected = (*state)->uniformU64(0, static_cast<std::uint64_t>(count - 1), checkpoint);
                    if (!selected)
                    {
                        return std::unexpected(DiagnosticCode::InternalFailure);
                    }
                    checkpoint(2);
                    const auto other = static_cast<std::size_t>(*selected);
                    if (count - 1 != other)
                    {
                        const auto status = swap(Access::element(array, count - 1), Access::element(array, other));
                        if (!status)
                        {
                            return status;
                        }
                    }
                }
                return {};
            };
            if constexpr (InlineValue<Element>)
            {
                auto temporary = FrameStorage<Element>::create(memory);
                if (!temporary)
                {
                    return std::unexpected(temporary.error());
                }
                return run(
                    [&](Element& first, Element& second) -> std::expected<void, DiagnosticCode>
                    {
                        auto status = moveValue(temporary->value(), first);
                        if (status)
                        {
                            status = moveValue(first, second);
                        }
                        return status ? moveValue(second, temporary->value()) : status;
                    });
            }
            else
            {
                return run(
                    [](Element& first, Element& second) -> std::expected<void, DiagnosticCode>
                    {
                        using std::swap;
                        swap(first, second);
                        return {};
                    });
            }
        });
}
} // namespace litrity::cpp_runtime
