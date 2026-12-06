#pragma once

#include "Cpp/FixedArrayValue.h"
#include "Cpp/NativeReference.h"

namespace litrity::cpp_runtime
{

// These private accessors are used only after the entire writable argument set
// has materialized. Source storage cannot resize or reenter during a Native call.
// Loop bounds come from the same live owner; commit never allocates or detaches.
template <typename T> struct NativeArrayAccess<DynamicArray<T>>
{
    using Value = T;
    // Relational order covers subobjects of successive vector elements.
    static constexpr bool kOrderedElements = true;

    [[nodiscard]] static std::expected<void, DiagnosticCode> prepare(DynamicArray<T>& source,
                                                                     MemoryDomain& memory) noexcept
    {
        // Empty storage has no elements to detach and must not allocate solely
        // to provide a non-null foreign pointer; each cell owns an empty scalar.
        return source.size() == 0 ? std::expected<void, DiagnosticCode>{} : source.prepare(memory);
    }

    [[nodiscard]] static bool valid(const DynamicArray<T>&) noexcept
    {
        return true;
    }

    [[nodiscard]] static T* element(DynamicArray<T>& source, std::size_t index) noexcept
    {
        return &source.storage_->elements[index].value;
    }

    [[nodiscard]] static const T* element(const DynamicArray<T>& source, std::size_t index) noexcept
    {
        return &source.storage_->elements[index].value;
    }
};

template <typename T, std::size_t Size> struct NativeArrayAccess<FixedArray<T, Size>>
{
    using Value = T;
    // Objects constructed in byte storage are not elements of a T array.
    static constexpr bool kOrderedElements = false;

    [[nodiscard]] static std::expected<void, DiagnosticCode> prepare(FixedArray<T, Size>& source,
                                                                     MemoryDomain&) noexcept
    {
        return valid(source) ? std::expected<void, DiagnosticCode>{}
                             : std::unexpected(DiagnosticCode::InvalidReferenceAccess);
    }

    [[nodiscard]] static bool valid(const FixedArray<T, Size>& source) noexcept
    {
        return source.initialized_ == Size;
    }

    [[nodiscard]] static T* element(FixedArray<T, Size>& source, std::size_t index) noexcept
    {
        return std::launder(source.slot(index));
    }

    [[nodiscard]] static const T* element(const FixedArray<T, Size>& source, std::size_t index) noexcept
    {
        return std::launder(reinterpret_cast<const T*>(source.storage_.data() + index * sizeof(T)));
    }
};

struct NativeBufferDescriptor
{
    const void* source;
    const void* address;
    std::size_t length;
    std::uint16_t representative;
    std::uint8_t kind;
    bool writable;
};

[[nodiscard]] inline bool resolveNativeBuffers(std::span<NativeBufferDescriptor> buffers,
                                               std::span<std::uint16_t> order) noexcept
{
    if (buffers.size() > 1 && order.size() != buffers.size())
    {
        return false;
    }
    for (std::size_t index = 0; index < order.size(); ++index)
    {
        order[index] = static_cast<std::uint16_t>(index);
    }
    std::ranges::sort(order,
                      [&](std::uint16_t left, std::uint16_t right)
                      {
                          return buffers[left].source == buffers[right].source
                                     ? left < right
                                     : std::less<const void*>{}(buffers[left].source, buffers[right].source);
                      });
    for (std::size_t index = 1; index < order.size(); ++index)
    {
        auto& current = buffers[order[index]];
        const auto& previous = buffers[order[index - 1]];
        if (current.source == previous.source)
        {
            if (current.writable || previous.writable || current.kind != previous.kind ||
                current.length != previous.length)
            {
                return false;
            }
            current.representative = previous.representative;
        }
    }
    return true;
}

// finishNativeReferences has already ordered aliases. This view reuses its
// compact indices, or natural order when sorted, without a second sorted copy.
class NativeReferenceLookup
{
public:
    NativeReferenceLookup(std::span<NativeReferenceDescriptor> references,
                          std::span<const std::uint16_t> order) noexcept
        : references_(references)
        , order_(order)
        , sorted_(std::ranges::is_sorted(references, std::less<const void*>{}, &NativeReferenceDescriptor::source))
    {
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return references_.size();
    }

