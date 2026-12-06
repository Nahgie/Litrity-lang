#include "Interop/NativeReferenceStorage.h"

#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <limits>
#include <stdexcept>
#include <type_traits>

namespace litrity::interop
{
namespace
{
struct ScalarDescription
{
    std::string_view spelling;
    NativeScalarKind kind;
    NativeValueType type;
    std::size_t bytes;
};

constexpr std::array kScalars{
    ScalarDescription{"bool", NativeScalarKind::Bool, NativeValueType::Bool, sizeof(bool)},
    ScalarDescription{"_Bool", NativeScalarKind::Bool, NativeValueType::Bool, sizeof(bool)},
    ScalarDescription{"signed char", NativeScalarKind::SignedChar, NativeValueType::I8, sizeof(signed char)},
    ScalarDescription{"unsigned char", NativeScalarKind::UnsignedChar, NativeValueType::U8, sizeof(unsigned char)},
    ScalarDescription{"short", NativeScalarKind::Short, NativeValueType::I16, sizeof(short)},
    ScalarDescription{"unsigned short", NativeScalarKind::UnsignedShort, NativeValueType::U16, sizeof(unsigned short)},
    ScalarDescription{"int", NativeScalarKind::Int, NativeValueType::I32, sizeof(int)},
    ScalarDescription{"unsigned int", NativeScalarKind::UnsignedInt, NativeValueType::U32, sizeof(unsigned int)},
    ScalarDescription{
        "long", NativeScalarKind::Long, sizeof(long) == 4 ? NativeValueType::I32 : NativeValueType::I64, sizeof(long)},
    ScalarDescription{"unsigned long",
                      NativeScalarKind::UnsignedLong,
                      sizeof(unsigned long) == 4 ? NativeValueType::U32 : NativeValueType::U64,
                      sizeof(unsigned long)},
    ScalarDescription{"long long", NativeScalarKind::LongLong, NativeValueType::I64, sizeof(long long)},
    ScalarDescription{
        "unsigned long long", NativeScalarKind::UnsignedLongLong, NativeValueType::U64, sizeof(unsigned long long)},
    ScalarDescription{"float", NativeScalarKind::Float, NativeValueType::F32, sizeof(float)},
    ScalarDescription{"double", NativeScalarKind::Double, NativeValueType::F64, sizeof(double)},
};

constexpr std::size_t scalarBytes(NativeValueType type) noexcept
{
    switch (type)
    {
    case NativeValueType::Bool:
    case NativeValueType::I8:
    case NativeValueType::U8:
        return 1;
    case NativeValueType::I16:
    case NativeValueType::U16:
        return 2;
    case NativeValueType::I32:
    case NativeValueType::U32:
    case NativeValueType::F32:
        return 4;
    case NativeValueType::I64:
    case NativeValueType::U64:
    case NativeValueType::F64:
        return 8;
    default:
        return 0;
    }
}
}

NativeScalarKind nativeScalarKind(std::string_view spelling) noexcept
{
    const auto found = std::ranges::find(kScalars, spelling, &ScalarDescription::spelling);
    return found == kScalars.end() ? NativeScalarKind::Invalid : found->kind;
}

bool nativeReferenceAvailable(NativeValueType type, std::string_view spelling) noexcept
{
    if (!nativeBorrowedType(type))
    {
        return false;
    }
    const auto found =
        std::ranges::find(kScalars, nativeReferenceElementSpelling(spelling), &ScalarDescription::spelling);
    const auto scalar = nativeReferenceValueType(type);
    return found != kScalars.end() && found->type == scalar && found->bytes == scalarBytes(scalar);
}

NativeReferenceStorage::NativeReferenceStorage(std::pmr::memory_resource* resource) noexcept
    : slots_(runtime::ResourceAllocator<Slot>(resource))
    , order_(runtime::ResourceAllocator<std::uint16_t>(resource))
{
}

void NativeReferenceStorage::reset(std::size_t arguments)
{
    finished_ = false;
    if (arguments > kMaximumNativeParameters)
    {
        throw std::length_error("native reference argument limit exceeded");
    }
    slots_.clear();
    order_.clear();
    slots_.resize(arguments);
    order_.reserve(arguments);
}

bool NativeReferenceStorage::prepare(
    std::size_t index, void* identity, NativeScalarKind kind, bool writable, std::uint64_t bits, std::uint8_t byteWidth)
{
    if (finished_ || index >= slots_.size() || !identity || slots_[index].identity || byteWidth > sizeof(bits))
    {
        return false;
    }
    auto& slot = slots_[index];
    switch (kind)
    {
    case NativeScalarKind::Bool:
        if (bits > 1)
        {
            return false;
        }
        slot.scalar.emplace<bool>(bits != 0);
        break;
    case NativeScalarKind::SignedChar:
        slot.scalar.emplace<signed char>(static_cast<signed char>(bits));
        break;
    case NativeScalarKind::UnsignedChar:
        slot.scalar.emplace<unsigned char>(static_cast<unsigned char>(bits));
        break;
    case NativeScalarKind::Short:
        slot.scalar.emplace<short>(static_cast<short>(bits));
        break;
    case NativeScalarKind::UnsignedShort:
        slot.scalar.emplace<unsigned short>(static_cast<unsigned short>(bits));
        break;
    case NativeScalarKind::Int:
        slot.scalar.emplace<int>(static_cast<int>(bits));
        break;
    case NativeScalarKind::UnsignedInt:
        slot.scalar.emplace<unsigned int>(static_cast<unsigned int>(bits));
        break;
    case NativeScalarKind::Long:
        slot.scalar.emplace<long>(static_cast<long>(bits));
        break;
    case NativeScalarKind::UnsignedLong:
        slot.scalar.emplace<unsigned long>(static_cast<unsigned long>(bits));
        break;
    case NativeScalarKind::LongLong:
        slot.scalar.emplace<long long>(static_cast<long long>(bits));
        break;
    case NativeScalarKind::UnsignedLongLong:
        slot.scalar.emplace<unsigned long long>(static_cast<unsigned long long>(bits));
        break;
    case NativeScalarKind::Float:
        slot.scalar.emplace<float>(std::bit_cast<float>(static_cast<std::uint32_t>(bits)));
        break;
    case NativeScalarKind::Double:
        slot.scalar.emplace<double>(std::bit_cast<double>(bits));
        break;
    default:
        return false;
    }
    slot.identity = identity;
    slot.writable = writable;
    slot.byteWidth = byteWidth;
    slot.kind = kind;
    slot.representative = static_cast<std::uint16_t>(index);
    order_.push_back(static_cast<std::uint16_t>(index));
    return true;
}

bool NativeReferenceStorage::finish() noexcept
{
    if (finished_)
    {
        return false;
    }
    std::ranges::sort(order_,
                      [&](std::uint16_t left, std::uint16_t right)
                      {
                          return std::less<void*>{}(slots_[left].identity, slots_[right].identity);
                      });
    for (std::size_t index = 1; index < order_.size(); ++index)
    {
        auto& current = slots_[order_[index]];
        const auto& previous = slots_[order_[index - 1]];
        if (current.identity != previous.identity)
        {
            continue;
        }
        if (current.writable || previous.writable || current.kind != previous.kind)
        {
            return false;
        }
        current.representative = previous.representative;
    }
    finished_ = true;
    return true;
}

bool NativeReferenceStorage::redirect(std::size_t index, NativeScalarKind kind, void* address) noexcept
{
    if (!finished_ || index >= slots_.size() || !slots_[index].identity || !address)
    {
        return false;
    }
    auto& slot = slots_[slots_[index].representative];
    if (slot.writable || slot.kind != kind)
    {
        return false;
    }
    if (auto* previous = std::get_if<void*>(&slot.scalar))
    {
        return *previous == address;
    }
    slot.scalar.emplace<void*>(address);
    return true;
}

NativeScalarKind NativeReferenceStorage::kind(std::size_t index) const noexcept
{
    return finished_ && index < slots_.size() && slots_[index].identity ? slots_[index].kind
                                                                        : NativeScalarKind::Invalid;
}

void* NativeReferenceStorage::address(std::size_t index) noexcept
{
    if (!finished_ || index >= slots_.size() || !slots_[index].identity)
    {
        return nullptr;
    }
    return std::visit(
        [](auto& scalar) -> void*
        {
            using T = std::remove_cvref_t<decltype(scalar)>;
            if constexpr (std::is_same_v<T, std::monostate>)
            {
                return nullptr;
            }
            else if constexpr (std::is_same_v<T, void*>)
            {
                return scalar;
            }
            else
            {
                return &scalar;
            }
        },
        slots_[slots_[index].representative].scalar);
}

std::uint64_t NativeReferenceStorage::value(std::size_t index) const noexcept
{
    if (!finished_ || index >= slots_.size() || !slots_[index].identity)
    {
        return 0;
    }
    return std::visit(
        [&](const auto& scalar) -> std::uint64_t
        {
            using T = std::remove_cvref_t<decltype(scalar)>;
            if constexpr (std::is_same_v<T, std::monostate>)
            {
                return 0;
            }
            else if constexpr (std::is_same_v<T, float>)
            {
                return std::bit_cast<std::uint32_t>(scalar);
            }
            else if constexpr (std::is_same_v<T, double>)
            {
                return std::bit_cast<std::uint64_t>(scalar);
            }
            else if constexpr (std::is_same_v<T, void*>)
            {
                switch (slots_[index].kind)
                {
                case NativeScalarKind::Bool:
                    return *static_cast<const bool*>(scalar);
                case NativeScalarKind::SignedChar:
                    return static_cast<std::uint64_t>(*static_cast<const signed char*>(scalar));
                case NativeScalarKind::UnsignedChar:
                    return *static_cast<const unsigned char*>(scalar);
                case NativeScalarKind::Short:
                    return static_cast<std::uint64_t>(*static_cast<const short*>(scalar));
                case NativeScalarKind::UnsignedShort:
                    return *static_cast<const unsigned short*>(scalar);
                case NativeScalarKind::Int:
                    return static_cast<std::uint64_t>(*static_cast<const int*>(scalar));
                case NativeScalarKind::UnsignedInt:
                    return *static_cast<const unsigned int*>(scalar);
                case NativeScalarKind::Long:
                    return static_cast<std::uint64_t>(*static_cast<const long*>(scalar));
                case NativeScalarKind::UnsignedLong:
                    return *static_cast<const unsigned long*>(scalar);
                case NativeScalarKind::LongLong:
                    return static_cast<std::uint64_t>(*static_cast<const long long*>(scalar));
                case NativeScalarKind::UnsignedLongLong:
                    return *static_cast<const unsigned long long*>(scalar);
                case NativeScalarKind::Float:
                    return std::bit_cast<std::uint32_t>(*static_cast<const float*>(scalar));
                case NativeScalarKind::Double:
                    return std::bit_cast<std::uint64_t>(*static_cast<const double*>(scalar));
                default:
                    return 0;
                }
            }
            else
            {
                return static_cast<std::uint64_t>(scalar);
            }
        },
        slots_[slots_[index].representative].scalar);
}

void* NativeReferenceStorage::source(std::size_t index) const noexcept
{
    return finished_ && index < slots_.size() ? slots_[index].identity : nullptr;
}

bool NativeReferenceStorage::writable(std::size_t index) const noexcept
{
    return finished_ && index < slots_.size() && slots_[index].identity && slots_[index].writable;
}

std::uint8_t NativeReferenceStorage::byteWidth(std::size_t index) const noexcept
{
    return finished_ && index < slots_.size() ? slots_[index].byteWidth : 0;
}

std::size_t NativeReferenceStorage::size() const noexcept
{
    return slots_.size();
}

std::pmr::memory_resource* NativeReferenceStorage::resource() const noexcept
{
    return slots_.get_allocator().resource();
}

}
