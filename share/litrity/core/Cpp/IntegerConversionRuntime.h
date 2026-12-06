#pragma once

#include "Runtime/IntegerConversion.h"

namespace litrity::cpp_runtime
{
template <class From, class To> [[nodiscard]] bool integerTryFromExact(From value, To& output) noexcept
{
    return runtime::tryConvertIntegerExact(value, output);
}
} // namespace litrity::cpp_runtime
