#pragma once

#include "Runtime/LibraryType.h"
#include "Runtime/StandardLibrary/FileStream.h"
#include "Runtime/StandardLibrary/Input.h"
#include "Runtime/StandardLibrary/Json.h"
#include "Runtime/StandardLibrary/Random.h"
#include "Runtime/StandardLibrary/Regex.h"
#include "Runtime/StandardLibrary/TimeZoneValue.h"

#include <memory>
#include <memory_resource>
#include <stdexcept>
#include <utility>

namespace litrity::detail
{
// Only the VM owns this discriminator. Separate allocations keep immutable
// JSON/regex handles small instead of embedding an RNG-sized variant in each.
class VmClosedLibraryValue
{
public:
    virtual ~VmClosedLibraryValue() = default;

    [[nodiscard]] runtime::LibraryStructKind kind() const noexcept
    {
        return kind_;
    }

    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept
    {
        return memory_;
    }

protected:
    VmClosedLibraryValue(runtime::LibraryStructKind kind, std::pmr::memory_resource* memory) noexcept
        : kind_(kind)
        , memory_(memory)
    {
    }

private:
    runtime::LibraryStructKind kind_;
    std::pmr::memory_resource* memory_;
};

class VmRandomState final : public VmClosedLibraryValue
{
public:
    VmRandomState(std::pmr::memory_resource* memory, std::uint64_t seed) noexcept
        : VmClosedLibraryValue(runtime::LibraryStructKind::RandomState, memory)
        , value_(seed)
    {
    }

    VmRandomState(std::pmr::memory_resource* memory, const runtime::stdlib::RandomState& source) noexcept
        : VmClosedLibraryValue(runtime::LibraryStructKind::RandomState, memory)
        , value_(source)
    {
    }

    [[nodiscard]] runtime::stdlib::RandomState& value() noexcept
    {
        return value_;
    }

    [[nodiscard]] const runtime::stdlib::RandomState& value() const noexcept
    {
        return value_;
    }

private:
    runtime::stdlib::RandomState value_;
};

class VmRegexPattern final : public VmClosedLibraryValue
{
public:
    VmRegexPattern(std::pmr::memory_resource* memory, runtime::stdlib::Pattern value) noexcept
        : VmClosedLibraryValue(runtime::LibraryStructKind::RegexPattern, memory)
        , value_(std::move(value))
    {
    }

    [[nodiscard]] const runtime::stdlib::Pattern& value() const noexcept
    {
        return value_;
    }

private:
    runtime::stdlib::Pattern value_;
};

class VmJsonValue final : public VmClosedLibraryValue
{
public:
    VmJsonValue(std::pmr::memory_resource* memory, runtime::stdlib::JsonValue value) noexcept
        : VmClosedLibraryValue(runtime::LibraryStructKind::JsonValue, memory)
        , value_(std::move(value))
    {
    }

    [[nodiscard]] const runtime::stdlib::JsonValue& value() const noexcept
    {
        return value_;
    }

private:
    runtime::stdlib::JsonValue value_;
};

using VmClosedLibrary = std::shared_ptr<VmClosedLibraryValue>;

class VmTimeZoneValue final : public VmClosedLibraryValue
{
public:
    VmTimeZoneValue(std::pmr::memory_resource* memory, runtime::stdlib::TimeZone value) noexcept
        : VmClosedLibraryValue(runtime::LibraryStructKind::TimeZone, memory)
        , value_(value)
    {
    }

