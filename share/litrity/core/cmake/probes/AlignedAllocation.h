#pragma once

#include <bit>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

namespace litrity::test
{
// Global-new failure probes cannot call aligned operator new recursively.
// One malloc block owns the aligned payload and a byte-copied base pointer.
[[nodiscard]] inline void* allocateAligned(std::size_t bytes, std::size_t alignment)
{
    if (!std::has_single_bit(alignment))
    {
        throw std::bad_alloc{};
    }
    bytes = bytes == 0 ? 1 : bytes;
    constexpr auto kMaximum = std::numeric_limits<std::size_t>::max();
    if (alignment - 1 > kMaximum - sizeof(void*) || bytes > kMaximum - sizeof(void*) - (alignment - 1))
    {
        throw std::bad_alloc{};
    }
    auto space = bytes + alignment - 1;
    auto* base = std::malloc(space + sizeof(void*));
    if (!base)
    {
        throw std::bad_alloc{};
    }
    void* payload = static_cast<std::byte*>(base) + sizeof(void*);
    if (!std::align(alignment, bytes, payload, space))
    {
        std::free(base);
        throw std::bad_alloc{};
    }
    std::memcpy(static_cast<std::byte*>(payload) - sizeof(void*), &base, sizeof(base));
    return payload;
}

inline void freeAligned(void* payload) noexcept
{
    if (payload)
    {
        void* base = nullptr;
        std::memcpy(&base, static_cast<std::byte*>(payload) - sizeof(void*), sizeof(base));
        std::free(base);
    }
}
}
