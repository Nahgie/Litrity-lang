#pragma once

#include "Cpp/FrameStorage.h"
#include "Cpp/NativeScalar.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <span>

namespace litrity::cpp_runtime
{

// Resolve again after every writable path has detached. The caller keeps no
// physical element address from the first, materializing pass.
template <bool Writable, typename Borrow>
[[nodiscard]] auto nativeReferencePointer(Borrow& borrow) noexcept
    requires(std::is_pointer_v<Borrow>)
{
    using Result = std::expected<Borrow, DiagnosticCode>;
    static_assert(!Writable || !std::is_const_v<std::remove_pointer_t<Borrow>>);
    return borrow ? Result(borrow) : Result(std::unexpected(DiagnosticCode::InvalidReferenceAccess));
}

template <bool Writable, typename Borrow>
[[nodiscard]] auto nativeReferencePointer(Borrow& borrow, MemoryDomain& memory) noexcept
    requires(!std::is_pointer_v<Borrow>)
{
    if constexpr (Writable)
    {
        return borrow.writePointer(memory);
    }
    else
    {
        return borrow.readPointer();
    }
}

struct NativeReferenceDescriptor
{
    const void* source;
    const void* address;
    std::uint8_t kind;
    bool writable;
};

// Canonical builtin identities, independent of width: long and long long must
// stay distinct even on a target where both represent the same integer range.
template <typename T> consteval std::uint8_t nativeReferenceKind()
{
    constexpr std::array kinds{std::is_same_v<T, bool>,
                               std::is_same_v<T, signed char>,
                               std::is_same_v<T, unsigned char>,
                               std::is_same_v<T, short>,
                               std::is_same_v<T, unsigned short>,
                               std::is_same_v<T, int>,
                               std::is_same_v<T, unsigned int>,
                               std::is_same_v<T, long>,
                               std::is_same_v<T, unsigned long>,
                               std::is_same_v<T, long long>,
                               std::is_same_v<T, unsigned long long>,
                               std::is_same_v<T, float>,
                               std::is_same_v<T, double>};
    for (std::uint8_t index = 0; index < kinds.size(); ++index)
    {
        if (kinds[index])
        {
            return static_cast<std::uint8_t>(index + 1);
        }
    }
    return 0;
}

// Equal C++ types borrow their live scalar directly. Distinct equal-width
// builtin types need a real typed object, never an aliasing reinterpret_cast.
template <typename Native, bool Direct> struct NativeReferenceValue
{
    Native value;
};

template <typename Native> struct NativeReferenceValue<Native, true>
{
};

template <typename Language, bool Stored> struct NativeReferenceSource
{
    Language* source;
};

template <typename Language> struct NativeReferenceSource<Language, false>
{
};

template <typename Native, typename Language>
class NativeReferenceCell
    : private NativeReferenceValue<Native, std::is_same_v<Native, std::remove_const_t<Language>>>,
      private NativeReferenceSource<Language,
                                    !std::is_const_v<Language> || std::is_same_v<Native, std::remove_const_t<Language>>>
{
public:
    using Value = std::remove_const_t<Language>;
    static_assert(nativeScalarCompatible<Native, Value>());
    static_assert(nativeReferenceKind<Native>() != 0);

    void prepare(Language* source) noexcept
    {
        if constexpr (!std::is_const_v<Language> || std::is_same_v<Native, Value>)
        {
            this->source = source;
        }
        if constexpr (!std::is_same_v<Native, Value>)
        {
            this->value = static_cast<Native>(*source);
        }
    }

    [[nodiscard]] auto address() noexcept
    {
        if constexpr (std::is_same_v<Native, Value>)
        {
            return this->source;
        }
        else
        {
            return &this->value;
        }
    }

    void describe(NativeReferenceDescriptor& destination, Language* source) noexcept
    {
        // Fill final storage: returning a padded record can force an avoidable
        // temporary and partial-store forwarding stalls on otherwise simple calls.
        destination.source = source;
        destination.address = address();
        destination.kind = nativeReferenceKind<Native>();
        destination.writable = !std::is_const_v<Language>;
    }

    void commit() noexcept
    {
        if constexpr (!std::is_const_v<Language> && !std::is_same_v<Native, Value>)
        {
            *this->source = static_cast<Value>(this->value);
        }
    }
};

// Keep descriptors in argument order and sort only bounded compact indices.
// Verified Native signatures have at most 1024 parameters. Publishing aliases
// in these same descriptors avoids a second address list; none escape before
// validation succeeds. The caller owns matching scratch for three or more refs.
[[nodiscard]] inline bool finishNativeReferences(std::span<NativeReferenceDescriptor> references,
                                                 std::span<std::uint16_t> order = {}) noexcept
{
    if (references.size() == 2)
    {
        const auto& first = references[0];
        auto& second = references[1];
        const bool shared = first.source == second.source;
        if (shared && (first.writable || second.writable || first.kind != second.kind))
        {
            return false;
        }
        if (shared)
        {
            second.address = first.address;
        }
        return true;
    }
    if (references.size() > 2 && order.size() != references.size())
    {
        return false;
    }
    const auto publish = [&](auto indexAt) noexcept
    {
        const NativeReferenceDescriptor* previous = nullptr;
        const void* shared = nullptr;
        for (std::size_t index = 0; index < references.size(); ++index)
        {
            auto& current = references[indexAt(index)];
            if (previous && current.source == previous->source)
            {
                if (current.writable || previous->writable || current.kind != previous->kind)
                {
                    return false;
                }
                current.address = shared;
            }
            else
            {
                shared = current.address;
            }
            previous = &current;
        }
        return true;
    };
    if (!std::ranges::is_sorted(references, std::less<const void*>{}, &NativeReferenceDescriptor::source))
    {
        for (std::size_t index = 0; index < order.size(); ++index)
        {
            order[index] = static_cast<std::uint16_t>(index);
        }
        std::ranges::sort(order,
                          std::less<const void*>{},
                          [&](std::uint16_t index)
                          {
                              return references[index].source;
                          });
        return publish(
            [&](std::size_t index)
            {
                return order[index];
            });
    }
    return publish(
        [](std::size_t index)
        {
            return index;
        });
}

}
