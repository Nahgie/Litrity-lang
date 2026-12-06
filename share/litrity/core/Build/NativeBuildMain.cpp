#include "Build/NativeBuildPlan.h"
#include "Build/NativeIntegerLeaf.h"
#include "CLI/DiagnosticOutput.h"
#include "CLI/ArgumentFile.h"
#include "CLI/CliGuard.h"
#include "Cpp/SourceBundle.h"
#include "Interop/NativePreparation.h"
#include "Runtime/PhysicalSize.h"
#include "Runtime/UnicodeCore.h"
#include "Support/Json.h"
#include "Support/PathEncoding.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <iostream>
#include <stdexcept>

namespace litrity::build
{
namespace
{
void require(bool condition, std::string_view message)
{
    if (!condition)
    {
        throw std::runtime_error(std::string(message));
    }
}

ProjectManifest projectAt(const std::filesystem::path& path)
{
    auto project = loadProjectManifest(path);
    if (!project)
    {
        throw std::runtime_error(pathToUtf8(path) + ":" + std::to_string(project.error().line) + ": " +
                                 project.error().message);
    }
    return std::move(*project);
}

void showDiagnostics(const SourceManager& sources, const DiagnosticSink& diagnostics)
{
    for (const auto& diagnostic : diagnostics.diagnostics())
    {
        if (sources.contains(diagnostic.range.sourceId))
        {
            const auto position = sources.position(diagnostic.range.sourceId, diagnostic.range.beginOffset);
            std::cerr << sources.path(diagnostic.range.sourceId) << ':' << position.line << ':' << position.byteColumn
                      << ": ";
        }

        const auto code = diagnosticCodeText(diagnostic.code);
        std::cerr << diagnosticSeverityName(diagnostic.effectiveSeverity) << ' '
                  << std::string_view(code.data(), code.size() - 1) << ": " << diagnostic.message << '\n';
    }
}

std::string headerInclude(const std::filesystem::path& path)
{
    auto value = pathToUtf8(path);
    std::ranges::replace(value, '\\', '/');
    require(value.find_first_of("\"\r\n") == std::string::npos, "header path cannot be represented by #include");
    return "#include \"" + value + "\"\n";
}

void createPlan(std::span<const std::string_view> arguments)
{
    require(arguments.size() == 5 || arguments.size() == 6,
            "usage: plan <manifest> <work> <target> <Debug|Release> [standard]");

    NativeBuildPlan plan;
    plan.manifest = std::filesystem::canonical(pathFromUtf8(arguments[0]));
    plan.work = std::filesystem::weakly_canonical(std::filesystem::absolute(pathFromUtf8(arguments[1])));
    plan.target = arguments[2];
    plan.configuration = arguments[3];
    plan.standard = arguments.size() == 6 ? arguments[4] : "23";
    const auto tool = arguments.back();

    require(plan.configuration == "Debug" || plan.configuration == "Release", "configuration must be Debug or Release");
    std::uint32_t standard = 0;
    const auto parsed = std::from_chars(plan.standard.data(), plan.standard.data() + plan.standard.size(), standard);
    require(parsed.ec == std::errc{} && parsed.ptr == plan.standard.data() + plan.standard.size() && standard >= 23 &&
                standard != 98,
            "automatic native builds require C++23 or a newer standard mode");
    require(plan.target.find_first_of("\r\n") == std::string::npos, "invalid target triple");

    plan.toolIdentity = hashBuildFile(pathFromUtf8(tool));
    auto root = projectAt(plan.manifest);
    plan.name = root.name;
    plan.strategy = root.target == ProjectBuildTarget::Vm ? "vm" : "native";
    switch (root.output)
    {
    case ProjectOutputKind::Executable:
        plan.outputKind = "executable";
        break;
    case ProjectOutputKind::StaticLibrary:
        plan.outputKind = "static";
        break;
    case ProjectOutputKind::SharedLibrary:
        plan.outputKind = "shared";
        break;
    }

    SourceManager sources;
    DiagnosticSink diagnostics;
    auto discovery = discoverNativeProjectBuild(sources, root, diagnostics);
    showDiagnostics(sources, diagnostics);
    require(discovery.has_value(), "native project discovery failed");

    plan.sources = std::move(discovery->sources);
    for (auto& project : discovery->projects)
    {
        require(plan.target.empty() || project.native.targetTriple.empty() ||
                    project.native.targetTriple == plan.target,
                "declared native target differs from the selected inspector target: " + project.name);
        project.native.targetTriple = plan.target;
        const auto index = plan.projects.size();
        for (auto& header : project.native.headers)
        {
            plan.headers.emplace_back(index, std::move(header));
        }
        project.native.headers.clear();
        plan.projects.emplace_back(std::move(project.manifestPath), std::move(project.name), std::move(project.native));
    }

    const auto planBytes = writeNativeBuildPlan(plan);
    for (std::size_t index = 0; index < plan.headers.size(); ++index)
    {
        writeBuildFile(headerBuildPath(plan, index, "inspection"),
                       headerInclude(pathFromUtf8(plan.headers[index].configuration.path)));
    }
    writeBuildFile(plan.work / "plan.json", planBytes);
}

std::size_t headerIndex(std::string_view argument, const NativeBuildPlan& plan)
{
    std::size_t index = 0;
    const auto parsed = std::from_chars(argument.data(), argument.data() + argument.size(), index);
    require(parsed.ec == std::errc{} && parsed.ptr == argument.data() + argument.size() && index < plan.headers.size(),
            "invalid native header index");
    return index;
}

int createProbe(const NativeBuildPlan& plan, std::size_t index)
{
    require(!plan.target.empty(), "native probe requires the inspected compiler target");
    const auto& header = plan.headers[index].configuration;
    const auto path = pathFromUtf8(header.path);
    const auto ast = readBuildFile(headerBuildPath(plan, index, "ast"),
                                   runtime::physicalSizeLimit(std::uint64_t{128} * 1024U * 1024U));
    auto declarations = interop::inspectNativeAst(ast, path, headerBuildPath(plan, index, "inspection"));
    if (!declarations)
    {
        throw std::runtime_error(declarations.error().detail);
    }
    for (const auto& unsupported : declarations->unsupported)
    {
        std::cerr << header.path << ':' << unsupported.line << ": " << unsupported.name << ": " << unsupported.detail
                  << '\n';
    }
    if (!declarations->unsupported.empty())
    {
        // The build broker transports this record only for a rejected probe.
        // stderr above retains every declaration, including additional failures.
        const auto& first = declarations->unsupported.front();
        std::string report = "{\"schema\":1,\"offset\":" + std::to_string(first.byteOffset);
        appendBuildString(report, "header", header.path);
        appendBuildString(report, "detail", first.name + ": " + first.detail);
        std::cout << report << "}\n";
        std::cerr
            << "header has unsupported declarations; expose supported functions through a native_src wrapper header\n";
        return 65;
    }
    require(!declarations->functions.empty(), "native header contains no supported functions: " + header.path);
    auto probe = interop::emitNativeProbe(header, path, plan.target, declarations->functions);
    if (!probe)
    {
        throw std::runtime_error(probe.error().detail);
    }
    writeBuildFile(headerBuildPath(plan, index, "probe"), *probe);
    return 0;
}

void createProviders(const NativeBuildPlan& plan)
{
    require(plan.headers.empty() || !plan.target.empty(), "native providers require the inspected compiler target");
    std::vector<interop::PreparedNativeHeader> prepared;
    std::vector<std::filesystem::path> paths;
    prepared.reserve(plan.headers.size());
    paths.reserve(plan.headers.size());
    for (const auto& header : plan.headers)
    {
        auto metadata = interop::loadPreparedNativeHeader(
            plan.projects[header.project].manifest, header.configuration, plan.target);
        if (!metadata)
        {
            throw std::runtime_error(header.configuration.path + ": " + metadata.error().detail);
        }
        prepared.push_back(std::move(*metadata));
        paths.push_back(pathFromUtf8(header.configuration.path));
    }
    std::vector<interop::NativePreparedInput> inputs;
    inputs.reserve(plan.headers.size());
    for (std::size_t index = 0; index < plan.headers.size(); ++index)
    {
        const auto& header = plan.headers[index];
        const auto& project = plan.projects[header.project];
        inputs.push_back(
            {header.configuration, paths[index], prepared[index], project.name, project.configuration.compileOptions});
    }
    auto providers = interop::emitNativeProviders(plan.name, inputs);
    if (!providers)
    {
        throw std::runtime_error(providers.error().detail);
    }
    require(providers->headers.size() == plan.headers.size(), "native provider output count mismatch");
    for (std::size_t index = 0; index < providers->headers.size(); ++index)
    {
        writeBuildFile(headerBuildPath(plan, index, "providerSource"), providers->headers[index].source);
    }
    writeBuildFile(plan.work / "NativeProviders.cpp", providers->table);
}

std::string vmRunner(std::span<const std::byte> artifact)
{
    std::string source = R"cpp(#include "Bytecode/BytecodeFile.h"
#include "CLI/CliGuard.h"
#include "Diagnostics/RuntimeDiagnostic.h"
#include "Interop/StaticNativeProviders.h"
#include "Runtime/UnicodeCore.h"
#include "Support/ProgramInvocation.h"
#include "VM/VirtualMachine.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

namespace
{
)cpp";
    source += "constexpr std::array<std::uint8_t, " + std::to_string(artifact.size()) + "> kArtifact = {\n";
    constexpr std::size_t kRunnerTailReserve = 12288;
    constexpr std::size_t kBytesPerInitializer = 10;
    require(source.max_size() - source.size() >= kRunnerTailReserve &&
                artifact.size() <= (source.max_size() - source.size() - kRunnerTailReserve) / kBytesPerInitializer,
            "embedded VM artifact exceeds source size limit");
    source.reserve(source.size() + artifact.size() * kBytesPerInitializer + kRunnerTailReserve);
    constexpr std::string_view digits = "0123456789abcdef";
    for (std::size_t index = 0; index < artifact.size(); ++index)
    {
        const auto value = std::to_integer<std::uint8_t>(artifact[index]);
        source += "    0x";
        source += digits[value >> 4];
        source += digits[value & 15];
        source += ",\n";
    }
    source += R"cpp(};

int run(int count, char** arguments)
{
    std::optional<litrity::support::ProgramInvocation> invocation;
    const auto report = [&](const litrity::support::ProgramInvocationFailure& failure)
    {
        if (invocation)
        {
            return litrity::support::writeProgramFailure(*invocation, failure) ? 4
                                                                               : litrity::cli::reportInternalFailure();
        }
        std::cerr << failure.message << '\n';
        return 1;
    };
    try
    {
        invocation = litrity::support::readProgramInvocation(count, arguments);
        bool quickened = invocation && invocation->quickened;
        int firstArgument = 1;
        if (!invocation && count >= 2 && std::string_view(arguments[1]) == "--vm-tier")
        {
            if (count < 3)
            {
                std::cerr << "--vm-tier requires portable or quickened\n";
                return 2;
            }
            const std::string_view tier = arguments[2];
            if (tier != "portable" && tier != "quickened")
            {
                std::cerr << "--vm-tier requires portable or quickened\n";
                return 2;
            }
            quickened = tier == "quickened";
            firstArgument = 3;
        }
        if (!invocation && firstArgument < count && std::string_view(arguments[firstArgument]) == "--")
        {
            ++firstArgument;
        }
        std::vector<std::string_view> inputs;
        if (invocation)
        {
            inputs.reserve(invocation->arguments.size());
            for (const auto& argument : invocation->arguments)
            {
                inputs.push_back(argument);
            }
        }
        else
        {
            inputs.reserve(static_cast<std::size_t>(count - firstArgument));
            for (int index = firstArgument; index < count; ++index)
            {
                const std::string_view input = arguments[index];
                if (!litrity::unicode::isValidUtf8(input))
                {
                    std::cerr << "program arguments must be UTF-8\n";
                    return 2;
                }
                inputs.push_back(input);
            }
        }
        auto verified = litrity::VerifiedBytecodeArtifact::decode(std::as_bytes(std::span(kArtifact)));
        if (!verified)
        {
            return report({.code = litrity::DiagnosticCode::BytecodeVerificationFailed,
                           .message = verified.error().message,
                           .internal = true});
        }
        const auto& program = verified->artifact().program;
        const auto reportExecution = [&](const litrity::VmExecutionError& error)
        {
            litrity::support::ProgramInvocationFailure failure;
            litrity::IrFunctionId function = litrity::kInvalidIrFunctionId;
            litrity::SourceRange range;
            std::vector<litrity::support::ProgramInvocationFrame> callers;
            const auto functionName = [&](litrity::IrFunctionId id) -> std::string_view
            {
                return id < program.functions.size() ? program.functions[id].name : std::string_view{};
            };
            const auto captureCallers = [&](const auto& frames)
            {
                if (!invocation || frames.size() <= 1)
                {
                    return;
                }
                const auto count = std::min<std::size_t>(frames.size() - 1, litrity::support::kMaximumProgramCallerFrames);
                try
                {
                    callers.reserve(count);
                    for (std::size_t index = 1; index <= count; ++index)
                    {
                        const auto& frame = frames[index];
                        callers.push_back({functionName(frame.function),
                                           frame.range.beginOffset,
                                           frame.range.endOffset,
                                           frame.range.sourceId});
                    }
                }
                catch (...)
                {
                    failure.traceIncomplete = true;
                }
                failure.callers = callers;
                failure.traceIncomplete |= count != frames.size() - 1;
            };
            if (const auto* invocationError = std::get_if<litrity::VmInvocationError>(&error))
            {
                failure.code = litrity::runtimeInvocationDiagnosticCode(*invocationError);
                failure.message = invocationError->message;
                failure.internal = true;
                range = invocationError->range;
                if (invocationError->kind == litrity::VmInvocationErrorKind::HostCallFailure)
                {
                    failure.foreignStatus = invocationError->hostStatus;
                }
                if (!invocationError->callStack.empty())
                {
                    function = invocationError->callStack.front().function;
                }
                captureCallers(invocationError->callStack);
            }
            else
            {
                const auto& trap = std::get<litrity::RuntimeTrap>(error);
                failure.code = litrity::runtimeTrapDiagnosticCode(trap.kind);
                failure.message = trap.message;
                failure.internal = trap.kind == litrity::RuntimeTrapKind::InvalidBytecode;
                range = trap.range;
                function = trap.function;
                failure.traceIncomplete = trap.detailsIncomplete;
                captureCallers(trap.callStack);
            }
            failure.function = functionName(function);
            failure.begin = range.beginOffset;
            failure.end = range.endOffset;
            failure.source = range.sourceId;
            return report(failure);
        };
        auto connections = litrity::interop::connectStaticNativeProviders(program.nativeBindings,
                                                                          litrity::interop::linkedNativeProviders());
        if (!connections)
        {
            return report({.code = litrity::DiagnosticCode::InternalFailure,
                           .message = connections.error().detail,
                           .internal = true});
        }
        litrity::VmExecutionOptions options;
        options.nativeCalls = *connections;
        options.quickening.enabled = quickened;
        auto session = litrity::VmExecutionSession::create(*verified, options);
        if (!session)
        {
            return reportExecution(session.error());
        }
        const auto result = session->runEntry(inputs);
        if (!result)
        {
            return reportExecution(result.error());
        }
        if (invocation)
        {
            return litrity::support::writeProgramReturn(*invocation, *result) ? 0
                                                                              : litrity::cli::reportInternalFailure();
        }
        if (*result < std::numeric_limits<int>::min() || *result > std::numeric_limits<int>::max())
        {
            std::cerr << "entry result is outside the host process-status range: " << *result << '\n';
            return 1;
        }
        return static_cast<int>(*result);
    }
    catch (const std::bad_alloc&)
    {
        return report({.code = litrity::DiagnosticCode::OutOfMemory, .message = "out of memory", .internal = true});
    }
    catch (const std::length_error&)
    {
        return report({.code = litrity::DiagnosticCode::ResourceLimitExceeded,
                       .message = "resource limit exceeded",
                       .internal = true});
    }
    catch (...)
    {
        return report({.code = litrity::DiagnosticCode::InternalFailure,
                       .message = "internal runtime failure",
                       .internal = true});
    }
}
}

int main(int count, char** arguments)
{
    return litrity::cli::runGuarded(count, arguments, run);
}
)cpp";
    return source;
}

