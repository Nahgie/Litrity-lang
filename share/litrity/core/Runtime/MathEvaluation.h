#pragma once

#include <cstdint>
#include <memory_resource>

namespace litrity::runtime
{
struct MathEvaluationContext
{
    void* state = nullptr;
    std::pmr::memory_resource* (*acquireMemory)(void*) = nullptr;
    void (*checkpoint)(void*, std::uint64_t) = nullptr;
};
} // namespace litrity::runtime
