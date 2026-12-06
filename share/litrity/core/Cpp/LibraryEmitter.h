#pragma once

#include "Cpp/CppEmitter.h"
#include "Cpp/LibraryTypes.h"
#include "Compiler/Project.h"
#include "Compiler/PublicInterface.h"

namespace litrity::cpp_detail
{

struct LibrarySources
{
    std::pmr::string source;
    std::pmr::string header;
    std::pmr::string namespaceName;
    std::pmr::string cHeaderName;
    std::pmr::string cHeader;
    std::pmr::string cSource;
    std::pmr::string cObjectHeader;
    CppNativeSources nativeAdapter;
    CppProgramSources program;
    std::pmr::vector<LibraryPublicHeader> publicHeaders;
};

// Exact explicit selection; source and header either succeed together or neither
// is published. Source names, generated engine layout and STL remain private.
// An optional interface must come from this exact, unmodified program's source
// compilation. It is private phase-owned metadata, never untrusted artifact input.
[[nodiscard]] std::expected<LibrarySources, CppEmissionError>
emitCppLibrary(const TypedProgram& program,
               const ProjectManifest& project,
               std::pmr::memory_resource* resource = std::pmr::get_default_resource(),
               const PublicInterface* compiledInterface = nullptr,
               std::span<const CppNativeIntegerLeaf> nativeIntegerLeaves = {}) noexcept;

}
