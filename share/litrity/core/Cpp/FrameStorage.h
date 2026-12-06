#pragma once

#include "Cpp/MemoryDomain.h"

#include <memory>

namespace litrity::cpp_runtime
{

// One charged allocation holds all inline aggregate registers of a generated
// frame. Large values and their result destinations never become native-stack
// temporaries. Frame fields keep stable addresses until their owners are torn down.
template <typename T> class FrameStorage
{
public:
    FrameStorage(const FrameStorage&) = delete;
    FrameStorage& operator=(const FrameStorage&) = delete;

    FrameStorage(FrameStorage&& other) noexcept
        : memory_(other.memory_)
        , value_(std::exchange(other.value_, nullptr))
    {
    }

    FrameStorage& operator=(FrameStorage&&) = delete;

    ~FrameStorage()
    {
        if (value_ != nullptr)
        {
            std::destroy_at(value_);
            memory_.deallocate(value_, sizeof(T), alignof(T));
        }
    }

    [[nodiscard]] static std::expected<FrameStorage, DiagnosticCode> create(MemoryDomain& memory) noexcept
    {
        static_assert(std::is_nothrow_default_constructible_v<T> && std::is_nothrow_destructible_v<T>);
        return containAllocation(
            [&]() -> std::expected<FrameStorage, DiagnosticCode>
            {
                // MemoryDomain rejects null callbacks and contains foreign cleanup.
                auto* storage = static_cast<T*>(memory.allocate(sizeof(T), alignof(T)));
                // Default-initialize the frame. Value-initializing an aggregate
                // with construct_at would zero every inline byte before its
                // member constructors establish just the initialized-prefix counts.
                auto* value = ::new (static_cast<void*>(storage)) T;
                return FrameStorage(memory, *value);
            });
    }

    // The emitter uses this only after successful create, before ownership moves.
    [[nodiscard]] T& value() const noexcept
    {
        return *value_;
    }

private:
    FrameStorage(MemoryDomain& memory, T& value) noexcept
        : memory_(memory)
        , value_(&value)
    {
    }

    MemoryDomain& memory_;
    T* value_;
};

}
