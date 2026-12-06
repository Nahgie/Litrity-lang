#pragma once

#include "Diagnostics/DiagnosticCatalog.h"

#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace litrity::support
{

inline constexpr std::uint32_t kMaximumProgramResultBytes = 1024U * 1024U;
inline constexpr std::uint32_t kMaximumProgramCallerFrames = 65535;

struct ProgramInvocation
{
    std::vector<std::string> arguments;
    std::filesystem::path resultPath;
    bool quickened = false;
};

struct ProgramInvocationFrame
{
    std::string_view function;
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    std::uint32_t source = std::numeric_limits<std::uint32_t>::max();
};

struct ProgramInvocationFailure
{
    DiagnosticCode code = DiagnosticCode::InternalFailure;
    std::string_view message;
    std::string_view sourcePath;
    std::string_view function;
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    std::uint32_t source = std::numeric_limits<std::uint32_t>::max();
    std::optional<std::int32_t> foreignStatus;
    bool internal = false;
    std::span<const ProgramInvocationFrame> callers;
    bool traceIncomplete = false;
};

// Private executable-entry transport. Ordinary argv returns nullopt; the
// reserved marker requires one ASCII hex-encoded absolute UTF-8 request path.
// Malformed requests and I/O failures throw; entry boundaries contain them.
[[nodiscard]] std::optional<ProgramInvocation> readProgramInvocation(int argc, char* const argv[]);
[[nodiscard]] bool writeProgramReturn(const ProgramInvocation& invocation, std::int32_t value) noexcept;
[[nodiscard]] bool writeProgramFailure(const ProgramInvocation& invocation,
                                       const ProgramInvocationFailure& failure) noexcept;

} // namespace litrity::support
