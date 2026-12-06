#pragma once

#include <memory>
#include <type_traits>

namespace litrity::runtime
{
// Invoke only the innermost foreign operation. Runtime cleanup/FP/ownership
// guards belong outside this boundary. False is a contract violation, never
// an expected operational status or a catchable Litrity exception.
// Foreign code must meet its C/C++ memory and lifetime preconditions. ISO C++
// exception containment does not recover hardware faults or undefined behavior.
[[nodiscard]] bool callForeign(void (*operation)(void*), void* state) noexcept;

template <class Operation> [[nodiscard]] bool callForeign(Operation&& operation) noexcept
{
    return callForeign(
        [](void* state)
        {
            (*static_cast<std::remove_reference_t<Operation>*>(state))();
        },
        std::addressof(operation));
}
}
