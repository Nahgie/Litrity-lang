#pragma once

#include <cstdint>
#include "Runtime/PhysicalSize.h"
#include "Cpp/FailureTrace.h"
#include "Cpp/MemoryDomain.h"

#include <memory>

namespace litrity::cpp_runtime
{
enum class FrameStep : std::uint8_t
{
    Pull,
    Yielded,
    Completed,
    Suspended,
    Reschedule
};

class FrameSlot;
class FramePool;
class FrameControl;

// Owned by one scheduled task. The scheduler alone serializes resume/cleanup;
// this cursor owns no frame and never extends a frame's storage lifetime.
class FrameCursor
{
public:
    FrameCursor() noexcept = default;
    FrameCursor(const FrameCursor&) = delete;
    FrameCursor& operator=(const FrameCursor&) = delete;

private:
    friend class FrameSlot;
    FrameControl* root_ = nullptr;
    FrameControl* current_ = nullptr;
    bool driving_ = false;
    bool terminal_ = false;
};

namespace detail
{
template <typename T> class CompiledFrameStorage;
template <typename State, typename Registers, typename Result, typename OwnedState> class CompiledTaskStorage;
}

// Private control metadata surrounds a concrete generated C++ register record.
// Function dispatch is generated C++; there is no bytecode or generic value box.
class FrameControl
{
public:
    struct Layout
    {
        std::uint32_t function;
        std::uint64_t logicalBytes;
        std::size_t storageBytes;
        Location definition;
        bool generator;
        bool definitionStackFailure;
        bool captureTrace;
        FrameControl* (*takeChild)(FrameControl&) noexcept;
        void (*destroyValues)(FrameControl&) noexcept;
        void (*destroyStorage)(FrameControl&) noexcept;
    };

    [[nodiscard]] std::uint32_t function() const noexcept
    {
        return layout_.function;
    }

    template <typename T> [[nodiscard]] T& values() noexcept;

    template <typename T> [[nodiscard]] T& output() noexcept
    {
        return *static_cast<T*>(output_);
    }

    [[nodiscard]] std::expected<bool, DiagnosticCode>
    request(FrameSlot& child, void* output, bool* yielded, Location location, std::uint32_t caller) noexcept;

    void captureAncestry(FailureTrace::Ancestry& ancestry, Location location) const noexcept
    {
        if (auto* trace = FailureTrace::active())
        {
            ancestry.parent = trace->ancestors();
            FailureTrace::captureCaller(ancestry, location, function());
            for (const auto* frame = this; frame->parent_ != nullptr && !ancestry.incomplete; frame = frame->parent_)
            {
                FailureTrace::captureCaller(ancestry, frame->incoming_, frame->caller_);
            }
        }
    }

protected:
    FrameControl(MemoryDomain& memory,
                 Invocation& invocation,
                 const Layout& layout,
                 FrameControl** owner,
                 FramePool* pool,
                 bool entered) noexcept
        : memory_(memory)
        , invocation_(&invocation)
        , layout_(layout)
        , owner_(owner)
        , pool_(pool)
        , entered_(entered)
    {
    }

    ~FrameControl() = default;

private:
    friend class FrameSlot;
    friend class FramePool;
    template <typename T> friend class detail::CompiledFrameStorage;
    template <typename State, typename Registers, typename Result, typename OwnedState>
    friend class detail::CompiledTaskStorage;

    enum class State : std::uint8_t
    {
        Ready,
        Running,
        Completed
    };

    MemoryDomain& memory_;
    Invocation* invocation_;
    const Layout& layout_;
    FrameControl** owner_;
    FramePool* pool_;
    FrameControl* parent_ = nullptr;
    FrameControl* requested_ = nullptr;
    void* output_ = nullptr;
    bool* yielded_ = nullptr;
    Location incoming_;
    std::uint32_t caller_ = 0;
    State state_ = State::Ready;
    bool entered_;

    void leave() noexcept
    {
        if (std::exchange(entered_, false))
        {
            invocation_->leave(layout_.logicalBytes);
        }
    }

    [[nodiscard]] DiagnosticCode enter() noexcept
    {
        if (state_ != State::Ready)
        {
            return DiagnosticCode::InternalFailure;
        }
        if (!entered_)
        {
            const auto status = invocation_->enter(layout_.logicalBytes);
            if (status != DiagnosticCode::None)
            {
                return status;
            }
            entered_ = true;
        }
        state_ = State::Running;
        return DiagnosticCode::None;
    }

