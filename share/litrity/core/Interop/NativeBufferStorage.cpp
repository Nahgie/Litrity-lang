#include "Interop/NativeBufferStorage.h"

#include <algorithm>
#include <functional>

namespace litrity::interop
{

NativeBufferStorage::NativeBufferStorage(std::pmr::memory_resource* resource) noexcept
    : buffers_(runtime::ResourceAllocator<Buffer>(resource))
    , order_(runtime::ResourceAllocator<std::uint16_t>(resource))
{
}

void NativeBufferStorage::reset(std::size_t arguments)
{
    state_ = State::Unavailable;
    order_.clear();
    if (arguments > kMaximumNativeParameters)
    {
        throw std::length_error("native buffer argument limit exceeded");
    }
    buffers_.resize(arguments);
    order_.reserve(arguments);
    for (auto& buffer : buffers_)
    {
        buffer.identity = nullptr;
        buffer.source = nullptr;
        buffer.length = 0;
        buffer.writable = false;
        buffer.prepared = false;
    }
    state_ = State::Collecting;
}

bool NativeBufferStorage::declare(
    std::size_t index, void* identity, void* source, NativeScalarKind kind, bool writable, std::size_t length)
{
    if (state_ != State::Collecting || index >= buffers_.size() || !identity || !source || buffers_[index].identity)
    {
        return false;
    }
    auto& buffer = buffers_[index];
    switch (kind)
    {
    case NativeScalarKind::Bool:
        useArray<bool>(buffer);
        break;
    case NativeScalarKind::SignedChar:
        useArray<signed char>(buffer);
        break;
    case NativeScalarKind::UnsignedChar:
        useArray<unsigned char>(buffer);
        break;
    case NativeScalarKind::Short:
        useArray<short>(buffer);
        break;
    case NativeScalarKind::UnsignedShort:
        useArray<unsigned short>(buffer);
        break;
    case NativeScalarKind::Int:
        useArray<int>(buffer);
        break;
    case NativeScalarKind::UnsignedInt:
        useArray<unsigned int>(buffer);
        break;
    case NativeScalarKind::Long:
        useArray<long>(buffer);
        break;
    case NativeScalarKind::UnsignedLong:
        useArray<unsigned long>(buffer);
        break;
    case NativeScalarKind::LongLong:
        useArray<long long>(buffer);
        break;
    case NativeScalarKind::UnsignedLongLong:
        useArray<unsigned long long>(buffer);
        break;
    case NativeScalarKind::Float:
        useArray<float>(buffer);
        break;
    case NativeScalarKind::Double:
        useArray<double>(buffer);
        break;
    default:
        return false;
    }
    buffer.identity = identity;
    buffer.source = source;
    buffer.kind = kind;
    buffer.writable = writable;
    buffer.length = length;
    buffer.representative = static_cast<std::uint16_t>(index);
    order_.push_back(static_cast<std::uint16_t>(index));
    return true;
}

bool NativeBufferStorage::resolveAliases() noexcept
{
    if (state_ != State::Collecting)
    {
        return false;
    }
    state_ = State::Unavailable;
    std::ranges::sort(order_,
                      [&](std::uint16_t left, std::uint16_t right)
                      {
                          if (buffers_[left].identity == buffers_[right].identity)
                          {
                              return left < right;
                          }
                          return std::less<void*>{}(buffers_[left].identity, buffers_[right].identity);
                      });
    for (std::size_t index = 1; index < order_.size(); ++index)
    {
        auto& current = buffers_[order_[index]];
        const auto& previous = buffers_[order_[index - 1]];
        if (current.identity != previous.identity)
        {
            continue;
        }
        if (current.writable || previous.writable || current.kind != previous.kind || current.length != previous.length)
        {
            return false;
        }
        current.representative = previous.representative;
    }
    state_ = State::Resolved;
    return true;
}

bool NativeBufferStorage::finish() noexcept
{
    if (state_ != State::Resolved)
    {
        return false;
    }
    for (const auto index : order_)
    {
        if (!buffers_[buffers_[index].representative].prepared)
        {
            return false;
        }
    }
    state_ = State::Published;
    return true;
}

void* NativeBufferStorage::address(std::size_t index, std::size_t element) noexcept
{
    if (state_ != State::Published || index >= buffers_.size() || !buffers_[index].identity ||
        (buffers_[index].length == 0 ? element != 0 : element >= buffers_[index].length))
    {
        return nullptr;
    }
    auto& buffer = buffers_[buffers_[index].representative];
    return std::visit(
        [&](auto& values) -> void*
        {
            using Storage = std::remove_cvref_t<decltype(values)>;
            if constexpr (std::is_same_v<Storage, std::monostate>)
            {
                return nullptr;
            }
            else
            {
                return values.address(element, buffer.length == 0);
            }
        },
        buffer.values);
}

std::uint64_t NativeBufferStorage::value(std::size_t index, std::size_t element) const noexcept
{
    if (state_ != State::Published || index >= buffers_.size() || !buffers_[index].identity ||
        element >= buffers_[index].length)
    {
        return 0;
    }
    return std::visit(
        [&](const auto& values) -> std::uint64_t
        {
            using Storage = std::remove_cvref_t<decltype(values)>;
            if constexpr (std::is_same_v<Storage, std::monostate>)
            {
                return 0;
            }
            else
            {
                return values.value(element);
            }
        },
        buffers_[buffers_[index].representative].values);
}

void* NativeBufferStorage::source(std::size_t index) const noexcept
{
    return index < buffers_.size() ? buffers_[index].source : nullptr;
}

NativeScalarKind NativeBufferStorage::kind(std::size_t index) const noexcept
{
    return index < buffers_.size() && buffers_[index].identity ? buffers_[index].kind : NativeScalarKind::Invalid;
}

bool NativeBufferStorage::writable(std::size_t index) const noexcept
{
    return state_ == State::Published && index < buffers_.size() && buffers_[index].identity &&
           buffers_[index].writable;
}

std::size_t NativeBufferStorage::length(std::size_t index) const noexcept
{
    return index < buffers_.size() ? buffers_[index].length : 0;
}

std::size_t NativeBufferStorage::size() const noexcept
{
    return buffers_.size();
}

std::pmr::memory_resource* NativeBufferStorage::resource() const noexcept
{
    return buffers_.get_allocator().resource();
}

}
