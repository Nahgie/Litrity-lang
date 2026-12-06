#pragma once

#include <bit>
#include <cstdint>
#include <type_traits>

namespace litrity::detail
{

// Private scalar storage. Static register metadata identifies the active value
// kind; bit_cast preserves numeric bits without type punning. Reference values
// use the pointer alternative, activated explicitly before access. F32 values
// retain the VM's existing widened-double representation.
class VmScalarPayload
{
public:
    [[nodiscard]] std::int64_t signedInteger() const noexcept
    {
        return std::bit_cast<std::int64_t>(bits_);
    }

    void setSignedInteger(std::int64_t value) noexcept
    {
        bits_ = std::bit_cast<std::uint64_t>(value);
    }

    [[nodiscard]] std::uint64_t unsignedInteger() const noexcept
    {
        return bits_;
    }

    void setUnsignedInteger(std::uint64_t value) noexcept
    {
        bits_ = value;
    }

    [[nodiscard]] double floating() const noexcept
    {
        return std::bit_cast<double>(bits_);
    }

    void setFloating(double value) noexcept
    {
        bits_ = std::bit_cast<std::uint64_t>(value);
    }

    [[nodiscard]] std::uint32_t character() const noexcept
    {
        return static_cast<std::uint32_t>(bits_);
    }

    void setCharacter(std::uint32_t value) noexcept
    {
        bits_ = value;
    }

    [[nodiscard]] bool boolean() const noexcept
    {
        return bits_ != 0;
    }

    void setBoolean(bool value) noexcept
    {
        bits_ = value ? 1U : 0U;
    }

    [[nodiscard]] void* referenceOwner() const noexcept
    {
        return referenceOwner_;
    }

    void setReferenceOwner(void* owner) noexcept
    {
        referenceOwner_ = owner;
    }

private:
    union
    {
        std::uint64_t bits_ = 0;
        void* referenceOwner_;
    };
};

static_assert(sizeof(VmScalarPayload) == sizeof(std::uint64_t));
static_assert(std::is_trivially_copyable_v<VmScalarPayload>);
static_assert(std::is_nothrow_copy_assignable_v<VmScalarPayload>);
static_assert(std::is_nothrow_move_constructible_v<VmScalarPayload>);

} // namespace litrity::detail
