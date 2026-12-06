#pragma once

#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <string>
#include <type_traits>
#include <vector>

namespace litrity::runtime
{
// Private value-container allocator. Unlike polymorphic_allocator, copying a
// container retains its resource and move/swap propagate ownership without a
// fallible element transfer. This is essential for VM value/COW commit paths.
// The resource must outlive every copied container; no global/TLS override is
// involved. Deallocation failures are contained by the runtime resource.
template <class T> class ResourceAllocator
{
public:
    using value_type = T;
    using propagate_on_container_copy_assignment = std::true_type;
    using propagate_on_container_move_assignment = std::true_type;
    using propagate_on_container_swap = std::true_type;
    using is_always_equal = std::false_type;

    ResourceAllocator() noexcept = default;

    explicit ResourceAllocator(std::pmr::memory_resource* resource) noexcept
        : resource_(resource)
    {
    }

    template <class U>
    ResourceAllocator(const ResourceAllocator<U>& other) noexcept
        : resource_(other.resource())
    {
    }

    [[nodiscard]] T* allocate(std::size_t count)
    {
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T))
        {
            throw std::bad_array_new_length();
        }
        return static_cast<T*>(resource_->allocate(count * sizeof(T), alignof(T)));
    }

    void deallocate(T* pointer, std::size_t count) noexcept
    {
        resource_->deallocate(pointer, count * sizeof(T), alignof(T));
    }

    // Propagate to allocator-aware nested elements (notably string bytes).
    // Plain aggregate elements retain their own explicitly seeded resources.
    template <class U, class... Args> void construct(U* pointer, Args&&... args)
    {
        std::uninitialized_construct_using_allocator(pointer, *this, std::forward<Args>(args)...);
    }

    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept
    {
        return resource_;
    }

    template <class U> bool operator==(const ResourceAllocator<U>& other) const noexcept
    {
        return resource_ == other.resource();
    }

private:
    std::pmr::memory_resource* resource_ = std::pmr::get_default_resource();
};

template <class T> using ResourceVector = std::vector<T, ResourceAllocator<T>>;
using ResourceString = std::basic_string<char, std::char_traits<char>, ResourceAllocator<char>>;
}
