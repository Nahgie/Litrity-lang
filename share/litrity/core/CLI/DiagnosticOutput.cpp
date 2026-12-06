#include "CLI/DiagnosticOutput.h"
#include "CLI/ImmediateDiagnostic.h"
#include "Compiler/Compiler.h"
#include "Runtime/UnicodeCore.h"
#include "Support/PathEncoding.h"
#include "Support/Sha256.h"

#include <cstdint>
#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <iostream>
#include <limits>
#include <locale>
#include <numeric>
#include <spanstream>
#include <stdexcept>
#include <tuple>
#include <vector>

namespace litrity::cli
{
namespace
{

void writeJsonString(std::ostream& output, std::string_view text)
{
    constexpr std::string_view hex = "0123456789abcdef";
    output.put('"');
    std::size_t begin = 0;
    for (std::size_t offset = 0; offset < text.size();)
    {
        const auto byte = static_cast<std::uint8_t>(text[offset]);
        if (byte >= 0x20 && byte < 0x7f && byte != '"' && byte != '\\')
        {
            ++offset;
            continue;
        }
        if (byte >= 0x80)
        {
            if (const auto decoded = unicode::decodeUtf8(text, offset))
            {
                offset += decoded->width;
                continue;
            }
        }
        if (offset != begin)
        {
            output.write(text.data() + begin, static_cast<std::streamsize>(offset - begin));
        }
        switch (byte)
        {
        case '"':
            output << "\\\"";
            break;
        case '\\':
            output << "\\\\";
            break;
        default:
            if (byte >= 0x80)
            {
                // Foreign tool messages may contain invalid UTF-8. Source byte
                // coordinates remain exact; only display text is replaced.
                output << "\\ufffd";
            }
            else
            {
                output << "\\u00" << hex[byte >> 4U] << hex[byte & 0x0fU];
            }
            break;
        }
        begin = ++offset;
    }
    if (begin != text.size())
    {
        output.write(text.data() + begin, static_cast<std::streamsize>(text.size() - begin));
    }
    output.put('"');
}

template <typename Integer> void writeInteger(std::ostream& output, Integer value)
{
    std::array<char, std::numeric_limits<Integer>::digits10 + 3> buffer{};
    const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    output.write(buffer.data(), converted.ptr - buffer.data());
}

std::string normalizedPath(std::string_view path, const std::filesystem::path& projectRoot)
{
    auto normalized = pathFromUtf8(path);
    std::error_code error;
    normalized = std::filesystem::absolute(normalized, error).lexically_normal();
    if (error)
    {
        normalized = pathFromUtf8(path).lexically_normal();
    }
    if (!projectRoot.empty())
    {
        const auto relative = normalized.lexically_relative(projectRoot);
        if (!relative.empty() && *relative.begin() != "..")
        {
            normalized = relative;
        }
    }
    const auto utf8 = normalized.generic_u8string();
    return std::string(utf8.begin(), utf8.end());
}

struct RenderedSource
{
    std::string path;
    std::size_t moduleOrder = 0;
};

bool hasLocation(const SourceManager& sources, SourceRange range)
{
    return range.isValid() && sources.contains(range.sourceId) &&
           range.endOffset <= sources.contents(range.sourceId).size();
}

void writePosition(std::ostream& output, const SourceManager& sources, SourceId source, std::size_t offset)
{
    const auto position = sources.position(source, offset);
    output << "{\"byteOffset\":";
    writeInteger(output, offset);
    output << ",\"line\":";
    writeInteger(output, position.line);
    output << ",\"byteColumn\":";
    writeInteger(output, position.byteColumn);
    output.put('}');
}

void writeLocation(std::ostream& output,
                   const SourceManager& sources,
                   const std::vector<RenderedSource>& renderedSources,
                   SourceRange range)
{
    if (!hasLocation(sources, range))
    {
        output << "null";
        return;
    }
    output << "{\"file\":";
    writeJsonString(output, renderedSources[range.sourceId].path);
    output << ",\"start\":";
    writePosition(output, sources, range.sourceId, range.beginOffset);
    output << ",\"end\":";
    writePosition(output, sources, range.sourceId, range.endOffset);
    output.put('}');
}

void writeHumanLocation(std::ostream& output,
                        const SourceManager& sources,
                        const std::vector<RenderedSource>& renderedSources,
                        SourceRange range)
{
    if (hasLocation(sources, range))
    {
        const auto start = sources.position(range.sourceId, range.beginOffset);
        const auto end = sources.position(range.sourceId, range.endOffset);
        output << renderedSources[range.sourceId].path << ':' << start.line << ':' << start.byteColumn << '-'
               << end.line << ':' << end.byteColumn << ": ";
    }
}

void writeDiagnostic(std::ostream& output,
                     const SourceManager& sources,
                     const std::vector<RenderedSource>& renderedSources,
                     const Diagnostic& diagnostic,
                     bool json)
{
    const auto code = diagnosticCodeText(diagnostic.code);
    if (!json)
    {
        writeHumanLocation(output, sources, renderedSources, diagnostic.range);
        output << diagnosticSeverityName(diagnostic.effectiveSeverity);
        if (diagnostic.code != DiagnosticCode::None)
        {
            output << ' ' << code.data();
        }
        if (diagnostic.promoted)
        {
            output << " (promoted from warning)";
        }
        output << ": " << diagnostic.message << '\n';
        for (const auto& related : diagnostic.related)
        {
            writeHumanLocation(output, sources, renderedSources, related.range);
            output << diagnosticRelatedKindName(related.kind) << ": " << related.message << '\n';
        }
        return;
    }
    output << "{\"code\":";
    // None retains the registry's explicit migration marker, never LTR0000
    // or a made-up stable ID. DIAG-001 remains incomplete until assignment.
    writeJsonString(output, std::string_view(code.data(), code.size() - 1));
    output << ",\"severity\":";
    writeJsonString(output, diagnosticSeverityName(diagnostic.severity));
    output << ",\"effectiveSeverity\":";
    writeJsonString(output, diagnosticSeverityName(diagnostic.effectiveSeverity));
    output << ",\"promoted\":" << (diagnostic.promoted ? "true" : "false") << ",\"message\":";
    writeJsonString(output, diagnostic.message);
    output << ",\"location\":";
    writeLocation(output, sources, renderedSources, diagnostic.range);
    output << ",\"related\":[";
    bool first = true;
    for (const auto& related : diagnostic.related)
    {
        if (!first)
        {
            output.put(',');
        }
        first = false;
        output << "{\"kind\":";
        writeJsonString(output, diagnosticRelatedKindName(related.kind));
        output << ",\"message\":";
        writeJsonString(output, related.message);
        output << ",\"location\":";
        writeLocation(output, sources, renderedSources, related.range);
        output.put('}');
    }
    output << "]}";
}

std::string_view terminationName(std::int32_t exitCode, bool programReturned, bool cancelled)
{
    if (programReturned)
    {
        return "returned";
    }
    if (cancelled)
    {
        return "cancelled";
    }
    switch (exitCode)
    {
    case 0:
        return "returned";
    case 1:
        return "diagnosticFailure";
    case 2:
        return "usageError";
    case 3:
        return "environmentFailure";
    case 4:
        return "loadFailure";
    case 70:
        return "runtimeTrap";
    default:
        return "internalFailure";
    }
}

std::string_view internalMessage(InternalFailureReason reason)
{
    switch (reason)
    {
    case InternalFailureReason::OutOfMemory:
        return "internal compiler/runtime failure: out of memory";
    case InternalFailureReason::ResourceLimitExceeded:
        return "internal compiler/runtime failure: resource limit exceeded";
    case InternalFailureReason::InternalFailure:
        return "internal compiler/runtime failure";
    }
    return "internal compiler/runtime failure";
}

// stderr is commonly unbuffered. Batch small JSON fields into bounded stack
// storage rather than flushing the terminal once per token or source position.
class DiagnosticBuffer : public std::streambuf
{
public:
    explicit DiagnosticBuffer(std::streambuf* destination)
        : destination_(destination)
    {
        setp(bytes_.data(), bytes_.data() + bytes_.size());
    }

protected:
    int_type overflow(int_type character) override
    {
        if (!flushBuffer())
        {
            return traits_type::eof();
        }
        if (!traits_type::eq_int_type(character, traits_type::eof()))
        {
            *pptr() = traits_type::to_char_type(character);
            pbump(1);
        }
        return traits_type::not_eof(character);
    }

