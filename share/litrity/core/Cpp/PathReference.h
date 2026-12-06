#pragma once

#include "Cpp/InlineArrayValue.h"
#include "Cpp/ReferencePublication.h"

#include <algorithm>
#include <span>

namespace litrity::cpp_runtime
{

struct ReferenceCoordinateResolver
{
    using Read = std::expected<const void*, DiagnosticCode> (*)(const void*, std::size_t, std::size_t) noexcept;
    using Write = std::expected<void*, DiagnosticCode> (*)(void*, std::size_t, std::size_t, MemoryDomain&) noexcept;
    using Store =
        std::expected<void, DiagnosticCode> (*)(void*, std::size_t, std::size_t, MemoryDomain&, const void*) noexcept;
    using StoreOwned =
        std::expected<void, DiagnosticCode> (*)(void*, std::size_t, std::size_t, MemoryDomain&, void*) noexcept;
    Read read;
    Write write;
    Store store;
    StoreOwned storeOwned;
};

struct ReferencePathResolver
{
    using Read = std::expected<const void*, DiagnosticCode> (*)(const void*, std::size_t) noexcept;
    using Write = std::expected<void*, DiagnosticCode> (*)(void*, std::size_t, MemoryDomain&) noexcept;
    using Store = std::expected<void, DiagnosticCode> (*)(void*, std::size_t, MemoryDomain&, const void*) noexcept;
    using StoreOwned = std::expected<void, DiagnosticCode> (*)(void*, std::size_t, MemoryDomain&, void*) noexcept;
    Read read;
    Write write;
    Store store;
    StoreOwned storeOwned;
    const ReferenceCoordinateResolver* coordinates = nullptr;

    constexpr ReferencePathResolver(Read readStep, Write writeStep, Store storeStep, StoreOwned ownedStep) noexcept
        : read(readStep)
        , write(writeStep)
        , store(storeStep)
        , storeOwned(ownedStep)
    {
    }

