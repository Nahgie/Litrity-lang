#pragma once

#include "Interop/NativeReferenceStorage.h"

#include <bit>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

namespace litrity::interop
{

// Invocation-owned arrays contain the exact C++ scalar objects, including bool.
// Descriptors and aliases are complete before any element address is published.
class NativeBufferStorage
{
public:
    explicit NativeBufferStorage(std::pmr::memory_resource* resource) noexcept;

    void reset(std::size_t arguments);
    [[nodiscard]] bool
    declare(std::size_t index, void* identity, void* source, NativeScalarKind kind, bool writable, std::size_t length);
    [[nodiscard]] bool resolveAliases() noexcept;

    // Reader returns an optional scalar word from already-prepared source storage.
    // Alias representatives are copied once; no callback or address escapes here.
    template <class Reader> [[nodiscard]] bool prepare(std::size_t index, Reader&& read)
    {
        if (state_ != State::Resolved || index >= buffers_.size() || !buffers_[index].identity)
        {
            return false;
        }
        auto& buffer = buffers_[buffers_[index].representative];
        if (buffer.prepared)
        {
            return true;
        }
        buffer.prepared = std::visit(
            [&](auto& values)
            {
                using Storage = std::remove_cvref_t<decltype(values)>;
                if constexpr (std::is_same_v<Storage, std::monostate>)
                {
                    return false;
                }
                else
                {
                    values.reserve(buffer.length);
                    for (std::size_t element = 0; element < buffer.length; ++element)
                    {
                        const auto bits = read(element);
                        if (!bits || !values.set(element, *bits))
                        {
                            return false;
                        }
                    }
                    return true;
                }
            },
            buffer.values);
        return buffer.prepared;
    }

    [[nodiscard]] bool finish() noexcept;

    // Locations are addresses of actual source elements, never foreign pointers.
    // std::less provides a total order without subtracting unrelated pointers.
    template <class Location>
    [[nodiscard]] bool bindReferences(NativeReferenceStorage& references, Location&& location) noexcept
    {
        if (state_ != State::Published)
        {
            return false;
        }
        for (std::size_t reference = 0; reference < references.size(); ++reference)
        {
            const auto identity = references.source(reference);
            if (!identity)
            {
                continue;
            }
            for (const auto index : order_)
            {
                const auto& buffer = buffers_[index];
                if (buffer.representative != index)
                {
                    continue;
                }
                std::size_t first = 0;
                std::size_t last = buffer.length;
                while (first < last)
                {
                    const auto middle = first + (last - first) / 2;
                    if (std::less<void*>{}(location(buffer.source, middle), identity))
                    {
                        first = middle + 1;
                    }
                    else
                    {
                        last = middle;
                    }
                }
                if (first == buffer.length || location(buffer.source, first) != identity)
                {
                    continue;
                }
                if (buffer.writable || references.writable(reference) ||
                    !references.redirect(reference, buffer.kind, address(index, first)))
                {
                    state_ = State::Unavailable;
                    references.reset(0);
                    return false;
                }
            }
        }
        return true;
    }

    [[nodiscard]] void* address(std::size_t index, std::size_t element = 0) noexcept;
    [[nodiscard]] std::uint64_t value(std::size_t index, std::size_t element) const noexcept;

    // Select the exact element type once for a whole, already-published array.
    // Copyback must remain non-allocating even after a contained foreign failure.
    template <class Writer> void copyValues(std::size_t index, Writer&& write) const noexcept
    {
        static_assert(std::is_nothrow_invocable_v<Writer&, std::size_t, std::uint64_t>);
        if (state_ != State::Published || index >= buffers_.size() || !buffers_[index].identity)
        {
            return;
        }
        const auto& buffer = buffers_[buffers_[index].representative];
        std::visit(
            [&](const auto& values)
            {
                using Storage = std::remove_cvref_t<decltype(values)>;
                if constexpr (!std::is_same_v<Storage, std::monostate>)
                {
                    for (std::size_t element = 0; element < buffer.length; ++element)
                    {
                        write(element, values.value(element));
                    }
                }
            },
            buffer.values);
    }

