#pragma once

#include "Cpp/ScalarRuntime.h"

#include <cstdint>
#include <array>
#include <cstddef>
#include <span>
#include <type_traits>
#include <utility>

namespace litrity::cpp_runtime
{
struct ReferencePathStep;

// A generated boundary prepares only the changed public subtree. Its ownership
// remains here until the corresponding checked private store commits. Scalar
// writes use inline bytes; a prepared subtree already owns its required storage.
struct ReferencePublicationStageData
{
    void* context = nullptr;
    void* target = nullptr;
    void* prepared = nullptr;
    void* auxiliary = nullptr;
    std::size_t size = 0;
    std::size_t tag = 0;
    std::array<std::byte, 16> scalar{};
};

class ReferencePublicationStage
{
public:
    using Action = void (*)(ReferencePublicationStageData&) noexcept;

    ReferencePublicationStage() noexcept = default;

    ReferencePublicationStage(ReferencePublicationStageData data, Action commit, Action discard) noexcept
        : data_(data)
        , commit_(commit)
        , discard_(discard)
    {
    }

    ReferencePublicationStage(const ReferencePublicationStage&) = delete;
    ReferencePublicationStage& operator=(const ReferencePublicationStage&) = delete;

    ReferencePublicationStage(ReferencePublicationStage&& other) noexcept
        : data_(other.data_)
        , commit_(std::exchange(other.commit_, nullptr))
        , discard_(std::exchange(other.discard_, nullptr))
    {
    }

    ReferencePublicationStage& operator=(ReferencePublicationStage&& other) noexcept
    {
        if (this != &other)
        {
            discard();
            data_ = other.data_;
            commit_ = std::exchange(other.commit_, nullptr);
            discard_ = std::exchange(other.discard_, nullptr);
        }
        return *this;
    }

    ~ReferencePublicationStage()
    {
        discard();
    }

    void commit() noexcept
    {
        if (const auto action = std::exchange(commit_, nullptr))
        {
            discard_ = nullptr;
            action(data_);
        }
    }

private:
    void discard() noexcept
    {
        commit_ = nullptr;
        if (const auto action = std::exchange(discard_, nullptr))
        {
            action(data_);
        }
    }

    ReferencePublicationStageData data_;
    Action commit_ = nullptr;
    Action discard_ = nullptr;
};

template <typename T> inline constexpr std::uint8_t kReferencePublicationType = 0;

template <typename T> [[nodiscard]] constexpr const void* referencePublicationType() noexcept
{
    return &kReferencePublicationType<std::remove_cv_t<T>>;
}

enum class ReferenceArrayEditKind : std::uint8_t
{
    Push,
    Pop,
    Remove,
    Resize,
    Clear,
};

struct ReferenceArrayEdit
{
    ReferenceArrayEditKind kind;
    std::size_t index;
    std::size_t count;
    const void* element;
    const void* elementType;
};

struct ReferencePublication
{
    using Prepare = std::expected<ReferencePublicationStage, DiagnosticCode> (*)(void*,
                                                                                 std::span<const ReferencePathStep>,
                                                                                 const void*,
                                                                                 const void*) noexcept;
    using PublishScalar = std::expected<void, DiagnosticCode> (*)(void*,
                                                                  std::span<const ReferencePathStep>,
                                                                  const void*,
                                                                  const void*) noexcept;

    using PrepareArray = std::expected<ReferencePublicationStage, DiagnosticCode> (*)(
        void*, std::span<const ReferencePathStep>, const void*, const void*, const ReferenceArrayEdit&) noexcept;

    void* context = nullptr;
    Prepare prepare = nullptr;
    PublishScalar publishScalar = nullptr;
    // Native scalar buffers retain their admitted length. Reflect their cells
    // into the already allocated public shape without allocation or conversion.
    PublishScalar publishBuffer = nullptr;
    PrepareArray prepareArray = nullptr;
};

// The empty specialization leaves ordinary/executable reference storage and
// dispatch unchanged. Only units with selected managed mutable inputs opt in.
template <bool Enabled> class ReferencePublicationPointer
{
public:
    [[nodiscard]] ReferencePublication* get() const noexcept
    {
        return nullptr;
    }

    void set(ReferencePublication*) noexcept
    {
    }
};

template <> class ReferencePublicationPointer<true>
{
public:
    [[nodiscard]] ReferencePublication* get() const noexcept
    {
        return value_;
    }

    void set(ReferencePublication* value) noexcept
    {
        value_ = value;
    }

private:
    ReferencePublication* value_ = nullptr;
};
}
