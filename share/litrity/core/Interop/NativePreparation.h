#pragma once

#include "Interop/PreparedNativeHeader.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace litrity::interop
{
// Owned declaration facts from an external compiler's AST. Actual ABI sizes
// and alignments are established by the generated, externally compiled probe.
struct NativePreparationFunction
{
    std::string name;
    std::string type;
    std::string result;
    std::vector<std::string> parameters;
    NativeLanguageLinkage linkage = NativeLanguageLinkage::Cpp;
    std::uint32_t line = 0;
    bool nothrow = false;
};

struct NativePreparationDiagnostic
{
    std::string name;
    std::string type;
    std::string detail;
    std::uint32_t line = 0;
    std::int32_t byteOffset = -1;
};

struct NativePreparationDeclarations
{
    std::vector<NativePreparationFunction> functions;
    std::vector<NativePreparationDiagnostic> unsupported;
    std::vector<NativePreparationDiagnostic> nonCallable;
};

// Inputs are borrowed only for emitNativeProviders. No frontend objects,
// executable addresses, subprocess handles or installed-tool state are retained.
struct NativePreparedInput
{
    const NativeHeaderConfiguration& configuration;
    const std::filesystem::path& originalHeaderPath;
    const PreparedNativeHeader& prepared;
    std::string_view projectName = {};
    std::span<const std::string> compilerArguments = {};
};

struct NativeProviderSource
{
    std::string source;
    std::vector<std::string> deduplicatedDeclarations;
    std::uint32_t callableCount = 0;
};

struct NativeProviderSources
{
    std::vector<NativeProviderSource> headers;
    std::string table;
};

// Accepts Clang JSON AST data, not C++ source. Only direct declarations of the
// selected header are imported. Supplying the inspection wrapper path also
// permits includedFrom provenance when Clang elides a repeated file location.
[[nodiscard]] std::expected<NativePreparationDeclarations, NativeHeaderError>
inspectNativeAst(std::string_view json,
                 const std::filesystem::path& originalHeaderPath,
                 const std::filesystem::path& inspectionPath = {}) noexcept;

// The probe takes only its output-metadata path as argv. Scalar-reference
// contracts follow the actual typed declarations, without external sidecars.
// Its source includes the original header first and never invokes a selected
// function explicitly. Header-defined initialization remains external behavior.
[[nodiscard]] std::expected<std::string, NativeHeaderError>
emitNativeProbe(const NativeHeaderConfiguration& configuration,
                const std::filesystem::path& originalHeaderPath,
                std::string_view target,
                std::span<const NativePreparationFunction> functions) noexcept;

// Validates prepared artifacts/contracts independently before emitting typed
// adapters. Identical shared-provider declarations are deduplicated; conflicting
// declarations, policies, threading or preprocessing environments are rejected.
[[nodiscard]] std::expected<NativeProviderSources, NativeHeaderError>
emitNativeProviders(std::string_view project, std::span<const NativePreparedInput> inputs) noexcept;
}