    [[nodiscard]] void* source(std::size_t index) const noexcept;
    [[nodiscard]] NativeScalarKind kind(std::size_t index) const noexcept;
    [[nodiscard]] bool writable(std::size_t index) const noexcept;
    [[nodiscard]] std::size_t length(std::size_t index) const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept;

private:
    template <class T> class TypedArray
    {
    public:
        explicit TypedArray(std::pmr::memory_resource* resource) noexcept
            : resource_(resource)
        {
        }

        ~TypedArray()
        {
            release();
        }

        TypedArray(TypedArray&& other) noexcept
            : data_(std::exchange(other.data_, nullptr))
            , capacity_(std::exchange(other.capacity_, 0))
            , resource_(other.resource_)
        {
        }

        TypedArray& operator=(TypedArray&& other) noexcept
        {
            if (this != &other)
            {
                release();
                data_ = std::exchange(other.data_, nullptr);
                capacity_ = std::exchange(other.capacity_, 0);
                resource_ = other.resource_;
                empty_ = T{};
            }
            return *this;
        }

        TypedArray(const TypedArray&) = delete;
        TypedArray& operator=(const TypedArray&) = delete;

        void reserve(std::size_t count)
        {
            empty_ = T{};
            if (count <= capacity_)
            {
                return;
            }
            if (count > std::numeric_limits<std::size_t>::max() / sizeof(T))
            {
                throw std::length_error("native buffer storage limit exceeded");
            }
            auto* replacement = std::pmr::polymorphic_allocator<T>(resource_).allocate(count);
            release();
            data_ = replacement;
            capacity_ = count;
        }

        [[nodiscard]] bool set(std::size_t index, std::uint64_t bits) noexcept
        {
            if constexpr (std::is_same_v<T, bool>)
            {
                if (bits > 1)
                {
                    return false;
                }
                std::construct_at(data_ + index, bits != 0);
            }
            else if constexpr (std::is_same_v<T, float>)
            {
                std::construct_at(data_ + index, std::bit_cast<float>(static_cast<std::uint32_t>(bits)));
            }
            else if constexpr (std::is_same_v<T, double>)
            {
                std::construct_at(data_ + index, std::bit_cast<double>(bits));
            }
            else
            {
                std::construct_at(data_ + index, static_cast<T>(bits));
            }
            return true;
        }

        [[nodiscard]] void* address(std::size_t index, bool empty) noexcept
        {
            return empty ? &empty_ : data_ + index;
        }

        [[nodiscard]] std::uint64_t value(std::size_t index) const noexcept
        {
            if constexpr (std::is_same_v<T, float>)
            {
                return std::bit_cast<std::uint32_t>(data_[index]);
            }
            else if constexpr (std::is_same_v<T, double>)
            {
                return std::bit_cast<std::uint64_t>(data_[index]);
            }
            else
            {
                return static_cast<std::uint64_t>(data_[index]);
            }
        }

    private:
        void release() noexcept
        {
            if (data_)
            {
                std::pmr::polymorphic_allocator<T>(resource_).deallocate(data_, capacity_);
                data_ = nullptr;
                capacity_ = 0;
            }
        }

        T* data_ = nullptr;
        std::size_t capacity_ = 0;
        std::pmr::memory_resource* resource_;
        T empty_{};
    };

    using Values = std::variant<std::monostate,
                                TypedArray<bool>,
                                TypedArray<signed char>,
                                TypedArray<unsigned char>,
                                TypedArray<short>,
                                TypedArray<unsigned short>,
                                TypedArray<int>,
                                TypedArray<unsigned int>,
                                TypedArray<long>,
                                TypedArray<unsigned long>,
                                TypedArray<long long>,
                                TypedArray<unsigned long long>,
                                TypedArray<float>,
                                TypedArray<double>>;

    struct Buffer
    {
        Values values;
        void* identity = nullptr;
        void* source = nullptr;
        std::size_t length = 0;
        std::uint16_t representative = 0;
        NativeScalarKind kind = NativeScalarKind::Invalid;
        bool writable = false;
        bool prepared = false;
    };

    template <class T> void useArray(Buffer& buffer)
    {
        if (!std::holds_alternative<TypedArray<T>>(buffer.values))
        {
            buffer.values.template emplace<TypedArray<T>>(resource());
        }
    }

    enum class State : std::uint8_t
    {
        Unavailable,
        Collecting,
        Resolved,
        Published,
    };

    runtime::ResourceVector<Buffer> buffers_;
    runtime::ResourceVector<std::uint16_t> order_;
    State state_ = State::Unavailable;
};

}
