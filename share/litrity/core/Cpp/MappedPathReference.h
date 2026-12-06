#pragma once

#include "Cpp/AssociativeValue.h"
#include "Cpp/PathReference.h"

#include <memory>

namespace litrity::cpp_runtime
{

template <typename Owner, std::size_t Capacity, bool AggregateStores, bool Published> class MappedContainerLocator
{
    using Key = typename Owner::KeyType;
    using Value = typename Owner::Element;

public:
    MappedContainerLocator(const PathReference<Owner, Capacity, AggregateStores, Published>& root,
                           std::shared_ptr<void> parent,
                           Key&& key,
                           ContainerOwnerStamp&& stamp) noexcept
        : root_(root)
        , parent_(std::move(parent))
        , key_(std::move(key))
        , stamp_(std::move(stamp))
    {
    }

    [[nodiscard]] std::expected<const Value*, DiagnosticCode> element(std::size_t index) const noexcept
    {
        const auto owner = checkedOwner(index);
        if (!owner)
        {
            return std::unexpected(owner.error());
        }
        const auto value = (*owner)->findValue(key_);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        return *value ? value : std::unexpected(DiagnosticCode::InvalidReferenceAccess);
    }

    [[nodiscard]] std::expected<Value*, DiagnosticCode> mutableElement(MemoryDomain& memory, std::size_t index) noexcept
    {
        if constexpr (std::is_const_v<Owner>)
        {
            static_cast<void>(memory);
            static_cast<void>(index);
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        else
        {
            const auto checked = checkedOwner(index);
            if (!checked)
            {
                return std::unexpected(checked.error());
            }
            // A legal RHS can copy this map after projection. Resolve every parent
            // COW step now; the copied map preserves its logical identity and epoch.
            const auto owner = root_.writePointer(memory);
            if (!owner)
            {
                return std::unexpected(owner.error());
            }
            if (!(*owner)->matchesMapped(stamp_))
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
            return (*owner)->mutableMapped(memory, key_);
        }
    }

    [[nodiscard]] std::expected<void, DiagnosticCode>
    set(MemoryDomain& memory, std::size_t index, const Value& value) noexcept
    {
        const auto target = mutableElement(memory, index);
        return target ? assignValue(**target, value) : std::unexpected(target.error());
    }

    [[nodiscard]] std::expected<void, DiagnosticCode>
    setOwned(MemoryDomain& memory, std::size_t index, Value&& value) noexcept
    {
        const auto target = mutableElement(memory, index);
        return target ? moveValue(**target, value) : std::unexpected(target.error());
    }

private:
    PathReference<Owner, Capacity, AggregateStores, Published> root_;
    // Retain only the descriptor chain. Identity stamps are weak and do not
    // extend the lifetime of a removed map or its payloads.
    std::shared_ptr<void> parent_;
    Key key_;
    ContainerOwnerStamp stamp_;

    [[nodiscard]] std::expected<const Owner*, DiagnosticCode> checkedOwner(std::size_t index) const noexcept
    {
        if (index != 0)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        const auto owner = root_.readPointer();
        if (!owner)
        {
            return std::unexpected(owner.error());
        }
        return (*owner)->matchesMapped(stamp_) ? owner : std::unexpected(DiagnosticCode::InvalidReferenceAccess);
    }
};

// Selected only in generated programs with implicit mapped-owner projection.
// Existing programs keep the ordinary PathReference representation. A descriptor
// is allocated per live projection, never per stored map entry or scalar value.
template <typename T, std::size_t Capacity, bool AggregateStores = false, bool Published = false>
class MappedPathReference : public PathReference<T, Capacity, AggregateStores, Published>
{
    using Base = PathReference<T, Capacity, AggregateStores, Published>;

public:
    MappedPathReference() noexcept = default;
    MappedPathReference(const MappedPathReference&) noexcept = default;
    MappedPathReference& operator=(const MappedPathReference&) noexcept = default;

    template <typename U>
        requires(std::is_const_v<T> && std::same_as<U, std::remove_const_t<T>>)
    MappedPathReference(const MappedPathReference<U, Capacity, AggregateStores, Published>& source) noexcept
        : Base(static_cast<const PathReference<U, Capacity, AggregateStores, Published>&>(source))
        , context_(source.context_)
    {
    }

    template <typename U>
        requires(std::is_const_v<T> && std::same_as<U, std::remove_const_t<T>>)
    MappedPathReference& operator=(const MappedPathReference<U, Capacity, AggregateStores, Published>& source) noexcept
    {
        Base::operator=(static_cast<const PathReference<U, Capacity, AggregateStores, Published>&>(source));
        context_ = source.context_;
        return *this;
    }

    void setRoot(T& value) noexcept
    {
        Base::setRoot(value);
        context_.reset();
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> assign(ReferencePathView<T, Published> source) noexcept
    {
        const auto assigned = Base::assign(source);
        if (assigned)
        {
            // A parameter view borrows its caller's retained descriptor chain,
            // exactly as it borrows the caller's roots and live path prefix.
            context_.reset();
        }
        return assigned;
    }

    template <typename Parent, Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    element(const MappedPathReference<Parent, Capacity, AggregateStores, Published>& parent, Index index) noexcept
    {
        const auto projected = Base::element(base(parent), index);
        if (projected)
        {
            context_ = parent.context_;
        }
        return projected;
    }

    template <std::size_t Field, typename Parent>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    field(const MappedPathReference<Parent, Capacity, AggregateStores, Published>& parent) noexcept
    {
        const auto projected = Base::template field<Field>(base(parent));
        if (projected)
        {
            context_ = parent.context_;
        }
        return projected;
    }

    // The adjacent-load specialization does not transfer a mapped descriptor's
    // retained context. Generated mapped units keep the ordinary field/load pair.
    template <std::size_t Field, typename Parent>
    [[nodiscard]] std::expected<std::remove_const_t<T>, DiagnosticCode>
    fieldLoad(const PathReference<Parent, Capacity, AggregateStores, Published>& parent) noexcept = delete;

    template <typename Parent, Integer Row, Integer Column>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    matrix(const MappedPathReference<Parent, Capacity, AggregateStores, Published>& parent,
           Row row,
           Column column) noexcept
    {
        const auto projected = Base::matrix(base(parent), row, column);
        if (projected)
        {
            context_ = parent.context_;
        }
        return projected;
    }

    template <typename Parent, Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> elementRoot(Parent& parent, Index index) noexcept
    {
        const auto projected = Base::elementRoot(parent, index);
        if (projected)
        {
            context_.reset();
        }
        return projected;
    }

    template <typename Cursor> [[nodiscard]] std::expected<void, DiagnosticCode> cursorRoot(Cursor& cursor) noexcept
    {
        const auto projected = Base::cursorRoot(cursor);
        if (projected)
        {
            context_.reset();
        }
        return projected;
    }

    template <typename Owner>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    mapped(MemoryDomain& memory,
           const MappedPathReference<Owner, Capacity, AggregateStores, Published>& parent,
           const typename Owner::KeyType& key) noexcept
        requires(std::same_as<std::remove_const_t<T>, typename Owner::Element> &&
                 (!std::is_const_v<Owner> || std::is_const_v<T>))
    {
        const auto owner = parent.readPointer();
        if (!owner)
        {
            return std::unexpected(owner.error());
        }
        auto stamp = (*owner)->captureMapped(memory, key);
        if (!stamp)
        {
            return std::unexpected(stamp.error());
        }
        auto copiedKey = cloneElement(key);
        if (!copiedKey)
        {
            return std::unexpected(copiedKey.error());
        }
        using Locator = MappedContainerLocator<Owner, Capacity, AggregateStores, Published>;
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                auto locator = std::allocate_shared<Locator>(std::pmr::polymorphic_allocator<Locator>(&memory),
                                                             base(parent),
                                                             parent.context_,
                                                             std::move(*copiedKey),
                                                             std::move(*stamp));
                const auto projected = Base::elementRoot(*locator, 0U);
                if (!projected)
                {
                    return projected;
                }
                context_ = std::move(locator);
                return {};
            });
    }

private:
    template <typename, std::size_t, bool, bool> friend class MappedPathReference;
    std::shared_ptr<void> context_;

    template <typename Parent>
    [[nodiscard]] static const PathReference<Parent, Capacity, AggregateStores, Published>&
    base(const MappedPathReference<Parent, Capacity, AggregateStores, Published>& reference) noexcept
    {
        return reference;
    }
};

} // namespace litrity::cpp_runtime