    [[nodiscard]] const runtime::stdlib::TimeZone& value() const noexcept
    {
        return value_;
    }

private:
    runtime::stdlib::TimeZone value_;
};

[[nodiscard]] inline VmClosedLibrary makeTimeZone(std::pmr::memory_resource* memory, runtime::stdlib::TimeZone value)
{
    return std::allocate_shared<VmTimeZoneValue>(
        std::pmr::polymorphic_allocator<VmTimeZoneValue>(memory), memory, value);
}

[[nodiscard]] inline const runtime::stdlib::TimeZone& readTimeZone(const VmClosedLibrary& source)
{
    if (!source || source->kind() != runtime::LibraryStructKind::TimeZone)
    {
        throw std::logic_error("invalid closed time zone value");
    }
    return static_cast<const VmTimeZoneValue&>(*source).value();
}

class VmFileStream final : public VmClosedLibraryValue
{
public:
    VmFileStream(std::pmr::memory_resource* memory, runtime::stdlib::FileStream value) noexcept
        : VmClosedLibraryValue(runtime::LibraryStructKind::FileStream, memory)
        , value_(std::move(value))
    {
    }

    [[nodiscard]] runtime::stdlib::FileStream& value() noexcept
    {
        return value_;
    }

    [[nodiscard]] const runtime::stdlib::FileStream& value() const noexcept
    {
        return value_;
    }

private:
    runtime::stdlib::FileStream value_;
};

[[nodiscard]] inline VmClosedLibrary makeFileStream(std::pmr::memory_resource* memory,
                                                    runtime::stdlib::FileStream value)
{
    return std::allocate_shared<VmFileStream>(
        std::pmr::polymorphic_allocator<VmFileStream>(memory), memory, std::move(value));
}

[[nodiscard]] inline const runtime::stdlib::FileStream& readFileStream(const VmClosedLibrary& source)
{
    if (!source || source->kind() != runtime::LibraryStructKind::FileStream)
    {
        throw std::logic_error("invalid closed file stream value");
    }
    return static_cast<const VmFileStream&>(*source).value();
}

[[nodiscard]] inline runtime::stdlib::FileStream& writableFileStream(VmClosedLibrary& source,
                                                                     std::pmr::memory_resource* memory)
{
    const auto& value = readFileStream(source);
    if (source.use_count() != 1 || source->resource() != memory)
    {
        source = makeFileStream(memory, value);
    }
    return static_cast<VmFileStream&>(*source).value();
}

[[nodiscard]] inline VmClosedLibrary makeRandomState(std::pmr::memory_resource* memory, std::uint64_t seed)
{
    return std::allocate_shared<VmRandomState>(std::pmr::polymorphic_allocator<VmRandomState>(memory), memory, seed);
}

class VmInput final : public VmClosedLibraryValue
{
public:
    VmInput(std::pmr::memory_resource* memory, runtime::stdlib::Input value) noexcept
        : VmClosedLibraryValue(runtime::LibraryStructKind::IoInput, memory)
        , value_(std::move(value))
    {
    }

    [[nodiscard]] runtime::stdlib::Input& value() noexcept
    {
        return value_;
    }