std::vector<NativeProjectConfigurationOverride> configurationOverrides(const NativeBuildPlan& plan)
{
    std::vector<NativeProjectConfigurationOverride> overrides;
    overrides.reserve(plan.projects.size());
    for (const auto& project : plan.projects)
    {
        overrides.emplace_back(project.manifest, project.configuration);
    }
    for (const auto& header : plan.headers)
    {
        overrides[header.project].configuration.headers.push_back(header.configuration);
    }
    return overrides;
}

void appendNativeUnits(std::string& output,
                       const NativeBuildPlan& plan,
                       const TypedProgram& typed,
                       const JsonDocument& settings)
{
    output += ",\"nativeUnits\":[";
    const auto units = settings.member(0, "native_translation_units");
    require(settings.is(units, JsonKind::Array), "source bundle has no native unit metadata");
    for (auto unit = settings.first(units); unit != kNoJson; unit = settings.next(units, unit))
    {
        const auto environment = settings.integer(settings.member(unit, "configuration_index"));
        if (!environment || *environment < 0)
        {
            continue;
        }
        const auto configurations = typed.nativeConfigurations();
        const auto index = static_cast<std::size_t>(*environment);
        require(index < configurations.size(), "source bundle native configuration index is invalid");
        const auto& configuration = configurations[index];
        std::size_t match = plan.headers.size();
        for (std::size_t header = 0; header < plan.headers.size(); ++header)
        {
            const auto& candidate = plan.headers[header];
            if (candidate.configuration.id == configuration.id && candidate.configuration.path == configuration.path &&
                plan.projects[candidate.project].name +
                        "::" + std::string(interop::nativeHeaderProvider(candidate.configuration)) ==
                    configuration.provider)
            {
                require(match == plan.headers.size(), "source bundle native environment is ambiguous");
                match = header;
            }
        }
        require(match < plan.headers.size(), "source bundle native environment is absent from the build plan");
        if (output.back() != '[')
        {
            output += ',';
        }
        output += '{';
        appendBuildString(output, "path", settings.string(settings.member(unit, "path")));
        output += ",\"headerIndex\":" + std::to_string(match) + '}';
    }
    output += ']';
}

