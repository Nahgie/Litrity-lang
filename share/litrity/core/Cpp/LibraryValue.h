#pragma once

#include "Cpp/ArrayValue.h"
#include "Cpp/LibraryOutput.h"
#include "Runtime/UnicodeCore.h"

namespace litrity::cpp_runtime
{

// Private staging for dedicated generated C++ values. This storage never refers
// to an Instance, MemoryDomain, RC/COW header or caller-owned allocator. Generated
// wrappers publish it only after the invocation and all boundary checks succeed.
template <typename T> class LibraryBuffer
{
    static_assert(!std::is_void_v<T> && kIndependentLibraryValue<T>);

public:
    LibraryBuffer() noexcept = default;
    LibraryBuffer(const LibraryBuffer&) = delete;
    LibraryBuffer& operator=(const LibraryBuffer&) = delete;

    LibraryBuffer(LibraryBuffer&& other) noexcept
        : data_(std::exchange(other.data_, nullptr))
        , size_(std::exchange(other.size_, 0))
    {
    }

    LibraryBuffer& operator=(LibraryBuffer&& other) noexcept
    {
        if (this != &other)
        {
            delete[] data_;
            data_ = std::exchange(other.data_, nullptr);
            size_ = std::exchange(other.size_, 0);
        }
        return *this;
    }

    ~LibraryBuffer()
    {
        delete[] data_;
    }

    [[nodiscard]] std::span<const T> values() const noexcept
    {
        return {data_, size_};
    }

    // Transfers this exact allocation to its generated dedicated public owner.
    [[nodiscard]] T* releaseOwnership(std::size_t& count) noexcept
    {
        count = std::exchange(size_, 0);
        return std::exchange(data_, nullptr);
    }

    template <typename Fill>
    [[nodiscard]] static std::expected<LibraryBuffer, DiagnosticCode> create(std::size_t count, Fill&& fill) noexcept
    {
        static_assert(std::is_nothrow_default_constructible_v<T> && std::is_nothrow_destructible_v<T>);
        static_assert(std::is_nothrow_invocable_r_v<std::expected<void, DiagnosticCode>, Fill&, std::span<T>>);
        constexpr auto kMaximumBytes = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
        if (count > kMaximumBytes / sizeof(T))
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        return containAllocation(
            [&]() -> std::expected<LibraryBuffer, DiagnosticCode>
            {
                LibraryBuffer result;
                if (count != 0)
                {
                    // Default initialization starts every element lifetime without
                    // zeroing scalar payloads that fill will immediately overwrite.
                    result.data_ = new T[count];
                    result.size_ = count;
                }
                // Success must initialize every scalar slot before publication.
                // Failure may leave a partial payload; it is destroyed unread.
                const auto initialized = fill(std::span(result.data_, result.size_));
                if (!initialized)
                {
                    return std::unexpected(initialized.error());
                }
                return result;
            });
    }

    [[nodiscard]] static std::expected<LibraryBuffer, DiagnosticCode> copy(std::span<const T> input) noexcept
        requires std::is_trivially_copyable_v<T>
    {
        return create(input.size(),
                      [input](std::span<T> output) noexcept -> std::expected<void, DiagnosticCode>
                      {
                          std::ranges::copy(input, output.begin());
                          return {};
                      });
    }

private:
    T* data_ = nullptr;
    std::size_t size_ = 0;
};

// Check every representable extent before constructing a standard view. Pointer
// accessibility and the borrowed storage lifetime remain the caller's obligation.
template <typename T>
[[nodiscard]] std::expected<std::span<const T>, DiagnosticCode> checkedLibrarySpan(const T* data,
                                                                                   std::size_t count) noexcept
{
    constexpr auto kMaximumBytes = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
    if ((data == nullptr && count != 0) || count > kMaximumBytes / sizeof(T))
    {
        return std::unexpected(DiagnosticCode::ApiInvalidArgument);
    }
    return std::span<const T>(data, count);
}

[[nodiscard]] inline std::expected<std::string_view, DiagnosticCode> checkedLibraryText(const char* data,
                                                                                        std::size_t size) noexcept
{
    const auto checked = checkedLibrarySpan(data, size);
    if (!checked)
    {
        return std::unexpected(checked.error());
    }
    return size == 0 ? std::string_view{} : std::string_view(data, size);
}

[[nodiscard]] inline std::expected<String, DiagnosticCode> importLibraryString(MemoryDomain& memory,
                                                                               std::string_view input) noexcept
{
    if (!unicode::isValidUtf8(input))
    {
        return std::unexpected(DiagnosticCode::ApiInvalidArgument);
    }
    // A language assignment can retain its input after this call. An input view
    // cannot become an internal literal: cloning it would retain caller storage.
    return String::copy(memory, input);
}

[[nodiscard]] inline std::expected<LibraryBuffer<char>, DiagnosticCode>
exportLibraryString(const String& value) noexcept
{
    return LibraryBuffer<char>::copy(std::span(value.view()));
}

template <typename T>
    requires std::is_arithmetic_v<T>
[[nodiscard]] std::expected<DynamicArray<T>, DiagnosticCode> importLibraryArray(MemoryDomain& memory,
                                                                                std::span<const T> input) noexcept
{
    return DynamicArray<T>::create(memory,
                                   input.size(),
                                   [input](auto& output) noexcept -> std::expected<void, DiagnosticCode>
                                   {
                                       // create reserves exactly the admitted count before entering fill.
                                       for (const auto value : input)
                                       {
                                           output.emplace_back(T(value));
                                       }
                                       return {};
                                   });
}

template <typename T>
    requires std::is_arithmetic_v<T>
[[nodiscard]] std::expected<LibraryBuffer<T>, DiagnosticCode> exportLibraryArray(const DynamicArray<T>& value) noexcept
{
    return LibraryBuffer<T>::create(value.size(),
                                    [&value](std::span<T> output) noexcept -> std::expected<void, DiagnosticCode>
                                    {
                                        for (std::size_t index = 0; index < output.size(); ++index)
                                        {
                                            const auto element = value.element(index);
                                            if (!element)
                                            {
                                                return std::unexpected(element.error());
                                            }
                                            output[index] = **element;
                                        }
                                        return {};
                                    });
}

// Enum cells have their own object type: never reinterpret an enum array as its
// underlying integer array. Validation and the required input snapshot share a
// single pass, completed before any language body can observe the input.
template <typename Base, typename Enum, typename Valid>
    requires(std::is_enum_v<Enum> && std::is_same_v<Base, std::underlying_type_t<Enum>>)
[[nodiscard]] std::expected<DynamicArray<Base>, DiagnosticCode>
importLibraryEnumArray(MemoryDomain& memory, std::span<const Enum> input, Valid valid) noexcept
{
    static_assert(std::is_nothrow_invocable_r_v<bool, Valid&, Base> && std::is_nothrow_copy_constructible_v<Valid>);
    return DynamicArray<Base>::create(memory,
                                      input.size(),
                                      [input, valid](auto& output) noexcept -> std::expected<void, DiagnosticCode>
                                      {
                                          for (const auto item : input)
                                          {
                                              const auto value = static_cast<Base>(item);
                                              if (!valid(value))
                                              {
                                                  return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                                              }
                                              output.emplace_back(Base(value));
                                          }
                                          return {};
                                      });
}

template <typename Enum, typename Base, typename Valid>
    requires(std::is_enum_v<Enum> && std::is_same_v<Base, std::underlying_type_t<Enum>>)
[[nodiscard]] std::expected<LibraryBuffer<Enum>, DiagnosticCode>
exportLibraryEnumArray(const DynamicArray<Base>& input, Valid valid, DiagnosticCode invalid) noexcept
{
    static_assert(std::is_nothrow_invocable_r_v<bool, Valid&, Base> && std::is_nothrow_copy_constructible_v<Valid>);
    return LibraryBuffer<Enum>::create(
        input.size(),
        [&input, valid, invalid](std::span<Enum> output) noexcept -> std::expected<void, DiagnosticCode>
        {
            for (std::size_t index = 0; index < output.size(); ++index)
            {
                const auto element = input.element(index);
                if (!element)
                {
                    return std::unexpected(element.error());
                }
                if (!valid(**element))
                {
                    return std::unexpected(invalid);
                }
                output[index] = static_cast<Enum>(**element);
            }
            return {};
        });
}

template <typename View, typename Text>
[[nodiscard]] std::expected<DynamicArray<String>, DiagnosticCode>
importLibraryStrings(MemoryDomain& memory, std::span<const View> input, Text&& text) noexcept
{
    static_assert(std::is_nothrow_invocable_r_v<std::expected<std::string_view, DiagnosticCode>, Text&, const View&>);
    return DynamicArray<String>::create(
        memory,
        input.size(),
        [&memory, input, &text](auto& output) noexcept -> std::expected<void, DiagnosticCode>
        {
            for (const auto& item : input)
            {
                const auto checked = text(item);
                if (!checked)
                {
                    return std::unexpected(checked.error());
                }
                auto value = importLibraryString(memory, *checked);
                if (!value)
                {
                    return std::unexpected(value.error());
                }
                output.emplace_back(std::move(*value));
            }
            return {};
        });
}

// One independent allocation holds the index and every string byte. Element
// views borrow this owner only; no element retains the input or engine domain.
template <typename View> class LibraryStrings
{
    static_assert(std::is_trivially_copyable_v<View> && std::is_nothrow_default_constructible_v<View> &&
                  std::is_nothrow_constructible_v<View, const char*, std::size_t>);

public:
    LibraryStrings() noexcept = default;
    LibraryStrings(const LibraryStrings&) = delete;
    LibraryStrings& operator=(const LibraryStrings&) = delete;

    LibraryStrings(LibraryStrings&& other) noexcept
        : storage_(std::exchange(other.storage_, nullptr))
        , views_(std::exchange(other.views_, nullptr))
        , size_(std::exchange(other.size_, 0))
    {
    }

    LibraryStrings& operator=(LibraryStrings&& other) noexcept
    {
        if (this != &other)
        {
            release();
            storage_ = std::exchange(other.storage_, nullptr);
            views_ = std::exchange(other.views_, nullptr);
            size_ = std::exchange(other.size_, 0);
        }
        return *this;
    }

    ~LibraryStrings()
    {
        release();
    }

    [[nodiscard]] std::span<const View> values() const noexcept
    {
        return {views_, size_};
    }

    [[nodiscard]] std::byte* releaseOwnership(View*& data, std::size_t& count) noexcept
    {
        data = std::exchange(views_, nullptr);
        count = std::exchange(size_, 0);
        return std::exchange(storage_, nullptr);
    }

    [[nodiscard]] static std::expected<LibraryStrings, DiagnosticCode> copy(const DynamicArray<String>& input) noexcept
    {
        const auto count = input.size();
        constexpr auto kMaximumBytes = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
        if (count > kMaximumBytes / sizeof(View))
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        const auto indexBytes = count * sizeof(View);
        constexpr auto kAlignmentPadding = alignof(View) > alignof(std::max_align_t) ? alignof(View) - 1 : 0;
        auto bytes = indexBytes;
        // Immutable strings and the serialized engine keep this size pass valid
        // through copying. No per-element scratch/index allocation is needed.
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto element = input.element(index);
            if (!element)
            {
                return std::unexpected(element.error());
            }
            const auto size = (*element)->view().size();
            if (size > kMaximumBytes - bytes)
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            bytes += size;
        }
        if (kAlignmentPadding > kMaximumBytes - bytes)
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        return containAllocation(
            [&]() -> std::expected<LibraryStrings, DiagnosticCode>
            {
                LibraryStrings result;
                if (count == 0)
                {
                    return result;
                }
                // Byte-array new supplies fundamental alignment. Accommodate an
                // implementation choosing extended view alignment in this same
                // allocation, without assuming a particular standard-library ABI.
                // Placement array-new starts actual array lifetimes; individual
                // adjacent objects alone would not justify span pointer arithmetic.
                result.storage_ = new std::byte[bytes + kAlignmentPadding];
                void* indexStorage = result.storage_;
                if constexpr (kAlignmentPadding != 0)
                {
                    auto space = bytes + kAlignmentPadding;
                    if (std::align(alignof(View), bytes, indexStorage, space) == nullptr)
                    {
                        return std::unexpected(DiagnosticCode::InternalFailure);
                    }
                }
                result.views_ = ::new (indexStorage) View[count];
                if (result.views_ == nullptr)
                {
                    return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                }
                result.size_ = count;
                const auto textBytes = bytes - indexBytes;
                auto* cursor = textBytes == 0
                                   ? nullptr
                                   : ::new (static_cast<std::byte*>(indexStorage) + indexBytes) char[textBytes];
                if (textBytes != 0 && cursor == nullptr)
                {
                    return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                }
                for (std::size_t index = 0; index < count; ++index)
                {
                    const auto element = input.element(index);
                    if (!element)
                    {
                        return std::unexpected(element.error());
                    }
                    const auto text = (*element)->view();
                    if (!text.empty())
                    {
                        std::ranges::copy(text, cursor);
                        result.views_[index] = View(cursor, text.size());
                        cursor += text.size();
                    }
                    else
                    {
                        result.views_[index] = View{};
                    }
                }
                return result;
            });
    }

private:
    void release() noexcept
    {
        if (views_ != nullptr)
        {
            std::destroy_n(views_, size_);
        }
        delete[] storage_;
    }

    std::byte* storage_ = nullptr;
    View* views_ = nullptr;
    std::size_t size_ = 0;
};

}
