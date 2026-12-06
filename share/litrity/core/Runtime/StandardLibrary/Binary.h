#pragma once

#include "Runtime/LibraryOperation.h"

#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>

namespace litrity::runtime::stdlib
{
enum class BinaryOrder : std::uint32_t
{
    LittleEndian,
    BigEndian
};

// Decode the language enum before borrowing, allocating or visiting bytes.
[[nodiscard]] constexpr std::optional<bool> binaryBigEndian(std::uint64_t encoded) noexcept
{
    switch (encoded)
    {
    case std::to_underlying(BinaryOrder::LittleEndian):
        return false;
    case std::to_underlying(BinaryOrder::BigEndian):
        return true;
    default:
        return std::nullopt;
    }
}

enum class BinaryAction : std::uint8_t
{
    Read,
    Write,
    Append,
    Invalid
};

[[nodiscard]] constexpr BinaryAction binaryAction(LibraryOperation operation) noexcept
{
    if (operation >= LibraryOperation::BinaryReadI8 && operation <= LibraryOperation::BinaryReadF64)
    {
        return BinaryAction::Read;
    }
    if (operation >= LibraryOperation::BinaryWriteI8 && operation <= LibraryOperation::BinaryWriteF64)
    {
        return BinaryAction::Write;
    }
    if (operation >= LibraryOperation::BinaryAppendI8 && operation <= LibraryOperation::BinaryAppendF64)
    {
        return BinaryAction::Append;
    }
    return BinaryAction::Invalid;
}

[[nodiscard]] constexpr std::size_t binaryTypeIndex(LibraryOperation operation) noexcept
{
    return binaryAction(operation) == BinaryAction::Invalid
               ? std::size_t{10}
               : (static_cast<std::uint32_t>(operation) - static_cast<std::uint32_t>(LibraryOperation::BinaryReadI8)) %
                     10;
}

static_assert(static_cast<std::uint32_t>(LibraryOperation::BinaryWriteI8) -
                      static_cast<std::uint32_t>(LibraryOperation::BinaryReadI8) ==
                  10 &&
              static_cast<std::uint32_t>(LibraryOperation::BinaryAppendI8) -
                      static_cast<std::uint32_t>(LibraryOperation::BinaryReadI8) ==
                  20);

template <std::size_t Index>
using BinaryScalar = std::tuple_element_t<Index,
                                          std::tuple<std::int8_t,
                                                     std::int16_t,
                                                     std::int32_t,
                                                     std::int64_t,
                                                     std::uint8_t,
                                                     std::uint16_t,
                                                     std::uint32_t,
                                                     std::uint64_t,
                                                     float,
                                                     double>>;

namespace binary_detail
{
template <typename T>
concept Scalar = std::same_as<T, std::int8_t> || std::same_as<T, std::int16_t> || std::same_as<T, std::int32_t> ||
                 std::same_as<T, std::int64_t> || std::same_as<T, std::uint8_t> || std::same_as<T, std::uint16_t> ||
                 std::same_as<T, std::uint32_t> || std::same_as<T, std::uint64_t> || std::same_as<T, float> ||
                 std::same_as<T, double>;

template <Scalar T>
using Bits = std::conditional_t<sizeof(T) == 1,
                                std::uint8_t,
                                std::conditional_t<sizeof(T) == 2,
                                                   std::uint16_t,
                                                   std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t>>>;

// Fixed offsets let the compiler combine byte accesses. The comma fold visits callbacks in wire order.
template <Scalar T, class Visit> constexpr void forEachByte(Visit visit)
{
    [&]<std::size_t... Indices>(std::index_sequence<Indices...>)
    {
        (static_cast<void>(visit(Indices)), ...);
    }(std::make_index_sequence<sizeof(T)>{});
}

template <Scalar T> [[nodiscard]] constexpr Bits<T> canonical(Bits<T> bits) noexcept
{
    static_assert(std::numeric_limits<unsigned char>::digits == 8);
    if constexpr (std::is_floating_point_v<T>)
    {
        static_assert(std::numeric_limits<T>::is_iec559 && std::numeric_limits<T>::radix == 2);
        static_assert((sizeof(T) == 4 && std::numeric_limits<T>::digits == 24) ||
                      (sizeof(T) == 8 && std::numeric_limits<T>::digits == 53));
        constexpr auto fraction = std::numeric_limits<T>::digits - 1;
        constexpr auto mantissa = (Bits<T>{1} << fraction) - 1;
        constexpr auto infinity = static_cast<Bits<T>>(2 * std::numeric_limits<T>::max_exponent - 1) << fraction;
        if ((bits & infinity) == infinity && (bits & mantissa) != 0)
        {
            return infinity | (Bits<T>{1} << (fraction - 1));
        }
    }
    return bits;
}
}

template <binary_detail::Scalar T>
[[nodiscard]] constexpr bool binaryRange(std::size_t size, std::uint64_t offset) noexcept
{
    return !std::cmp_greater(offset, size) && sizeof(T) <= size - static_cast<std::size_t>(offset);
}

// A fixed-width codec borrows already validated array storage. A read publishes
// only after all bytes are decoded; a write checks the complete range first.
template <binary_detail::Scalar T, class Read>
[[nodiscard]] bool readBinary(std::size_t size, Read read, std::uint64_t offset, bool bigEndian, T& output)
{
    if (!binaryRange<T>(size, offset))
    {
        return false;
    }
    std::uint64_t bits = 0;
    binary_detail::forEachByte<T>(
        [&](std::size_t index)
        {
            const auto shift = 8 * index;
            bits |= static_cast<std::uint64_t>(read(static_cast<std::size_t>(offset) + index)) << shift;
        });
    const auto wire = static_cast<binary_detail::Bits<T>>(bits);
    const auto valueBits = bigEndian ? std::byteswap(wire) : wire;
    output = std::bit_cast<T>(binary_detail::canonical<T>(valueBits));
    return true;
}

template <binary_detail::Scalar T, class Emit> void emitBinary(T value, bool bigEndian, Emit emit)
{
    const auto valueBits = binary_detail::canonical<T>(std::bit_cast<binary_detail::Bits<T>>(value));
    const auto wire = bigEndian ? std::byteswap(valueBits) : valueBits;
    binary_detail::forEachByte<T>(
        [&](std::size_t index)
        {
            const auto shift = 8 * index;
            emit(index, static_cast<std::uint8_t>(wire >> shift));
        });
}

template <binary_detail::Scalar T, class Write>
[[nodiscard]] bool writeBinary(std::size_t size, Write write, std::uint64_t offset, bool bigEndian, T value)
{
    if (!binaryRange<T>(size, offset))
    {
        return false;
    }
    emitBinary(value,
               bigEndian,
               [&](std::size_t index, std::uint8_t byte)
               {
                   write(static_cast<std::size_t>(offset) + index, byte);
               });
    return true;
}
}