int compilePlan(const NativeBuildPlan& plan,
                const std::filesystem::path& report,
                std::string_view format,
                bool promote,
                std::span<const CppNativeIntegerLeaf> nativeIntegerLeaves = {})
{
    auto project = projectAt(plan.manifest);
    project.configuration =
        plan.configuration == "Debug" ? ProjectBuildConfigurationName::Debug : ProjectBuildConfigurationName::Release;
    project.outputDirectory = plan.work / "products";
    auto overrides = configurationOverrides(plan);
    project.native = overrides.front().configuration;
    cli::DiagnosticOutput output;
    output.command = "build";
    output.projectRoot = plan.manifest.parent_path();
    output.json = format == "json";
    output.diagnostics.setWarningsAsErrors(promote);
    output.diagnostics.enableModuleOrder();
    auto& sources = output.sources;
    auto& diagnostics = output.diagnostics;
    const auto reportFailure = [&](const CompileFailure& failure, bool causeReported = false)
    {
        if (report.empty())
        {
            return 1;
        }
        if (diagnostics.diagnostics().empty())
        {
            output.error("compilation failed before a source diagnostic could be retained",
                         compileFailureDiagnosticCode(failure.kind));
        }
        const auto status =
            causeReported ? output.reportedCompileExitCode(failure.kind) : output.compileExitCode(failure.kind);
        output.writeBuildReport(report, status);
        return 66;
    };
    std::string result = "{\"schema\":1";
    appendBuildString(result, "name", plan.name);
    appendBuildString(result, "strategy", plan.strategy);
    appendBuildString(result, "outputKind", plan.outputKind);
    appendBuildString(result, "providerSource", pathToUtf8(plan.work / "NativeProviders.cpp"));
    std::vector<std::string> providerPaths;
    providerPaths.reserve(plan.headers.size());
    for (std::size_t index = 0; index < plan.headers.size(); ++index)
    {
        providerPaths.push_back(pathToUtf8(headerBuildPath(plan, index, "providerSource")));
    }
    appendBuildStrings(result, "providerSources", providerPaths);
    if (plan.strategy == "vm")
    {
        auto compiled = compileVmProjectArtifact(sources, project, diagnostics, overrides);
        showDiagnostics(sources, diagnostics);
        if (!compiled)
        {
            return reportFailure(compiled.error());
        }
        auto serialized = serializeBytecodeArtifact(*compiled);
        if (!serialized)
        {
            throw std::runtime_error(serialized.error().message);
        }
        const auto artifact = plan.work / "Program.litb";
        writeBuildFile(artifact, {reinterpret_cast<const char*>(serialized->data()), serialized->size()});
        appendBuildString(result, "artifact", pathToUtf8(artifact));
        if (project.kind == ProjectKind::Executable)
        {
            const auto runner = plan.work / "VmRunner.cpp";
            writeBuildFile(runner, vmRunner(*serialized));
            appendBuildString(result, "runnerSource", pathToUtf8(runner));
        }
    }
    else
    {
        std::optional<PublicInterface> publicInterface;
        auto typed = compileProjectToTypedIr(sources, project, diagnostics, {}, &publicInterface, nullptr, overrides);
        if (!typed)
        {
            showDiagnostics(sources, diagnostics);
            return reportFailure(typed.error());
        }
        auto bundle =
            writeCppSourceBundle(**typed, project, publicInterface ? &*publicInterface : nullptr, nativeIntegerLeaves);
        if (!bundle)
        {
            const auto kind = reportCppEmissionError(diagnostics, bundle.error());
            showDiagnostics(sources, diagnostics);
            return reportFailure({kind}, true);
        }
        showDiagnostics(sources, diagnostics);
        const auto bytes = readBuildFile(*bundle / "build-settings.json",
                                         runtime::physicalSizeLimit(std::uint64_t{32} * 1024U * 1024U));
        const auto settings = JsonDocument::parse(bytes);
        require(settings.has_value(), "source bundle build settings are invalid");
        appendBuildString(result, "bundle", pathToUtf8(*bundle));
        appendBuildString(result, "target", settings->string(settings->member(0, "target")));
        appendNativeUnits(result, plan, **typed, *settings);
    }
    std::vector<std::string> sourcePaths;
    sourcePaths.reserve(sources.sourceCount());
    for (std::size_t index = 0; index < sources.sourceCount(); ++index)
    {
        const auto source = static_cast<SourceId>(index);
        sourcePaths.emplace_back(sources.isBundled(source) ? std::string_view{} : sources.path(source));
    }
    appendBuildStrings(result, "sourcePaths", sourcePaths);
    result += "}\n";
    writeBuildFile(plan.work / "result.json", result);
    if (!report.empty())
    {
        output.writeBuildReport(report, 0);
    }
    return 0;
}