    [[nodiscard]] NativeReferenceDescriptor& at(std::size_t index) const noexcept
    {
        return references_[sorted_ ? index : references_.size() == 2 ? 1 - index : order_[index]];
    }

    [[nodiscard]] std::size_t lowerBound(const void* source) const noexcept
    {
        std::size_t first = 0;
        auto last = size();
        while (first < last)
        {
            const auto middle = first + (last - first) / 2;
            if (std::less<const void*>{}(at(middle).source, source))
            {
                first = middle + 1;
            }
            else
            {
                last = middle;
            }
        }
        return first;
    }

    [[nodiscard]] bool bind(const void* source, const void* address, std::uint8_t kind, bool writable) const noexcept
    {
        for (auto index = lowerBound(source); index < size() && at(index).source == source; ++index)
        {
            auto& reference = at(index);
            if (writable || reference.writable || reference.kind != kind)
            {
                return false;
            }
            reference.address = address;
        }
        return true;
    }

private:
    std::span<NativeReferenceDescriptor> references_;
    std::span<const std::uint16_t> order_;
    bool sorted_;
};

// Multiple parameters of one exact builtin type share one real array allocation.
// Planning counts only alias representatives. Published slices never overlap;
// the invocation owns the arena until copyback and all foreign cleanup finish.
template <typename Native> class NativeBufferArena
{
    static_assert(nativeReferenceKind<Native>() != 0);

public:
    NativeBufferArena() noexcept = default;
    NativeBufferArena(const NativeBufferArena&) = delete;
    NativeBufferArena& operator=(const NativeBufferArena&) = delete;

    ~NativeBufferArena()
    {
        if (values_)
        {
            std::pmr::polymorphic_allocator<Native>(memory_).deallocate(values_, count_);
        }
    }

    [[nodiscard]] bool add(std::size_t count) noexcept
    {
        constexpr auto kMaximum = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(Native);
        if (count > kMaximum - count_)
        {
            return false;
        }
        count_ += count;
        return true;
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> allocate(MemoryDomain& memory) noexcept
    {
        if (count_ == 0)
        {
            return {};
        }
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                memory_ = &memory;
                values_ = std::pmr::polymorphic_allocator<Native>(&memory).allocate(count_);
                return {};
            });
    }

    [[nodiscard]] std::expected<Native*, DiagnosticCode> take(std::size_t count) noexcept
    {
        if (count > count_ - used_ || (count != 0 && values_ == nullptr))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        auto* result = count == 0 ? nullptr : values_ + used_;
        used_ += count;
        return result;
    }

private:
    Native* values_ = nullptr;
    MemoryDomain* memory_ = nullptr;
    std::size_t count_ = 0;
    std::size_t used_ = 0;
};

template <bool Owned> struct NativeBufferOwner
{
    MemoryDomain* memory = nullptr;
};

template <> struct NativeBufferOwner<false>
{
};