    explicit constexpr ReferencePathResolver(const ReferenceCoordinateResolver& matrix) noexcept
        : read(nullptr)
        , write(nullptr)
        , store(nullptr)
        , storeOwned(nullptr)
        , coordinates(&matrix)
    {
    }
};

template <typename Owner> class ReferenceMatrixAccess
{
    using Child = typename Owner::Element;

    [[nodiscard]] static std::expected<const void*, DiagnosticCode>
    read(const void* owner, std::size_t row, std::size_t column) noexcept
    {
        const auto value = static_cast<const Owner*>(owner)->element(row, column);
        return value ? std::expected<const void*, DiagnosticCode>(*value) : std::unexpected(value.error());
    }

    [[nodiscard]] static std::expected<void*, DiagnosticCode>
    write(void* owner, std::size_t row, std::size_t column, MemoryDomain& memory) noexcept
    {
        const auto value = static_cast<Owner*>(owner)->mutableElement(memory, row, column);
        return value ? std::expected<void*, DiagnosticCode>(*value) : std::unexpected(value.error());
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode>
    store(void* owner, std::size_t row, std::size_t column, MemoryDomain& memory, const void* value) noexcept
    {
        return static_cast<Owner*>(owner)->set(memory, row, column, *static_cast<const Child*>(value));
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode>
    storeOwned(void* owner, std::size_t row, std::size_t column, MemoryDomain& memory, void* value) noexcept
    {
        const auto destination = static_cast<Owner*>(owner)->mutableElement(memory, row, column);
        return destination ? moveValue(**destination, *static_cast<Child*>(value))
                           : std::unexpected(destination.error());
    }

public:
    static constexpr ReferenceCoordinateResolver kCoordinates{read, write, store, storeOwned};
    static constexpr ReferencePathResolver kResolver{kCoordinates};
};

template <typename Cursor> class ReferenceCursorAccess
{
    using ChildPointer = typename decltype(std::declval<const Cursor&>().element(std::uint64_t{}))::value_type;
    using Child = std::remove_const_t<std::remove_pointer_t<ChildPointer>>;

    [[nodiscard]] static std::expected<const void*, DiagnosticCode> read(const void* owner,
                                                                         std::size_t generation) noexcept
    {
        const auto value = static_cast<const Cursor*>(owner)->element(generation);
        return value ? std::expected<const void*, DiagnosticCode>(*value) : std::unexpected(value.error());
    }

    [[nodiscard]] static std::expected<void*, DiagnosticCode>
    write(void* owner, std::size_t generation, MemoryDomain&) noexcept
    {
        if constexpr (requires(Cursor& cursor) { cursor.mutableElement(generation); })
        {
            const auto value = static_cast<Cursor*>(owner)->mutableElement(generation);
            return value ? std::expected<void*, DiagnosticCode>(*value) : std::unexpected(value.error());
        }
        else
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode>
    store(void* owner, std::size_t generation, MemoryDomain& memory, const void* value) noexcept
    {
        const auto destination = write(owner, generation, memory);
        return destination ? assignValue(*static_cast<Child*>(*destination), *static_cast<const Child*>(value))
                           : std::unexpected(destination.error());
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode>
    storeOwned(void* owner, std::size_t generation, MemoryDomain& memory, void* value) noexcept
    {
        const auto destination = write(owner, generation, memory);
        return destination ? moveValue(*static_cast<Child*>(*destination), *static_cast<Child*>(value))
                           : std::unexpected(destination.error());
    }

public:
    static constexpr ReferencePathResolver kResolver{read, write, store, storeOwned};
};

// Resolvers specialize only on their owner/field, independent of path capacity
// and leaf constness. The last store uses set directly so shared replacement
// does not clone the row or scalar that is about to be overwritten.
template <typename Owner, bool AggregateStores = false> class ReferenceElementAccess
{
    [[nodiscard]] static std::expected<const void*, DiagnosticCode> read(const void* owner, std::size_t index) noexcept
    {
        const auto value = static_cast<const Owner*>(owner)->element(index);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        return static_cast<const void*>(*value);
    }

    [[nodiscard]] static std::expected<void*, DiagnosticCode>
    write(void* owner, std::size_t index, MemoryDomain& memory) noexcept
    {
        auto& array = *static_cast<Owner*>(owner);
        const auto value = [&]() noexcept
        {
            if constexpr (requires { array.mutableElement(memory, index); })
            {
                return array.mutableElement(memory, index);
            }
            else
            {
                return array.element(index);
            }
        }();
        if (!value)
        {
            return std::unexpected(value.error());
        }
        return static_cast<void*>(*value);
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode>
    store(void* owner, std::size_t index, MemoryDomain& memory, const void* input) noexcept
    {
        using ChildPointer = typename decltype(std::declval<const Owner&>().element(index))::value_type;
        using Child = std::remove_const_t<std::remove_pointer_t<ChildPointer>>;
        return static_cast<Owner*>(owner)->set(memory, index, *static_cast<const Child*>(input));
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode>
    storeOwned(void* owner, std::size_t index, MemoryDomain& memory, void* input) noexcept
    {
        using ChildPointer = typename decltype(std::declval<const Owner&>().element(index))::value_type;
        using Child = std::remove_const_t<std::remove_pointer_t<ChildPointer>>;
        if constexpr (std::same_as<Child, String> ||
                      (AggregateStores && (InlineValue<Child> || requires(const Child& value) { value.clone(); })))
        {
            auto& array = *static_cast<Owner*>(owner);
            if constexpr (requires { array.setOwned(memory, index, std::move(*static_cast<Child*>(input))); })
            {
                return array.setOwned(memory, index, std::move(*static_cast<Child*>(input)));
            }
            else
            {
                const auto destination = [&]() noexcept
                {
                    if constexpr (requires { array.mutableElement(memory, index); })
                    {
                        return array.mutableElement(memory, index);
                    }
                    else
                    {
                        return array.element(index);
                    }
                }();
                if (!destination)
                {
                    return std::unexpected(destination.error());
                }
                return moveValue(**destination, *static_cast<Child*>(input));
            }
        }
        else
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
    }

public:
    static constexpr ReferencePathResolver kResolver{read, write, store, storeOwned};
};

template <typename Owner, std::size_t Field, bool AggregateStores = false> class ReferenceFieldAccess
{
    [[nodiscard]] static std::expected<const void*, DiagnosticCode> read(const void* owner, std::size_t) noexcept
    {
        const auto value = static_cast<const Owner*>(owner)->template field<Field>();
        if (!value)
        {
            return std::unexpected(value.error());
        }
        return static_cast<const void*>(*value);
    }

    [[nodiscard]] static std::expected<void*, DiagnosticCode> write(void* owner, std::size_t, MemoryDomain&) noexcept
    {
        const auto value = static_cast<Owner*>(owner)->template field<Field>();
        if (!value)
        {
            return std::unexpected(value.error());
        }
        return static_cast<void*>(*value);
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode>
    store(void* owner, std::size_t, MemoryDomain&, const void* input) noexcept
    {
        using ChildPointer = typename decltype(std::declval<const Owner&>().template field<Field>())::value_type;
        using Child = std::remove_const_t<std::remove_pointer_t<ChildPointer>>;
        return writeField<Field>(*static_cast<Owner*>(owner), *static_cast<const Child*>(input));
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode>
    storeOwned(void* owner, std::size_t, MemoryDomain&, void* input) noexcept
    {
        using ChildPointer = typename decltype(std::declval<const Owner&>().template field<Field>())::value_type;
        using Child = std::remove_const_t<std::remove_pointer_t<ChildPointer>>;
        if constexpr (std::same_as<Child, String> ||
                      (AggregateStores && (InlineValue<Child> || requires(const Child& value) { value.clone(); })))
        {
            const auto destination = static_cast<Owner*>(owner)->template field<Field>();
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            return moveValue(**destination, *static_cast<Child*>(input));
        }
        else
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
    }

public:
    static constexpr ReferencePathResolver kResolver{read, write, store, storeOwned};
};

struct ReferencePathStep
{
    std::size_t index;
    const ReferencePathResolver* resolver;
};

// A call borrows these steps only until its callee has copied the live prefix
// into charged final storage. Read-only conversion never builds a large temporary.
template <typename T, bool Published = false> struct ReferencePathView : ReferencePublicationPointer<Published>
{
    using Root = std::conditional_t<std::is_const_v<T>, const void*, void*>;
    Root root = nullptr;
    std::span<const ReferencePathStep> steps;

    ReferencePathView() noexcept = default;

    ReferencePathView(Root value,
                      std::span<const ReferencePathStep> path,
                      ReferencePublication* publication = nullptr) noexcept
        : root(value)
        , steps(path)
    {
        this->set(publication);
    }

    template <typename U>
        requires(std::is_const_v<U> && std::same_as<std::remove_const_t<U>, T>)
    operator ReferencePathView<U, Published>() const noexcept
    {
        return {root, steps, this->get()};
    }
};

// Own a bounded path snapshot, not pointers to mutable reference registers.
// Every access starts at the live root; each mutable array step detaches before
// proceeding to a child. Generated type depth bounds Capacity and charged frames
// own large descriptors. Only initialized steps are copied or inspected.
template <typename T, std::size_t Capacity, bool AggregateStores = false, bool Published = false>
class PathReference : private ReferencePublicationPointer<Published>
{
public:
    using Value = std::remove_const_t<T>;

    PathReference() noexcept
        : root_(nullptr)
        , count_(0)
    {
    }

    PathReference(const PathReference& other) noexcept
        : root_(other.root_)
        , count_(other.count_)
    {
        this->set(other.get());
        std::copy_n(other.steps_.begin(), count_, steps_.begin());
    }

    PathReference& operator=(const PathReference& other) noexcept
    {
        if (this != &other)
        {
            root_ = other.root_;
            count_ = other.count_;
            this->set(other.get());
            std::copy_n(other.steps_.begin(), count_, steps_.begin());
        }
        return *this;
    }

    template <typename U>
        requires(std::is_const_v<T> && std::same_as<U, Value>)
    PathReference(const PathReference<U, Capacity, AggregateStores, Published>& other) noexcept
        : root_(other.root_)
        , count_(other.count_)
    {
        this->set(other.get());
        std::copy_n(other.steps_.begin(), count_, steps_.begin());
    }

    template <typename U>
        requires(std::is_const_v<T> && std::same_as<U, Value>)
    PathReference& operator=(const PathReference<U, Capacity, AggregateStores, Published>& other) noexcept
    {
        root_ = other.root_;
        count_ = other.count_;
        this->set(other.get());
        std::copy_n(other.steps_.begin(), count_, steps_.begin());
        return *this;
    }

    void setRoot(T& value) noexcept
    {
        root_ = &value;
        count_ = 0;
        this->set(nullptr);
    }

    [[nodiscard]] ReferencePathView<T, Published> view() const noexcept
    {
        return {root_, {steps_.data(), std::min(count_, Capacity)}, this->get()};
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> assign(ReferencePathView<T, Published> source) noexcept
    {
        if (source.steps.size() > Capacity)
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        for (std::size_t index = 0; index < source.steps.size(); ++index)
        {
            const auto* resolver = source.steps[index].resolver;
            if (resolver == nullptr || (resolver->coordinates != nullptr &&
                                        (++index == source.steps.size() || source.steps[index].resolver != nullptr)))
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
        }
        root_ = source.root;
        count_ = source.steps.size();
        this->set(source.get());
        if (source.steps.data() != steps_.data())
        {
            std::copy_n(source.steps.begin(), count_, steps_.begin());
        }
        return {};
    }

    [[nodiscard]] std::expected<const Value*, DiagnosticCode> readPointer() const noexcept
    {
        if (root_ == nullptr)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        const void* pointer = root_;
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto& step = steps_[index];
            const auto next = [&]() -> std::expected<const void*, DiagnosticCode>
            {
                if (const auto* matrix = step.resolver->coordinates)
                {
                    const auto* column = columnAfter(index++, count_);
                    return column ? matrix->read(pointer, step.index, column->index)
                                  : std::unexpected(DiagnosticCode::InvalidReferenceAccess);
                }
                return step.resolver->read(pointer, step.index);
            }();
            if (!next)
            {
                return std::unexpected(next.error());
            }
            pointer = *next;
        }
        return static_cast<const Value*>(pointer);
    }

    [[nodiscard]] std::expected<Value*, DiagnosticCode> writePointer(MemoryDomain& memory) const noexcept
        requires(!std::is_const_v<T>)
    {
        const auto pointer = resolveWrite(memory, count_);
        if (!pointer)
        {
            return std::unexpected(pointer.error());
        }
        return static_cast<Value*>(*pointer);
    }

    [[nodiscard]] std::expected<Value, DiagnosticCode> load() const noexcept
        requires(!InlineValue<Value>)
    {
        const auto source = readPointer();
        if (!source)
        {
            return std::unexpected(source.error());
        }
        return cloneElement(**source);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> copyTo(Value& destination) const noexcept
    {
        const auto source = readPointer();
        if (!source)
        {
            return std::unexpected(source.error());
        }
        return assignValue(destination, **source);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> store(MemoryDomain& memory, const Value& input) const noexcept
        requires(!std::is_const_v<T>)
    {
        if constexpr (Published)
        {
            if (this->get() != nullptr)
            {
                auto staged = preparePublication(input);
                if (!staged)
                {
                    return std::unexpected(staged.error());
                }
                const auto stored = storeValue(memory, input);
                if (!stored)
                {
                    return stored;
                }
                staged->commit();
                return {};
            }
        }
        return storeValue(memory, input);
    }

private:
    template <std::size_t Field, typename Parent>
    [[nodiscard]] std::expected<void, DiagnosticCode> storeFieldValue(MemoryDomain& memory,
                                                                      const Value& input) const noexcept
        requires(!std::is_const_v<T>)
    {
        const auto destination = resolveWrite(memory, count_ - 1);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        return writeField<Field>(*static_cast<std::remove_const_t<Parent>*>(*destination), input);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> storeValue(MemoryDomain& memory,
                                                                 const Value& input) const noexcept
        requires(!std::is_const_v<T>)
    {
        const auto leaf = leafIndex();
        const auto destination = resolveWrite(memory, leaf);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        if (count_ == 0)
        {
            return assignValue(*static_cast<Value*>(*destination), input);
        }
        const auto& last = steps_[leaf];
        if (const auto* matrix = last.resolver->coordinates)
        {
            const auto* column = columnAfter(leaf, count_);
            return column ? matrix->store(*destination, last.index, column->index, memory, &input)
                          : std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        return last.resolver->store(*destination, last.index, memory, &input);
    }

public:
    // A scalar update knows the final field resolver. Keep resolving the
    // saved prefix at the write, after publication preparation and any COW work.
    // The tag guard also gives nonmatching internal callers the ordinary store.
    template <std::size_t Field, typename Parent>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    storeField(MemoryDomain& memory,
               const PathReference<Parent, Capacity, AggregateStores, Published>&,
               const Value& input) const noexcept
        requires(!std::is_const_v<T> && !std::is_const_v<Parent> && std::is_arithmetic_v<Value>)
    {
        using Owner = std::remove_const_t<Parent>;
        using ChildPointer = typename decltype(std::declval<const Owner&>().template field<Field>())::value_type;
        static_assert(std::same_as<Value, std::remove_const_t<std::remove_pointer_t<ChildPointer>>>);
        if (count_ == 0 ||
            steps_[count_ - 1].resolver != &ReferenceFieldAccess<Owner, Field, AggregateStores>::kResolver)
        {
            return store(memory, input);
        }
        if constexpr (Published)
        {
            if (this->get() != nullptr)
            {
                auto staged = preparePublication(input);
                if (!staged)
                {
                    return std::unexpected(staged.error());
                }
                const auto stored = storeFieldValue<Field, Parent>(memory, input);
                if (!stored)
                {
                    return stored;
                }
                staged->commit();
                return {};
            }
        }
        return storeFieldValue<Field, Parent>(memory, input);
    }

    // Consume only a freshly prepared owner; all parent COW steps complete
    // before moving into the leaf. The final resolver avoids cloning the old leaf.
    [[nodiscard]] std::expected<void, DiagnosticCode> storeOwned(MemoryDomain& memory, Value&& input) const noexcept
        requires(!std::is_const_v<T> && (std::same_as<Value, String> || AggregateStores))
    {
        if constexpr (Published)
        {
            if (this->get() != nullptr)
            {
                auto staged = preparePublication(input);
                if (!staged)
                {
                    return std::unexpected(staged.error());
                }
                const auto stored = storeOwnedValue(memory, std::move(input));
                if (!stored)
                {
                    return stored;
                }
                staged->commit();
                return {};
            }
        }
        return storeOwnedValue(memory, std::move(input));
    }

    [[nodiscard]] bool published() const noexcept
    {
        return this->get() != nullptr;
    }

    [[nodiscard]] std::expected<ReferencePublicationStage, DiagnosticCode>
    preparePublication(const Value& input) const noexcept
    {
        const auto* publication = this->get();
        if (publication == nullptr)
        {
            return ReferencePublicationStage{};
        }
        if (publication->prepare == nullptr)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return publication->prepare(
            publication->context, {steps_.data(), count_}, &input, referencePublicationType<Value>());
    }

    // Native scalar stores already own valid typed storage. Publishing that
    // scalar cannot allocate and therefore cannot discard a completed write.
    [[nodiscard]] std::expected<void, DiagnosticCode> publishCurrentScalar() const noexcept
        requires(std::is_arithmetic_v<Value> && !std::is_const_v<T>)
    {
        const auto* publication = this->get();
        if (publication == nullptr)
        {
            return {};
        }
        if (publication->publishScalar == nullptr)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const auto value = readPointer();
        if (!value)
        {
            return std::unexpected(value.error());
        }
        return publication->publishScalar(
            publication->context, {steps_.data(), count_}, *value, referencePublicationType<Value>());
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> publishCurrentBuffer() const noexcept
        requires(!std::is_const_v<T>)
    {
        const auto* publication = this->get();
        if (publication == nullptr)
        {
            return {};
        }
        if (publication->publishBuffer == nullptr)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const auto value = readPointer();
        if (!value)
        {
            return std::unexpected(value.error());
        }
        return publication->publishBuffer(
            publication->context, {steps_.data(), count_}, *value, referencePublicationType<Value>());
    }

    [[nodiscard]] std::expected<ReferencePublicationStage, DiagnosticCode>
    prepareArrayPublication(const Value& input, const ReferenceArrayEdit& edit) const noexcept
    {
        const auto* publication = this->get();
        if (publication == nullptr || publication->prepareArray == nullptr)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return publication->prepareArray(
            publication->context, {steps_.data(), count_}, &input, referencePublicationType<Value>(), edit);
    }

private:
    [[nodiscard]] std::expected<void, DiagnosticCode> storeOwnedValue(MemoryDomain& memory,
                                                                      Value&& input) const noexcept
        requires(!std::is_const_v<T>)
    {
        const auto leaf = leafIndex();
        const auto destination = resolveWrite(memory, leaf);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        if (count_ == 0)
        {
            return moveValue(*static_cast<Value*>(*destination), input);
        }
        const auto& last = steps_[leaf];
        if (const auto* matrix = last.resolver->coordinates)
        {
            const auto* column = columnAfter(leaf, count_);
            return column ? matrix->storeOwned(*destination, last.index, column->index, memory, &input)
                          : std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        return last.resolver->storeOwned(*destination, last.index, memory, &input);
    }

public:
    template <typename Parent, Integer Row, Integer Column>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    matrix(const PathReference<Parent, Capacity, AggregateStores, Published>& parent, Row row, Column column) noexcept
    {
        using Owner = std::remove_const_t<Parent>;
        static_assert(std::same_as<Value, typename Owner::Element>);
        static_assert(!std::is_const_v<Parent> || std::is_const_v<T>);
        const auto first = arraySize(row);
        const auto second = arraySize(column);
        if (!first || !second)
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
        if (Capacity - parent.count_ < 2)
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        const auto owner = parent.readPointer();
        if (!owner)
        {
            return std::unexpected(owner.error());
        }
        const auto child = (*owner)->element(*first, *second);
        if (!child)
        {
            return std::unexpected(child.error());
        }
        root_ = parent.root_;
        this->set(parent.get());
        std::copy_n(parent.steps_.begin(), parent.count_, steps_.begin());
        steps_[parent.count_] = {*first, &ReferenceMatrixAccess<Owner>::kResolver};
        steps_[parent.count_ + 1] = {*second, nullptr};
        count_ = parent.count_ + 2;
        return {};
    }

    template <typename Cursor> [[nodiscard]] std::expected<void, DiagnosticCode> cursorRoot(Cursor& cursor) noexcept
    {
        using ChildPointer = typename decltype(cursor.element(std::uint64_t{}))::value_type;
        static_assert(std::same_as<Value, std::remove_const_t<std::remove_pointer_t<ChildPointer>>>);
        if (Capacity == 0 || !std::in_range<std::size_t>(cursor.generation()))
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        const auto generation = static_cast<std::size_t>(cursor.generation());
        const auto value = cursor.element(generation);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        root_ = &cursor;
        count_ = 1;
        this->set(nullptr);
        steps_[0] = {generation, &ReferenceCursorAccess<Cursor>::kResolver};
        return {};
    }

    template <typename Parent, Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    element(const PathReference<Parent, Capacity, AggregateStores, Published>& parent, Index index) noexcept
    {
        using Owner = std::remove_const_t<Parent>;
        using ChildPointer = typename decltype(std::declval<const Owner&>().element(std::size_t{}))::value_type;
        static_assert(std::same_as<Value, std::remove_const_t<std::remove_pointer_t<ChildPointer>>>);
        static_assert(!std::is_const_v<Parent> || std::is_const_v<T>);
        const auto position = arraySize(index);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        return project(parent, *position, ReferenceElementAccess<Owner, AggregateStores>::kResolver);
    }

    template <std::size_t Field, typename Parent>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    field(const PathReference<Parent, Capacity, AggregateStores, Published>& parent) noexcept
    {
        using Owner = std::remove_const_t<Parent>;
        using ChildPointer = typename decltype(std::declval<const Owner&>().template field<Field>())::value_type;
        static_assert(std::same_as<Value, std::remove_const_t<std::remove_pointer_t<ChildPointer>>>);
        static_assert(!std::is_const_v<Parent> || std::is_const_v<T>);
        return project(parent, Field, ReferenceFieldAccess<Owner, Field, AggregateStores>::kResolver);
    }

    // A verified adjacent scalar load can consume this checked leaf immediately.
    // Keep ordinary projections unchanged; later stores still resolve the saved
    // descriptor against current COW storage instead of retaining this pointer.
    template <std::size_t Field, typename Array = void, typename Parent>
    [[nodiscard]] std::expected<Value, DiagnosticCode>
    fieldLoad(const PathReference<Parent, Capacity, AggregateStores, Published>& parent) noexcept
        requires(std::is_arithmetic_v<Value>)
    {
        using Owner = std::remove_const_t<Parent>;
        using ChildPointer = typename decltype(std::declval<const Owner&>().template field<Field>())::value_type;
        static_assert(std::same_as<Value, std::remove_const_t<std::remove_pointer_t<ChildPointer>>>);
        static_assert(!std::is_const_v<Parent> || std::is_const_v<T>);
        if (parent.count_ == Capacity)
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        if constexpr (!std::is_void_v<Array>)
        {
            // Also accept a descriptor supplied by another internal caller. The
            // resolver identifies the array type before its erased root is cast.
            if (parent.count_ != 1 ||
                parent.steps_[0].resolver != &ReferenceElementAccess<Array, AggregateStores>::kResolver)
            {
                return fieldLoad<Field>(parent);
            }
        }
        const auto owner = [&]() noexcept -> std::expected<const Owner*, DiagnosticCode>
        {
            if constexpr (std::is_void_v<Array>)
            {
                return parent.readPointer();
            }
            else
            {
                if (parent.root_ == nullptr)
                {
                    return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
                }
                return static_cast<const Array*>(parent.root_)->element(parent.steps_[0].index);
            }
        }();
        if (!owner)
        {
            return std::unexpected(owner.error());
        }
        const auto child = (*owner)->template field<Field>();
        if (!child)
        {
            return std::unexpected(child.error());
        }
        root_ = parent.root_;
        this->set(parent.get());
        const auto depth = std::is_void_v<Array> ? parent.count_ : std::size_t{1};
        count_ = depth + 1;
        std::copy_n(parent.steps_.begin(), depth, steps_.begin());
        steps_[depth] = {Field, &ReferenceFieldAccess<Owner, Field, AggregateStores>::kResolver};
        return **child;
    }

    template <typename Parent, Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> elementRoot(Parent& parent, Index index) noexcept
    {
        using Owner = std::remove_const_t<Parent>;
        using ChildPointer = typename decltype(std::declval<const Owner&>().element(std::size_t{}))::value_type;
        static_assert(std::same_as<Value, std::remove_const_t<std::remove_pointer_t<ChildPointer>>>);
        static_assert(!std::is_const_v<Parent> || std::is_const_v<T>);
        if constexpr (Capacity == 0)
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        const auto position = arraySize(index);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        const auto child = parent.element(*position);
        if (!child)
        {
            return std::unexpected(child.error());
        }
        root_ = &parent;
        this->set(nullptr);
        count_ = 1;
        steps_[0] = {*position, &ReferenceElementAccess<Owner, AggregateStores>::kResolver};
        return {};
    }

private:
    template <typename, std::size_t, bool, bool> friend class PathReference;
    std::conditional_t<std::is_const_v<T>, const void*, void*> root_;
    std::size_t count_;
    std::array<ReferencePathStep, Capacity> steps_;

    [[nodiscard]] const ReferencePathStep* columnAfter(std::size_t row, std::size_t liveCount) const noexcept
    {
        if constexpr (Capacity > 1)
        {
            if (row < Capacity - 1 && row + 1 < liveCount)
            {
                return &steps_[row + 1];
            }
        }
        return nullptr;
    }

    [[nodiscard]] std::size_t leafIndex() const noexcept
    {
        if (count_ == 0)
        {
            return 0;
        }
        return count_ - (steps_[count_ - 1].resolver == nullptr ? 2 : 1);
    }

    template <typename Parent>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    project(const PathReference<Parent, Capacity, AggregateStores, Published>& parent,
            std::size_t index,
            const ReferencePathResolver& resolver) noexcept
    {
        if (parent.count_ == Capacity)
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        const auto owner = parent.readPointer();
        if (!owner)
        {
            return std::unexpected(owner.error());
        }
        const auto child = resolver.read(*owner, index);
        if (!child)
        {
            return std::unexpected(child.error());
        }
        root_ = parent.root_;
        this->set(parent.get());
        count_ = parent.count_ + 1;
        std::copy_n(parent.steps_.begin(), parent.count_, steps_.begin());
        steps_[parent.count_] = {index, &resolver};
        return {};
    }

    [[nodiscard]] std::expected<void*, DiagnosticCode> resolveWrite(MemoryDomain& memory,
                                                                    std::size_t count) const noexcept
        requires(!std::is_const_v<T>)
    {
        if (root_ == nullptr)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        void* pointer = root_;
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto& step = steps_[index];
            const auto next = [&]() -> std::expected<void*, DiagnosticCode>
            {
                if (const auto* matrix = step.resolver->coordinates)
                {
                    const auto* column = columnAfter(index++, count);
                    return column ? matrix->write(pointer, step.index, column->index, memory)
                                  : std::unexpected(DiagnosticCode::InvalidReferenceAccess);
                }
                return step.resolver->write(pointer, step.index, memory);
            }();
            if (!next)
            {
                return std::unexpected(next.error());
            }
            pointer = *next;
        }
        return pointer;
    }
};

// The generated operation only accesses the resolved owner while this callback
// is active. It cannot retain an element pointer across another COW mutation.
template <typename T, std::size_t Capacity, bool AggregateStores, bool Published, typename Operation>
[[nodiscard]] auto withReferenceRead(const PathReference<T, Capacity, AggregateStores, Published>& reference,
                                     Operation&& operation) noexcept
{
    using Result = std::invoke_result_t<Operation&, const std::remove_const_t<T>&>;
    static_assert(std::is_nothrow_invocable_v<Operation&, const std::remove_const_t<T>&>);
    const auto owner = reference.readPointer();
    if (!owner)
    {
        return Result(std::unexpected(owner.error()));
    }
    return operation(**owner);
}

template <bool Publish = true,
          typename T,
          std::size_t Capacity,
          bool AggregateStores,
          bool Published,
          typename Operation>
[[nodiscard]] auto withReferenceWrite(MemoryDomain& memory,
                                      const PathReference<T, Capacity, AggregateStores, Published>& reference,
                                      Operation&& operation) noexcept
{
    using Result = std::invoke_result_t<Operation&, T&>;
    static_assert(!std::is_const_v<T> && std::is_nothrow_invocable_v<Operation&, T&>);
    if constexpr (Published && Publish)
    {
        if (reference.published())
        {
            // Admitted public writes use exact stores or the array-edit helper.
            // Generic map mutations cannot carry a public watch: maps and map
            // fields are not admitted public types. Never mutate then discover
            // that independently owned publication storage was unavailable.
            return Result(std::unexpected(DiagnosticCode::InternalFailure));
        }
    }
    const auto owner = reference.writePointer(memory);
    if (!owner)
    {
        return Result(std::unexpected(owner.error()));
    }
    return operation(**owner);
}

template <typename T,
          std::size_t Capacity,
          bool AggregateStores,
          bool Published,
          Integer Index,
          typename Element,
          typename Operation>
[[nodiscard]] auto withReferenceArrayWrite(MemoryDomain& memory,
                                           const PathReference<T, Capacity, AggregateStores, Published>& reference,
                                           ReferenceArrayEditKind kind,
                                           Index index,
                                           const Element* element,
                                           Operation&& operation) noexcept
{
    using Result = std::invoke_result_t<Operation&, T&>;
    static_assert(!std::is_const_v<T> && std::is_nothrow_invocable_v<Operation&, T&>);
    if constexpr (Published)
    {
        if (reference.published())
        {
            const auto source = reference.readPointer();
            if (!source)
            {
                return Result(std::unexpected(source.error()));
            }
            const auto size = (*source)->size();
            ReferenceArrayEdit edit{kind, 0, size, element, referencePublicationType<Element>()};
            switch (kind)
            {
            case ReferenceArrayEditKind::Push:
                if (size == T::maximumSize())
                {
                    return Result(std::unexpected(DiagnosticCode::ResourceLimitExceeded));
                }
                edit.index = size;
                edit.count = size + 1;
                break;
            case ReferenceArrayEditKind::Pop:
                if (size == 0)
                {
                    return Result(std::unexpected(DiagnosticCode::EmptyArrayPop));
                }
                edit.index = size - 1;
                edit.count = size - 1;
                break;
            case ReferenceArrayEditKind::Remove:
            {
                const auto position = arraySize(index);
                if (!position || *position >= size)
                {
                    return Result(std::unexpected(DiagnosticCode::InvalidArrayIndex));
                }
                edit.index = *position;
                edit.count = size - 1;
                break;
            }
            case ReferenceArrayEditKind::Resize:
            {
                const auto count = arraySize(index);
                if (!count)
                {
                    return Result(std::unexpected(count.error()));
                }
                if (*count > T::maximumSize())
                {
                    return Result(std::unexpected(DiagnosticCode::ResourceLimitExceeded));
                }
                edit.index = size;
                edit.count = *count;
                break;
            }
            case ReferenceArrayEditKind::Clear:
                edit.count = 0;
                break;
            }
            if (edit.count != size)
            {
                auto staged = reference.prepareArrayPublication(**source, edit);
                if (!staged)
                {
                    return Result(std::unexpected(staged.error()));
                }
                // Prepare only the changed public shape. The original checked
                // operation retains its unique/COW storage without an extra
                // private clone; success publishes the prepared update no-fail.
                auto result = withReferenceWrite<false>(memory, reference, operation);
                if (!result)
                {
                    return result;
                }
                staged->commit();
                return result;
            }
        }
    }
    return withReferenceWrite<false>(memory, reference, std::forward<Operation>(operation));
}

template <typename T, std::size_t Capacity, bool AggregateStores, bool Published, typename Operation>
[[nodiscard]] std::expected<bool, DiagnosticCode>
writeScalarOnSuccess(MemoryDomain& memory,
                     const PathReference<T, Capacity, AggregateStores, Published>& target,
                     Operation&& operation) noexcept
{
    static_assert(std::is_arithmetic_v<T> && !std::is_const_v<T>);
    static_assert(std::is_nothrow_invocable_r_v<std::expected<bool, DiagnosticCode>, Operation&, T&>);
    T output;
    const auto result = operation(output);
    if (!result || !*result)
    {
        return result;
    }
    const auto stored = target.store(memory, output);
    if (!stored)
    {
        return std::unexpected(stored.error());
    }
    return true;
}

}
