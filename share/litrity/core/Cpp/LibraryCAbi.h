#pragma once

#include "Cpp/CppExports.h"
#include "Cpp/LibraryAggregates.h"
#include "Cpp/LibraryEmitter.h"

namespace litrity::cpp_detail
{
// Called inside the generated library namespace. Colocated C definitions use global scope.
void emitLibraryCAbi(LibrarySources& result,
                     const TypedProgram& program,
                     const ProjectManifest& project,
                     const PublicInterface& interface,
                     std::span<const SelectedCppExport> selection,
                     const LibraryNominals& nominals,
                     const LibraryAggregates& aggregates,
                     std::size_t implementationBytes,
                     std::string_view engineNamespace);
}
