#include "Compiler/Diagnostics.h"

#include <limits>
#include <stdexcept>
#include <utility>

namespace litrity
{

void DiagnosticSink::report(Diagnostic diagnostic)
{
    diagnostic.promoted = diagnostic.severity == DiagnosticSeverity::Warning && warningsAsErrors_;
    diagnostic.effectiveSeverity = diagnostic.promoted ? DiagnosticSeverity::Error : diagnostic.severity;
    if constexpr (sizeof(std::size_t) > sizeof(std::uint64_t))
    {
        if (diagnostics_.size() > static_cast<std::size_t>(std::numeric_limits<std::uint64_t>::max()))
        {
            throw std::length_error("diagnostic emission sequence is exhausted");
        }
    }
    diagnostic.emissionSequence = static_cast<std::uint64_t>(diagnostics_.size());

    diagnostics_.push_back(std::move(diagnostic));
    const Diagnostic& stored = diagnostics_.back();
    if (stored.severity == DiagnosticSeverity::Error)
    {
        ++errorCount_;
    }
    if (stored.severity == DiagnosticSeverity::Warning)
    {
        ++warningCount_;
    }
    if (stored.promoted)
    {
        ++promotedWarningCount_;
    }
    if (stored.code == DiagnosticCode::None)
    {
        ++unassignedCount_;
    }
}

std::vector<Diagnostic> DiagnosticSink::takeDiagnostics() && noexcept
{
    auto result = std::move(diagnostics_);
    clear();
    return result;
}

void DiagnosticSink::append(DiagnosticSink&& source)
{
    if (this != &source)
    {
        for (auto& diagnostic : std::move(source).takeDiagnostics())
        {
            report(std::move(diagnostic));
        }
    }
}

void DiagnosticSink::error(DiagnosticCode code, SourceRange range, std::string message)
{
    report(Diagnostic{
        .code = code,
        .severity = DiagnosticSeverity::Error,
        .range = range,
        .message = std::move(message),
    });
}

void DiagnosticSink::warning(DiagnosticCode code, SourceRange range, std::string message)
{
    report(Diagnostic{
        .code = code,
        .severity = DiagnosticSeverity::Warning,
        .range = range,
        .message = std::move(message),
    });
}

void DiagnosticSink::note(DiagnosticCode code, SourceRange range, std::string message)
{
    report(Diagnostic{
        .code = code,
        .severity = DiagnosticSeverity::Note,
        .range = range,
        .message = std::move(message),
    });
}

void DiagnosticSink::help(DiagnosticCode code, SourceRange range, std::string message)
{
    report(Diagnostic{
        .code = code,
        .severity = DiagnosticSeverity::Help,
        .range = range,
        .message = std::move(message),
    });
}

bool DiagnosticSink::hasErrors() const noexcept
{
    return effectiveErrorCount() != 0;
}

std::size_t DiagnosticSink::errorCount() const noexcept
{
    return errorCount_;
}

std::size_t DiagnosticSink::warningCount() const noexcept
{
    return warningCount_;
}

std::size_t DiagnosticSink::promotedWarningCount() const noexcept
{
    return promotedWarningCount_;
}

std::size_t DiagnosticSink::effectiveErrorCount() const noexcept
{
    return errorCount_ + promotedWarningCount_;
}

std::size_t DiagnosticSink::unassignedCount() const noexcept
{
    return unassignedCount_;
}

const std::vector<Diagnostic>& DiagnosticSink::diagnostics() const noexcept
{
    return diagnostics_;
}

bool DiagnosticSink::warningsAsErrors() const noexcept
{
    return warningsAsErrors_;
}

void DiagnosticSink::setWarningsAsErrors(bool enabled) noexcept
{
    warningsAsErrors_ = enabled;
}

void DiagnosticSink::enableModuleOrder() noexcept
{
    collectModuleOrder_ = true;
}

void DiagnosticSink::completeModule(SourceId source)
{
    if (collectModuleOrder_)
    {
        moduleOrder_.push_back(source);
    }
}

const std::vector<SourceId>& DiagnosticSink::moduleOrder() const noexcept
{
    return moduleOrder_;
}

void DiagnosticSink::clear() noexcept
{
    diagnostics_.clear();
    errorCount_ = 0;
    warningCount_ = 0;
    promotedWarningCount_ = 0;
    unassignedCount_ = 0;
    moduleOrder_.clear();
}

std::string_view diagnosticSeverityName(DiagnosticSeverity severity) noexcept
{
    switch (severity)
    {
    case DiagnosticSeverity::Error:
        return "error";
    case DiagnosticSeverity::Warning:
        return "warning";
    case DiagnosticSeverity::Note:
        return "note";
    case DiagnosticSeverity::Help:
        return "help";
    }

    return "unknown";
}

std::string_view diagnosticRelatedKindName(DiagnosticRelatedKind kind) noexcept
{
    switch (kind)
    {
    case DiagnosticRelatedKind::Note:
        return "note";
    case DiagnosticRelatedKind::Help:
        return "help";
    }

    return "unknown";
}

} // namespace litrity
