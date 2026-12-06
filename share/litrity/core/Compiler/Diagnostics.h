#pragma once

#include "Compiler/SourceManager.h"
#include "Diagnostics/DiagnosticRegistry.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace litrity
{

enum class DiagnosticSeverity : std::uint8_t
{
    Error,
    Warning,
    Note,
    Help,
};

enum class DiagnosticRelatedKind : std::uint8_t
{
    Note,
    Help,
};

struct DiagnosticLabel
{
    DiagnosticRelatedKind kind = DiagnosticRelatedKind::Note;
    SourceRange range;
    std::string message;
};

struct Diagnostic
{
    DiagnosticCode code = DiagnosticCode::None;
    // severity is the original public severity. effectiveSeverity records
    // policy such as warnings-as-errors without destroying that identity.
    DiagnosticSeverity severity = DiagnosticSeverity::Error;
    DiagnosticSeverity effectiveSeverity = DiagnosticSeverity::Error;
    bool promoted = false;
    SourceRange range;
    std::string message;
    std::vector<DiagnosticLabel> related;
    std::uint64_t emissionSequence = 0;
};

class DiagnosticSink
{
public:
    explicit DiagnosticSink(bool warningsAsErrors = false) noexcept
        : warningsAsErrors_(warningsAsErrors)
    {
    }

    void report(Diagnostic diagnostic);
    void append(DiagnosticSink&& source);
    [[nodiscard]] std::vector<Diagnostic> takeDiagnostics() && noexcept;
    void error(DiagnosticCode code, SourceRange range, std::string message);
    void warning(DiagnosticCode code, SourceRange range, std::string message);
    void note(DiagnosticCode code, SourceRange range, std::string message);
    void help(DiagnosticCode code, SourceRange range, std::string message);

    [[nodiscard]] bool hasErrors() const noexcept;
    // Primary counts retain original severity. effectiveErrorCount includes
    // warnings promoted by policy and controls compilation success.
    [[nodiscard]] std::size_t errorCount() const noexcept;
    [[nodiscard]] std::size_t warningCount() const noexcept;
    [[nodiscard]] std::size_t promotedWarningCount() const noexcept;
    [[nodiscard]] std::size_t effectiveErrorCount() const noexcept;
    [[nodiscard]] std::size_t unassignedCount() const noexcept;
    [[nodiscard]] const std::vector<Diagnostic>& diagnostics() const noexcept;
    [[nodiscard]] bool warningsAsErrors() const noexcept;
    void setWarningsAsErrors(bool enabled) noexcept;

    void enableModuleOrder() noexcept;
    void completeModule(SourceId source);
    [[nodiscard]] const std::vector<SourceId>& moduleOrder() const noexcept;

    void clear() noexcept;

private:
    std::vector<Diagnostic> diagnostics_;
    std::size_t errorCount_ = 0;
    std::size_t warningCount_ = 0;
    std::size_t promotedWarningCount_ = 0;
    std::size_t unassignedCount_ = 0;
    bool warningsAsErrors_ = false;
    bool collectModuleOrder_ = false;
    std::vector<SourceId> moduleOrder_;
};

[[nodiscard]] std::string_view diagnosticSeverityName(DiagnosticSeverity severity) noexcept;
[[nodiscard]] std::string_view diagnosticRelatedKindName(DiagnosticRelatedKind kind) noexcept;

} // namespace litrity