    [[nodiscard]] Failure admissionFailure(DiagnosticCode code) const noexcept
    {
        return {code,
                layout_.definitionStackFailure && code == DiagnosticCode::ResourceLimitExceeded ? layout_.definition
                                                                                                : incoming_,
                caller_};
    }

    // Children are detached and destroyed before their parent's values. Reuse
    // the inactive parent link as a work stack, with no allocation or recursion.
    static void retire(FrameControl& root, bool storage) noexcept;
};

// A serialized generated instance retains a bounded set of inactive typed
// frames. No T values remain alive in this cache. Same-layout reuse is O(1),
// and a MemoryDomain budget request can reclaim every idle frame without
// retrying a failed upstream allocation or weakening a memory limit.
class FramePool
{
public:
    explicit FramePool(MemoryDomain& memory) noexcept
        : memory_(memory)
        , cache_{this,
                 [](void* owner) noexcept
                 {
                     static_cast<FramePool*>(owner)->clear();
                 }}
    {
    }

    FramePool(const FramePool&) = delete;
    FramePool& operator=(const FramePool&) = delete;

    ~FramePool()
    {
        if (attached_)
        {
            // Retention sets attached_ before publishing a cached frame.
            // An unattached pool therefore has no storage to release.
            clear();
            memory_.detach(cache_);
        }
    }

    void clear() noexcept
    {
        for (auto& bucket : buckets_)
        {
            release(bucket);
        }
    }

private:
    friend class FrameSlot;
    friend class FrameControl;

    struct Bucket
    {
        const FrameControl::Layout* layout = nullptr;
        FrameControl* first = nullptr;
    };

    static constexpr std::size_t kBuckets = 8;
    static constexpr std::size_t kMaximumRetainedBytes =
        ::litrity::runtime::physicalSizeLimit(std::uint64_t{64} * 1024);
    MemoryDomain& memory_;
    MemoryDomain::StorageCache cache_;
    std::array<Bucket, kBuckets> buckets_;
    std::size_t retainedBytes_ = 0;
    bool attached_ = false;

    void release(Bucket& bucket) noexcept
    {
        while (auto* value = bucket.first)
        {
            bucket.first = value->parent_;
            retainedBytes_ -= MemoryDomain::allocationBytes(value->layout_.storageBytes);
            value->layout_.destroyStorage(*value);
        }
        bucket.layout = nullptr;
    }

    [[nodiscard]] Bucket& bucketFor(const FrameControl::Layout& layout) noexcept
    {
        const auto start = layout.function % kBuckets;
        for (std::size_t offset = 0; offset < kBuckets; ++offset)
        {
            auto& bucket = buckets_[(start + offset) % kBuckets];
            if (bucket.layout == &layout || bucket.layout == nullptr)
            {
                return bucket;
            }
        }
        // Only capacity exhaustion replaces a layout. Hash collisions between
        // the admitted layouts do not force otherwise avoidable allocations.
        return buckets_[start];
    }

    [[nodiscard]] FrameControl* take(const FrameControl::Layout& layout) noexcept
    {
        auto& bucket = bucketFor(layout);
        if (bucket.layout != &layout)
        {
            return nullptr;
        }
        auto* value = bucket.first;
        if (value != nullptr)
        {
            bucket.first = value->parent_;
            retainedBytes_ -= MemoryDomain::allocationBytes(layout.storageBytes);
        }
        return value;
    }

