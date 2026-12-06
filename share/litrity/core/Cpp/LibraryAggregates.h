#pragma once

#include "Cpp/LibraryNominals.h"

#include <unordered_map>

namespace litrity::cpp_detail
{

// The selected graph is collected once. Stable indices address a contiguous
// catalog; the generated runtime walks final storage without native recursion.
class LibraryAggregates
{
public:
    explicit LibraryAggregates(std::pmr::memory_resource* memory);

    [[nodiscard]] LibraryType select(const TypedProgram& program, LibraryNominals& nominals, IrTypeMetadata type);
    [[nodiscard]] bool
    requireGraph(const TypedProgram& program, LibraryNominals& nominals, IrTypeMetadata type, bool mutableRoot = true);
    [[nodiscard]] std::size_t graphType(IrTypeMetadata type) const;
    [[nodiscard]] std::string_view viewType(IrTypeMetadata type) const;

    [[nodiscard]] std::span<const std::size_t> graphOrder() const noexcept
    {
        return order_;
    }

    [[nodiscard]] IrTypeMetadata graphMetadata(std::size_t id) const
    {
        return entries_.at(id).metadata;
    }

    [[nodiscard]] std::span<const std::string_view> fieldNames(std::size_t id) const
    {
        return entries_.at(id).members;
    }

    void finalize(const TypedProgram& program, const PublicInterface& interface, const LibraryNominals& nominals);
    [[nodiscard]] LibraryType
    type(const TypedProgram& program, const LibraryNominals& nominals, IrTypeMetadata type) const noexcept;
    [[nodiscard]] bool empty() const noexcept;

    void setPrivateNamespace(std::string_view name) noexcept
    {
        privateNamespace_ = name;
    }

    void emitHeader(const TypedProgram& program,
                    std::pmr::string& header,
                    const std::pmr::string& source,
                    std::pmr::vector<LibraryPublicHeader>& publicHeaders,
                    std::size_t& additionalBytes) const;
    void emitDefinitions(const TypedProgram& program, std::pmr::string& header, std::pmr::string& source) const;
    void privateType(LibraryText& text, const TypedProgram& program, IrTypeMetadata type) const;

private:
    struct Entry
    {
        Entry(IrTypeMetadata metadata, std::pmr::memory_resource* memory);
        IrTypeMetadata metadata;
        const PublicNominalType* identity = nullptr;
        std::pmr::string name;
        std::pmr::string viewName;
        std::pmr::string headerPath;
        std::pmr::string canonical;
        std::pmr::string contract;
        std::pmr::vector<std::string_view> members;
        std::size_t depth = 1;
        bool complete = false;
        bool owner = false;
        bool mutableRoot = false;
        bool indirectMutable = false;
        std::pmr::string ownerName;
    };

    [[nodiscard]] static std::uint64_t key(IrTypeMetadata type) noexcept;
    [[nodiscard]] std::size_t index(IrTypeMetadata type) const;
    [[nodiscard]] bool collect(const TypedProgram& program, LibraryNominals& nominals, IrTypeMetadata type);
    void emitGraph(const TypedProgram& program, LibraryText& source) const;
    void emitCloneStep(const TypedProgram& program, LibraryText& source, std::size_t id) const;
    void emitFactories(LibraryText& source) const;
    void emitPublication(const TypedProgram& program, LibraryText& source) const;
    void emitStep(const TypedProgram& program, LibraryText& source, std::size_t id, bool importing) const;

    std::pmr::vector<Entry> entries_;
    std::pmr::vector<std::size_t> order_;
    std::pmr::unordered_map<std::uint64_t, std::size_t> indices_;
    bool publication_ = false;
    bool borrowing_ = false;
    std::string_view privateNamespace_ = "litrity::generated::unit0";
};

}