int runArguments(std::span<const std::string_view> values)
{
    try
    {
        // Argument-file transport has a dummy executable supplied by its shared
        // decoder. Its JSON contains the full UTF-8 command, including argv[0].
        if (!values.empty() && values.front().empty())
        {
            values = values.subspan(1);
        }
        require(values.size() >= 3, "usage: litrity_native_build <plan|probe|providers|build> <stage arguments>");
        std::vector<std::string_view> arguments;
        arguments.reserve(values.size());
        for (std::size_t index = 0; index < values.size(); ++index)
        {
            require(unicode::isValidUtf8(values[index]), "build arguments must be UTF-8");
            if (index != 0)
            {
                arguments.emplace_back(values[index]);
            }
        }
        const auto command = arguments.front();
        std::filesystem::path report;
        std::string_view format;
        bool promote = false;
        if ((command == "build" || command == "build-integer-leaf") && arguments.size() >= 5 &&
            arguments[arguments.size() - 4] == "--compiler-diagnostics")
        {
            report = pathFromUtf8(arguments[arguments.size() - 3]);
            format = arguments[arguments.size() - 2];
            const auto warnings = arguments.back();
            require(report.is_absolute() && (format == "json" || format == "human") &&
                        (warnings == "normal" || warnings == "promote"),
                    "invalid compiler diagnostics request");
            promote = warnings == "promote";
            arguments.resize(arguments.size() - 4);
        }

        if ((command == "integer-leaf" || command == "build-integer-leaf") && arguments.size() == 4)
        {
            const auto input = readBuildFile(pathFromUtf8(arguments[2]), 8U * 1024U * 1024U);
            auto ast = JsonDocument::parse(input, {8U * 1024U * 1024U, 524288, 128});
            if (!ast)
            {
                return 1;
            }
            auto source = readBuildFile(pathFromUtf8(arguments[1]), 256U * 1024U);
            std::vector<CppNativeIntegerLeaf> leaves;
            NativeIntegerLeafProof(*ast).prepare(source, leaves);
            if (leaves.empty())
            {
                return 1;
            }
            if (command == "integer-leaf")
            {
                writeBuildFile(pathFromUtf8(arguments[3]), source);
            }
            else
            {
                return compilePlan(readNativeBuildPlan(pathFromUtf8(arguments[3])), report, format, promote, leaves);
            }
        }
        else if (command == "plan")
        {
            arguments.push_back(values[0]);
            createPlan(std::span(arguments).subspan(1));
        }
        else
        {
            require((command == "probe" && arguments.size() == 3) ||
                        ((command == "providers" || command == "build") && arguments.size() == 2),
                    "unknown build stage or incorrect argument count");
            const auto plan = readNativeBuildPlan(pathFromUtf8(arguments[1]));
            if (command == "probe")
            {
                return createProbe(plan, headerIndex(arguments[2], plan));
            }
            else if (command == "providers")
            {
                createProviders(plan);
            }
            else
            {
                return compilePlan(plan, report, format, promote);
            }
        }
        return 0;
    }
    catch (const std::runtime_error& error)
    {
        std::cerr << "native build: " << error.what() << '\n';
        return 1;
    }
}

int run(int count, char** arguments)
{
    if (count == 3 && std::string_view(arguments[1]) == "--arguments-file")
    {
        return cli::runArgumentFile(arguments[2], "", runArguments);
    }
    std::vector<std::string_view> values;
    values.reserve(static_cast<std::size_t>(count));
    for (int index = 0; index < count; ++index)
    {
        values.emplace_back(arguments[index]);
    }
    return runArguments(values);
}
}
}

int main(int count, char** arguments)
{
    return litrity::cli::runGuarded(count, arguments, litrity::build::run);
}
