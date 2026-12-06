#pragma once

#include "Cpp/ArrayValue.h"
#include "Cpp/PathReference.h"
#include "Runtime/ContainerKind.h"
#include "Runtime/ContainerOperation.h"

#include <cstdint>
#include <expected>
#include <type_traits>

namespace litrity::cpp_runtime
{

// All dispatch is a compile-time selection made from verified typed IR. Values
// are copied directly into their final register/slot, including immovable T.
template <ContainerOperation Operation, typename Owner, typename Value, typename... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
readContainer(MemoryDomain& memory, Owner& owner, Value& output, const Arguments&... arguments) noexcept
{
    constexpr auto kind = std::remove_const_t<Owner>::kKind;
    if constexpr (Operation == ContainerOperation::Read || Operation == ContainerOperation::GetFirst)
    {
        if constexpr (isMapContainerKind(kind))
        {
            return owner.copyTo(arguments..., output);
        }
        else
        {
            const auto source = owner.element(arguments...);
            return source ? assignValue(output, **source) : std::unexpected(source.error());
        }
    }
    else
    {
        const auto result = [&]() noexcept
        {
            if constexpr (Operation == ContainerOperation::Peek)
            {
                return owner.tryFront(output);
            }
            else if constexpr (Operation == ContainerOperation::PopFront)
            {
                return owner.tryPopFront(memory, output);
            }
            else if constexpr (Operation == ContainerOperation::PopBack)
            {
                return owner.tryPopBack(memory, output);
            }
            else
            {
                static_assert(Operation == ContainerOperation::RemoveFirst);
                return owner.tryRemove(memory, arguments..., output);
            }
        }();
        if (!result)
        {
            return std::unexpected(result.error());
        }
        constexpr auto absent = Operation == ContainerOperation::RemoveFirst ? DiagnosticCode::MissingMapRemoveKey
                                                                             : DiagnosticCode::EmptyArrayPop;
        return *result ? std::expected<void, DiagnosticCode>{} : std::unexpected(absent);
    }
}

template <typename Reference> [[nodiscard]] auto containerOutput(MemoryDomain& memory, const Reference& output) noexcept
{
    if constexpr (std::is_pointer_v<Reference>)
    {
        using Result = std::expected<Reference, DiagnosticCode>;
        return output ? Result(output) : Result(std::unexpected(DiagnosticCode::InvalidReferenceAccess));
    }
    else
    {
        return output.writePointer(memory);
    }
}

template <ContainerOperation Operation, typename Owner, typename Reference, typename... Arguments>
[[nodiscard]] std::expected<bool, DiagnosticCode>
tryContainer(MemoryDomain& memory, Owner& owner, const Reference& output, const Arguments&... arguments) noexcept
{
    constexpr auto kind = std::remove_const_t<Owner>::kKind;
    // Absence is checked before resolving a projected output: false must not
    // detach its parent, allocate storage or change even an owning output.
    if constexpr (isMapContainerKind(kind))
    {
        const auto present = owner.contains(arguments...);
        if (!present)
        {
            return std::unexpected(present.error());
        }
        if (!*present)
        {
            return false;
        }
    }
    else if constexpr (kind == ContainerKind::Matrix)
    {
        if (!owner.element(arguments...))
        {
            return false;
        }
    }
    else if (owner.size() == 0)
    {
        return false;
    }
    const auto destination = containerOutput(memory, output);
    if (!destination)
    {
        return std::unexpected(destination.error());
    }
    if constexpr (Operation == ContainerOperation::TryGet || Operation == ContainerOperation::TryGetFirst)
    {
        return owner.tryGet(arguments..., **destination);
    }
    else if constexpr (Operation == ContainerOperation::TryFront || Operation == ContainerOperation::TryPeek)
    {
        return owner.tryFront(**destination);
    }
    else if constexpr (Operation == ContainerOperation::TryBack)
    {
        return owner.tryBack(**destination);
    }
    else if constexpr (Operation == ContainerOperation::TryPopFront)
    {
        return owner.tryPopFront(memory, **destination);
    }
    else if constexpr (Operation == ContainerOperation::TryPopBack)
    {
        return owner.tryPopBack(memory, **destination);
    }
    else
    {
        static_assert(Operation == ContainerOperation::TryRemove || Operation == ContainerOperation::TryRemoveFirst);
        return owner.tryRemove(memory, arguments..., **destination);
    }
}

template <ContainerOperation Operation, typename Owner, typename... Arguments>
[[nodiscard]] auto callContainer(MemoryDomain& memory, Owner& owner, const Arguments&... arguments) noexcept
{
    if constexpr (Operation == ContainerOperation::Length)
    {
        return std::expected<std::uint64_t, DiagnosticCode>(static_cast<std::uint64_t>(owner.size()));
    }
    else if constexpr (Operation == ContainerOperation::Rows)
    {
        return std::expected<std::uint64_t, DiagnosticCode>(static_cast<std::uint64_t>(owner.rows()));
    }
    else if constexpr (Operation == ContainerOperation::Columns)
    {
        return std::expected<std::uint64_t, DiagnosticCode>(static_cast<std::uint64_t>(owner.columns()));
    }
    else if constexpr (Operation == ContainerOperation::Write)
    {
        return owner.set(memory, arguments...);
    }
    else if constexpr (Operation == ContainerOperation::Clear)
    {
        return owner.clear();
    }
    else if constexpr (Operation == ContainerOperation::PushFront)
    {
        return owner.pushFront(memory, arguments...);
    }
    else if constexpr (Operation == ContainerOperation::PushBack)
    {
        return owner.pushBack(memory, arguments...);
    }
    else if constexpr (Operation == ContainerOperation::Contains)
    {
        return owner.contains(arguments...);
    }
    else if constexpr (Operation == ContainerOperation::TryAdd)
    {
        return owner.tryAdd(memory, arguments...);
    }
    else if constexpr (Operation == ContainerOperation::Add)
    {
        return owner.add(memory, arguments...);
    }
    else if constexpr (Operation == ContainerOperation::Remove || Operation == ContainerOperation::RemoveFirst)
    {
        return owner.remove(memory, arguments...);
    }
    else if constexpr (Operation == ContainerOperation::TryRemove || Operation == ContainerOperation::TryRemoveFirst)
    {
        return owner.tryRemove(memory, arguments...);
    }
    else if constexpr (Operation == ContainerOperation::Count)
    {
        return std::expected<std::uint64_t, DiagnosticCode>(static_cast<std::uint64_t>(owner.count(arguments...)));
    }
    else if constexpr (Operation == ContainerOperation::GetAll)
    {
        return owner.getAll(memory, arguments...);
    }
    else if constexpr (Operation == ContainerOperation::RemoveAll)
    {
        const auto removed = owner.removeAll(memory, arguments...);
        return removed ? std::expected<std::uint64_t, DiagnosticCode>(static_cast<std::uint64_t>(*removed))
                       : std::unexpected(removed.error());
    }
    else
    {
        static_assert(Operation == ContainerOperation::Resize);
        return owner.resize(memory, arguments...);
    }
}

template <ContainerIterationMode Mode, typename Owner>
[[nodiscard]] auto beginContainerCursor(MemoryDomain& memory, Owner& owner) noexcept
{
    if constexpr (isMapContainerKind(Owner::kKind) || isSetContainerKind(Owner::kKind))
    {
        return owner.cursor(Mode);
    }
    else
    {
        return owner.cursor(memory, Mode);
    }
}

template <bool Mapped, typename Cursor, typename Value>
[[nodiscard]] std::expected<void, DiagnosticCode> readContainerCursor(const Cursor& cursor, Value& output) noexcept
{
    const auto value = [&]() noexcept
    {
        if constexpr (Mapped)
        {
            return cursor.value(cursor.generation());
        }
        else
        {
            return cursor.element(cursor.generation());
        }
    }();
    return value ? assignValue(output, **value) : std::unexpected(value.error());
}

} // namespace litrity::cpp_runtime
