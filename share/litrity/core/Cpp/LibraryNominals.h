#pragma once

#include "Cpp/LibraryTypes.h"
#include "Compiler/PublicInterface.h"

namespace litrity::cpp_detail
{

// Selected nominal names are constructed once, then remain immutable while
// signatures borrow their views. No table is allocated for scalar-only exports.
class LibraryNominals
{
public:
    explicit LibraryNominals(std::pmr::memory_resource* resource);

    [[nodiscard]] LibraryType select(const TypedProgram& program, IrTypeMetadata metadata)
    {
        const auto builtin = libraryType(program, metadata);
        return builtin.name.empty() ? selectNominal(program, metadata) : builtin;
    }

    void requireMutableArray(IrEnumId id);
    void finalize(const TypedProgram& program, const PublicInterface& interface);

    [[nodiscard]] LibraryType type(const TypedProgram& program, IrTypeMetadata metadata) const noexcept
    {
        const auto builtin = libraryType(program, metadata);
        return builtin.name.empty() ? nominal(program, metadata) : builtin;
    }

    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] bool hasArrays() const noexcept;
    [[nodiscard]] std::string_view memberNames(IrEnumId id) const;
    void emitHeader(const TypedProgram& program,
                    std::pmr::string& header,
                    const std::pmr::string& source,
                    std::pmr::vector<LibraryPublicHeader>& publicHeaders,
                    std::size_t& additionalBytes) const;
    void emitDefinitions(const TypedProgram& program, std::pmr::string& header, std::pmr::string& source) const;

private:
    [[nodiscard]] LibraryType selectNominal(const TypedProgram& program, IrTypeMetadata metadata);
    [[nodiscard]] LibraryType nominal(const TypedProgram& program, IrTypeMetadata metadata) const noexcept;

    struct Request
    {
        IrEnumId id;
        bool array;
        bool mutableArray = false;
    };

    struct Entry
    {
        explicit Entry(IrEnumId id, bool array, std::pmr::memory_resource* resource);
        IrEnumId id;
        bool array;
        bool mutableArray = false;
        const PublicNominalType* identity = nullptr;
        std::string_view memberNames;
        std::string_view name;
        std::pmr::string qualifiedName;
        std::pmr::string arrayName;
        std::pmr::string contract;
    };

    std::pmr::vector<Request> requests_;
    std::pmr::vector<Entry> entries_;
};

}