    [[nodiscard]] const runtime::stdlib::Input& value() const noexcept
    {
        return value_;
    }

private:
    runtime::stdlib::Input value_;
};

[[nodiscard]] inline VmClosedLibrary makeInput(std::pmr::memory_resource* memory, runtime::stdlib::Input value)
{
    return std::allocate_shared<VmInput>(std::pmr::polymorphic_allocator<VmInput>(memory), memory, std::move(value));
}

[[nodiscard]] inline const runtime::stdlib::Input& readInput(const VmClosedLibrary& source)
{
    if (!source || source->kind() != runtime::LibraryStructKind::IoInput)
    {
        throw std::logic_error("invalid closed input value");
    }
    return static_cast<const VmInput&>(*source).value();
}

[[nodiscard]] inline runtime::stdlib::Input& writableInput(VmClosedLibrary& source, std::pmr::memory_resource* memory)
{
    const auto& value = readInput(source);
    if (source.use_count() != 1 || source->resource() != memory)
    {
        source = makeInput(memory, value.resource() && value.resource() != memory ? value.cloneTo(memory) : value);
    }
    return static_cast<VmInput&>(*source).value();
}

[[nodiscard]] inline VmClosedLibrary makeRegexPattern(std::pmr::memory_resource* memory, runtime::stdlib::Pattern value)
{
    return std::allocate_shared<VmRegexPattern>(
        std::pmr::polymorphic_allocator<VmRegexPattern>(memory), memory, std::move(value));
}

[[nodiscard]] inline VmClosedLibrary makeJsonValue(std::pmr::memory_resource* memory, runtime::stdlib::JsonValue value)
{
    return std::allocate_shared<VmJsonValue>(
        std::pmr::polymorphic_allocator<VmJsonValue>(memory), memory, std::move(value));
}

[[nodiscard]] inline const runtime::stdlib::RandomState& readRandom(const VmClosedLibrary& source)
{
    if (!source || source->kind() != runtime::LibraryStructKind::RandomState)
    {
        throw std::logic_error("invalid closed random value");
    }
    return static_cast<const VmRandomState&>(*source).value();
}

[[nodiscard]] inline runtime::stdlib::RandomState& writableRandom(VmClosedLibrary& source,
                                                                  std::pmr::memory_resource* memory)
{
    const auto& value = readRandom(source);
    if (source.use_count() != 1 || source->resource() != memory)
    {
        source =
            std::allocate_shared<VmRandomState>(std::pmr::polymorphic_allocator<VmRandomState>(memory), memory, value);
    }
    return static_cast<VmRandomState&>(*source).value();
}

[[nodiscard]] inline const runtime::stdlib::Pattern& readPattern(const VmClosedLibrary& source)
{
    if (!source || source->kind() != runtime::LibraryStructKind::RegexPattern)
    {
        throw std::logic_error("invalid closed regex value");
    }
    return static_cast<const VmRegexPattern&>(*source).value();
}

[[nodiscard]] inline const runtime::stdlib::JsonValue& readJson(const VmClosedLibrary& source)
{
    if (!source || source->kind() != runtime::LibraryStructKind::JsonValue)
    {
        throw std::logic_error("invalid closed JSON value");
    }
    return static_cast<const VmJsonValue&>(*source).value();
}

[[nodiscard]] inline std::size_t closedSnapshotSize(const VmClosedLibrary& source)
{
    if (!source)
    {
        throw std::logic_error("empty closed library value");
    }
    switch (source->kind())
    {
    case runtime::LibraryStructKind::RandomState:
    case runtime::LibraryStructKind::FileStream:
    case runtime::LibraryStructKind::TimeZone:
        return 0;
    case runtime::LibraryStructKind::RegexPattern:
        return readPattern(source).snapshotSize();
    case runtime::LibraryStructKind::IoInput:
        return readInput(source).snapshotSize();
    case runtime::LibraryStructKind::JsonValue:
        return readJson(source).snapshotSize();
    default:
        throw std::logic_error("invalid closed library value kind");
    }
}

template <class Checkpoint = runtime::stdlib::UnmeteredWork>
[[nodiscard]] VmClosedLibrary
cloneClosedLibrary(const VmClosedLibrary& source, std::pmr::memory_resource* memory, Checkpoint checkpoint = {})
{
    if (!source)
    {
        throw std::logic_error("empty closed library value");
    }
    switch (source->kind())
    {
    case runtime::LibraryStructKind::FileStream:
        return makeFileStream(memory, readFileStream(source));
    case runtime::LibraryStructKind::TimeZone:
        return makeTimeZone(memory, readTimeZone(source));
    case runtime::LibraryStructKind::IoInput:
        return makeInput(memory, readInput(source).cloneTo(memory, checkpoint));
    case runtime::LibraryStructKind::RandomState:
        return std::allocate_shared<VmRandomState>(
            std::pmr::polymorphic_allocator<VmRandomState>(memory), memory, readRandom(source));
    case runtime::LibraryStructKind::RegexPattern:
        return makeRegexPattern(memory, readPattern(source).cloneTo(memory, checkpoint));
    case runtime::LibraryStructKind::JsonValue:
        return makeJsonValue(memory, readJson(source).cloneTo(memory, checkpoint));
    default:
        throw std::logic_error("invalid closed library value kind");
    }
}
}