    void retain(FrameControl& value) noexcept
    {
        const auto bytes = MemoryDomain::allocationBytes(value.layout_.storageBytes);
        if (bytes > kMaximumRetainedBytes || !memory_.retainsStorage() || !memory_.valid())
        {
            value.layout_.destroyStorage(value);
            return;
        }
        auto& bucket = bucketFor(value.layout_);
        if (bucket.layout != &value.layout_)
        {
            release(bucket);
            bucket.layout = &value.layout_;
        }
        if (bytes > kMaximumRetainedBytes - retainedBytes_)
        {
            value.layout_.destroyStorage(value);
            return;
        }
        if (!attached_)
        {
            // Tasks that never retain an ordinary frame need no eviction-list
            // entry. Publication precedes the first idle buffer becoming cached.
            memory_.attach(cache_);
            attached_ = true;
        }
        value.parent_ = bucket.first;
        bucket.first = &value;
        retainedBytes_ += bytes;
    }
};

inline void FrameControl::retire(FrameControl& root, bool storage) noexcept
{
    auto* current = &root;
    current->parent_ = nullptr;
    while (current != nullptr)
    {
        if (auto* child = current->layout_.takeChild(*current))
        {
            child->parent_ = current;
            current = child;
            continue;
        }
        auto* parent = current->parent_;
        current->parent_ = nullptr;
        current->leave();
        current->layout_.destroyValues(*current);
        if (current != &root || storage)
        {
            *current->owner_ = nullptr;
            if (current->pool_ != nullptr)
            {
                current->pool_->retain(*current);
            }
            else
            {
                current->layout_.destroyStorage(*current);
            }
        }
        current = parent;
    }
}

namespace detail
{
template <typename T> class CompiledFrameStorage : public FrameControl
{
public:
    CompiledFrameStorage(MemoryDomain& memory,
                         Invocation& invocation,
                         FrameControl** owner,
                         FramePool* pool,
                         bool entered,
                         const Layout& description = layout()) noexcept
        : FrameControl(memory, invocation, description, owner, pool, entered)
    {
        ::new (static_cast<void*>(std::addressof(value_))) T;
    }

    ~CompiledFrameStorage()
    {
        if (active_)
        {
            std::destroy_at(std::addressof(value_));
        }
    }

    [[nodiscard]] T& value() noexcept
    {
        return value_;
    }

    [[nodiscard]] static constexpr Layout definition() noexcept
    {
        return {T::kFunction,
                T::kFrameBytes,
                sizeof(CompiledFrameStorage),
                T::kLocation,
                T::kGenerator,
                T::kGenerator,
                kCapturesFailureTrace<T>,
                [](FrameControl& control) noexcept -> FrameControl*
                {
                    auto& storage = static_cast<CompiledFrameStorage&>(control);
                    return storage.active_ ? storage.value_.takeChild() : nullptr;
                },
                [](FrameControl& control) noexcept
                {
                    auto& storage = static_cast<CompiledFrameStorage&>(control);
                    if (std::exchange(storage.active_, false))
                    {
                        std::destroy_at(std::addressof(storage.value_));
                    }
                },
                [](FrameControl& control) noexcept
                {
                    auto* storage = static_cast<CompiledFrameStorage*>(std::addressof(control));
                    auto& memory = storage->memory_;
                    std::destroy_at(storage);
                    memory.deallocate(storage, sizeof(CompiledFrameStorage), alignof(CompiledFrameStorage));
                }};
    }

    [[nodiscard]] static const Layout& layout() noexcept
    {
        static constexpr Layout kLayout = definition();
        return kLayout;
    }

private:
    friend class ::litrity::cpp_runtime::FrameSlot;

    // Only FramePool::take for this exact layout reaches here. Retirement has
    // ended T and its logical call; the storage/domain/layout bindings survive.
    // Rebind the next owner and invocation without destroying the storage object.
    [[nodiscard]] T& reactivate(Invocation& invocation, FrameControl** owner, bool entered) noexcept
    {
        invocation_ = &invocation;
        owner_ = owner;
        parent_ = nullptr;
        requested_ = nullptr;
        output_ = nullptr;
        yielded_ = nullptr;
        // drive/request replace incoming location and caller before admission
        // or dispatch. Keep output empty for drive's stale-cursor guard.
        state_ = FrameControl::State::Ready;
        entered_ = entered;
        ::new (static_cast<void*>(std::addressof(value_))) T;
        active_ = true;
        return value_;
    }

    union
    {
        T value_;
    };

    bool active_ = true;
};
}

template <typename T> T& FrameControl::values() noexcept
{
    return static_cast<detail::CompiledFrameStorage<T>&>(*this).value();
}

class FrameSlot
{
public:
    FrameSlot() noexcept = default;
    FrameSlot(const FrameSlot&) = delete;
    FrameSlot& operator=(const FrameSlot&) = delete;

    ~FrameSlot()
    {
        if (value_ != nullptr)
        {
            FrameControl::retire(*value_, true);
        }
    }

    template <typename T>
    [[nodiscard]] std::expected<T*, DiagnosticCode>
    create(MemoryDomain& memory, Invocation& invocation, FramePool* pool = nullptr) noexcept
    {
        return createStorage<T, false>(memory, invocation, pool);
    }

