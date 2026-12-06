#include <cstdint>
#include "Runtime/PhysicalSize.h"
#include "CLI/ArgumentFile.h"
#include "CLI/CliGuard.h"
#include "CLI/ImmediateDiagnostic.h"
#include "Support/Json.h"
#include "Support/PathEncoding.h"

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace litrity::cli
{
namespace
{
constexpr std::size_t kMaximumBytes =
    ::litrity::runtime::physicalSizeLimit(std::uint64_t{8} * std::uint64_t{1024} * 1024U);
constexpr std::size_t kMaximumArguments = 65536;

int invalidArgumentFile(DiagnosticCode code = DiagnosticCode::InvalidArgumentFile) noexcept
{
    writeImmediateDiagnostic(code,
                             "arguments file must be a UTF-8 JSON array of strings without NUL; "
                             "maximum 8 MiB and 65536 arguments, with no nested arguments file");
    return 2;
}
}

int runArgumentFile(std::string_view path, std::string_view executable, CommandOperation operation)
{
    if (operation == nullptr)
    {
        return reportInternalFailure();
    }

    const auto filePath = pathFromUtf8(path);
    std::ifstream input(filePath, std::ios::binary);
    if (!input)
    {
        writeImmediateDiagnostic(DiagnosticCode::ArgumentFileOpenFailure, "cannot open arguments file");
        return 3;
    }

    // Bound actual bytes read rather than trusting a racy file_size result.
    std::string bytes;
    std::array<char, 4096> chunk;
    while (input.read(chunk.data(), static_cast<std::streamsize>(chunk.size())) || input.gcount() > 0)
    {
        const auto count = static_cast<std::size_t>(input.gcount());
        if (count > kMaximumBytes - bytes.size())
        {
            return invalidArgumentFile(DiagnosticCode::ArgumentFileResourceLimitExceeded);
        }
        bytes.append(chunk.data(), count);
    }
    if (bytes.empty())
    {
        // Some standard file streams expose an opened directory as empty EOF.
        // Check this only on empty input; valid argument files need no stat.
        std::error_code error;
        if (std::filesystem::is_directory(filePath, error))
        {
            writeImmediateDiagnostic(DiagnosticCode::ArgumentFileOpenFailure, "cannot open arguments file");
            return 3;
        }
    }
    if (input.bad() || !input.eof())
    {
        writeImmediateDiagnostic(DiagnosticCode::ArgumentFileReadFailure, "cannot read arguments file");
        return 3;
    }

    auto document = JsonDocument::parse(bytes,
                                        {.maximumBytes = static_cast<std::uint32_t>(kMaximumBytes),
                                         .maximumNodes = static_cast<std::uint32_t>(kMaximumArguments + 1),
                                         .maximumDepth = 2});
    if (!document)
    {
        switch (document.error())
        {
        case JsonError::OutOfMemory:
            return reportInternalFailure(InternalFailureReason::OutOfMemory);
        case JsonError::Invalid:
            return invalidArgumentFile();
        case JsonError::ResourceLimit:
            return invalidArgumentFile(DiagnosticCode::ArgumentFileResourceLimitExceeded);
        }
        return reportInternalFailure();
    }
    if (!document->is(0, JsonKind::Array))
    {
        return invalidArgumentFile();
    }

    std::size_t count = 0;
    for (auto item = document->first(0); item != kNoJson; item = document->next(0, item))
    {
        if (!document->is(item, JsonKind::String) || document->string(item).find('\0') != std::string_view::npos)
        {
            return invalidArgumentFile();
        }
        if (++count > kMaximumArguments)
        {
            return invalidArgumentFile(DiagnosticCode::ArgumentFileResourceLimitExceeded);
        }
    }
    if (count == 0 || document->string(document->first(0)) == "--arguments-file")
    {
        return invalidArgumentFile();
    }

    // One view array; decoded strings share the parser's contiguous storage.
    // The document and its input stay at fixed addresses through dispatch.
    std::vector<std::string_view> arguments;
    arguments.reserve(count + 1);
    arguments.push_back(executable);
    for (auto item = document->first(0); item != kNoJson; item = document->next(0, item))
    {
        arguments.push_back(document->string(item));
    }

    return operation(arguments);
}
}
