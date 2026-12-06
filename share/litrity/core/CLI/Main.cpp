#include "Bytecode/BytecodeFile.h"
#include "CLI/ArgumentFile.h"
#include "CLI/AutomaticBuild.h"
#include "CLI/AutomaticRun.h"
#include "CLI/BuildCache.h"
#include "CLI/CliGuard.h"
#include "CLI/CommandLine.h"
#include "CLI/DiagnosticOutput.h"
#include "CLI/ImmediateDiagnostic.h"
#include "Compiler/Compiler.h"
#include "Compiler/Diagnostics.h"
#include "Compiler/Project.h"
#include "Compiler/SourceManager.h"
#include "Cpp/SourceBundle.h"
#include "Diagnostics/RuntimeDiagnostic.h"
#include "Interop/StaticNativeProviders.h"
#include "Runtime/UnicodeCore.h"
#include "Support/PathEncoding.h"
#include "VM/VirtualMachine.h"

#include <algorithm>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace
{

using litrity::cli::DiagnosticOutput;

void printUsage(std::string_view executable)
{
    std::cerr << "Litrity development runner\n"
              << "usage:\n"
              << "  " << executable << " check [source.lits|project|module.litb]\n"
              << "  " << executable
              << " run [--vm-tier=portable|quickened] [source.lits|project|module.litb] [-- args...]\n"
              << "  " << executable << " build [project]\n"
              << "  " << executable << " --arguments-file <UTF-8 JSON file>\n";
}

void printProjectError(const litrity::ProjectError& error,
                       DiagnosticOutput& output,
                       litrity::ProjectErrorSource* source = nullptr)
{
    const auto path = litrity::pathToUtf8(error.path);
    litrity::SourceRange range;
    if (source != nullptr && !path.empty() && error.line != 0 && !source->contents.empty() &&
        source->lineOffset <= source->contents.size() && source->contents.size() <= output.sources.maximumSourceBytes())
    {
        // Index the parser's immutable snapshot. A manifest can satisfy its byte
        // limit but exceed the source manager's separate line-index budget.
        try
        {
            const auto id = output.sources.addSource(path, std::move(source->contents));
            range = {id, source->lineOffset, source->lineOffset};
        }
        catch (const std::length_error&)
        {
        }
        catch (const std::bad_alloc&)
        {
        }
    }
    std::string message;
    if (!range.isValid() && !path.empty())
    {
        message = path;
        if (error.line != 0)
        {
            message += ':' + std::to_string(error.line);
        }
        message += ": ";
    }
    message += error.message.empty() ? (error.kind == litrity::ProjectErrorKind::ResourceLimitExceeded
                                            ? "project input exceeds an implementation resource limit"
                                            : "project operation failed")
                                     : error.message;
    output.error(std::move(message), error.code, range);
}

constexpr std::int32_t kSuccessExitCode = 0;
constexpr std::int32_t kSourceFailureExitCode = 1;
constexpr std::int32_t kUsageFailureExitCode = 2;
constexpr std::int32_t kEnvironmentFailureExitCode = 3;
constexpr std::int32_t kBytecodeFailureExitCode = 4;
constexpr std::int32_t kRuntimeTrapExitCode = 70;

litrity::DiagnosticCode bytecodeDiagnosticCode(litrity::BytecodeFileErrorKind kind) noexcept
{
    switch (kind)
    {
    case litrity::BytecodeFileErrorKind::ArtifactStructureInvalid:
        return litrity::DiagnosticCode::ArtifactStructureInvalid;
    case litrity::BytecodeFileErrorKind::ArtifactUnsupported:
        return litrity::DiagnosticCode::ArtifactUnsupported;
    case litrity::BytecodeFileErrorKind::BytecodeVerificationFailed:
        return litrity::DiagnosticCode::BytecodeVerificationFailed;
    case litrity::BytecodeFileErrorKind::FileIoFailure:
        return litrity::DiagnosticCode::ArtifactFileIoFailure;
    case litrity::BytecodeFileErrorKind::ResourceLimitExceeded:
        return litrity::DiagnosticCode::ArtifactResourceLimitExceeded;
    case litrity::BytecodeFileErrorKind::OutOfMemory:
        return litrity::DiagnosticCode::OutOfMemory;
    case litrity::BytecodeFileErrorKind::InternalFailure:
        return litrity::DiagnosticCode::InternalFailure;
    default:
        return litrity::DiagnosticCode::InternalFailure;
    }
}

std::int32_t bytecodeReadExitCode(litrity::BytecodeFileErrorKind kind, DiagnosticOutput& output) noexcept
{
    switch (kind)
    {
    case litrity::BytecodeFileErrorKind::FileIoFailure:
        return kEnvironmentFailureExitCode;
    case litrity::BytecodeFileErrorKind::OutOfMemory:
        return output.internalFailure(litrity::cli::InternalFailureReason::OutOfMemory);
    case litrity::BytecodeFileErrorKind::InternalFailure:
        return output.internalFailure();
    case litrity::BytecodeFileErrorKind::ArtifactStructureInvalid:
    case litrity::BytecodeFileErrorKind::ArtifactUnsupported:
    case litrity::BytecodeFileErrorKind::BytecodeVerificationFailed:
    case litrity::BytecodeFileErrorKind::ResourceLimitExceeded:
        return kBytecodeFailureExitCode;
    }
    return output.internalFailure();
}

std::int32_t bytecodeWriteExitCode(litrity::BytecodeFileErrorKind kind, DiagnosticOutput& output) noexcept
{
    switch (kind)
    {
    case litrity::BytecodeFileErrorKind::FileIoFailure:
        return kEnvironmentFailureExitCode;
    case litrity::BytecodeFileErrorKind::OutOfMemory:
        return output.internalFailure(litrity::cli::InternalFailureReason::OutOfMemory);
    case litrity::BytecodeFileErrorKind::ResourceLimitExceeded:
        return output.internalFailure(litrity::cli::InternalFailureReason::ResourceLimitExceeded);
    case litrity::BytecodeFileErrorKind::ArtifactStructureInvalid:
    case litrity::BytecodeFileErrorKind::ArtifactUnsupported:
    case litrity::BytecodeFileErrorKind::BytecodeVerificationFailed:
    case litrity::BytecodeFileErrorKind::InternalFailure:
        return output.internalFailure();
    }
    return output.internalFailure();
}

std::int32_t projectExitCode(litrity::ProjectErrorKind kind, DiagnosticOutput& output) noexcept
{
    switch (kind)
    {
    case litrity::ProjectErrorKind::FileSystem:
        return kEnvironmentFailureExitCode;
    case litrity::ProjectErrorKind::NotFound:
    case litrity::ProjectErrorKind::InvalidManifest:
    case litrity::ProjectErrorKind::MultipleManifests:
    case litrity::ProjectErrorKind::ResourceLimitExceeded:
        return kSourceFailureExitCode;
    case litrity::ProjectErrorKind::OutOfMemory:
        return output.internalFailure(litrity::cli::InternalFailureReason::OutOfMemory);
    case litrity::ProjectErrorKind::InternalFailure:
        return output.internalFailure();
    }
    return output.internalFailure();
}

std::int32_t sourceLoadExitCode(litrity::SourceLoadErrorKind kind, DiagnosticOutput& output) noexcept
{
    switch (kind)
    {
    case litrity::SourceLoadErrorKind::FileSystem:
        return kEnvironmentFailureExitCode;
    case litrity::SourceLoadErrorKind::ResourceLimitExceeded:
        return kSourceFailureExitCode;
    case litrity::SourceLoadErrorKind::Cancelled:
        output.cancelled = true;
        return kEnvironmentFailureExitCode;
    case litrity::SourceLoadErrorKind::OutOfMemory:
        return output.internalFailure(litrity::cli::InternalFailureReason::OutOfMemory);
    case litrity::SourceLoadErrorKind::InternalFailure:
        return output.internalFailure();
    }
    return output.internalFailure();
}

std::int32_t
invocationExitCode(litrity::VmInvocationErrorKind kind, bool untrustedArtifact, DiagnosticOutput& output) noexcept
{
    switch (kind)
    {
    case litrity::VmInvocationErrorKind::OutOfMemory:
        return output.internalFailure(litrity::cli::InternalFailureReason::OutOfMemory);
    case litrity::VmInvocationErrorKind::InternalFailure:
        return output.internalFailure();
    case litrity::VmInvocationErrorKind::InvalidArgument:
    case litrity::VmInvocationErrorKind::TypeMismatch:
    case litrity::VmInvocationErrorKind::HostCallFailure:
    case litrity::VmInvocationErrorKind::InvalidProgram:
    case litrity::VmInvocationErrorKind::UnsupportedType:
    case litrity::VmInvocationErrorKind::ResourceLimitExceeded:
        if (untrustedArtifact)
        {
            return kBytecodeFailureExitCode;
        }
        return output.internalFailure(litrity::cli::InternalFailureReason::ResourceLimitExceeded);
    }
    return output.internalFailure();
}

std::int32_t reportExecutionFailure(const litrity::VmExecutionError& error,
                                    const litrity::BytecodeProgram& program,
                                    DiagnosticOutput& output,
                                    bool untrustedArtifact,
                                    const litrity::cli::BuildCacheState* cache)
{
    // Load only named frames on a cached run. Recursive frames share one snapshot.
    std::unordered_map<litrity::SourceId, litrity::SourceId> loaded;
    const auto location = [&](litrity::SourceRange range)
    {
        if (cache != nullptr && range.isValid())
        {
            const auto& paths = cache->cached->sourcePaths;
            if (range.sourceId >= paths.size())
            {
                return litrity::SourceRange{};
            }
            auto [slot, inserted] = loaded.try_emplace(range.sourceId, litrity::kInvalidSourceId);
            if (inserted)
            {
                slot->second = cache->loadDiagnosticSource(output.sources, paths[range.sourceId]);
            }
            range.sourceId = slot->second;
        }
        return range;
    };
    if (const auto* invocation = std::get_if<litrity::VmInvocationError>(&error))
    {
        output.error("Litrity invocation error: " + invocation->message,
                     litrity::runtimeInvocationDiagnosticCode(*invocation),
                     location(invocation->range));
        return invocationExitCode(invocation->kind, untrustedArtifact, output);
    }
    const auto& trap = std::get<litrity::RuntimeTrap>(error);
    litrity::Diagnostic diagnostic{
        .code = litrity::runtimeTrapDiagnosticCode(trap.kind),
        .range = location(trap.range),
        .message = "Litrity runtime error: " + trap.message,
    };
    diagnostic.related.reserve(trap.callStack.size() + 2);
    diagnostic.related.push_back({.message = "category: " + std::string(litrity::runtimeTrapCategoryName(trap.kind))});
    const auto functionName = [&](litrity::IrFunctionId function) -> std::string
    {
        return function < program.functions.size() ? std::string(program.functions[function].name) : "<unknown>";
    };
    diagnostic.related.push_back({.range = diagnostic.range, .message = "function: " + functionName(trap.function)});
    for (std::size_t index = 1; index < trap.callStack.size(); ++index)
    {
        const auto& frame = trap.callStack[index];
        diagnostic.related.push_back(
            {.range = location(frame.range), .message = "called from: " + functionName(frame.function)});
    }
    output.diagnostics.report(std::move(diagnostic));
    if (trap.kind == litrity::RuntimeTrapKind::InvalidBytecode)
    {
        return litrity::cli::kInternalFailureExitCode;
    }
    return kRuntimeTrapExitCode;
}

std::int32_t runProgram(const litrity::BytecodeProgram& program,
                        std::span<const std::string_view> arguments,
                        litrity::detail::QuickeningOptions quickening,
                        DiagnosticOutput& output,
                        bool untrustedArtifact,
                        const litrity::VerifiedBytecodeArtifact* verified = nullptr,
                        const litrity::cli::BuildCacheState* cache = nullptr)
{
    auto nativeCalls = litrity::interop::connectStaticNativeProviders(program.nativeBindings,
                                                                      litrity::interop::linkedNativeProviders());
    if (!nativeCalls)
    {
        using enum litrity::interop::NativeCallErrorKind;
        litrity::DiagnosticCode code;
        switch (nativeCalls.error().kind)
        {
        case MissingSymbol:
            code = litrity::DiagnosticCode::NativeProviderSymbolMissing;
            break;
        case SignatureMismatch:
            code = litrity::DiagnosticCode::NativeProviderSignatureMismatch;
            break;
        case InvalidArgument:
            code = litrity::DiagnosticCode::InvalidNativeProviderArguments;
            break;
        case ResourceLimit:
            code = litrity::DiagnosticCode::NativeProviderResourceLimitExceeded;
            break;
        case OutOfMemory:
            return output.internalFailure(litrity::cli::InternalFailureReason::OutOfMemory);
        default:
            return output.internalFailure();
        }
        output.error("native bindings require matching compiled static providers", code);
        return kEnvironmentFailureExitCode;
    }
    const litrity::VmExecutionOptions options{.nativeCalls = *nativeCalls, .quickening = quickening};
    auto session = verified ? litrity::VmExecutionSession::create(*verified, options)
                            : litrity::VmExecutionSession::create(program, options);
    if (!session)
    {
        return reportExecutionFailure(session.error(), program, output, untrustedArtifact, cache);
    }
    const auto result = session->runEntry(arguments);
    if (!result)
    {
        return reportExecutionFailure(result.error(), program, output, untrustedArtifact, cache);
    }
    output.programReturned = true;
    return *result;
}

std::int32_t reportBuildError(const litrity::cli::AutomaticBuildError& error, DiagnosticOutput& output)
{
    if (!error.diagnosticReport.empty())
    {
        const bool compilerFailed = error.kind == litrity::cli::AutomaticBuildErrorKind::Compilation;
        const auto status = output.adoptBuildReport(error.diagnosticReport, compilerFailed);
        if (compilerFailed && status)
        {
            return *status;
        }
    }
    auto message = error.detail;
    if (!error.log.empty())
    {
        message += "\nLog: " + litrity::pathToUtf8(error.log);
    }
    if (error.kind == litrity::cli::AutomaticBuildErrorKind::UnsupportedBinding)
    {
        litrity::SourceRange range;
        if (error.byteOffset >= 0 && error.header.is_absolute())
        {
            if (const auto source = output.sources.loadFile(error.header))
            {
                const auto offset = static_cast<std::size_t>(error.byteOffset);
                if (offset <= output.sources.contents(*source).size())
                {
                    range = {*source, offset, offset};
                }
            }
        }
        output.error(std::move(message), litrity::DiagnosticCode::UnsupportedNativeBinding, range);
        return kSourceFailureExitCode;
    }
    output.error(std::move(message), litrity::DiagnosticCode::NativeBuildEnvironmentFailure);
    return error.kind == litrity::cli::AutomaticBuildErrorKind::Source     ? kSourceFailureExitCode
           : error.kind == litrity::cli::AutomaticBuildErrorKind::Internal ? output.internalFailure()
                                                                           : kEnvironmentFailureExitCode;
}

std::int32_t runBuiltProject(const litrity::cli::BuildCacheState& cache,
                             const litrity::ProjectManifest& project,
                             const std::filesystem::path& executable,
                             std::span<const std::string_view> arguments,
                             litrity::detail::QuickeningOptions quickening,
                             DiagnosticOutput& output)
{
    const auto& built = *cache.cached;
    if (built.strategy == "bytecode")
    {
        auto artifact = litrity::VerifiedBytecodeArtifact::read(built.file);
        if (!artifact)
        {
            output.error("could not read built bytecode: " + artifact.error().message,
                         bytecodeDiagnosticCode(artifact.error().kind));
            return bytecodeReadExitCode(artifact.error().kind, output);
        }
        if (artifact->artifact().kind != litrity::BytecodeArtifactKind::Executable)
        {
            output.error("library bytecode cannot be run directly", litrity::DiagnosticCode::ArtifactUnsupported);
            return kSourceFailureExitCode;
        }
        return runProgram(artifact->artifact().program, arguments, quickening, output, true, &*artifact, &cache);
    }
    std::error_code error;
    const auto workingDirectory = std::filesystem::current_path(error);
    if (error)
    {
        output.error("could not determine the execution directory: " + error.message(),
                     litrity::DiagnosticCode::CurrentDirectoryUnavailable);
        return kEnvironmentFailureExitCode;
    }
    const auto result = litrity::cli::automaticRun({.application = built.file,
                                                    .work = litrity::projectBuildOutputDirectory(project) / ".litrity",
                                                    .workingDirectory = workingDirectory,
                                                    .executable = executable,
                                                    .arguments = arguments,
                                                    .quickened = quickening.enabled});
    if (!result)
    {
        return reportBuildError(result.error(), output);
    }
    if (result->kind == litrity::cli::AutomaticRunKind::Returned)
    {
        output.programReturned = true;
        return result->value;
    }
    const auto& failure = result->failure;
    std::unordered_map<litrity::SourceId, litrity::SourceId> loaded;
    const auto sourceLocation = [&](const auto& frame, std::string_view sourcePath = {}) -> litrity::SourceRange
    {
        auto id = litrity::kInvalidSourceId;
        if (!sourcePath.empty())
        {
            id = cache.loadDiagnosticSource(output.sources, litrity::pathFromUtf8(sourcePath));
        }
        else if (frame.source < built.sourcePaths.size())
        {
            auto [slot, inserted] = loaded.try_emplace(frame.source, litrity::kInvalidSourceId);
            if (inserted)
            {
                slot->second = cache.loadDiagnosticSource(output.sources, built.sourcePaths[frame.source]);
            }
            id = slot->second;
        }
        if (id == litrity::kInvalidSourceId || frame.end > output.sources.contents(id).size())
        {
            return {};
        }
        return {id, static_cast<std::size_t>(frame.begin), static_cast<std::size_t>(frame.end)};
    };
    const auto range = sourceLocation(failure, failure.sourcePath);
    litrity::Diagnostic diagnostic{
        .code = failure.code, .range = range, .message = "Litrity runtime error: " + failure.message};
    diagnostic.related.reserve(failure.callers.size() + 3);
    if (!failure.function.empty())
    {
        diagnostic.related.push_back({.range = range, .message = "function: " + failure.function});
    }
    for (const auto& caller : failure.callers)
    {
        diagnostic.related.push_back(
            {.range = sourceLocation(caller),
             .message = "called from: " + (caller.function.empty() ? std::string("<unknown>") : caller.function)});
    }
    if (failure.traceIncomplete)
    {
        diagnostic.related.push_back({.message = "runtime diagnostic details were truncated"});
    }
    if (failure.foreignStatus)
    {
        diagnostic.related.push_back({.message = "foreign status: " + std::to_string(*failure.foreignStatus)});
    }
    output.diagnostics.report(std::move(diagnostic));
    return result->kind == litrity::cli::AutomaticRunKind::Internal ? output.internalFailure() : kRuntimeTrapExitCode;
}

std::int32_t executeCommand(std::span<const std::string_view> arguments, DiagnosticOutput& output)
{
    std::size_t argumentCount = arguments.size();
    if (argumentCount < 2)
    {
        output.usageError("invalid command-line usage; expected check, run or build");
        return kUsageFailureExitCode;
    }

    const std::string_view command = arguments[1];
    if (command != "check" && command != "run" && command != "build")
    {
        output.usageError("invalid command-line usage or option combination");
        return kUsageFailureExitCode;
    }

    litrity::detail::QuickeningOptions quickening;
    // A runner control, not language syntax or artifact metadata. Only the
    // leading run option is interpreted; tokens after -- belong to the program.
    std::vector<std::string_view> normalizedArguments;
    bool explicitVmTier = false;
    if (command == "run" && argumentCount > 2 && arguments[2].starts_with("--vm-tier="))
    {
        const auto tier = arguments[2].substr(std::string_view("--vm-tier=").size());
        if (tier != "portable" && tier != "quickened")
        {
            output.usageError("invalid command-line usage or option combination");
            return kUsageFailureExitCode;
        }
        quickening.enabled = tier == "quickened";
        explicitVmTier = true;
        normalizedArguments.reserve(argumentCount - 1);
        normalizedArguments.insert(normalizedArguments.end(), arguments.begin(), arguments.begin() + 2);
        normalizedArguments.insert(normalizedArguments.end(), arguments.begin() + 3, arguments.end());
        arguments = normalizedArguments;
        argumentCount = arguments.size();
    }
    std::size_t separatorIndex = argumentCount;
    for (std::size_t index = 2; index < argumentCount; ++index)
    {
        if (std::string_view(arguments[index]) == "--")
        {
            separatorIndex = index;
            break;
        }
    }
    bool inputProvided = false;
    std::size_t runtimeArgumentBegin = argumentCount;
    if (command == "check" || command == "build")
    {
        if (separatorIndex != argumentCount || argumentCount > 3)
        {
            output.usageError("invalid command-line usage or option combination");
            return kUsageFailureExitCode;
        }
        inputProvided = argumentCount == 3;
    }
    else if (separatorIndex != argumentCount)
    {
        if (separatorIndex > 3)
        {
            output.usageError("invalid command-line usage or option combination");
            return kUsageFailureExitCode;
        }
        inputProvided = separatorIndex == 3;
        runtimeArgumentBegin = separatorIndex + 1;
    }
    else
    {
        if (argumentCount > 3)
        {
            output.usageError("invalid command-line usage or option combination");
            return kUsageFailureExitCode;
        }
        inputProvided = argumentCount == 3;
    }
    const auto runtimeArguments = arguments.subspan(runtimeArgumentBegin);

    std::filesystem::path sourcePath;
    std::filesystem::path sourceRoot;
    bool projectInput = !inputProvided;
    std::filesystem::path inputPath;
    if (inputProvided)
    {
        inputPath = litrity::pathFromUtf8(arguments[2]);
    }
    else
    {
        std::error_code currentPathError;
        inputPath = std::filesystem::current_path(currentPathError);
        if (currentPathError)
        {
            output.error("could not determine the current directory: " + currentPathError.message(),
                         litrity::DiagnosticCode::CurrentDirectoryUnavailable);
            return kEnvironmentFailureExitCode;
        }
    }
    const bool bytecodeInput = inputProvided && inputPath.extension() == ".litb";
    std::error_code pathError;
    if (inputProvided && (std::filesystem::is_directory(inputPath, pathError) || inputPath.extension() == ".litsproj"))
    {
        projectInput = true;
    }
    if (command == "build" && !projectInput)
    {
        output.usageError(std::string(command) + " requires a project directory or .litsproj file");
        return kUsageFailureExitCode;
    }

    if (bytecodeInput)
    {
        const auto reportArtifactError = [&](const litrity::BytecodeFileError& error)
        {
            if (!error.message.empty())
            {
                output.error(litrity::pathToUtf8(inputPath) + ": bytecode error at byte " +
                                 std::to_string(error.offset) + ": " + error.message,
                             bytecodeDiagnosticCode(error.kind));
            }
            else if (error.kind == litrity::BytecodeFileErrorKind::ResourceLimitExceeded)
            {
                output.error("bytecode error: artifact exceeds an implementation resource limit",
                             litrity::DiagnosticCode::ArtifactResourceLimitExceeded);
            }
            return bytecodeReadExitCode(error.kind, output);
        };
        if (command == "check")
        {
            const auto artifact = litrity::readBytecodeArtifactFile(inputPath);
            return artifact ? kSuccessExitCode : reportArtifactError(artifact.error());
        }
        auto artifact = litrity::VerifiedBytecodeArtifact::read(inputPath);
        if (!artifact)
        {
            return reportArtifactError(artifact.error());
        }
        if (artifact->artifact().kind != litrity::BytecodeArtifactKind::Executable)
        {
            output.error("library bytecode cannot be run directly", litrity::DiagnosticCode::ArtifactUnsupported);
            return kSourceFailureExitCode;
        }
        return runProgram(artifact->artifact().program, runtimeArguments, quickening, output, true, &*artifact);
    }

    std::optional<litrity::ProjectManifest> project;
    if (projectInput)
    {
        const bool explicitManifest = inputPath.extension() == ".litsproj";
        auto searchPath = explicitManifest ? inputPath.parent_path() : std::move(inputPath);
        if (searchPath.empty())
        {
            searchPath = ".";
        }
        const auto manifestPath = explicitManifest ? litrity::discoverProjectManifest(searchPath, {}, inputPath)
                                                   : litrity::discoverProjectManifest(searchPath);
        if (!manifestPath)
        {
            printProjectError(manifestPath.error(), output);
            return projectExitCode(manifestPath.error().kind, output);
        }
        litrity::ProjectErrorSource manifestSource;
        auto loadedProject = litrity::loadProjectManifest(*manifestPath, &manifestSource);
        if (!loadedProject)
        {
            output.projectRoot = manifestPath->parent_path();
            printProjectError(loadedProject.error(), output, &manifestSource);
            return projectExitCode(loadedProject.error().kind, output);
        }
        output.projectRoot = loadedProject->manifestPath.parent_path();
        project = std::move(*loadedProject);
        if (command == "run" && project->kind == litrity::ProjectKind::Library)
        {
            output.error("library projects cannot be run", litrity::DiagnosticCode::LibraryProjectCannotRun);
            return kSourceFailureExitCode;
        }
    }
    else
    {
        sourcePath = std::move(inputPath);
        if (sourcePath.has_parent_path())
        {
            sourceRoot = sourcePath.parent_path();
        }
        else
        {
            std::error_code currentPathError;
            sourceRoot = std::filesystem::current_path(currentPathError);
            if (currentPathError)
            {
                output.error("could not determine the current directory: " + currentPathError.message(),
                             litrity::DiagnosticCode::CurrentDirectoryUnavailable);
                return kEnvironmentFailureExitCode;
            }
        }
        const auto discovered = litrity::discoverProjectManifest(sourceRoot);
        if (discovered)
        {
            litrity::ProjectErrorSource manifestSource;
            auto loadedProject = litrity::loadProjectManifest(*discovered, &manifestSource);
            if (!loadedProject)
            {
                output.projectRoot = discovered->parent_path();
                printProjectError(loadedProject.error(), output, &manifestSource);
                return projectExitCode(loadedProject.error().kind, output);
            }
            sourceRoot = std::move(loadedProject->sourceRoot);
            output.projectRoot = loadedProject->manifestPath.parent_path();
        }
        else if (discovered.error().kind != litrity::ProjectErrorKind::NotFound)
        {
            printProjectError(discovered.error(), output);
            return projectExitCode(discovered.error().kind, output);
        }
    }

    auto& sources = output.sources;
    auto& diagnostics = output.diagnostics;
    if (project && (command == "build" || command == "run"))
    {
        if (command == "run" && explicitVmTier && project->target != litrity::ProjectBuildTarget::Vm)
        {
            output.usageError("--vm-tier applies only to VM execution");
            return kUsageFailureExitCode;
        }
        const auto executable = litrity::pathFromUtf8(arguments[0]);
        auto cache = litrity::cli::prepareBuildCache(*project, executable);
        if (command == "run")
        {
            if (!cache.cached)
            {
                output.error("project has no current build result; run litrity build \"" +
                                 litrity::pathToUtf8(project->manifestPath) + "\" first",
                             litrity::DiagnosticCode::ProjectBuildRequired);
                return kEnvironmentFailureExitCode;
            }
            return runBuiltProject(cache, *project, executable, runtimeArguments, quickening, output);
        }
        const auto finishBuild = [&](litrity::cli::AutomaticBuildResult result) -> std::int32_t
        {
            if (!result.diagnosticReport.empty() && !output.adoptBuildReport(result.diagnosticReport, false))
            {
                output.error("invalid automatic compiler diagnostic report",
                             litrity::DiagnosticCode::NativeBuildEnvironmentFailure);
                return kEnvironmentFailureExitCode;
            }
            if (result.sourcePaths.empty())
            {
                result.sourcePaths.reserve(sources.sourceCount());
                for (std::size_t index = 0; index < sources.sourceCount(); ++index)
                {
                    const auto source = static_cast<litrity::SourceId>(index);
                    result.sourcePaths.push_back(sources.isBundled(source)
                                                     ? std::filesystem::path{}
                                                     : litrity::pathFromUtf8(sources.path(source)));
                }
            }
            if (!litrity::cli::publishBuildCache(cache, result))
            {
                output.error("build finished but its dependency receipt could not be recorded; inputs may have changed "
                             "during compilation, dependency information may be incomplete, or the output directory "
                             "may be unavailable; retry litrity build",
                             litrity::DiagnosticCode::ProjectBuildRequired);
                return kEnvironmentFailureExitCode;
            }
            std::cout << litrity::pathToUtf8(result.file) << '\n';
            return kSuccessExitCode;
        };
        if (cache.cached && !diagnostics.warningsAsErrors())
        {
            std::cout << litrity::pathToUtf8(cache.cached->file) << '\n';
            return kSuccessExitCode;
        }
        const auto automaticBuild = [&](const std::filesystem::path& bundle = {}) -> std::int32_t
        {
            auto result = litrity::cli::automaticBuild(
                {.manifest = project->manifestPath,
                 .work = litrity::projectBuildOutputDirectory(*project) / ".litrity",
                 .configuration =
                     project->configuration == litrity::ProjectBuildConfigurationName::Debug ? "Debug" : "Release",
                 .executable = executable,
                 .bundle = bundle,
                 .forceRebuild = cache.forceRebuild,
                 .jsonToStandardError = output.json && (output.destination.empty() || output.destination == "-"),
                 .jsonDiagnostics = output.json,
                 .warningsAsErrors = diagnostics.warningsAsErrors()});
            if (!result)
            {
                return reportBuildError(result.error(), output);
            }
            return finishBuild(std::move(*result));
        };
        const auto discovery = litrity::discoverNativeProjectBuild(sources, *project, diagnostics);
        if (!discovery)
        {
            if (diagnostics.diagnostics().empty())
            {
                output.error("project discovery failed before a source diagnostic could be retained",
                             litrity::compileFailureDiagnosticCode(discovery.error().kind));
            }
            return output.compileExitCode(discovery.error().kind);
        }
        const bool nativeInputs = std::ranges::any_of(discovery->projects,
                                                      [](const auto& selected)
                                                      {
                                                          return !selected.native.headers.empty() ||
                                                                 !selected.native.sources.empty() ||
                                                                 !selected.native.libraries.empty();
                                                      });
        if (nativeInputs)
        {
            return automaticBuild();
        }
        if (project->target == litrity::ProjectBuildTarget::Vm)
        {
            auto artifact = litrity::compileVmProjectArtifact(sources, *project, diagnostics);
            if (!artifact)
            {
                if (artifact.error().kind == litrity::CompileFailureKind::ResourceLimitExceeded &&
                    diagnostics.diagnostics().empty())
                {
                    output.error("compilation exceeds an implementation resource limit",
                                 litrity::DiagnosticCode::CompilerResourceLimitExceeded);
                }
                if (diagnostics.diagnostics().empty())
                {
                    output.error("compilation failed before a source diagnostic could be retained",
                                 litrity::compileFailureDiagnosticCode(artifact.error().kind));
                }
                return output.compileExitCode(artifact.error().kind);
            }

            const std::filesystem::path outputDirectory = litrity::projectBuildOutputDirectory(*project);
            std::error_code directoryError;
            std::filesystem::create_directories(outputDirectory, directoryError);
            if (directoryError)
            {
                output.error(litrity::pathToUtf8(outputDirectory) +
                                 ": could not create VM build output directory: " + directoryError.message(),
                             litrity::DiagnosticCode::BuildOutputDirectoryFailure);
                return kEnvironmentFailureExitCode;
            }
            std::filesystem::path artifactPath = outputDirectory / (project->name + ".litb");
            const auto written = litrity::writeBytecodeArtifactFile(artifactPath, *artifact);
            if (!written)
            {
                if (!written.error().message.empty())
                {
                    output.error(litrity::pathToUtf8(artifactPath) + ": bytecode error at byte " +
                                     std::to_string(written.error().offset) + ": " + written.error().message,
                                 bytecodeDiagnosticCode(written.error().kind));
                }
                return bytecodeWriteExitCode(written.error().kind, output);
            }
            return finishBuild(
                {.file = std::move(artifactPath),
                 .strategy = "bytecode",
                 .configuration =
                     project->configuration == litrity::ProjectBuildConfigurationName::Debug ? "Debug" : "Release",
                 .outputKind = project->kind == litrity::ProjectKind::Library ? "library" : "executable"});
        }
        std::optional<litrity::PublicInterface> interface;
        const auto typed = litrity::compileProjectToTypedIr(
            sources, *project, diagnostics, {}, project->kind == litrity::ProjectKind::Library ? &interface : nullptr);
        if (!typed)
        {
            if (diagnostics.diagnostics().empty())
            {
                output.error("compilation failed before a source diagnostic could be retained",
                             litrity::compileFailureDiagnosticCode(typed.error().kind));
            }
            return output.compileExitCode(typed.error().kind);
        }
        const auto bundle = litrity::writeCppSourceBundle(**typed, *project, interface ? &*interface : nullptr);
        if (!bundle)
        {
            return output.reportedCompileExitCode(litrity::reportCppEmissionError(diagnostics, bundle.error()));
        }
        return automaticBuild(*bundle);
    }

    std::expected<litrity::BytecodeProgram, litrity::CompileFailure> program =
        std::unexpected(litrity::CompileFailure{});
    if (project)
    {
        program = litrity::compileProject(sources, *project, diagnostics);
    }
    else
    {
        const auto sourceId = sources.loadFile(sourcePath);
        if (!sourceId)
        {
            const auto& error = sourceId.error();
            if (error.kind == litrity::SourceLoadErrorKind::FileSystem ||
                error.kind == litrity::SourceLoadErrorKind::ResourceLimitExceeded)
            {
                const auto& path = error.path.empty() ? sourcePath : error.path;
                const std::string_view message = !error.message.empty() ? std::string_view(error.message)
                                                 : error.kind == litrity::SourceLoadErrorKind::FileSystem
                                                     ? "could not resolve or read source file"
                                                     : "source input exceeds an implementation resource limit";
                output.error(litrity::pathToUtf8(path) + ": " + std::string(message), error.code);
            }
            return sourceLoadExitCode(sourceId.error().kind, output);
        }
        program = litrity::compileModuleTree(sources, *sourceId, sourceRoot, diagnostics);
    }
    if (!program)
    {
        if (program.error().kind == litrity::CompileFailureKind::ResourceLimitExceeded &&
            diagnostics.diagnostics().empty())
        {
            output.error("compilation exceeds an implementation resource limit",
                         litrity::DiagnosticCode::CompilerResourceLimitExceeded);
        }
        if (diagnostics.diagnostics().empty())
        {
            output.error("compilation failed before a source diagnostic could be retained",
                         litrity::compileFailureDiagnosticCode(program.error().kind));
        }
        return output.compileExitCode(program.error().kind);
    }

    if (command == "check")
    {
        return kSuccessExitCode;
    }

    return runProgram(*program, runtimeArguments, quickening, output, false);
}

int runCli(std::span<const std::string_view> arguments)
{
    DiagnosticOutput output;
    std::int32_t exitCode = litrity::cli::kInternalFailureExitCode;
    try
    {
        constexpr std::string_view formatPrefix = "--diagnostics=";
        constexpr std::string_view outputPrefix = "--diagnostics-output=";
        bool formatSeen = false;
        bool destinationSeen = false;
        bool warningsSeen = false;
        bool invalid = false;
        std::size_t optionCount = 0;
        std::size_t optionEnd = arguments.size();

        for (std::size_t index = 1; index < arguments.size(); ++index)
        {
            const auto argument = arguments[index];
            if (argument == "--")
            {
                optionEnd = index;
                break;
            }
            if (argument.starts_with(formatPrefix))
            {
                const auto format = argument.substr(formatPrefix.size());
                invalid = invalid || formatSeen || format != "json";
                formatSeen = true;
                output.json = output.json || format == "json";
                ++optionCount;
            }
            else if (argument.starts_with(outputPrefix))
            {
                invalid = invalid || destinationSeen;
                destinationSeen = true;
                output.destination = argument.substr(outputPrefix.size());
                invalid = invalid || output.destination.empty();
                ++optionCount;
            }
            else if (argument == "--warnings-as-errors")
            {
                invalid = invalid || warningsSeen;
                warningsSeen = true;
                ++optionCount;
            }
            else if (argument.starts_with("--") && !argument.starts_with("--vm-tier="))
            {
                invalid = true;
            }
        }

        // Preserve the allocation-free argument view when no options are removed.
        std::vector<std::string_view> normalized;
        if (optionCount != 0)
        {
            normalized.reserve(arguments.size() - optionCount);
            for (std::size_t index = 0; index < arguments.size(); ++index)
            {
                const auto argument = arguments[index];
                if (index > 0 && index < optionEnd &&
                    (argument.starts_with(formatPrefix) || argument.starts_with(outputPrefix) ||
                     argument == "--warnings-as-errors"))
                {
                    continue;
                }
                normalized.push_back(argument);
            }
            arguments = normalized;
        }

        output.command = arguments.size() > 1 ? arguments[1] : std::string_view{};
        output.diagnostics.setWarningsAsErrors(warningsSeen);
        output.diagnostics.enableModuleOrder();
        if (invalid)
        {
            output.usageError("invalid diagnostic option or option combination");
            exitCode = kUsageFailureExitCode;
        }
        else
        {
            exitCode = executeCommand(arguments, output);
        }
    }
    catch (const std::bad_alloc&)
    {
        exitCode = output.internalFailure(litrity::cli::InternalFailureReason::OutOfMemory);
    }
    catch (const std::length_error&)
    {
        exitCode = output.internalFailure(litrity::cli::InternalFailureReason::ResourceLimitExceeded);
    }
    catch (...)
    {
        exitCode = output.internalFailure();
    }
    // Preserve the language's full i32 result through JSON rendering before the host int return boundary.
    return static_cast<int>(output.finish(exitCode));
}

} // namespace

int litrity::cli::runCommandLine(std::span<const std::string_view> arguments)
{
    for (std::size_t index = 1; index < arguments.size(); ++index)
    {
        if (!unicode::isValidUtf8(arguments[index]) || arguments[index].find('\0') != std::string_view::npos)
        {
            writeImmediateDiagnostic(DiagnosticCode::InvalidCommandLineEncoding,
                                     "command-line arguments must be UTF-8 without NUL; "
                                     "use --arguments-file with an ASCII file path for native encodings");
            return kUsageFailureExitCode;
        }
    }
    if (arguments.size() > 1 && arguments[1] == "--arguments-file")
    {
        if (arguments.size() != 3)
        {
            printUsage(arguments[0]);
            writeImmediateDiagnostic(DiagnosticCode::InvalidCommandLineUsage,
                                     "--arguments-file requires exactly one file path");
            return kUsageFailureExitCode;
        }
        return runArgumentFile(arguments[2], arguments[0], runCli);
    }
    return runCli(arguments);
}
