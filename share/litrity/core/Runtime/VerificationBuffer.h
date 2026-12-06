#pragma once

#include "Runtime/OperationFailure.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <exception>
#include <limits>
#include <memory>
#include <memory_resource>
#include <span>
#include <type_traits>

namespace litrity::runtime
{
// Private proof scratch for plain records. Exact PMR requests and a fixed growth
// rule keep scratch charges independent of std::vector's capacity policy.
// The resource outlives the buffer. No ownership transfer or element exceptions.
template <class T> class VerificationBuffer
{
    static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>);
    static_assert(std::is_nothrow_copy_constructible_v<T> && std::is_nothrow_copy_assignable_v<T>);

public:
    explicit VerificationBuffer(std::pmr::memory_resource* resource) noexcept
        : allocator_(resource)
    {
    }

    VerificationBuffer(std::size_t count, std::pmr::memory_resource* resource)
        : VerificationBuffer(resource)
    {
        resize(count);
    }

    VerificationBuffer(std::size_t count, T value, std::pmr::memory_resource* resource)
        : VerificationBuffer(resource)
    {
        assign(count, value);
    }

    VerificationBuffer(const VerificationBuffer& source, std::pmr::memory_resource* resource)
        : VerificationBuffer(resource)
    {
        assign(source.begin(), source.end());
    }

    VerificationBuffer(const VerificationBuffer&) = delete;
    VerificationBuffer& operator=(const VerificationBuffer&) = delete;

    ~VerificationBuffer()
    {
        release();
    }

    [[nodiscard]] T* data() noexcept
    {
        return data_;
    }

    [[nodiscard]] const T* data() const noexcept
    {
        return data_;
    }

    [[nodiscard]] T* begin() noexcept
    {
        return data_;
    }

    [[nodiscard]] const T* begin() const noexcept
    {
        return data_;
    }

    [[nodiscard]] T* end() noexcept
    {
        return size_ == 0 ? data_ : data_ + size_;
    }

    [[nodiscard]] const T* end() const noexcept
    {
        return size_ == 0 ? data_ : data_ + size_;
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return size_;
    }

    [[nodiscard]] std::size_t capacity() const noexcept
    {
        return capacity_;
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return size_ == 0;
    }

    [[nodiscard]] T& operator[](std::size_t index) noexcept
    {
        checkIndex(index);
        return data_[index];
    }

    [[nodiscard]] const T& operator[](std::size_t index) const noexcept
    {
        checkIndex(index);
        return data_[index];
    }

    [[nodiscard]] T& back() noexcept
    {
        if (empty())
        {
            std::terminate();
        }
        return data_[size_ - 1];
    }

    [[nodiscard]] const T& back() const noexcept
    {
        if (empty())
        {
            std::terminate();
        }
        return data_[size_ - 1];
    }

    [[nodiscard]] std::span<T> subspan(std::size_t first, std::size_t count) noexcept
    {
        if (first > size_ || count > size_ - first)
        {
            std::terminate();
        }
        return {first == 0 ? data_ : data_ + first, count};
    }

    [[nodiscard]] std::span<const T> subspan(std::size_t first, std::size_t count) const noexcept
    {
        if (first > size_ || count > size_ - first)
        {
            std::terminate();
        }
        return {first == 0 ? data_ : data_ + first, count};
    }

    void reserve(std::size_t count)
    {
        if (count <= capacity_)
        {
            return;
        }
        if (count > maximumSize())
        {
            exhausted();
        }
        auto* replacement = allocator_.allocate(count);
        if (size_ != 0)
        {
            std::uninitialized_copy_n(data_, size_, replacement);
        }
        release();
        data_ = replacement;
        capacity_ = count;
    }

    void resize(std::size_t count)
    {
        static_assert(std::is_nothrow_default_constructible_v<T>);
        reserve(count);
        if (count > size_)
        {
            std::uninitialized_value_construct_n(data_ + size_, count - size_);
        }
        else if (count < size_)
        {
            std::destroy_n(data_ + count, size_ - count);
        }
        size_ = count;
    }

    void clear() noexcept
    {
        if (size_ != 0)
        {
            std::destroy_n(data_, size_);
        }
        size_ = 0;
    }

    void push_back(T value)
    {
        if (size_ == capacity_)
        {
            if (size_ == maximumSize())
            {
                exhausted();
            }
            const auto growth =
                capacity_ == 0 ? std::size_t{1} : std::min<std::size_t>(capacity_, maximumSize() - capacity_);
            reserve(capacity_ + growth);
        }
        std::construct_at(data_ + size_, value);
        ++size_;
    }

    void assign(std::size_t count, T value)
    {
        reserve(count);
        const auto existing = std::min(count, size_);
        if (existing != 0)
        {
            std::fill_n(data_, existing, value);
        }
        if (count > size_)
        {
            std::uninitialized_fill_n(data_ + size_, count - size_, value);
        }
        else if (count < size_)
        {
            std::destroy_n(data_ + count, size_ - count);
        }
        size_ = count;
    }

    template <std::contiguous_iterator Iterator> void assign(Iterator first, Iterator last)
    {
        static_assert(std::is_same_v<std::iter_value_t<Iterator>, T>);
        // A self-subrange cannot grow this buffer. Copying toward begin is safe.
        if (first == last)
        {
            clear();
            return;
        }
        const auto count = static_cast<std::size_t>(last - first);
        if (std::to_address(first) == data_)
        {
            resize(count);
            return;
        }
        reserve(count);
        const auto existing = std::min(count, size_);
        if (existing != 0)
        {
            std::copy_n(first, existing, data_);
        }
        if (count > size_)
        {
            std::uninitialized_copy_n(first + size_, count - size_, data_ + size_);
        }
        else if (count < size_)
        {
            std::destroy_n(data_ + count, size_ - count);
        }
        size_ = count;
    }

    void erase(T* first, T* last) noexcept
    {
        // Proofs only remove the suffix produced by std::unique.
        if (last != end())
        {
            std::terminate();
        }
        if (first == last)
        {
            return;
        }
        const auto count = static_cast<std::size_t>(first - begin());
        std::destroy_n(first, size_ - count);
        size_ = count;
    }

private:
    void checkIndex(std::size_t index) const noexcept
    {
        if (index >= size_)
        {
            std::terminate();
        }
    }

    [[nodiscard]] static constexpr std::size_t maximumSize() noexcept
    {
        return std::min<std::size_t>(std::numeric_limits<std::size_t>::max() / sizeof(T),
                                     static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()));
    }

    [[noreturn]] static void exhausted()
    {
        throw OperationFailure{OperationFailureKind::ResourceLimit, "verification scratch index limit exceeded"};
    }

    void release() noexcept
    {
        if (!data_)
        {
            return;
        }
        std::destroy_n(data_, size_);
        allocator_.deallocate(data_, capacity_);
    }

    std::pmr::polymorphic_allocator<T> allocator_;
    T* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t capacity_ = 0;
};
}
