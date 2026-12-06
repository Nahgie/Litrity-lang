#pragma once

#include "Interop/NativeBindings.h"

#include <variant>

namespace litrity::interop
{

enum class NativeScalarKind : std::uint8_t
{
    Invalid,
    Bool,
    SignedChar,
    UnsignedChar,
    Short,
    UnsignedShort,
    Int,
    UnsignedInt,
    Long,
    UnsignedLong,
    LongLong,
    UnsignedLongLong,
    Float,
    Double,
};

[[nodiscard]] NativeScalarKind nativeScalarKind(std::string_view spelling) noexcept;
[[nodiscard]] bool nativeReferenceAvailable(NativeValueType type, std::string_view spelling) noexcept;

// Exact C++ scalar objects live until the synchronous call and copyback finish.
// The identity names language storage, never a foreign address or an owned value.
class NativeReferenceStorage
{
public:
    explicit NativeReferenceStorage(std::pmr::memory_resource* resource) noexcept;

    void reset(std::size_t arguments);
    [[nodiscard]] bool prepare(std::size_t index,
                               void* identity,
                               NativeScalarKind kind,
                               bool writable,
                               std::uint64_t bits,
                               std::uint8_t byteWidth = 0);
    [[nodiscard]] bool finish() noexcept;
    // A readonly array element must retain the same foreign address as its buffer.
    [[nodiscard]] bool redirect(std::size_t index, NativeScalarKind kind, void* address) noexcept;
    [[nodiscard]] NativeScalarKind kind(std::size_t index) const noexcept;
    [[nodiscard]] void* address(std::size_t index) noexcept;
    [[nodiscard]] std::uint64_t value(std::size_t index) const noexcept;
    [[nodiscard]] void* source(std::size_t index) const noexcept;
    [[nodiscard]] bool writable(std::size_t index) const noexcept;
    [[nodiscard]] std::uint8_t byteWidth(std::size_t index) const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept;

private:
    using Scalar = std::variant<std::monostate,
                                bool,
                                signed char,
                                unsigned char,
                                short,
                                unsigned short,
                                int,
                                unsigned int,
                                long,
                                unsigned long,
                                long long,
                                unsigned long long,
                                float,
                                double,
                                void*>;

    struct Slot
    {
        Scalar scalar;
        void* identity = nullptr;
        std::uint16_t representative = 0;
        bool writable = false;
        std::uint8_t byteWidth = 0;
        NativeScalarKind kind = NativeScalarKind::Invalid;
    };

    runtime::ResourceVector<Slot> slots_;
    runtime::ResourceVector<std::uint16_t> order_;
    bool finished_ = false;
};

}
