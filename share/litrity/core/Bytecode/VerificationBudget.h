#pragma once

#include "Bytecode/BytecodeVerifier.h"

#include <limits>
#include <utility>

namespace litrity::detail
{
using VerificationResult = std::expected<void, BytecodeVerificationError>;

inline VerificationResult fail(SourceRange range,
                               std::string message,
                               BytecodeVerificationErrorKind kind = BytecodeVerificationErrorKind::InvalidBytecode)
{
    return std::unexpected(BytecodeVerificationError{
        .range = range,
        .message = std::move(message),
        .kind = kind,
    });
}

inline VerificationResult resourceLimit(SourceRange range, std::string message)
{
    return fail(range, std::move(message), BytecodeVerificationErrorKind::ResourceLimitExceeded);
}

class VerificationBudget
{
public:
    explicit VerificationBudget(BytecodeVerifierLimits limits) noexcept
        : remainingWork_(limits.maximumWorkUnits)
        , maximumScratchBytes_(limits.maximumScratchBytes)
        , resource_(limits.memoryResource)
    {
    }

    [[nodiscard]] bool consume(std::uint64_t units) noexcept
    {
        if (units > remainingWork_)
        {
            return false;
        }
        remainingWork_ -= units;
        return true;
    }

    [[nodiscard]] bool permitsScratch(std::uint64_t bytes) const noexcept
    {
        return bytes <= maximumScratchBytes_;
    }

    [[nodiscard]] std::uint64_t maximumScratchBytes() const noexcept
    {
        return maximumScratchBytes_;
    }

    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept
    {
        return resource_;
    }

    [[nodiscard]] std::uint64_t remainingWork() const noexcept
    {
        return remainingWork_;
    }

private:
    std::uint64_t remainingWork_ = 0;
    std::uint64_t maximumScratchBytes_ = 0;
    std::pmr::memory_resource* resource_;
};

inline VerificationResult consumeWork(VerificationBudget& budget, std::uint64_t units, SourceRange range = {})
{
    if (budget.consume(units))
    {
        return {};
    }
    return resourceLimit(range, "bytecode verification work limit exceeded");
}

inline VerificationResult requireScratch(const VerificationBudget& budget, std::uint64_t bytes, SourceRange range = {})
{
    if (budget.permitsScratch(bytes))
    {
        return {};
    }
    return resourceLimit(range, "bytecode verification scratch-memory limit exceeded");
}

inline bool checkedAdd(std::uint64_t& value, std::uint64_t addend) noexcept
{
    if (addend > std::numeric_limits<std::uint64_t>::max() - value)
    {
        return false;
    }
    value += addend;
    return true;
}

inline bool checkedMultiply(std::uint64_t left, std::uint64_t right, std::uint64_t& result) noexcept
{
    if (left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left)
    {
        return false;
    }
    result = left * right;
    return true;
}

template <typename T> bool addStorage(std::uint64_t count, std::uint64_t& bytes) noexcept
{
    std::uint64_t storage = 0;
    return checkedMultiply(count, sizeof(T), storage) && checkedAdd(bytes, storage);
}

inline bool rangeFits(std::uint32_t offset, std::uint32_t count, std::size_t size) noexcept
{
    return static_cast<std::uint64_t>(offset) + count <= size;
}

} // namespace litrity::detail