    int sync() override
    {
        return flushBuffer() ? destination_->pubsync() : -1;
    }

private:
    bool flushBuffer()
    {
        const auto count = pptr() - pbase();
        if (destination_ == nullptr || destination_->sputn(pbase(), count) != count)
        {
            return false;
        }
        setp(bytes_.data(), bytes_.data() + bytes_.size());
        return true;
    }

    std::streambuf* destination_;
    std::array<char, 4096> bytes_{};
};

// Both hashing and replay use bounded storage, irrespective of diagnostic volume.
bool readReportBytes(std::istream& input, std::streamoff size, Sha256* digest, std::ostream* destination)
{
    std::array<char, 8192> bytes;
    while (size > 0)
    {
        const auto count = static_cast<std::streamsize>(std::min<std::streamoff>(size, bytes.size()));
        if (!input.read(bytes.data(), count))
        {
            return false;
        }
        if (digest != nullptr)
        {
            digest->append(std::as_bytes(std::span(bytes.data(), static_cast<std::size_t>(count))));
        }
        if (destination != nullptr && !destination->write(bytes.data(), count))
        {
            return false;
        }
        size -= count;
    }
    return true;
}

} // namespace

void DiagnosticOutput::error(std::string message, DiagnosticCode code, SourceRange range)
{
    diagnostics.error(code, range, std::move(message));
}

void DiagnosticOutput::usageError(std::string message)
{
    diagnostics.report({.code = DiagnosticCode::InvalidCommandLineUsage,
                        .range = {},
                        .message = std::move(message),
                        .related = {{.kind = DiagnosticRelatedKind::Help,
                                     .range = {},
                                     .message = "usage: litrity check|run|build [input] "
                                                "[--diagnostics=json] [--diagnostics-output=<path>] "
                                                "[--warnings-as-errors]; use - for standard error"}}});
}

std::int32_t DiagnosticOutput::internalFailure(InternalFailureReason reason) noexcept
{
    internalFailure_ = reason;
    programReturned = false;
    return kInternalFailureExitCode;
}

std::int32_t DiagnosticOutput::compileExitCode(CompileFailureKind kind) noexcept
{
    if (kind == CompileFailureKind::OutOfMemory)
    {
        return internalFailure(litrity::cli::InternalFailureReason::OutOfMemory);
    }
    if (kind == CompileFailureKind::InternalFailure)
    {
        return internalFailure();
    }
    return reportedCompileExitCode(kind);
}

std::int32_t DiagnosticOutput::reportedCompileExitCode(CompileFailureKind kind) noexcept
{
    switch (kind)
    {
    case CompileFailureKind::SourceDiagnostics:
    case CompileFailureKind::ResourceLimitExceeded:
        return 1;
    case CompileFailureKind::Cancelled:
        cancelled = true;
        return 3;
    case CompileFailureKind::EnvironmentFailure:
        return 3;
    case CompileFailureKind::OutOfMemory:
    case CompileFailureKind::InternalFailure:
        return kInternalFailureExitCode;
    }
    return internalFailure();
}

void DiagnosticOutput::writeBuildReport(const std::filesystem::path& path, std::int32_t status) const
{
    if (diagnostics.diagnostics().empty() && !internalFailure_)
    {
        return;
    }
    auto partial = path;
    partial += ".part";
    std::fstream stream(partial, std::ios::in | std::ios::out | std::ios::binary | std::ios::trunc);
    stream.imbue(std::locale::classic());
    const auto internal = internalFailure_ ? 1U : 0U;
    stream << "LDR1 " << (json ? 'J' : 'H') << ' ' << status << ' ' << cancelled << ' '
           << diagnostics.diagnostics().size() + internal << ' ' << diagnostics.errorCount() + internal << ' '
           << diagnostics.warningCount() << ' ' << diagnostics.promotedWarningCount() << '\n';
    if (json)
    {
        stream.put('[');
    }
    renderRecords(stream);
    if (json)
    {
        stream.put(']');
    }
    const auto end = stream.tellp();
    stream.seekg(0);
    Sha256 digest;
    if (end < 0 || !readReportBytes(stream, end, &digest, nullptr))
    {
        throw std::runtime_error("could not read compiler diagnostic report");
    }
    stream.seekp(end);
    const auto checksum = digest.finish();
    stream.write(checksum.data(), checksum.size());
    stream.close();
    if (!stream)
    {
        throw std::runtime_error("could not write compiler diagnostics");
    }
    std::filesystem::rename(partial, path);
}

std::optional<std::int32_t> DiagnosticOutput::adoptBuildReport(const std::filesystem::path& path, bool failed)
{
    std::ifstream stream(path, std::ios::binary);
    std::array<char, 192> header{};
    if (!stream.getline(header.data(), header.size()))
    {
        return std::nullopt;
    }

    const auto start = stream.tellg();
    std::ispanstream fields{std::string_view(header.data())};
    fields.imbue(std::locale::classic());
    std::string magic;
    char format = 0;
    std::int32_t status = -1;
    unsigned cancel = 0;
    std::size_t records = 0;
    std::size_t errors = 0;
    std::size_t warnings = 0;
    std::size_t promoted = 0;
    if (!(fields >> magic >> format >> status >> cancel >> records >> errors >> warnings >> promoted) ||
        fields.peek() != std::char_traits<char>::eof() || magic != "LDR1" || format != (json ? 'J' : 'H') ||
        (status != 0 && status != 1 && status != 3 && status != 101) || failed != (status != 0) || cancel > 1 ||
        (cancel != 0 && status != 3) || records == 0 || errors > records || warnings > records - errors ||
        promoted > warnings || (status == 0 && (errors != 0 || promoted != 0)))
    {
        return std::nullopt;
    }

    stream.seekg(0, std::ios::end);
    std::array<char, 64> expected{};
    const std::streamoff end = stream.tellg();
    if (start < 0 || end - start <= static_cast<std::streamoff>(expected.size()))
    {
        return std::nullopt;
    }
    const auto payloadEnd = end - static_cast<std::streamoff>(expected.size());
    auto size = payloadEnd - start;
    if (records > static_cast<std::uintmax_t>(size) || (json && size < 4))
    {
        return std::nullopt;
    }

    // The checksum binds the public renderer's complete array (or human text)
    // and its summary. A truncated/stale report cannot become partial JSON.
    stream.seekg(0);
    Sha256 digest;
    if (!readReportBytes(stream, payloadEnd, &digest, nullptr) || !stream.read(expected.data(), expected.size()) ||
        digest.finish() != expected)
    {
        return std::nullopt;
    }

    std::streamoff offset = start;
    if (json)
    {
        stream.seekg(offset);
        if (stream.get() != '[' || stream.get() != '{')
        {
            return std::nullopt;
        }
        stream.seekg(payloadEnd - 2);
        if (stream.get() != '}' || stream.get() != ']')
        {
            return std::nullopt;
        }
        ++offset;
        size -= 2;
    }
    // Discovery can also emit warnings. The prepared compiler's complete set
    // supersedes them and retains the original, immutable locations.
    diagnostics.clear();
    forwardedRecords_ = std::move(stream);
    forwardedOffset_ = offset;
    forwardedSize_ = size;
    forwardedErrors_ = errors;
    forwardedWarnings_ = warnings;
    forwardedPromoted_ = promoted;
    cancelled = cancel != 0;
    return status;
}

void DiagnosticOutput::renderRecords(std::ostream& output) const
{
    const auto& records = diagnostics.diagnostics();
    std::vector<RenderedSource> renderedSources;
    std::vector<std::size_t> order;
    if (!records.empty())
    {
        renderedSources.reserve(sources.sourceCount());
        for (SourceId source = 0; source < sources.sourceCount(); ++source)
        {
            renderedSources.emplace_back(normalizedPath(sources.path(source), projectRoot),
                                         diagnostics.moduleOrder().size() + source);
        }
        for (std::size_t rank = 0; rank < diagnostics.moduleOrder().size(); ++rank)
        {
            const auto source = diagnostics.moduleOrder()[rank];
            if (sources.contains(source))
            {
                renderedSources[source].moduleOrder = rank;
            }
        }
        order.resize(records.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        const auto key = [&](const Diagnostic& record)
        {
            const bool located = hasLocation(sources, record.range);
            return std::tuple(
                located ? renderedSources[record.range.sourceId].moduleOrder : std::numeric_limits<std::size_t>::max(),
                located ? std::string_view(renderedSources[record.range.sourceId].path) : std::string_view{},
                located ? record.range.beginOffset : std::numeric_limits<std::size_t>::max(),
                diagnosticCodeValue(record.code) / 1000U,
                diagnosticCodeValue(record.code),
                record.emissionSequence);
        };
        std::sort(order.begin(),
                  order.end(),
                  [&](std::size_t left, std::size_t right)
                  {
                      return key(records[left]) < key(records[right]);
                  });
    }
    bool first = !forwardedRecords_;
    if (!first)
    {
        forwardedRecords_->clear();
        forwardedRecords_->seekg(forwardedOffset_);
        if (!readReportBytes(*forwardedRecords_, forwardedSize_, nullptr, &output))
        {
            output.setstate(std::ios::badbit);
            return;
        }
    }
    for (const auto index : order)
    {
        if (json && !first)
        {
            output.put(',');
        }
        first = false;
        writeDiagnostic(output, sources, renderedSources, records[index], json);
    }
    if (internalFailure_)
    {
        // This path requires no diagnostic/string allocation after an OOM.
        const auto message = internalMessage(*internalFailure_);
        if (json)
        {
            if (!first)
            {
                output.put(',');
            }
            output << "{\"code\":\"LTR9999\",\"severity\":\"error\",\"effectiveSeverity\":\"error\","
                      "\"promoted\":false,\"message\":";
            writeJsonString(output, message);
            output << ",\"location\":null,\"related\":[]}";
        }
        else
        {
            output << "error LTR9999: " << message << '\n';
        }
    }
}

void DiagnosticOutput::render(std::ostream& output, std::int32_t exitCode) const
{
    if (json)
    {
        output << "{\"schemaVersion\":{\"major\":1,\"minor\":0},"
                  "\"tool\":{\"name\":\"litrity\",\"version\":\"1.0.0\"},\"command\":";
        writeJsonString(output, command);
        output << ",\"diagnostics\":[";
    }
    renderRecords(output);
    if (json)
    {
        output << "],\"summary\":{\"errorCount\":";
        writeInteger(output, forwardedErrors_ + diagnostics.errorCount() + (internalFailure_ ? 1U : 0U));
        output << ",\"warningCount\":";
        writeInteger(output, forwardedWarnings_ + diagnostics.warningCount());
        output << ",\"promotedWarningCount\":";
        writeInteger(output, forwardedPromoted_ + diagnostics.promotedWarningCount());
        output << ",\"termination\":";
        writeJsonString(output, terminationName(exitCode, programReturned, cancelled));
        if (programReturned)
        {
            output << ",\"programExitCode\":";
            writeInteger(output, exitCode);
        }
        output << "}}\n";
    }
}

std::int32_t DiagnosticOutput::finish(std::int32_t exitCode) noexcept
{
    try
    {
        if (destination.empty() || destination == "-")
        {
            DiagnosticBuffer buffer(std::cerr.rdbuf());
            std::ostream output(&buffer);
            render(output, exitCode);
            output.flush();
            if (output)
            {
                return exitCode;
            }
        }
        else
        {
            std::ofstream output(pathFromUtf8(destination), std::ios::binary | std::ios::trunc);
            if (output)
            {
                render(output, exitCode);
                output.close();
                if (output)
                {
                    return exitCode;
                }
            }
        }
    }
    catch (...)
    {
        // A failed destination or serializer must not escape the CLI boundary.
    }
    writeImmediateDiagnostic(DiagnosticCode::DiagnosticOutputFailure, "could not write diagnostics output");
    return 3;
}

} // namespace litrity::cli