template <typename Native, typename Array, bool Owned = true> class NativeBufferCell : private NativeBufferOwner<Owned>
{
    using Access = NativeArrayAccess<std::remove_const_t<Array>>;
    using Value = typename Access::Value;
    static_assert(nativeScalarCompatible<Native, Value>() && nativeReferenceKind<Native>() != 0);

public:
    NativeBufferCell() noexcept = default;
    NativeBufferCell(const NativeBufferCell&) = delete;
    NativeBufferCell& operator=(const NativeBufferCell&) = delete;

    ~NativeBufferCell()
    {
        if constexpr (Owned)
        {
            if (values_)
            {
                std::pmr::polymorphic_allocator<Native>(this->memory).deallocate(values_, source_->size());
            }
        }
    }

    [[nodiscard]] bool describe(NativeBufferDescriptor& descriptor, Array* source, std::uint16_t position) noexcept
    {
        if (!source || !Access::valid(*source))
        {
            return false;
        }
        source_ = source;
        descriptor.source = source->size() == 0 ? static_cast<const void*>(source) : Access::element(*source, 0);
        descriptor.address = nullptr;
        descriptor.length = source->size();
        descriptor.representative = position;
        descriptor.kind = nativeReferenceKind<Native>();
        descriptor.writable = !std::is_const_v<Array>;
        return true;
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> prepare(MemoryDomain& memory) noexcept
        requires(Owned)
    {
        return prepare<false>(memory, nullptr);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> prepare(MemoryDomain& memory,
                                                              const NativeReferenceLookup& references) noexcept
        requires(Owned)
    {
        return prepare<true>(memory, &references);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> prepare(NativeBufferArena<Native>& arena) noexcept
        requires(!Owned)
    {
        return prepare<false>(arena, nullptr);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> prepare(NativeBufferArena<Native>& arena,
                                                              const NativeReferenceLookup& references) noexcept
        requires(!Owned)
    {
        return prepare<true>(arena, &references);
    }

private:
    template <bool WithReferences>
    [[nodiscard]] std::expected<void, DiagnosticCode> prepare(MemoryDomain& memory,
                                                              const NativeReferenceLookup* references) noexcept
        requires(Owned)
    {
        const auto length = source_->size();
        if (length == 0)
        {
            return {};
        }
        if (length > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(Native))
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        const auto allocated = containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                this->memory = &memory;
                // allocate creates real array storage, including bool. Source
                // wrapper subobjects and inline byte slots are not a T array.
                values_ = std::pmr::polymorphic_allocator<Native>(&memory).allocate(length);
                return {};
            });
        if (!allocated)
        {
            return allocated;
        }
        // Scalar construction and alias checks cannot throw. Keep the copy loop
        // outside the allocator's exception boundary so it can inline independently.
        return fill<WithReferences>(references, length);
    }

    template <bool WithReferences>
    [[nodiscard]] std::expected<void, DiagnosticCode> prepare(NativeBufferArena<Native>& arena,
                                                              const NativeReferenceLookup* references) noexcept
        requires(!Owned)
    {
        const auto length = source_->size();
        const auto values = arena.take(length);
        if (!values)
        {
            return std::unexpected(values.error());
        }
        values_ = *values;
        return fill<WithReferences>(references, length);
    }

    template <bool WithReferences>
    [[nodiscard]] std::expected<void, DiagnosticCode> fill(const NativeReferenceLookup* references,
                                                           std::size_t length) noexcept
    {
        for (std::size_t index = 0; index < length; ++index)
        {
            const auto source = Access::element(*source_, index);
            std::construct_at(values_ + index, static_cast<Native>(*source));
            if constexpr (WithReferences && !Access::kOrderedElements)
            {
                // Match actual object identity in the required fill pass;
                // no address/index ordering is assumed for inline slots.
                if (!references->bind(source, values_ + index, nativeReferenceKind<Native>(), !std::is_const_v<Array>))
                {
                    return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
                }
            }
        }
        if constexpr (WithReferences && Access::kOrderedElements)
        {
            if (!bindReferences(*references))
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
        }
        return {};
    }

public:
    [[nodiscard]] auto address() noexcept
    {
        using Pointer = std::conditional_t<std::is_const_v<Array>, const Native*, Native*>;
        return static_cast<Pointer>(values_ ? values_ : &empty_);
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return source_->size();
    }

    [[nodiscard]] bool bindReferences(const NativeReferenceLookup& references) noexcept
        requires(Access::kOrderedElements)
    {
        const auto length = source_->size();
        if (length == 0)
        {
            return true;
        }
        const auto end = Access::element(*source_, length - 1);
        for (auto index = references.lowerBound(Access::element(*source_, 0)); index < references.size(); ++index)
        {
            auto& reference = references.at(index);
            if (std::less<const void*>{}(end, reference.source))
            {
                break;
            }
            std::size_t first = 0;
            auto last = length;
            while (first < last)
            {
                const auto middle = first + (last - first) / 2;
                if (std::less<const void*>{}(Access::element(*source_, middle), reference.source))
                {
                    first = middle + 1;
                }
                else
                {
                    last = middle;
                }
            }
            if (first != length && Access::element(*source_, first) == reference.source)
            {
                if (!std::is_const_v<Array> || reference.writable || reference.kind != nativeReferenceKind<Native>())
                {
                    return false;
                }
                reference.address = values_ + first;
            }
        }
        return true;
    }

    void commit() noexcept
    {
        if constexpr (!std::is_const_v<Array>)
        {
            for (std::size_t index = 0; index < source_->size(); ++index)
            {
                *Access::element(*source_, index) = static_cast<Value>(values_[index]);
            }
        }
    }

private:
    Array* source_ = nullptr;
    Native* values_ = nullptr;
    Native empty_{};
};

}
