#include "Runtime/PhysicalSize.h"
#include "Compiler/SourceManager.h"
#include "Support/PathEncoding.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <new>
#include <stdexcept>
#include <utility>
#include <cstdint>
#include <limits>

namespace litrity
{
namespace
{

SourceLoadError
sourceLoadError(DiagnosticCode code, SourceLoadErrorKind kind, const std::filesystem::path& path, std::string message)
{
    return SourceLoadError{
        .kind = kind,
        .code = code,
        .path = path,
        .message = std::move(message),
    };
}

SourceLoadError sourceLoadExceptionFallback(SourceLoadErrorKind kind) noexcept
{
    return SourceLoadError{.kind = kind};
}

// Borrow immutable source bytes so vector growth cannot obscure their bounds.
// Only the cancellable specialization polls; both specializations enforce the
// line-index budget once per bounded block, without per-newline budget branches.
template <bool Cancellable>
bool buildSourceLineIndex(std::string_view contents,
                          std::vector<std::size_t>& lineStarts,
                          std::size_t maximumLineIndexBytes,
                          const std::stop_token& stop)
{
    constexpr std::size_t kScanBlockBytes = runtime::physicalSizeLimit(std::uint64_t{16} * 1024U);
    const auto maximumLines = std::min<std::size_t>(lineStarts.max_size(), maximumLineIndexBytes / sizeof(std::size_t));
    if (maximumLines == 0)
    {
        throw std::length_error("source line index is too large");
    }

    // The loop ends prove every access is within this immutable owned source.
    const char* bytes = contents.data();
    std::size_t lineCount = 1;
    std::size_t offset = 0;
    while (offset < contents.size())
    {
        if constexpr (Cancellable)
        {
            if (stop.stop_requested())
            {
                return false;
            }
        }
        const auto end = offset + std::min<std::size_t>(kScanBlockBytes, contents.size() - offset);
        std::size_t blockLines = 0;
        // Count LF and unpaired CR without skipping bytes. The final byte
        // has no lookahead; all other iterations read two existing bytes.
        const auto pairedEnd = std::min<std::size_t>(end, contents.size() - 1);
        for (; offset < pairedEnd; ++offset)
        {
            const char character = bytes[offset];
            const bool isLineFeed = character == '\n';
            const bool isUnpairedReturn = (character == '\r') & (bytes[offset + 1] != '\n');
            blockLines += isLineFeed | isUnpairedReturn;
        }
        if (offset < end)
        {
            blockLines += bytes[offset] == '\r' || bytes[offset] == '\n';
            ++offset;
        }
        // blockLines is at most kScanBlockBytes. Subtract before adding so
        // neither the budget check nor the accumulated count can overflow.
        if (blockLines > maximumLines - lineCount)
        {
            throw std::length_error("source line index is too large");
        }
        lineCount += blockLines;
    }
    lineStarts.reserve(lineCount);
    lineStarts.push_back(0);

    offset = 0;
    const auto fillBlockBytes = Cancellable ? kScanBlockBytes : contents.size();
    while (offset < contents.size())
    {
        if constexpr (Cancellable)
        {
            if (stop.stop_requested())
            {
                return false;
            }
        }
        const auto end = offset + std::min<std::size_t>(fillBlockBytes, contents.size() - offset);
        for (; offset < end; ++offset)
        {
            const char character = bytes[offset];
            if (character == '\r' || character == '\n')
            {
                if (character == '\r' && offset + 1 < contents.size() && bytes[offset + 1] == '\n')
                {
                    ++offset;
                }
                lineStarts.push_back(offset + 1);
            }
        }
    }

    return true;
}

} // namespace

SourceId SourceManager::addSource(std::string path, std::string contents)
{
    // An empty stop token cannot cancel. Keep the existing in-memory API and
    // its size diagnostic contract; only cancellable file loads use nullopt.
    return addSourceIfActive(std::move(path), std::move(contents), {}).value();
}

std::optional<SourceId>
SourceManager::addBundledSource(std::string path, std::string_view contents, const std::stop_token& stop)
{
    const auto source = addSourceIfActive(std::move(path), std::string(contents), stop);
    if (source)
    {
        sources_[*source].bundled = true;
    }

    return source;
}

bool SourceManager::isBundled(SourceId sourceId) const noexcept
{
    return sourceId < sources_.size() && sources_[sourceId].bundled;
}

std::optional<SourceId>
SourceManager::addSourceIfActive(std::string&& path, std::string&& contents, const std::stop_token& stop)
{
    if (stop.stop_requested())
    {
        return std::nullopt;
    }

    if (sources_.size() >= static_cast<std::size_t>(kInvalidSourceId))
    {
        throw std::length_error("source identifier space is exhausted");
    }

    SourceFile source;
    source.path = std::move(path);
    source.contents = std::move(contents);

    const bool indexed =
        stop.stop_possible()
            ? buildSourceLineIndex<true>(source.contents, source.lineStarts, limits_.maximumLineIndexBytes, stop)
            : buildSourceLineIndex<false>(source.contents, source.lineStarts, limits_.maximumLineIndexBytes, stop);
    if (!indexed)
    {
        return std::nullopt;
    }

    if (stop.stop_requested())
    {
        return std::nullopt;
    }

    const auto sourceId = static_cast<SourceId>(sources_.size());
    sources_.push_back(std::move(source));
    if (stop.stop_requested())
    {
        sources_.pop_back();
        return std::nullopt;
    }

    return sourceId;
}

std::expected<SourceId, SourceLoadError> SourceManager::loadFile(const std::filesystem::path& path,
                                                                 const std::stop_token& stop) noexcept
{
    try
    {
        const auto cancelled = []
        {
            return std::unexpected(sourceLoadExceptionFallback(SourceLoadErrorKind::Cancelled));
        };
        const auto fail = [&](DiagnosticCode code, SourceLoadErrorKind kind, std::string message)
        {
            auto failure = sourceLoadError(code, kind, path, std::move(message));
            return stop.stop_requested() ? cancelled() : std::unexpected(std::move(failure));
        };
        if (stop.stop_requested())
        {
            return cancelled();
        }
        if (sources_.size() >= static_cast<std::size_t>(kInvalidSourceId))
        {
            return fail(DiagnosticCode::SourceResourceLimitExceeded,
                        SourceLoadErrorKind::ResourceLimitExceeded,
                        "source identifier space is exhausted");
        }

        if (!overlays_.empty())
        {
            const auto canonical = std::filesystem::weakly_canonical(path);
            for (const auto& overlay : overlays_)
            {
                if (stop.stop_requested())
                {
                    return cancelled();
                }
                if (overlay.path != canonical)
                {
                    continue;
                }
                if (overlay.contents.size() > limits_.maximumSourceBytes)
                {
                    return fail(DiagnosticCode::SourceSizeLimitExceeded,
                                SourceLoadErrorKind::ResourceLimitExceeded,
                                "source overlay exceeds the implementation safety limit");
                }
                const auto source = addSourceIfActive(pathToUtf8(path), std::string(overlay.contents), stop);
                return source ? std::expected<SourceId, SourceLoadError>(*source) : cancelled();
            }
        }

        std::ifstream input(path, std::ios::binary);
        if (stop.stop_requested())
        {
            return cancelled();
        }
        if (!input)
        {
            return fail(
                DiagnosticCode::ModuleSourceLoadFailure, SourceLoadErrorKind::FileSystem, "could not open source file");
        }

        std::error_code sizeError;
        const std::uintmax_t fileBytes = std::filesystem::file_size(path, sizeError);
        if (stop.stop_requested())
        {
            return cancelled();
        }
        if (!sizeError && fileBytes > limits_.maximumSourceBytes)
        {
            return fail(DiagnosticCode::SourceSizeLimitExceeded,
                        SourceLoadErrorKind::ResourceLimitExceeded,
                        "source file exceeds the " + std::to_string(limits_.maximumSourceBytes) +
                            " byte implementation safety limit");
        }

        std::string contents;
        if (!sizeError)
        {
            // A bounded hint avoids repeatedly copying stable files. Every read
            // still checks the actual byte count if the file changes meanwhile.
            contents.reserve(static_cast<std::size_t>(fileBytes));
        }
        constexpr std::size_t kReadBufferBytes = runtime::physicalSizeLimit(std::min<std::uintmax_t>(
            std::uint64_t{64} * 1024U, static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max())));
        // read() initializes exactly the gcount() prefix consumed below.
        std::array<char, kReadBufferBytes> buffer;
        while (input)
        {
            if (stop.stop_requested())
            {
                return cancelled();
            }
            input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            if (stop.stop_requested())
            {
                return cancelled();
            }
            const std::streamsize readCount = input.gcount();
            if (readCount <= 0)
            {
                break;
            }
            const std::size_t count = static_cast<std::size_t>(readCount);
            if (contents.size() > limits_.maximumSourceBytes || count > limits_.maximumSourceBytes - contents.size())
            {
                return fail(DiagnosticCode::SourceSizeLimitExceeded,
                            SourceLoadErrorKind::ResourceLimitExceeded,
                            "source file exceeds the " + std::to_string(limits_.maximumSourceBytes) +
                                " byte implementation safety limit");
            }
            contents.append(buffer.data(), count);
        }

        if (input.bad())
        {
            return fail(
                DiagnosticCode::ModuleSourceLoadFailure, SourceLoadErrorKind::FileSystem, "could not read source file");
        }

        const auto source = addSourceIfActive(pathToUtf8(path), std::move(contents), stop);
        return source ? std::expected<SourceId, SourceLoadError>(*source) : cancelled();
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(sourceLoadExceptionFallback(stop.stop_requested() ? SourceLoadErrorKind::Cancelled
                                                                                 : SourceLoadErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(sourceLoadExceptionFallback(
            stop.stop_requested() ? SourceLoadErrorKind::Cancelled : SourceLoadErrorKind::ResourceLimitExceeded));
    }
    catch (const std::filesystem::filesystem_error&)
    {
        return std::unexpected(sourceLoadExceptionFallback(stop.stop_requested() ? SourceLoadErrorKind::Cancelled
                                                                                 : SourceLoadErrorKind::FileSystem));
    }
    catch (...)
    {
        return std::unexpected(sourceLoadExceptionFallback(
            stop.stop_requested() ? SourceLoadErrorKind::Cancelled : SourceLoadErrorKind::InternalFailure));
    }
}

bool SourceManager::hasOverlay(const std::filesystem::path& path) const
{
    if (overlays_.empty())
    {
        return false;
    }
    const auto canonical = std::filesystem::weakly_canonical(path);
    return std::ranges::any_of(overlays_,
                               [&](const SourceOverlay& overlay)
                               {
                                   return overlay.path == canonical;
                               });
}

std::string_view SourceManager::path(SourceId sourceId) const noexcept
{
    if (!contains(sourceId))
    {
        return {};
    }

    return sources_[sourceId].path;
}

std::string_view SourceManager::contents(SourceId sourceId) const noexcept
{
    if (!contains(sourceId))
    {
        return {};
    }

    return sources_[sourceId].contents;
}

std::string_view SourceManager::text(SourceRange range) const noexcept
{
    if (!contains(range.sourceId))
    {
        return {};
    }

    const auto& source = sources_[range.sourceId].contents;
    if (range.beginOffset > range.endOffset || range.endOffset > source.size())
    {
        return {};
    }

    return std::string_view(source).substr(range.beginOffset, range.length());
}

std::string_view SourceManager::lineText(SourceId sourceId, std::size_t byteOffset) const noexcept
{
    if (!contains(sourceId))
    {
        return {};
    }

    const SourceFile& source = sources_[sourceId];
    byteOffset = std::min(byteOffset, source.contents.size());
    const auto lineIterator = std::upper_bound(source.lineStarts.begin(), source.lineStarts.end(), byteOffset);
    const auto lineIndex = static_cast<std::size_t>(std::distance(source.lineStarts.begin(), lineIterator) - 1);
    const std::size_t lineBegin = source.lineStarts[lineIndex];
    std::size_t lineEnd = source.contents.size();
    if (lineIterator != source.lineStarts.end())
    {
        // Each indexed successor follows one LF, CR, or CRLF terminator.
        // Reuse that boundary instead of rescanning immutable source bytes.
        lineEnd = *lineIterator - 1;
        if (lineEnd > lineBegin && source.contents[lineEnd] == '\n' && source.contents[lineEnd - 1] == '\r')
        {
            --lineEnd;
        }
    }

    return std::string_view(source.contents).substr(lineBegin, lineEnd - lineBegin);
}

SourcePosition SourceManager::position(SourceId sourceId, std::size_t byteOffset) const noexcept
{
    if (!contains(sourceId))
    {
        return {};
    }

    const auto& source = sources_[sourceId];
    byteOffset = std::min(byteOffset, source.contents.size());

    const auto lineIterator = std::upper_bound(source.lineStarts.begin(), source.lineStarts.end(), byteOffset);
    const auto lineIndex = static_cast<std::size_t>(std::distance(source.lineStarts.begin(), lineIterator) - 1);

    return SourcePosition{
        .line = lineIndex + 1,
        .byteColumn = byteOffset - source.lineStarts[lineIndex] + 1,
    };
}

bool SourceManager::contains(SourceId sourceId) const noexcept
{
    return sourceId < sources_.size();
}

std::size_t SourceManager::sourceCount() const noexcept
{
    return sources_.size();
}

bool SourceManager::sourceSizeAllowed(SourceId sourceId) const noexcept
{
    return contains(sourceId) && sources_[sourceId].contents.size() <= limits_.maximumSourceBytes;
}

std::size_t SourceManager::maximumSourceBytes() const noexcept
{
    return limits_.maximumSourceBytes;
}

} // namespace litrity
