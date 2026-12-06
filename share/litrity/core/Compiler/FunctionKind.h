#pragma once

#include <cstdint>

namespace litrity
{
enum class FunctionKind : std::uint8_t
{
    Ordinary,
    Async,
    Generator,
};
}
