#pragma once

#include "Cpp/LibraryAggregates.h"

#include <map>

namespace litrity::cpp_detail
{
// The C translation unit owns typed C++ objects behind opaque C handles.
// Only the POD input/snapshot projections cross the C language boundary.
class LibraryCAbiShapes
{
public:
    LibraryCAbiShapes(std::string_view prefix,
                      std::string_view cppNamespace,
                      const LibraryAggregates& aggregates,
                      const LibraryNominals& nominals,
                      const PublicInterface& interface,
                      std::pmr::memory_resource* memory);

    void collect(const TypedProgram& program, IrTypeMetadata metadata, const LibraryType& type, bool mutableInput);
    [[nodiscard]] bool contains(const LibraryType& type) const noexcept;
    [[nodiscard]] std::pmr::string name(const LibraryType& type) const;
    void emit(LibraryText& header, LibraryText& source) const;

private:
    struct Root
    {
        IrTypeMetadata metadata;
        LibraryType type;
    };

    const std::string_view prefix_;
    const LibraryAggregates& aggregates_;
    const LibraryNominals& nominals_;
    const TypedProgram* program_ = nullptr;
    std::pmr::map<std::string_view, Root> roots_;

    [[nodiscard]] std::pmr::string viewName(IrTypeMetadata type) const;
    void emitView(std::size_t id, LibraryText& header) const;
    void emitStep(std::size_t id, bool importing, LibraryText& source) const;
    void emitRoot(const Root& root, LibraryText& header, LibraryText& source) const;
    void emitEnumeration(const Root& root, LibraryText& header, LibraryText& source) const;
    void emitConstants(IrTypeMetadata metadata, LibraryText& header) const;
};
}
