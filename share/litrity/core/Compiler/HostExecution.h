#pragma once

#include <cstdint>

namespace litrity
{
class TypedProgram;
struct BytecodeProgram;
// A compiler-generated cold adapter has exactly HostCall/Return. Derive its
// executor from independently verified code, never from an artifact privilege bit.
[[nodiscard]] bool isBlockingHostFunction(const TypedProgram&, std::uint32_t function) noexcept;
[[nodiscard]] bool isBlockingHostFunction(const BytecodeProgram&, std::uint32_t function) noexcept;
}
