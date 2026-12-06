#pragma once

#include "Cpp/FrameStorage.h"
#include "Cpp/LibraryValue.h"

#include <array>
#include <optional>

namespace litrity::cpp_runtime
{

// Each node borrows its source and the final destination. Generated steps advance
// the parent cursor before returning a child; no payload travels through this stack.
struct LibraryGraphNode
{
    const void* source;
    void* destination;
    std::size_t type;
    std::size_t next = 0;
    void* elements = nullptr;
};

template <typename Step>
[[nodiscard]] std::expected<void, DiagnosticCode>
walkLibraryGraph(MemoryDomain& memory, LibraryGraphNode root, std::size_t maximumDepth, Step&& step) noexcept
{
    const auto walked = containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            std::array<LibraryGraphNode, 8> inlineNodes;
            std::pmr::vector<LibraryGraphNode> overflow(&memory);
            std::size_t depth = 1;
            inlineNodes[0] = root;
            while (depth != 0)
            {
                auto& node = depth <= inlineNodes.size() ? inlineNodes[depth - 1] : overflow.back();
                const auto next = step(node);
                if (!next)
                {
                    return std::unexpected(next.error());
                }
                if (*next)
                {
                    if (depth >= maximumDepth)
                    {
                        return std::unexpected(DiagnosticCode::InternalFailure);
                    }
                    if (depth < inlineNodes.size())
                    {
                        inlineNodes[depth] = **next;
                    }
                    else
                    {
                        overflow.push_back(**next);
                    }
                    ++depth;
                }
                else
                {
                    if (depth > inlineNodes.size())
                    {
                        overflow.pop_back();
                    }
                    --depth;
                }
            }
            return {};
        });
    // Scratch dies before import admission or result publication. A failed
    // upstream cleanup must not allow the subsequent language body to start.
    return memory.valid() ? walked : std::unexpected(DiagnosticCode::InternalFailure);
}

// The same checked cursor sizes and fills one independent allocation. The
// compiler emits only trivially destructible public views into this arena.
class LibraryGraphArena
{
public:
    LibraryGraphArena() noexcept = default;

    LibraryGraphArena(std::byte* storage, std::size_t capacity) noexcept
        : storage_(storage)
        , capacity_(capacity)
    {
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return size_;
    }

    template <typename T> [[nodiscard]] std::expected<T*, DiagnosticCode> allocate(std::size_t count) noexcept
    {
        static_assert(std::is_trivially_destructible_v<T> && std::is_nothrow_default_constructible_v<T>);
        static_assert(alignof(T) <= alignof(std::max_align_t));
        constexpr auto kMaximum = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
        if (count == 0)
        {
            return nullptr;
        }
        const auto padding = (alignof(T) - size_ % alignof(T)) % alignof(T);
        if (padding > kMaximum - size_ || count > (kMaximum - size_ - padding) / sizeof(T))
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        const auto begin = size_ + padding;
        const auto end = begin + count * sizeof(T);
        if (storage_ != nullptr && end > capacity_)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        size_ = end;
        if (storage_ == nullptr)
        {
            return nullptr;
        }
        // Standard non-allocating placement array new has no allocation overhead
        // and starts a real array lifetime for the public view's T pointer.
        return ::new (static_cast<void*>(storage_ + begin)) T[count];
    }

private:
    std::byte* storage_ = nullptr;
    std::size_t capacity_ = 0;
    std::size_t size_ = 0;
};

