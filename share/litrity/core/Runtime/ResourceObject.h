#pragma once

#include <memory>
#include <memory_resource>
#include <utility>

namespace litrity::runtime
{
// Private bulk-lifetime ownership. The explicit resource must outlive the
// object and contain failures from foreign deallocation callbacks.
template <class T> struct ResourceDelete
{
    std::pmr::memory_resource* resource = std::pmr::get_default_resource();

    void operator()(T* value) const noexcept
    {
        if (!value)
        {
            return;
        }
        std::destroy_at(value);
        resource->deallocate(value, sizeof(T), alignof(T));
    }
};

template <class T> using ResourceObject = std::unique_ptr<T, ResourceDelete<T>>;

template <class T, class... Args>
[[nodiscard]] ResourceObject<T> makeResourceObject(std::pmr::memory_resource* resource, Args&&... args)
{
    const auto releaseStorage = [resource](T* address) noexcept
    {
        resource->deallocate(address, sizeof(T), alignof(T));
    };
    // Until construction succeeds the owner releases raw storage without destroying T.
    std::unique_ptr<T, decltype(releaseStorage)> storage(static_cast<T*>(resource->allocate(sizeof(T), alignof(T))),
                                                         releaseStorage);
    std::construct_at(storage.get(), std::forward<Args>(args)...);
    return ResourceObject<T>(storage.release(), ResourceDelete<T>{resource});
}
}
