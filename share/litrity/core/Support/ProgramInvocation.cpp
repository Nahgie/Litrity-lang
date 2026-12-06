#include "Support/ProgramInvocation.h"
#include "Diagnostics/DiagnosticRegistry.h"
#include "Runtime/UnicodeCore.h"
#include "Support/Json.h"
#include "Support/PathEncoding.h"

#include <array>
#include <fstream>
#include <new>
#include <stdexcept>
#include <utility>

namespace litrity::support
{
namespace
{
constexpr std::uint32_t kMaximumRequestBytes = 16U * 1024U * 1024U;
constexpr std::uint32_t kMaximumArguments = 65536;
constexpr std::uint32_t kMaximumPathBytes = 65536;
constexpr std::uint32_t kMaximumFailureTextBytes = 65536;

void require(bool condition, const char* message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

bool validText(std::string_view text) noexcept
{
    return unicode::isValidUtf8(text) && text.find('\0') == std::string_view::npos;
}

std::uint32_t hexDigit(char value)
{
    if (value >= '0' && value <= '9')
    {
        return static_cast<std::uint32_t>(value - '0');
    }
    if (value >= 'a' && value <= 'f')
    {
        return static_cast<std::uint32_t>(value - 'a') + 10U;
    }
    if (value >= 'A' && value <= 'F')
    {
        return static_cast<std::uint32_t>(value - 'A') + 10U;
    }
    throw std::runtime_error("invalid private program request path encoding");
}

std::string_view stringMember(const JsonDocument& document, std::string_view name)
{
    const auto member = document.member(0, name);
    require(document.is(member, JsonKind::String), "private program request has an invalid string field");
    const auto text = document.string(member);
    require(validText(text), "private program request strings must be UTF-8 without NUL");
    return text;
}

bool writeResult(const std::filesystem::path& path, std::string_view text)
{
    if (text.size() > kMaximumProgramResultBytes)
    {
        return false;
    }
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
    {
        return false;
    }
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    output.close();
    return static_cast<bool>(output);
}

void appendMember(std::string& output, std::string_view key, std::string_view value)
{
    output += ',';
    appendJsonString(output, key);
    output += ':';
    appendJsonString(output, value);
}

std::string_view
boundedFailureText(std::string_view text, bool& incomplete, std::uint32_t limit = kMaximumFailureTextBytes) noexcept
{
    if (text.size() > limit)
    {
        std::size_t end = limit;
        while (end != 0 && (static_cast<std::uint8_t>(text[end]) & 0xc0U) == 0x80U)
        {
            --end;
        }
        text = text.substr(0, end);
        incomplete = true;
    }
    if (!validText(text))
    {
        incomplete = true;
        return {};
    }
    return text;
}

void appendLocation(std::string& output, std::uint32_t source, std::uint64_t begin, std::uint64_t end)
{
    output += ",\"source\":" + std::to_string(source) + ",\"begin\":" + std::to_string(begin) +
              ",\"end\":" + std::to_string(end);
}
}

std::optional<ProgramInvocation> readProgramInvocation(int argc, char* const argv[])
{
    if (argc < 2 || std::string_view(argv[1]) != "--litrity-run-request")
    {
        return std::nullopt;
    }
    require(argc == 3, "private program invocation requires exactly one request path");
    const std::string_view encoded(argv[2]);
    require(!encoded.empty() && encoded.size() <= kMaximumPathBytes * 2 && encoded.size() % 2 == 0,
            "private program request path exceeds its encoding limit");
    std::string decoded(encoded.size() / 2, '\0');
    for (std::size_t index = 0; index < decoded.size(); ++index)
    {
        decoded[index] = static_cast<char>((hexDigit(encoded[index * 2]) << 4) | hexDigit(encoded[index * 2 + 1]));
    }
    require(validText(decoded), "private program request path must be UTF-8 without NUL");
    const auto path = pathFromUtf8(decoded);
    require(path.is_absolute(), "private program request path must be absolute");
    std::ifstream input(path, std::ios::binary);
    require(static_cast<bool>(input), "cannot open private program request");
    std::string bytes;
    std::array<char, 4096> chunk{};
    while (input)
    {
        input.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const auto count = static_cast<std::size_t>(input.gcount());
        require(count <= kMaximumRequestBytes - bytes.size(), "private program request exceeds its byte limit");
        bytes.append(chunk.data(), count);
    }
    require(input.eof() && !input.bad(), "cannot read private program request");
    const auto document = JsonDocument::parse(
        bytes, {.maximumBytes = kMaximumRequestBytes, .maximumNodes = kMaximumArguments + 32, .maximumDepth = 3});
    if (!document && document.error() == JsonError::OutOfMemory)
    {
        throw std::bad_alloc();
    }
    require(document && document->is(0, JsonKind::Object) && document->integer(document->member(0, "schema")) == 1,
            "invalid private program request schema");
    ProgramInvocation result;
    const auto resultText = stringMember(*document, "result");
    require(!resultText.empty() && resultText.size() <= kMaximumPathBytes, "invalid private program result path");
    result.resultPath = pathFromUtf8(resultText);
    require(result.resultPath.is_absolute() && result.resultPath != path,
            "private program result must be a distinct absolute path");
    const auto tier = stringMember(*document, "vmTier");
    require(tier == "portable" || tier == "quickened", "invalid private program VM tier");
    result.quickened = tier == "quickened";
    const auto arguments = document->member(0, "arguments");
    require(document->is(arguments, JsonKind::Array), "private program request requires an argument array");
    std::size_t count = 0;
    for (auto item = document->first(arguments); item != kNoJson; item = document->next(arguments, item))
    {
        require(document->is(item, JsonKind::String) && validText(document->string(item)),
                "private program arguments must be UTF-8 strings without NUL");
        require(++count <= kMaximumArguments, "private program argument count exceeds its limit");
    }
    result.arguments.reserve(count);
    for (auto item = document->first(arguments); item != kNoJson; item = document->next(arguments, item))
    {
        result.arguments.emplace_back(document->string(item));
    }
    return result;
}

bool writeProgramReturn(const ProgramInvocation& invocation, std::int32_t value) noexcept
{
    try
    {
        return writeResult(invocation.resultPath,
                           "{\"schema\":1,\"kind\":\"returned\",\"value\":" + std::to_string(value) + "}\n");
    }
    catch (...)
    {
        return false;
    }
}

bool writeProgramFailure(const ProgramInvocation& invocation, const ProgramInvocationFailure& failure) noexcept
{
    try
    {
        const auto condition = diagnosticConditionText(failure.code);
        if (condition.empty() || failure.begin > failure.end)
        {
            return false;
        }
        std::string output =
            failure.internal ? "{\"schema\":1,\"kind\":\"internal\"" : "{\"schema\":1,\"kind\":\"trap\"";
        const auto code = diagnosticCodeText(failure.code);
        appendMember(output, "code", std::string_view(code.data(), code.size() - 1));
        auto incomplete = failure.traceIncomplete;
        const auto message = boundedFailureText(failure.message, incomplete);
        appendMember(output, "message", message.empty() ? condition : message);
        const auto path = boundedFailureText(failure.sourcePath, incomplete, kMaximumFailureTextBytes / 2);
        appendMember(output, "sourcePath", path.size() == failure.sourcePath.size() ? path : std::string_view{});
        appendMember(output, "function", boundedFailureText(failure.function, incomplete));
        appendLocation(output, failure.source, failure.begin, failure.end);
        if (failure.foreignStatus)
        {
            output += ",\"foreignStatus\":" + std::to_string(*failure.foreignStatus);
        }
        output += ",\"callers\":[";
        constexpr std::string_view kIncomplete = "],\"traceIncomplete\":true}\n";
        std::uint32_t count = 0;
        for (const auto& caller : failure.callers)
        {
            if (count == kMaximumProgramCallerFrames || caller.begin > caller.end)
            {
                incomplete = true;
                break;
            }
            const auto checkpoint = output.size();
            output += count == 0 ? "{" : ",{";
            output += "\"function\":";
            appendJsonString(output, boundedFailureText(caller.function, incomplete));
            appendLocation(output, caller.source, caller.begin, caller.end);
            output += '}';
            if (output.size() > kMaximumProgramResultBytes - kIncomplete.size())
            {
                output.resize(checkpoint);
                incomplete = true;
                break;
            }
            ++count;
        }
        if (incomplete)
        {
            output += kIncomplete;
            return writeResult(invocation.resultPath, output);
        }
        output += ']';
        output += "}\n";
        return writeResult(invocation.resultPath, output);
    }
    catch (...)
    {
        return false;
    }
}

} // namespace litrity::support