template <typename View> class LibraryAggregateBuffer
{
public:
    LibraryAggregateBuffer() noexcept = default;
    LibraryAggregateBuffer(const LibraryAggregateBuffer&) = delete;
    LibraryAggregateBuffer& operator=(const LibraryAggregateBuffer&) = delete;

    LibraryAggregateBuffer(LibraryAggregateBuffer&& other) noexcept
        : storage_(std::exchange(other.storage_, nullptr))
        , view_(std::exchange(other.view_, nullptr))
    {
    }

    LibraryAggregateBuffer& operator=(LibraryAggregateBuffer&& other) noexcept
    {
        if (this != &other)
        {
            delete[] storage_;
            storage_ = std::exchange(other.storage_, nullptr);
            view_ = std::exchange(other.view_, nullptr);
        }
        return *this;
    }

    ~LibraryAggregateBuffer()
    {
        delete[] storage_;
    }

    [[nodiscard]] std::byte* releaseOwnership(const View*& view) noexcept
    {
        view = std::exchange(view_, nullptr);
        return std::exchange(storage_, nullptr);
    }

    template <typename Graph, std::size_t Root, typename Prefix = void, typename Value>
    [[nodiscard]] static std::expected<LibraryAggregateBuffer, DiagnosticCode> copy(MemoryDomain& memory,
                                                                                    const Value& source) noexcept
    {
        LibraryGraphArena measured;
        if constexpr (!std::is_void_v<Prefix>)
        {
            const auto prefix = measured.template allocate<Prefix>(1);
            if (!prefix)
            {
                return std::unexpected(prefix.error());
            }
        }
        const auto rootSize = measured.template allocate<View>(1);
        if (!rootSize)
        {
            return std::unexpected(rootSize.error());
        }
        const auto measure = walkLibraryGraph(memory,
                                              {&source, nullptr, Root},
                                              Graph::kMaximumDepth,
                                              [&](LibraryGraphNode& node) noexcept
                                              {
                                                  return Graph::exportNext(node, measured);
                                              });
        if (!measure)
        {
            return std::unexpected(measure.error());
        }
        return containAllocation(
            [&]() -> std::expected<LibraryAggregateBuffer, DiagnosticCode>
            {
                LibraryAggregateBuffer result;
                result.storage_ = new std::byte[measured.size()];
                LibraryGraphArena arena(result.storage_, measured.size());
                if constexpr (!std::is_void_v<Prefix>)
                {
                    const auto prefix = arena.template allocate<Prefix>(1);
                    if (!prefix)
                    {
                        return std::unexpected(prefix.error());
                    }
                }
                const auto root = arena.template allocate<View>(1);
                if (!root)
                {
                    return std::unexpected(root.error());
                }
                result.view_ = *root;
                const auto copied = walkLibraryGraph(memory,
                                                     {&source, *root, Root},
                                                     Graph::kMaximumDepth,
                                                     [&](LibraryGraphNode& node) noexcept
                                                     {
                                                         return Graph::exportNext(node, arena);
                                                     });
                if (!copied)
                {
                    return std::unexpected(copied.error());
                }
                if (arena.size() != measured.size())
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                return result;
            });
    }

private:
    std::byte* storage_ = nullptr;
    const View* view_ = nullptr;
};

template <typename View> inline constexpr bool kIndependentLibraryValue<LibraryAggregateBuffer<View>> = true;

template <typename Graph> struct LibraryPublicCopyGraph
{
    static constexpr std::size_t kMaximumDepth = Graph::kMaximumDepth;

    [[nodiscard]] static auto exportNext(LibraryGraphNode& node, LibraryGraphArena& arena) noexcept
    {
        return Graph::cloneNext(node, arena);
    }
};

// Public owning values do not require an execution instance. Their copy uses
// independent storage; the local domain owns only bounded traversal scratch.
template <typename View, typename Graph, std::size_t Root>
[[nodiscard]] std::expected<LibraryAggregateBuffer<View>, DiagnosticCode>
copyLibraryPublicValue(const View& value) noexcept
{
    MemoryDomain memory(*std::pmr::new_delete_resource());
    if (!memory.valid())
    {
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    auto result = LibraryAggregateBuffer<View>::template copy<LibraryPublicCopyGraph<Graph>, Root>(memory, value);
    if (!memory.finish() && result)
    {
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    return result;
}

}
