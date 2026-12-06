#pragma once

#include <cstdint>
#include "Runtime/PhysicalSize.h"
#include "Compiler/TypedIR.h"

#include <stdexcept>
#include <cstddef>
#include <limits>

namespace litrity::cpp_detail
{

struct LibraryPublicHeader
{
    explicit LibraryPublicHeader(std::pmr::memory_resource* resource)
        : path(resource)
        , content(resource)
    {
    }

    std::pmr::string path;
    std::pmr::string content;
};

[[nodiscard]] std::pmr::string libraryPublicHeaderPath(std::string_view identity, std::pmr::memory_resource* resource);

// Both public files share one output budget. Write directly into final storage;
// even long nominal names must not first create an unbounded temporary fragment.
class LibraryText
{
public:
    LibraryText(std::pmr::string& output, const std::pmr::string& other, std::size_t additionalBytes = 0) noexcept
        : output_(output)
        , other_(other)
        , additionalBytes_(additionalBytes)
    {
    }

    LibraryText& append(std::string_view text)
    {
        constexpr std::size_t kMaximumBytes =
            ::litrity::runtime::physicalSizeLimit(std::uint64_t{64} * std::uint64_t{1024} * 1024U);
        if (additionalBytes_ > kMaximumBytes || output_.size() > kMaximumBytes - additionalBytes_ ||
            other_.size() > kMaximumBytes - additionalBytes_ - output_.size() ||
            text.size() > kMaximumBytes - additionalBytes_ - output_.size() - other_.size())
        {
            throw std::length_error("C++ public output exceeds its byte limit");
        }
        output_.append(text);
        return *this;
    }

    void operator+=(char value)
    {
        append(std::string_view(&value, 1));
    }

private:
    std::pmr::string& output_;
    const std::pmr::string& other_;
    std::size_t additionalBytes_;
};

struct LibraryType
{
    std::string_view name;
    std::string_view elementName;
    ValueType element = ValueType::Invalid;
    std::uint32_t bit = 0;
    bool array = false;
    IrEnumId enumeration = kInvalidIrEnumId;
    std::size_t aggregate = std::numeric_limits<std::size_t>::max();
    std::string_view viewName;

    [[nodiscard]] bool managed() const noexcept
    {
        return bit != 0 || array || aggregate != std::numeric_limits<std::size_t>::max();
    }
};

[[nodiscard]] LibraryType libraryType(const TypedProgram& program, IrTypeMetadata type) noexcept;
void emitLibraryValueTypes(std::pmr::string& header,
                           std::pmr::string& source,
                           std::uint32_t selected,
                           std::uint32_t mutableValues = 0,
                           bool sharedText = false);
void emitLibraryArrayType(std::pmr::string& header,
                          std::pmr::string& source,
                          const LibraryType& type,
                          bool mutableValue = false);

}
