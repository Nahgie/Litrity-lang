#pragma once

#include "Cpp/MemoryDomain.h"
#include "Runtime/StandardLibrary/FileStream.h"
#include "Runtime/StandardLibrary/Input.h"
#include "Runtime/StandardLibrary/Json.h"
#include "Runtime/StandardLibrary/Random.h"
#include "Runtime/StandardLibrary/Regex.h"
#include "Runtime/StandardLibrary/TimeZoneValue.h"

#include <array>
#include <cstddef>
#include <expected>
#include <memory>
#include <type_traits>
#include <utility>

namespace litrity::cpp_runtime
{
// Compiler-private closed values obey the same destination-based transfer
// protocol as generated structs. In particular the 312-word RNG never travels
// through an expected<T> or temporary native-stack result.
template <class T> class ClosedLibraryValue
{
public:
    static constexpr bool kContainsHostObjects = false;

    ClosedLibraryValue() noexcept = default;
    ClosedLibraryValue(const ClosedLibraryValue&) = delete;
    ClosedLibraryValue& operator=(const ClosedLibraryValue&) = delete;
    ClosedLibraryValue(ClosedLibraryValue&&) = delete;
    ClosedLibraryValue& operator=(ClosedLibraryValue&&) = delete;

    ~ClosedLibraryValue()
    {
        reset();
    }

    [[nodiscard]] bool initialized() const noexcept
    {
        return initialized_;
    }

    template <class... Arguments>
    [[nodiscard]] std::expected<void, DiagnosticCode> initialize(Arguments&&... arguments) noexcept
    {
        static_assert(std::is_nothrow_constructible_v<T, Arguments...>);
        reset();
        std::construct_at(pointer(), std::forward<Arguments>(arguments)...);
        initialized_ = true;
        return {};
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> copyFrom(const ClosedLibraryValue& source) noexcept
    {
        static_assert(std::is_nothrow_copy_constructible_v<T>);
        if (!source.initialized_)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        if (this == &source)
        {
            return {};
        }
        reset();
        std::construct_at(pointer(), *source.pointer());
        initialized_ = true;
        return {};
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> moveFrom(ClosedLibraryValue& source) noexcept
    {
        static_assert(std::is_nothrow_move_constructible_v<T>);
        if (!source.initialized_)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        if (this == &source)
        {
            return {};
        }
        reset();
        std::construct_at(pointer(), std::move(*source.pointer()));
        initialized_ = true;
        source.reset();
        return {};
    }

    [[nodiscard]] std::expected<T*, DiagnosticCode> get() noexcept
    {
        if (!initialized_)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        return pointer();
    }

    [[nodiscard]] std::expected<const T*, DiagnosticCode> get() const noexcept
    {
        if (!initialized_)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        return pointer();
    }

    [[nodiscard]] bool ownsStorage(const MemoryDomain& memory) const noexcept
    {
        if constexpr (requires(const T& value) { value.resource(); })
        {
            return !initialized_ || pointer()->resource() == nullptr || pointer()->resource() == &memory;
        }
        else
        {
            static_cast<void>(memory);
            return true;
        }
    }

    template <class Snapshot>
    [[nodiscard]] std::expected<void, DiagnosticCode> snapshotWorker(Snapshot& snapshot) noexcept
    {
        if (!initialized_)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        if constexpr (requires(const T& value) {
                          value.snapshotSize();
                          value.cloneTo(&snapshot.memory);
                      })
        {
            const auto children = snapshot.children(pointer()->snapshotSize());
            if (!children)
            {
                return std::unexpected(children.error());
            }
            if (!ownsStorage(snapshot.memory))
            {
                return containAllocation(
                    [&]() -> std::expected<void, DiagnosticCode>
                    {
                        auto replacement = pointer()->cloneTo(&snapshot.memory);
                        *pointer() = std::move(replacement);
                        return {};
                    });
            }
        }
        return {};
    }

    void reset() noexcept
    {
        if (initialized_)
        {
            std::destroy_at(pointer());
            initialized_ = false;
        }
    }

private:
    [[nodiscard]] T* pointer() noexcept
    {
        return initialized_ ? std::launder(reinterpret_cast<T*>(storage_.data()))
                            : reinterpret_cast<T*>(storage_.data());
    }

    [[nodiscard]] const T* pointer() const noexcept
    {
        return std::launder(reinterpret_cast<const T*>(storage_.data()));
    }

    alignas(T) std::array<std::byte, sizeof(T)> storage_;
    bool initialized_ = false;
};

using RandomState = ClosedLibraryValue<runtime::stdlib::RandomState>;
using FileStream = ClosedLibraryValue<runtime::stdlib::FileStream>;
using Input = ClosedLibraryValue<runtime::stdlib::Input>;
using TimeZone = ClosedLibraryValue<runtime::stdlib::TimeZone>;
using RegexPattern = ClosedLibraryValue<runtime::stdlib::Pattern>;
using JsonValue = ClosedLibraryValue<runtime::stdlib::JsonValue>;
}
