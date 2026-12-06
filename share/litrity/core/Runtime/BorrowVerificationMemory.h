#pragma once

#include "Runtime/OperationFailure.h"

#include <cstdint>
#include <memory_resource>

namespace litrity::runtime
{
class BorrowVerificationMemory final : public std::pmr::memory_resource
{
public:
    BorrowVerificationMemory(std::pmr::memory_resource* upstream, std::uint64_t maximum) noexcept
        : upstream_(upstream)
        , maximum_(maximum)
    {
    }

private:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        if (bytes > maximum_ - live_)
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit, "borrow verification scratch limit exceeded"};
        }
        auto* result = upstream_->allocate(bytes, alignment);
        live_ += bytes;
        return result;
    }

    void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override
    {
        upstream_->deallocate(pointer, bytes, alignment);
        live_ -= bytes;
    }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
    {
        return this == &other;
    }

    std::pmr::memory_resource* upstream_;
    std::uint64_t maximum_;
    std::uint64_t live_ = 0;
};
}