    // Cold operations capture arguments without entering a logical call. Their
    // first scheduled resume performs admission using the captured ancestry.
    template <typename T>
    [[nodiscard]] std::expected<T*, DiagnosticCode>
    createDeferred(MemoryDomain& memory, Invocation& invocation, FramePool* pool = nullptr) noexcept
    {
        return createStorage<T, true>(memory, invocation, pool);
    }

private:
    template <typename T, bool Deferred>
    [[nodiscard]] std::expected<T*, DiagnosticCode>
    createStorage(MemoryDomain& memory, Invocation& invocation, FramePool* pool) noexcept
    {
        static_assert(std::is_nothrow_default_constructible_v<T> && std::is_nothrow_destructible_v<T>);
        if (value_ != nullptr || (pool != nullptr && std::addressof(pool->memory_) != std::addressof(memory)))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        using Storage = detail::CompiledFrameStorage<T>;
        const auto& layout = Storage::layout();
        constexpr bool kEnterNow = !T::kGenerator && !Deferred;
        if constexpr (kEnterNow)
        {
            const auto admitted = invocation.enter(layout.logicalBytes);
            if (admitted != DiagnosticCode::None)
            {
                return std::unexpected(admitted);
            }
        }
        auto result = containAllocation(
            [&]() -> std::expected<T*, DiagnosticCode>
            {
                if (!memory.valid())
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                if (pool != nullptr)
                {
                    if (auto* cached = pool->take(layout))
                    {
                        auto* storage = static_cast<Storage*>(cached);
                        auto& value = storage->reactivate(invocation, &value_, kEnterNow);
                        value_ = storage;
                        return std::addressof(value);
                    }
                }
                auto* address = memory.allocate(sizeof(Storage), alignof(Storage));
                auto* storage = ::new (address) Storage(memory, invocation, &value_, pool, kEnterNow);
                value_ = storage;
                return std::addressof(storage->value());
            });
        if constexpr (kEnterNow)
        {
            if (!result)
            {
                invocation.leave(layout.logicalBytes);
            }
        }
        return result;
    }

public:
    // Generated takeChild visits slots in reverse destruction order. A detached
    // child keeps its owner's address only until the parent is destroyed later.
    [[nodiscard]] FrameControl* take() noexcept
    {
        return std::exchange(value_, nullptr);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> close() noexcept
    {
        if (value_ != nullptr)
        {
            if (value_->state_ == FrameControl::State::Running)
            {
                return std::unexpected(DiagnosticCode::InternalFailure);
            }
            FrameControl::retire(*value_, true);
        }
        return {};
    }

    template <typename Dispatch>
    [[nodiscard]] std::expected<bool, Failure>
    run(Dispatch&& dispatch, void* output, Location location, std::uint32_t caller) noexcept
    {
        FrameCursor cursor;
        const auto result = drive<false>(cursor, dispatch, output, location, caller);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        return *result == FrameStep::Yielded;
    }

    template <typename Dispatch>
    [[nodiscard]] std::expected<FrameStep, Failure>
    resume(FrameCursor& cursor, Dispatch&& dispatch, void* output, Location location, std::uint32_t caller) noexcept
    {
        if (cursor.driving_ || cursor.terminal_)
        {
            return std::unexpected(Failure{DiagnosticCode::InternalFailure, location, caller});
        }
        cursor.driving_ = true;
        const auto result = drive<true>(cursor, dispatch, output, location, caller);
        cursor.driving_ = false;
        return result;
    }

    // The scheduler calls this only after all descendants have joined. A fatal
    // resume cannot destroy values while a borrowed child may still use them.
    [[nodiscard]] std::expected<void, DiagnosticCode> cleanup(FrameCursor& cursor, bool releaseStorage = true) noexcept
    {
        if (cursor.driving_ || (cursor.root_ != nullptr && cursor.root_ != value_))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (value_ != nullptr)
        {
            FrameControl::retire(*value_, releaseStorage);
        }
        cursor.root_ = nullptr;
        cursor.current_ = nullptr;
        cursor.terminal_ = false;
        return {};
    }

private:
    friend class FrameControl;
    template <typename State, typename Registers, typename Result, typename OwnedState>
    friend class detail::CompiledTaskStorage;
    FrameControl* value_ = nullptr;

    explicit FrameSlot(FrameControl& value) noexcept
        : value_(&value)
    {
        value.owner_ = &value_;
    }

    template <bool Resumable, typename Dispatch>
    [[nodiscard]] std::expected<FrameStep, Failure>
    drive(FrameCursor& cursor, Dispatch& dispatch, void* output, Location location, std::uint32_t caller) noexcept
    {
        static_assert(std::is_nothrow_invocable_r_v<std::expected<FrameStep, Failure>, Dispatch&, FrameControl&>);
        auto* const root = value_;
        if (root == nullptr || (cursor.root_ != nullptr && (cursor.root_ != root || root->output_ != output)) ||
            (cursor.current_ == nullptr && root->state_ == FrameControl::State::Running) ||
            (root->layout_.generator && output == nullptr))
        {
            return std::unexpected(Failure{DiagnosticCode::InternalFailure, location, caller});
        }
        if (root->state_ == FrameControl::State::Completed)
        {
            return FrameStep::Completed;
        }
        root->output_ = output;
        root->incoming_ = location;
        root->caller_ = caller;
        auto* current = cursor.current_;
        const auto fail = [&](Failure failure) noexcept -> std::expected<FrameStep, Failure>
        {
            if (root->layout_.captureTrace && failure.code != DiagnosticCode::CooperativeCancelled)
            {
                if (auto* trace = FailureTrace::active())
                {
                    for (auto* frame = current; frame != nullptr && frame->parent_ != nullptr && !trace->incomplete();
                         frame = frame->parent_)
                    {
                        trace->addCaller(frame->incoming_, frame->caller_);
                    }
                }
            }
            if constexpr (Resumable)
            {
                cursor.root_ = root;
                cursor.terminal_ = true;
            }
            else
            {
                cursor.root_ = nullptr;
                cursor.current_ = nullptr;
                FrameControl::retire(*root, true);
            }
            return std::unexpected(failure);
        };
        if (cursor.current_ == nullptr)
        {
            const auto admitted = root->enter();
            if (admitted != DiagnosticCode::None)
            {
                return fail(root->admissionFailure(admitted));
            }
            cursor.root_ = root;
            cursor.current_ = root;
            current = root;
        }
        for (;;)
        {
            const auto step = dispatch(*current);
            if (!step)
            {
                return fail(step.error());
            }
            switch (*step)
            {
            case FrameStep::Pull:
            {
                auto* child = std::exchange(current->requested_, nullptr);
                if (child == nullptr)
                {
                    return fail({DiagnosticCode::InternalFailure, current->incoming_, current->caller_});
                }
                child->parent_ = current;
                const auto status = child->enter();
                if (status != DiagnosticCode::None)
                {
                    return fail(child->admissionFailure(status));
                }
                current = child;
                break;
            }
            case FrameStep::Yielded:
            {
                if (!current->layout_.generator)
                {
                    return fail({DiagnosticCode::InternalFailure, current->incoming_, current->caller_});
                }
                auto* parent = std::exchange(current->parent_, nullptr);
                current->leave();
                current->state_ = FrameControl::State::Ready;
                if (parent == nullptr)
                {
                    cursor.root_ = nullptr;
                    cursor.current_ = nullptr;
                    return FrameStep::Yielded;
                }
                *current->yielded_ = true;
                current->yielded_ = nullptr;
                current = parent;
                break;
            }
            case FrameStep::Completed:
            {
                auto* parent = std::exchange(current->parent_, nullptr);
                if constexpr (Resumable)
                {
                    if (parent == nullptr)
                    {
                        cursor.current_ = current;
                        cursor.terminal_ = true;
                        return FrameStep::Completed;
                    }
                }
                if (current->yielded_ != nullptr)
                {
                    *current->yielded_ = false;
                    current->yielded_ = nullptr;
                }
                current->state_ = FrameControl::State::Completed;
                FrameControl::retire(*current, !current->layout_.generator);
                if (parent == nullptr)
                {
                    cursor.root_ = nullptr;
                    cursor.current_ = nullptr;
                    return FrameStep::Completed;
                }
                current = parent;
                break;
            }
            case FrameStep::Suspended:
            case FrameStep::Reschedule:
                if constexpr (Resumable)
                {
                    cursor.current_ = current;
                    return *step;
                }
                else
                {
                    return fail({DiagnosticCode::InternalFailure, current->incoming_, current->caller_});
                }
            default:
                return fail({DiagnosticCode::InternalFailure, current->incoming_, current->caller_});
            }
        }
    }
};

inline std::expected<bool, DiagnosticCode>
FrameControl::request(FrameSlot& child, void* output, bool* yielded, Location location, std::uint32_t caller) noexcept
{
    auto* target = child.value_;
    if (state_ != State::Running || requested_ != nullptr || target == nullptr || target->invocation_ != invocation_ ||
        target->layout_.generator != (yielded != nullptr) || target->state_ == State::Running ||
        (target->layout_.generator && output == nullptr))
    {
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    if (target->state_ == State::Completed)
    {
        if (yielded == nullptr)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        *yielded = false;
        return false;
    }
    target->output_ = output;
    target->yielded_ = yielded;
    target->incoming_ = location;
    target->caller_ = caller;
    requested_ = target;
    return true;
}

}
