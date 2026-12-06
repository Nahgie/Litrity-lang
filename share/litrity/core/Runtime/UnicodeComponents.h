#pragma once

#include "Runtime/UnicodeComponent.h"

#include <array>
#include <expected>
#include <memory_resource>
#include <string>
#include <string_view>

namespace litrity::unicode
{
enum class ComponentError : std::uint8_t
{
    InvalidInput,
    OutOfMemory,
    InputTooLarge,
    InternalFailure,
    Unavailable,
    VersionMismatch,
    Bounds,
    Overflow,
};

struct ComponentResult
{
    explicit ComponentResult(std::pmr::memory_resource* resource)
        : text(resource)
    {
    }

    std::pmr::string text;
    std::uint64_t scalar = 0;
    std::uint64_t secondary = 0;
};

// Context-owned lazy static engines. No image handles, external loaders or paths.
class Components
{
public:
    explicit Components(std::pmr::memory_resource* resource) noexcept;
    Components(const Components&) = delete;
    Components& operator=(const Components&) = delete;
    [[nodiscard]] std::expected<ComponentResult, ComponentError> invoke(component::Operation operation,
                                                                        std::string_view input,
                                                                        std::uint64_t argument = 0,
                                                                        std::uint64_t count = 0,
                                                                        std::string_view pattern = {}) noexcept;
    [[nodiscard]] bool isLoaded(component::Kind kind) const noexcept;

private:
    std::expected<const component::Api*, ComponentError> load(component::Kind kind);

    std::array<const component::Api*, static_cast<std::size_t>(component::Kind::Count)> loaded_{};
    std::pmr::memory_resource* resource_;
    bool active_ = false;
    bool poisoned_ = false;
};
}
