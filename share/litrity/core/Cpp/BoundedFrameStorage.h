#pragma once

#include "Cpp/FrameStorage.h"

#include <concepts>
#include <cstddef>
#include <expected>
#include <optional>
#include <type_traits>
#include <variant>

namespace litrity::cpp_runtime
{

// Selected only for proven nonescaping scalar aggregate scratch in a bounded
// direct-call chain. Logical invocation admission is independent of this storage.
template <typename T> class LocalFrameStorage
{
public:
    LocalFrameStorage() noexcept
    {
    }

    LocalFrameStorage(const LocalFrameStorage&) = delete;
    LocalFrameStorage& operator=(const LocalFrameStorage&) = delete;

    [[nodiscard]] static auto create(MemoryDomain& memory) noexcept
    {
        static_assert(std::is_nothrow_default_constructible_v<T> && std::is_nothrow_destructible_v<T>);
        // Removing physical allocation must not remove its domain admission
        // check, including an independently poisoned shared domain.
        if (!memory.valid())
        {
            return std::expected<LocalFrameStorage, DiagnosticCode>(std::unexpect, DiagnosticCode::InternalFailure);
        }
        // Guaranteed prvalue elision keeps immovable aggregate fields in their
        // final stack slot; no copy, allocator or callback is involved.
        return std::expected<LocalFrameStorage, DiagnosticCode>(std::in_place);
    }

    [[nodiscard]] T& value() noexcept
    {
        return value_;
    }

private:
    T value_;
};

// The bound includes expected's state and alignment, not just aggregate payload.
// Oversized layouts retain the original single charged allocation.
template <typename T, std::size_t MaximumBytes> class FrameStorageSelection
{
    using Local = LocalFrameStorage<T>;
    using Result = std::expected<Local, DiagnosticCode>;

public:
    using Type = std::conditional_t<(sizeof(Result) <= MaximumBytes), Local, FrameStorage<T>>;
};

template <typename T, std::size_t MaximumBytes>
using BoundedFrameStorage = typename FrameStorageSelection<T, MaximumBytes>::Type;

// These descriptors are needed only for the duration of a direct call. Keep
// the original physical reservation when the domain observes allocations.
template <typename T> class RootReferenceFrame
{
public:
    explicit RootReferenceFrame(std::in_place_t) noexcept : storage_(std::in_place_index<0>) {}
    explicit RootReferenceFrame(FrameStorage<T>&& charged) noexcept
        : storage_(std::in_place_index<1>, std::move(charged))
    {
    }

    [[nodiscard]] static std::expected<RootReferenceFrame, DiagnosticCode> create(MemoryDomain& memory) noexcept
    {
        if (memory.permitsBoundedLocalReserve())
        {
            return std::expected<RootReferenceFrame, DiagnosticCode>(std::in_place, std::in_place);
        }
        auto charged = FrameStorage<T>::create(memory);
        if (!charged)
        {
            return std::unexpected(charged.error());
        }
        return std::expected<RootReferenceFrame, DiagnosticCode>(std::in_place, std::move(*charged));
    }

    [[nodiscard]] T& value() noexcept
    {
        if (auto* local = std::get_if<0>(&storage_))
        {
            return *local;
        }
        return std::get<1>(storage_).value();
    }

private:
    std::variant<T, FrameStorage<T>> storage_;
};

template <typename T, std::size_t MaximumBytes>
using BoundedRootReferenceFrame =
    std::conditional_t<(sizeof(std::expected<RootReferenceFrame<T>, DiagnosticCode>) <= MaximumBytes),
                       RootReferenceFrame<T>, FrameStorage<T>>;

// Each use of these local descriptors was lowered to its known owner. Keep
// the original allocation size and lifetime wherever the domain observes it.
template <typename T, std::size_t MaximumBytes>
[[nodiscard]] std::expected<std::optional<FrameStorage<T>>, DiagnosticCode>
reserveElidedRootFrame(MemoryDomain& memory) noexcept
{
    if constexpr (std::same_as<BoundedRootReferenceFrame<T, MaximumBytes>, RootReferenceFrame<T>>)
    {
        if (memory.permitsBoundedLocalReserve())
        {
            return std::nullopt;
        }
    }
    auto charged = FrameStorage<T>::create(memory);
    if (!charged)
    {
        return std::unexpected(charged.error());
    }
    return std::optional<FrameStorage<T>>(std::in_place, std::move(*charged));
}

}
