#pragma once

#include "Compiler/Project.h"
#include "Compiler/PublicInterface.h"
#include "Cpp/CppEmitter.h"

#include <cstdint>

namespace litrity
{
class DiagnosticSink;
enum class CompileFailureKind : std::uint8_t;
CompileFailureKind reportCppEmissionError(DiagnosticSink& diagnostics, const CppEmissionError& failure);

// Returns only a complete, verified source directory. Existing output is never
// overwritten. Filesystem failures and unsupported language slices are explicit.
// A supplied interface belongs to this exact unmodified source compilation.
[[nodiscard]] std::expected<std::filesystem::path, CppEmissionError>
writeCppSourceBundle(const TypedProgram& program,
                     const ProjectManifest& project,
                     const PublicInterface* compiledInterface = nullptr,
                     std::span<const CppNativeIntegerLeaf> nativeIntegerLeaves = {}) noexcept;
}
