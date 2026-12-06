#pragma once

#include <array>
#include <cstddef>
#include <memory_resource>
#include <optional>
#include <stdexcept>
#include <unordered_map>

namespace litrity::runtime
{
// Predict final releases without changing owners. Call once per planned drop;
// only a final container drop exposes its children. Owner identities and their
// reference counts must remain stable until commit under the enclosing borrow.
// Independent RC owners must have distinct identities, including coallocations.
class ValueReleasePlan
{
public:
    explicit ValueReleasePlan(std::pmr::memory_resource* memory) noexcept
        : memory_(memory)
    {
    }

    ValueReleasePlan(const ValueReleasePlan&) = delete;
    ValueReleasePlan& operator=(const ValueReleasePlan&) = delete;

    [[nodiscard]] bool releases(const void* identity, std::size_t references)
    {
        if (!identity || references == 0)
        {
            throw std::logic_error("invalid release-plan owner");
        }
        if (references == 1)
        {
            return true;
        }
        for (std::size_t index = 0; index < inlineSize_; ++index)
        {
            if (inline_[index].identity == identity)
            {
                return increment(inline_[index].drops, references);
            }
        }
        if (inlineSize_ < inline_.size())
        {
            inline_[inlineSize_++] = {identity, 1};
            return false;
        }
        // Broad shared graphs need identity lookup, not quadratic rescanning.
        // Allocation failure remains inside the caller's pre-commit boundary.
        if (!overflow_)
        {
            overflow_.emplace(memory_);
        }
        return increment((*overflow_)[identity], references);
    }

private:
    struct Count
    {
        const void* identity;
        std::size_t drops;
    };

    std::array<Count, 8> inline_;
    std::size_t inlineSize_ = 0;
    std::pmr::memory_resource* memory_;
    std::optional<std::pmr::unordered_map<const void*, std::size_t>> overflow_;

    [[nodiscard]] static bool increment(std::size_t& drops, std::size_t references)
    {
        if (drops >= references)
        {
            throw std::logic_error("release-plan owner count exceeded");
        }
        return ++drops == references;
    }
};
}
