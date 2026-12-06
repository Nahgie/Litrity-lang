#include "Runtime/OperationFailure.h"
#include "Bytecode/BytecodeProjectPartitioner.h"

#include "Bytecode/BytecodeLinkInterface.h"
#include "Bytecode/BytecodeVerifier.h"
#include "Bytecode/ConcurrencyEncoding.h"
#include "Compiler/TypedIRVerifier.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace litrity
{

namespace
{

constexpr std::uint32_t kNoLocalId = std::numeric_limits<std::uint32_t>::max();
constexpr std::size_t kNoRecord = std::numeric_limits<std::size_t>::max();
constexpr std::size_t kMaximumTypeDepth = 256;

enum class ProjectRootKind : std::uint8_t
{
    Executable,
    Library,
};

using Status = std::expected<void, BytecodeProjectPartitionError>;

template <typename T> using PartitionResult = std::expected<T, BytecodeProjectPartitionError>;

BytecodeProjectPartitionError makeError(std::string message, SourceRange range = {})
{
    return BytecodeProjectPartitionError{
        .range = range,
        .message = std::move(message),
    };
}

constexpr BytecodeProjectPartitionError makeNonAllocatingError(BytecodeProjectPartitionErrorKind kind) noexcept
{
    return BytecodeProjectPartitionError{.kind = kind};
}

BytecodeProjectPartitionErrorKind partitionErrorKind(runtime::OperationFailureKind kind) noexcept
{
    switch (kind)
    {
    case runtime::OperationFailureKind::OutOfMemory:
        return BytecodeProjectPartitionErrorKind::OutOfMemory;
    case runtime::OperationFailureKind::ResourceLimit:
        return BytecodeProjectPartitionErrorKind::ResourceLimitExceeded;
    case runtime::OperationFailureKind::InternalFailure:
        return BytecodeProjectPartitionErrorKind::InternalFailure;
    }
    return BytecodeProjectPartitionErrorKind::InternalFailure;
}

BytecodeProjectPartitionErrorKind partitionErrorKind(BytecodeVerificationErrorKind kind) noexcept
{
    switch (kind)
    {
    case BytecodeVerificationErrorKind::InvalidBytecode:
        return BytecodeProjectPartitionErrorKind::ValidationFailed;
    case BytecodeVerificationErrorKind::ResourceLimitExceeded:
        return BytecodeProjectPartitionErrorKind::ResourceLimitExceeded;
    case BytecodeVerificationErrorKind::OutOfMemory:
        return BytecodeProjectPartitionErrorKind::OutOfMemory;
    case BytecodeVerificationErrorKind::InternalFailure:
        return BytecodeProjectPartitionErrorKind::InternalFailure;
    }
    return BytecodeProjectPartitionErrorKind::InternalFailure;
}

BytecodeProjectPartitionErrorKind partitionErrorKind(BytecodeLinkErrorKind kind) noexcept
{
    switch (kind)
    {
    case BytecodeLinkErrorKind::ValidationFailed:
        return BytecodeProjectPartitionErrorKind::ValidationFailed;
    case BytecodeLinkErrorKind::ResourceLimitExceeded:
        return BytecodeProjectPartitionErrorKind::ResourceLimitExceeded;
    case BytecodeLinkErrorKind::OutOfMemory:
        return BytecodeProjectPartitionErrorKind::OutOfMemory;
    case BytecodeLinkErrorKind::InternalFailure:
        return BytecodeProjectPartitionErrorKind::InternalFailure;
    }
    return BytecodeProjectPartitionErrorKind::InternalFailure;
}

BytecodeProjectPartitionErrorKind partitionErrorKind(BytecodeLinkInterfaceErrorKind kind) noexcept
{
    switch (kind)
    {
    case BytecodeLinkInterfaceErrorKind::ValidationFailed:
        return BytecodeProjectPartitionErrorKind::ValidationFailed;
    case BytecodeLinkInterfaceErrorKind::ResourceLimitExceeded:
        return BytecodeProjectPartitionErrorKind::ResourceLimitExceeded;
    case BytecodeLinkInterfaceErrorKind::OutOfMemory:
        return BytecodeProjectPartitionErrorKind::OutOfMemory;
    case BytecodeLinkInterfaceErrorKind::InternalFailure:
        return BytecodeProjectPartitionErrorKind::InternalFailure;
    }
    return BytecodeProjectPartitionErrorKind::InternalFailure;
}

BytecodeProjectPartitionError forwardInterfaceError(std::string_view context, const BytecodeLinkInterfaceError& error)
{
    const BytecodeProjectPartitionErrorKind kind = partitionErrorKind(error.kind);
    if (kind != BytecodeProjectPartitionErrorKind::ValidationFailed)
    {
        return makeNonAllocatingError(kind);
    }
    return makeError(std::string(context) + error.message);
}

bool rangeFits(std::uint32_t offset, std::uint32_t count, std::size_t size) noexcept
{
    return offset <= size && count <= size - offset;
}

bool usesArgumentSlice(BytecodeOpcode opcode) noexcept
{
    switch (opcode)
    {
    case BytecodeOpcode::Call:
    case BytecodeOpcode::CreateOperation:
    case BytecodeOpcode::SpawnOperation:
    case BytecodeOpcode::GeneratorCreate:
    case BytecodeOpcode::NativeCall:
    case BytecodeOpcode::HostCall:
    case BytecodeOpcode::ConcatStrings:
    case BytecodeOpcode::LibraryCall:
    case BytecodeOpcode::FloatApproxEqual:
    case BytecodeOpcode::MakeStruct:
    case BytecodeOpcode::MakeArray:
    case BytecodeOpcode::MakeMap:
    case BytecodeOpcode::MakeContainer:
    case BytecodeOpcode::ContainerCall:
        return true;
    default:
        return false;
    }
}

bool symbolLess(const BytecodeLinkSymbol& left, const BytecodeLinkSymbol& right) noexcept
{
    if (left.provider != right.provider)
    {
        return left.provider < right.provider;
    }
    if (left.module != right.module)
    {
        return left.module < right.module;
    }
    if (left.kind != right.kind)
    {
        return static_cast<std::uint32_t>(left.kind) < static_cast<std::uint32_t>(right.kind);
    }
    if (left.name != right.name)
    {
        return left.name < right.name;
    }
    return std::lexicographical_compare(left.interfaceBytes.begin(),
                                        left.interfaceBytes.end(),
                                        right.interfaceBytes.begin(),
                                        right.interfaceBytes.end());
}

struct ImportCandidate
{
    BytecodeLinkSymbolKind kind = BytecodeLinkSymbolKind::UnitDependency;
    std::uint32_t originalId = kNoLocalId;
    std::uint32_t providerProject = kNoLocalId;
    std::string provider;
    std::string module;
    std::string name;
    bool method = false;
};

struct ProjectUnitState
{
    std::uint32_t project = 0;
    std::string name;

    std::vector<std::uint32_t> functionMap;
    std::vector<std::uint32_t> globalMap;
    std::vector<std::uint32_t> enumMap;
    std::vector<std::uint32_t> structMap;
    std::vector<std::uint32_t> arrayMap;
    std::vector<std::uint32_t> containerMap;
    std::vector<std::uint32_t> referenceMap;
    std::vector<std::uint32_t> registerMap;
    std::vector<std::uint32_t> stringMap;
    std::vector<std::uint32_t> nativeMap;
    std::vector<std::uint32_t> natives;
    std::vector<std::uint32_t> hostMap;
    std::vector<std::uint32_t> hosts;

    std::vector<std::uint32_t> functions;
    std::vector<std::uint32_t> globals;
    std::vector<std::uint32_t> enums;
    std::vector<std::uint32_t> structs;
    std::vector<std::uint32_t> arrays;
    std::vector<std::uint32_t> maps;
    std::vector<std::uint32_t> references;
    std::vector<std::uint32_t> registers;
    std::vector<std::uint32_t> strings;
    std::uint64_t stringBytes = 0;
    std::uint64_t fieldPathSteps = 0;
    std::vector<std::uint32_t> localFunctionFirstRegisters;

    std::vector<std::size_t> functionImports;
    std::vector<std::size_t> globalImports;
    std::vector<std::size_t> enumImports;
    std::vector<std::size_t> structImports;
    std::vector<ImportCandidate> importCandidates;
    std::vector<std::size_t> importOrder;
    std::vector<std::size_t> importPositions;

    BytecodeProgram program;
    BytecodeLinkSection imports;
    BytecodeLinkSection exports;
};

class ProjectPartitionBuilder
{
public:
    ProjectPartitionBuilder(const TypedProgram& typedProgram,
                            BytecodeProgram bytecodeProgram,
                            BytecodeFileLimits limits,
                            ProjectRootKind rootKind)
        : typed_(typedProgram)
        , bytecode_(std::move(bytecodeProgram))
        , limits_(limits)
        , rootKind_(rootKind)
    {
    }

    PartitionResult<BytecodeProjectPartition> buildExecutable()
    {
        if (rootKind_ != ProjectRootKind::Executable)
        {
            return std::unexpected(makeError("executable partition requested from a library-root builder"));
        }
        if (auto status = prepareUnits(); !status)
        {
            return std::unexpected(std::move(status).error());
        }

        BytecodeProjectPartition result;
        result.libraries.reserve(units_.size() > 1 ? units_.size() - 1 : 0);
        for (ProjectUnitState& unit : units_)
        {
            if (unit.project == 0)
            {
                const IrFunctionId entryFunction = unit.program.entryFunction;
                const IrFunctionId initializerFunction = unit.program.initializerFunction;
                unit.program.entryFunction = kInvalidIrFunctionId;
                unit.program.initializerFunction = kInvalidIrFunctionId;
                result.root = BytecodeLinkRoot{
                    .name = unit.name,
                    .program = std::move(unit.program),
                    .entryFunction = entryFunction,
                    .initializerFunction = initializerFunction,
                    .imports = std::move(unit.imports),
                };
                continue;
            }

            auto artifact = takeLibraryArtifact(unit);
            if (!artifact)
            {
                return std::unexpected(std::move(artifact).error());
            }
            result.libraries.push_back(std::move(*artifact));
        }
        return result;
    }

    PartitionResult<BytecodeLibraryProjectPartition> buildLibrary()
    {
        if (rootKind_ != ProjectRootKind::Library)
        {
            return std::unexpected(makeError("library partition requested from an executable-root builder"));
        }
        if (auto status = prepareUnits(); !status)
        {
            return std::unexpected(std::move(status).error());
        }

        BytecodeLibraryProjectPartition result;
        result.dependencies.reserve(units_.size() > 1 ? units_.size() - 1 : 0);
        for (ProjectUnitState& unit : units_)
        {
            auto artifact = takeLibraryArtifact(unit);
            if (!artifact)
            {
                return std::unexpected(std::move(artifact).error());
            }
            if (unit.project == 0)
            {
                result.library = std::move(*artifact);
            }
            else
            {
                result.dependencies.push_back(std::move(*artifact));
            }
        }
        return result;
    }

private:
    Status prepareUnits();
    Status initialize();
    Status validateGeneratedPrefix();
    Status buildOwnershipTables();
    Status buildProjectDependencyClosure();
    Status initializeUnitMappings();
    Status collectUnits();
    Status collectUnit(ProjectUnitState& unit);
    Status collectType(ProjectUnitState& unit, const IrTypeMetadata& type, std::size_t depth = 0);
    Status collectInstruction(ProjectUnitState& unit, const BytecodeInstruction& instruction);
    Status collectPublicInterfaces(ProjectUnitState& unit);

    Status ensureArray(ProjectUnitState& unit, IrArrayId id, std::size_t depth);
    Status ensureMap(ProjectUnitState& unit, IrContainerId id, std::size_t depth);
    Status ensureReference(ProjectUnitState& unit, IrReferenceId id, std::size_t depth);
    Status ensureEnum(ProjectUnitState& unit, IrEnumId id, std::size_t depth);
    Status ensureStruct(ProjectUnitState& unit, IrStructId id, std::size_t depth);
    Status ensureFunctionImport(ProjectUnitState& unit, IrFunctionId id);
    Status ensureGlobalImport(ProjectUnitState& unit, IrGlobalId id);
    Status ensureProviderAllowed(const ProjectUnitState& unit, std::uint32_t provider, std::string_view context) const;
    Status ensureString(ProjectUnitState& unit, IrStringId id);
    PartitionResult<std::size_t> addImportCandidate(ProjectUnitState& unit, ImportCandidate candidate);

    Status finalizeImports(ProjectUnitState& unit);
    PartitionResult<BytecodeLinkSymbol> encodeImportCandidate(const ProjectUnitState& unit, std::size_t serial) const;
    PartitionResult<runtime::ResourceVector<std::byte>> encodeFunctionInterface(const ProjectUnitState& unit,
                                                                                const IrLinkFunction& link) const;
    PartitionResult<runtime::ResourceVector<std::byte>> encodeGlobalInterface(const ProjectUnitState& unit,
                                                                              const IrLinkGlobal& link) const;
    PartitionResult<runtime::ResourceVector<std::byte>> encodeEnumInterface(const IrLinkEnum& link) const;
    PartitionResult<runtime::ResourceVector<std::byte>> encodeStructInterface(const ProjectUnitState& unit,
                                                                              const IrLinkStruct& link) const;

    PartitionResult<IrTypeMetadata> remapType(const ProjectUnitState& unit, IrTypeMetadata type) const;
    PartitionResult<std::uint32_t> remapFunction(const ProjectUnitState& unit, IrFunctionId id) const;
    PartitionResult<std::uint32_t> remapGlobal(const ProjectUnitState& unit, IrGlobalId id) const;
    PartitionResult<std::uint32_t> remapEnum(const ProjectUnitState& unit, IrEnumId id) const;
    PartitionResult<std::uint32_t> remapStruct(const ProjectUnitState& unit, IrStructId id) const;
    PartitionResult<std::uint32_t>
    remapLocal(std::uint32_t id, const std::vector<std::uint32_t>& map, std::string_view context) const;
    PartitionResult<IrRegister> remapRegister(const ProjectUnitState& unit, IrRegister id) const;

    Status buildProgram(ProjectUnitState& unit);
    Status buildPublicMetadata(ProjectUnitState& unit);
    PartitionResult<BytecodeArtifact> takeLibraryArtifact(ProjectUnitState& unit);
    Status appendInitializerDispatcher(ProjectUnitState& unit, std::span<const IrFunctionId> initializers);
    Status buildExports(ProjectUnitState& unit);
    Status addExport(ProjectUnitState& unit, BytecodeLinkSymbol symbol);

    Status assignLocal(std::vector<std::uint32_t>& map,
                       std::vector<std::uint32_t>& oldIds,
                       std::uint32_t oldId,
                       std::string_view table);

    const IrLinkModule& module(std::uint32_t id) const
    {
        return typed_.linkModule(id);
    }

    const TypedProgram& typed_;
    BytecodeProgram bytecode_;
    BytecodeFileLimits limits_;
    ProjectRootKind rootKind_ = ProjectRootKind::Executable;
    std::uint64_t fieldPathWork_ = 0;

    std::size_t projectCount_ = 0;
    std::vector<std::string> projectNames_;
    std::vector<std::vector<std::uint32_t>> directDependencies_;
    std::vector<std::vector<std::uint32_t>> dependencyReachability_;

    std::vector<std::uint32_t> functionOwners_;
    std::vector<std::uint32_t> globalOwners_;
    std::vector<std::uint32_t> enumOwners_;
    std::vector<std::uint32_t> structOwners_;
    std::vector<std::size_t> functionLinks_;
    std::vector<std::size_t> globalLinks_;
    std::vector<std::size_t> enumLinks_;
    std::vector<std::size_t> structLinks_;
    std::vector<ProjectUnitState> units_;
};

Status ProjectPartitionBuilder::prepareUnits()
{
    if (auto status = initialize(); !status)
    {
        return status;
    }
    if (auto status = collectUnits(); !status)
    {
        return status;
    }
    for (ProjectUnitState& unit : units_)
    {
        if (auto status = finalizeImports(unit); !status)
        {
            return status;
        }
        if (auto status = buildProgram(unit); !status)
        {
            return status;
        }
    }
    return {};
}

Status ProjectPartitionBuilder::initialize()
{
    auto typedVerification = verifyTypedProgram(typed_);
    if (!typedVerification)
    {
        return std::unexpected(
            makeError("project partition input Typed IR is not verified: " + typedVerification.error().message,
                      typedVerification.error().range));
    }
    auto bytecodeVerification =
        verifyBytecodeProgram(bytecode_, rootKind_ == ProjectRootKind::Executable, limits_.verifierLimits);
    if (!bytecodeVerification)
    {
        const BytecodeProjectPartitionErrorKind kind = partitionErrorKind(bytecodeVerification.error().kind);
        if (kind != BytecodeProjectPartitionErrorKind::ValidationFailed)
        {
            return std::unexpected(makeNonAllocatingError(kind));
        }
        return std::unexpected(
            makeError("project partition input bytecode is not verified: " + bytecodeVerification.error().message,
                      bytecodeVerification.error().range));
    }
    if (typed_.linkModuleCount() == 0)
    {
        return std::unexpected(makeError("project partition input has no module ownership metadata"));
    }

    const auto footprint =
        detail::concurrencyEncodingFootprint(bytecode_.functions,
                                             {.maximumBytes = limits_.maximumFileBytes,
                                              .maximumDecodedBytes = limits_.maximumDecodedConcurrencyBytes,
                                              .maximumEntries = limits_.maximumEntriesPerTable,
                                              .resource = limits_.memoryResource});
    if (!footprint)
    {
        return std::unexpected(
            makeNonAllocatingError(footprint.error() == detail::ConcurrencyEncodingError::ResourceLimit
                                       ? BytecodeProjectPartitionErrorKind::ResourceLimitExceeded
                                       : BytecodeProjectPartitionErrorKind::ValidationFailed));
    }

    if (auto status = validateGeneratedPrefix(); !status)
    {
        return status;
    }
    if (auto status = buildOwnershipTables(); !status)
    {
        return status;
    }
    if (auto status = buildProjectDependencyClosure(); !status)
    {
        return status;
    }
    return initializeUnitMappings();
}

Status ProjectPartitionBuilder::validateGeneratedPrefix()
{
    if (bytecode_.registerTypes.size() != typed_.registerCount() ||
        bytecode_.registerEnumTypes.size() != typed_.registerCount() ||
        bytecode_.registerStructTypes.size() != typed_.registerCount() ||
        bytecode_.registerArrayTypes.size() != typed_.registerCount() ||
        bytecode_.registerContainerTypes.size() != typed_.registerCount() ||
        bytecode_.registerReferenceTypes.size() != typed_.registerCount() ||
        bytecode_.globalTypes.size() != typed_.globalCount() ||
        bytecode_.globalEnumTypes.size() != typed_.globalCount() ||
        bytecode_.globalStructTypes.size() != typed_.globalCount() ||
        bytecode_.globalArrayTypes.size() != typed_.globalCount() ||
        bytecode_.globalContainerTypes.size() != typed_.globalCount() ||
        bytecode_.globalReferenceTypes.size() != typed_.globalCount() ||
        bytecode_.stringConstants.size() != typed_.stringConstantCount() ||
        bytecode_.enumTypes.size() != typed_.enumTypeCount() ||
        bytecode_.structTypes.size() != typed_.structTypeCount() ||
        bytecode_.arrayTypes.size() != typed_.arrayTypeCount() ||
        bytecode_.containerTypes.size() != typed_.containerTypeCount() ||
        bytecode_.referenceTypes.size() != typed_.referenceTypeCount() ||
        !std::ranges::equal(bytecode_.nativeBindings, typed_.nativeBindings()) ||
        !std::ranges::equal(bytecode_.hostBindings, typed_.hostBindings()))
    {
        return std::unexpected(makeError("generated bytecode tables do not match the Typed IR closure"));
    }

    for (IrRegister reg = 0; reg < typed_.registerCount(); ++reg)
    {
        if (bytecode_.registerEnumTypes[reg] != typed_.registerEnumType(reg))
        {
            return std::unexpected(makeError("generated bytecode register enum identity does not match Typed IR"));
        }
    }
    for (IrGlobalId global = 0; global < typed_.globalCount(); ++global)
    {
        if (bytecode_.globalEnumTypes[global] != typed_.globalEnumType(global))
        {
            return std::unexpected(makeError("generated bytecode global enum identity does not match Typed IR"));
        }
    }

    const std::size_t typedFunctionCount = typed_.functionCount();
    std::vector<IrFunctionId> initializers;
    IrFunctionId expectedEntry = kInvalidIrFunctionId;
    for (IrFunctionId id = 0; id < typedFunctionCount; ++id)
    {
        const IrFunction& source = typed_.function(id);
        if (source.isInitializer)
        {
            initializers.push_back(id);
        }
        if (source.isEntry)
        {
            if (expectedEntry != kInvalidIrFunctionId)
            {
                return std::unexpected(makeError("project closure has more than one entry function", source.range));
            }
            expectedEntry = id;
        }
    }
    const std::size_t expectedFunctionCount = typedFunctionCount + (initializers.size() > 1 ? 1U : 0U);
    if (bytecode_.functions.size() != expectedFunctionCount || bytecode_.entryFunction != expectedEntry)
    {
        return std::unexpected(makeError("generated bytecode function prefix does not match the Typed IR closure"));
    }
    const IrFunctionId expectedInitializer = initializers.empty()       ? kInvalidIrFunctionId
                                             : initializers.size() == 1 ? initializers.front()
                                                                        : static_cast<IrFunctionId>(typedFunctionCount);
    if (bytecode_.initializerFunction != expectedInitializer ||
        (initializers.size() > 1 && bytecode_.functions.back().name != "<module-init-dispatch>"))
    {
        return std::unexpected(makeError("generated bytecode initializer prefix does not match the Typed IR closure"));
    }

    for (IrFunctionId id = 0; id < typedFunctionCount; ++id)
    {
        const IrFunction& source = typed_.function(id);
        const BytecodeFunction& generated = bytecode_.functions[id];
        if (generated.name != source.name ||
            (generated.concurrency ? generated.concurrency->kind : FunctionKind::Ordinary) != source.kind ||
            generated.firstRegister != source.firstRegister || generated.registerCount != source.registerCount ||
            generated.returnType != source.returnType || generated.returnEnumType != source.returnEnumType ||
            generated.returnStructType != source.returnStructType ||
            generated.returnArrayType != source.returnArrayType ||
            generated.returnContainerType != source.returnContainerType ||
            generated.parameterRegisters.size() != source.parameterCount ||
            !rangeFits(source.parameterOffset, source.parameterCount, typed_.parameterRegisterCount()))
        {
            return std::unexpected(makeError(
                "generated bytecode function does not match Typed IR function " + std::to_string(id), source.range));
        }
        for (std::uint32_t parameter = 0; parameter < source.parameterCount; ++parameter)
        {
            if (generated.parameterRegisters[parameter] != typed_.parameterRegister(source.parameterOffset + parameter))
            {
                return std::unexpected(
                    makeError("generated bytecode parameter register does not match Typed IR", source.range));
            }
        }
    }
    return {};
}

Status ProjectPartitionBuilder::buildOwnershipTables()
{
    const std::size_t moduleCount = typed_.linkModuleCount();
    if (moduleCount > limits_.maximumEntriesPerTable || moduleCount > std::numeric_limits<std::uint32_t>::max())
    {
        return std::unexpected(makeError("project module table exceeds the configured entry limit"));
    }
    std::uint32_t largestProject = 0;
    for (std::size_t index = 0; index < moduleCount; ++index)
    {
        largestProject = std::max(largestProject, module(static_cast<std::uint32_t>(index)).project);
    }
    projectCount_ = static_cast<std::size_t>(largestProject) + 1U;
    if (projectCount_ > limits_.maximumEntriesPerTable)
    {
        return std::unexpected(makeError("project closure exceeds the configured entry limit"));
    }
    projectNames_.resize(projectCount_);
    std::vector<std::uint8_t> present(projectCount_, 0);
    for (std::size_t index = 0; index < moduleCount; ++index)
    {
        const IrLinkModule& identity = module(static_cast<std::uint32_t>(index));
        if (identity.project >= projectCount_ || identity.provider.empty())
        {
            return std::unexpected(makeError("invalid project module ownership"));
        }
        present[identity.project] = 1;
        std::string& name = projectNames_[identity.project];
        if (name.empty())
        {
            name = identity.provider;
        }
        else if (name != identity.provider)
        {
            return std::unexpected(makeError("one project has inconsistent provider identities"));
        }
    }
    for (std::size_t project = 0; project < projectCount_; ++project)
    {
        if (present[project] == 0 || projectNames_[project].empty())
        {
            return std::unexpected(makeError("project ownership IDs are not a contiguous closure"));
        }
        for (std::size_t prior = 0; prior < project; ++prior)
        {
            if (projectNames_[prior] == projectNames_[project])
            {
                return std::unexpected(makeError("dependency closure contains duplicate project provider '" +
                                                 projectNames_[project] + "'"));
            }
        }
    }

    functionOwners_.assign(typed_.functionCount(), kNoLocalId);
    globalOwners_.assign(typed_.globalCount(), kNoLocalId);
    enumOwners_.assign(typed_.enumTypeCount(), kNoLocalId);
    structOwners_.assign(typed_.structTypeCount(), kNoLocalId);
    functionLinks_.assign(typed_.functionCount(), kNoRecord);
    globalLinks_.assign(typed_.globalCount(), kNoRecord);
    enumLinks_.assign(typed_.enumTypeCount(), kNoRecord);
    structLinks_.assign(typed_.structTypeCount(), kNoRecord);

    for (IrFunctionId id = 0; id < typed_.functionCount(); ++id)
    {
        const IrFunction& function = typed_.function(id);
        if (function.module >= typed_.linkModuleCount())
        {
            return std::unexpected(makeError("function has invalid project module ownership", function.range));
        }
        functionOwners_[id] = module(function.module).project;
    }
    for (std::size_t index = 0; index < typed_.linkFunctionCount(); ++index)
    {
        const IrLinkFunction& link = typed_.linkFunction(index);
        if (link.function >= functionLinks_.size() || functionLinks_[link.function] != kNoRecord)
        {
            return std::unexpected(makeError("invalid function link ownership table"));
        }
        functionLinks_[link.function] = index;
    }
    for (IrFunctionId id = 0; id < typed_.functionCount(); ++id)
    {
        if (!typed_.function(id).isInitializer && functionLinks_[id] == kNoRecord)
        {
            return std::unexpected(makeError("source function has no link identity", typed_.function(id).range));
        }
    }

    for (std::size_t index = 0; index < typed_.linkGlobalCount(); ++index)
    {
        const IrLinkGlobal& link = typed_.linkGlobal(index);
        if (link.isConstant)
        {
            continue;
        }
        if (link.global >= globalLinks_.size() || globalLinks_[link.global] != kNoRecord)
        {
            return std::unexpected(makeError("invalid global link ownership table"));
        }
        globalLinks_[link.global] = index;
        globalOwners_[link.global] = module(link.module).project;
    }
    for (IrGlobalId id = 0; id < globalLinks_.size(); ++id)
    {
        if (globalLinks_[id] == kNoRecord)
        {
            return std::unexpected(makeError("runtime global has no link identity"));
        }
    }

    for (std::size_t index = 0; index < typed_.linkEnumCount(); ++index)
    {
        const IrLinkEnum& link = typed_.linkEnum(index);
        if (link.type >= enumLinks_.size() || enumLinks_[link.type] != kNoRecord)
        {
            return std::unexpected(makeError("invalid enum link ownership table"));
        }
        enumLinks_[link.type] = index;
        enumOwners_[link.type] = module(link.module).project;
    }
    for (IrEnumId id = 0; id < enumLinks_.size(); ++id)
    {
        if (enumLinks_[id] == kNoRecord && typed_.enumType(id).libraryKind == runtime::LibraryEnumKind::None)
        {
            return std::unexpected(makeError("enum type has no link identity"));
        }
    }

    for (std::size_t index = 0; index < typed_.linkStructCount(); ++index)
    {
        const IrLinkStruct& link = typed_.linkStruct(index);
        if (link.type >= structLinks_.size() || structLinks_[link.type] != kNoRecord)
        {
            return std::unexpected(makeError("invalid struct link ownership table"));
        }
        structLinks_[link.type] = index;
        structOwners_[link.type] = module(link.module).project;
    }
    for (IrStructId id = 0; id < structLinks_.size(); ++id)
    {
        if (structLinks_[id] == kNoRecord && typed_.structType(id).libraryKind == runtime::LibraryStructKind::None)
        {
            return std::unexpected(makeError("struct type has no link identity"));
        }
    }
    return {};
}

Status ProjectPartitionBuilder::buildProjectDependencyClosure()
{
    directDependencies_.resize(projectCount_);

    for (std::size_t index = 0; index < typed_.linkProjectDependencyCount(); ++index)
    {
        const IrLinkProjectDependency& dependency = typed_.linkProjectDependency(index);
        if (dependency.consumerProject >= projectCount_ || dependency.providerProject >= projectCount_ ||
            dependency.consumerProject == dependency.providerProject)
        {
            return std::unexpected(makeError("project dependency references an invalid project"));
        }

        std::vector<std::uint32_t>& dependencies = directDependencies_[dependency.consumerProject];
        if (dependencies.size() >= limits_.maximumEntriesPerTable)
        {
            return std::unexpected(makeError("project dependency table exceeds the configured limit"));
        }
        dependencies.push_back(dependency.providerProject);
    }

    for (auto& dependencies : directDependencies_)
    {
        std::sort(dependencies.begin(), dependencies.end());
        dependencies.erase(std::unique(dependencies.begin(), dependencies.end()), dependencies.end());
    }

    dependencyReachability_.resize(projectCount_);
    std::vector<std::uint32_t> visitEpoch(projectCount_, 0);
    std::vector<std::uint32_t> pending;
    std::uint32_t epoch = 0;
    std::uint64_t totalReachableProjects = 0;

    for (std::size_t consumer = 0; consumer < projectCount_; ++consumer)
    {
        if (epoch == std::numeric_limits<std::uint32_t>::max())
        {
            std::fill(visitEpoch.begin(), visitEpoch.end(), 0);
            epoch = 0;
        }
        ++epoch;

        const auto& direct = directDependencies_[consumer];
        pending.assign(direct.begin(), direct.end());
        std::vector<std::uint32_t>& reachable = dependencyReachability_[consumer];
        while (!pending.empty())
        {
            const std::uint32_t provider = pending.back();
            pending.pop_back();
            if (provider == consumer)
            {
                return std::unexpected(makeError("project dependency closure contains a cycle"));
            }
            if (visitEpoch[provider] == epoch)
            {
                continue;
            }

            visitEpoch[provider] = epoch;
            if (reachable.size() >= limits_.maximumEntriesPerTable)
            {
                return std::unexpected(makeError("project dependency closure exceeds the configured limit"));
            }
            if (totalReachableProjects >= limits_.maximumEntriesPerTable)
            {
                return std::unexpected(makeError("aggregate project dependency closure exceeds the configured limit"));
            }
            reachable.push_back(provider);
            ++totalReachableProjects;

            const std::vector<std::uint32_t>& next = directDependencies_[provider];
            if (pending.size() > limits_.maximumEntriesPerTable ||
                next.size() > limits_.maximumEntriesPerTable - pending.size())
            {
                return std::unexpected(makeError("project dependency traversal exceeds the configured limit"));
            }
            pending.insert(pending.end(), next.begin(), next.end());
        }

        std::sort(reachable.begin(), reachable.end());
    }
    for (std::uint32_t project = 1; project < projectCount_; ++project)
    {
        if (!std::binary_search(
                dependencyReachability_.front().begin(), dependencyReachability_.front().end(), project))
        {
            return std::unexpected(makeError("project unit is outside the root dependency closure"));
        }
    }
    return {};
}

Status ProjectPartitionBuilder::initializeUnitMappings()
{
    units_.resize(projectCount_);
    for (std::size_t project = 0; project < projectCount_; ++project)
    {
        ProjectUnitState& unit = units_[project];
        unit.project = static_cast<std::uint32_t>(project);
        unit.name = projectNames_[project];
        unit.functionMap.assign(typed_.functionCount(), kNoLocalId);
        unit.globalMap.assign(typed_.globalCount(), kNoLocalId);
        unit.enumMap.assign(typed_.enumTypeCount(), kNoLocalId);
        unit.structMap.assign(typed_.structTypeCount(), kNoLocalId);
        unit.arrayMap.assign(typed_.arrayTypeCount(), kNoLocalId);
        unit.containerMap.assign(typed_.containerTypeCount(), kNoLocalId);
        unit.referenceMap.assign(typed_.referenceTypeCount(), kNoLocalId);
        unit.registerMap.assign(typed_.registerCount(), kNoLocalId);
        unit.stringMap.assign(typed_.stringConstantCount(), kNoLocalId);
        unit.nativeMap.assign(bytecode_.nativeBindings.size(), kNoLocalId);
        unit.hostMap.assign(bytecode_.hostBindings.size(), kNoLocalId);
        unit.localFunctionFirstRegisters.assign(typed_.functionCount(), kNoLocalId);
        unit.functionImports.assign(typed_.functionCount(), kNoRecord);
        unit.globalImports.assign(typed_.globalCount(), kNoRecord);
        unit.enumImports.assign(typed_.enumTypeCount(), kNoRecord);
        unit.structImports.assign(typed_.structTypeCount(), kNoRecord);
        unit.imports.unitName = unit.name;
        unit.exports.unitName = unit.name;
    }

    for (IrFunctionId id = 0; id < typed_.functionCount(); ++id)
    {
        ProjectUnitState& unit = units_[functionOwners_[id]];
        if (auto status = assignLocal(unit.functionMap, unit.functions, id, "function"); !status)
        {
            return status;
        }
    }
    for (IrGlobalId id = 0; id < typed_.globalCount(); ++id)
    {
        ProjectUnitState& unit = units_[globalOwners_[id]];
        if (auto status = assignLocal(unit.globalMap, unit.globals, id, "global"); !status)
        {
            return status;
        }
    }
    for (IrEnumId id = 0; id < typed_.enumTypeCount(); ++id)
    {
        if (typed_.enumType(id).libraryKind != runtime::LibraryEnumKind::None)
        {
            continue;
        }
        ProjectUnitState& unit = units_[enumOwners_[id]];
        if (auto status = assignLocal(unit.enumMap, unit.enums, id, "enum"); !status)
        {
            return status;
        }
    }
    for (IrStructId id = 0; id < typed_.structTypeCount(); ++id)
    {
        if (typed_.structType(id).libraryKind != runtime::LibraryStructKind::None)
        {
            continue;
        }
        ProjectUnitState& unit = units_[structOwners_[id]];
        if (auto status = assignLocal(unit.structMap, unit.structs, id, "struct"); !status)
        {
            return status;
        }
    }
    return {};
}

Status ProjectPartitionBuilder::assignLocal(std::vector<std::uint32_t>& map,
                                            std::vector<std::uint32_t>& oldIds,
                                            std::uint32_t oldId,
                                            std::string_view table)
{
    if (oldId >= map.size() || map[oldId] != kNoLocalId || oldIds.size() >= limits_.maximumEntriesPerTable ||
        oldIds.size() > kBytecodeLocalIdMaximum)
    {
        return std::unexpected(makeError("cannot assign a compact local " + std::string(table) + " ID"));
    }
    map[oldId] = static_cast<std::uint32_t>(oldIds.size());
    oldIds.push_back(oldId);
    return {};
}

Status ProjectPartitionBuilder::collectUnits()
{
    std::vector<std::uint32_t> registerOwners(typed_.registerCount(), kNoLocalId);
    for (ProjectUnitState& unit : units_)
    {
        for (const std::uint32_t functionId : unit.functions)
        {
            const IrFunction& function = typed_.function(functionId);
            if (!rangeFits(function.firstRegister, function.registerCount, typed_.registerCount()))
            {
                return std::unexpected(makeError("function register range is outside the closure", function.range));
            }
            unit.localFunctionFirstRegisters[functionId] = static_cast<std::uint32_t>(unit.registers.size());
            for (std::uint32_t offset = 0; offset < function.registerCount; ++offset)
            {
                const IrRegister reg = function.firstRegister + offset;
                if (registerOwners[reg] != kNoLocalId)
                {
                    return std::unexpected(makeError("function register ranges overlap", function.range));
                }
                registerOwners[reg] = unit.project;
                if (auto status = assignLocal(unit.registerMap, unit.registers, reg, "register"); !status)
                {
                    return status;
                }
            }
        }
    }
    if (std::ranges::any_of(registerOwners,
                            [](std::uint32_t owner)
                            {
                                return owner == kNoLocalId;
                            }))
    {
        return std::unexpected(makeError("closure register table is not partitioned by its functions"));
    }

    for (ProjectUnitState& unit : units_)
    {
        if (auto status = collectUnit(unit); !status)
        {
            return status;
        }
    }
    return {};
}

Status ProjectPartitionBuilder::collectUnit(ProjectUnitState& unit)
{
    for (const std::uint32_t provider : dependencyReachability_[unit.project])
    {
        auto added = addImportCandidate(unit,
                                        ImportCandidate{
                                            .kind = BytecodeLinkSymbolKind::UnitDependency,
                                            .providerProject = provider,
                                            .provider = projectNames_[provider],
                                        });
        if (!added)
        {
            return std::unexpected(std::move(added).error());
        }
    }

    for (std::size_t structIndex = 0; structIndex < unit.structs.size(); ++structIndex)
    {
        const auto structId = unit.structs[structIndex];
        const BytecodeStructType& structure = bytecode_.structTypes[structId];
        for (const IrTypeMetadata& field : structure.fields)
        {
            if (auto status = collectType(unit, field); !status)
            {
                return status;
            }
        }
    }

    for (const std::uint32_t globalId : unit.globals)
    {
        if (auto status = collectType(unit,
                                      IrTypeMetadata{
                                          .type = bytecode_.globalTypes[globalId],
                                          .enumType = bytecode_.globalEnumTypes[globalId],
                                          .structType = bytecode_.globalStructTypes[globalId],
                                          .arrayType = bytecode_.globalArrayTypes[globalId],
                                          .containerType = bytecode_.globalContainerTypes[globalId],
                                          .referenceType = bytecode_.globalReferenceTypes[globalId],
                                      });
            !status)
        {
            return status;
        }
    }

    for (const std::uint32_t reg : unit.registers)
    {
        if (auto status = collectType(unit,
                                      IrTypeMetadata{
                                          .type = bytecode_.registerTypes[reg],
                                          .enumType = bytecode_.registerEnumTypes[reg],
                                          .structType = bytecode_.registerStructTypes[reg],
                                          .arrayType = bytecode_.registerArrayTypes[reg],
                                          .containerType = bytecode_.registerContainerTypes[reg],
                                          .referenceType = bytecode_.registerReferenceTypes[reg],
                                      });
            !status)
        {
            return status;
        }
    }

    for (const std::uint32_t functionId : unit.functions)
    {
        const BytecodeFunction& function = bytecode_.functions[functionId];
        if (auto status = collectType(unit,
                                      IrTypeMetadata{
                                          .type = function.returnType,
                                          .enumType = function.returnEnumType,
                                          .structType = function.returnStructType,
                                          .arrayType = function.returnArrayType,
                                          .containerType = function.returnContainerType,
                                      });
            !status)
        {
            return status;
        }
        for (const BytecodeInstruction& instruction : function.instructions)
        {
            if (auto status = collectInstruction(unit, instruction); !status)
            {
                return status;
            }
        }
    }
    return collectPublicInterfaces(unit);
}

Status ProjectPartitionBuilder::collectType(ProjectUnitState& unit, const IrTypeMetadata& type, std::size_t depth)
{
    if (depth > kMaximumTypeDepth)
    {
        return std::unexpected(makeError("project structural type graph exceeds the depth limit"));
    }
    if (auto status = ensureEnum(unit, type.enumType, depth); !status)
    {
        return status;
    }
    if (auto status = ensureStruct(unit, type.structType, depth); !status)
    {
        return status;
    }
    if (auto status = ensureArray(unit, type.arrayType, depth); !status)
    {
        return status;
    }
    if (auto status = ensureMap(unit, type.containerType, depth); !status)
    {
        return status;
    }
    return ensureReference(unit, type.referenceType, depth);
}

Status ProjectPartitionBuilder::collectInstruction(ProjectUnitState& unit, const BytecodeInstruction& instruction)
{
    if (instruction.opcode == BytecodeOpcode::LoadReferenceFieldPath)
    {
        const auto count = instruction.argumentCount;
        if (count == 0 || !rangeFits(instruction.argumentOffset, count, bytecode_.fieldPathSteps.size()))
        {
            return std::unexpected(makeError("instruction field path slice is outside the closure", instruction.range));
        }
        if (count > limits_.verifierLimits.maximumWorkUnits - fieldPathWork_ ||
            count > std::numeric_limits<std::uint32_t>::max() - unit.fieldPathSteps)
        {
            return std::unexpected(makeNonAllocatingError(BytecodeProjectPartitionErrorKind::ResourceLimitExceeded));
        }
        fieldPathWork_ += count;
        unit.fieldPathSteps += count;
        if (unit.fieldPathSteps > limits_.maximumEntriesPerTable ||
            unit.fieldPathSteps > unit.program.fieldPathSteps.max_size() ||
            unit.fieldPathSteps > limits_.maximumDecodedFieldPathBytes / sizeof(IrFieldPathStep) ||
            limits_.maximumFileBytes < 16 || unit.fieldPathSteps > (limits_.maximumFileBytes - 16) / 24)
        {
            return std::unexpected(makeNonAllocatingError(BytecodeProjectPartitionErrorKind::ResourceLimitExceeded));
        }
    }
    if (auto status = ensureString(unit, instruction.stringConstant); !status)
    {
        return status;
    }
    if (auto status = ensureEnum(unit, instruction.enumType, 0); !status)
    {
        return status;
    }
    if (auto status = ensureStruct(unit, instruction.structType, 0); !status)
    {
        return status;
    }
    if (auto status = ensureArray(unit, instruction.arrayType, 0); !status)
    {
        return status;
    }
    if (auto status = ensureMap(unit, instruction.containerType, 0); !status)
    {
        return status;
    }
    if (auto status = ensureReference(unit, instruction.referenceType, 0); !status)
    {
        return status;
    }
    if (instruction.opcode == BytecodeOpcode::HostCall)
    {
        if (rootKind_ != ProjectRootKind::Executable || unit.project != 0)
        {
            return std::unexpected(
                makeError("typed host imports belong to the executable build root", instruction.range));
        }
        if (instruction.callee >= unit.hostMap.size())
        {
            return std::unexpected(makeError("host binding is outside the closure table", instruction.range));
        }
        if (unit.hostMap[instruction.callee] == kNoLocalId)
        {
            unit.hostMap[instruction.callee] = static_cast<std::uint32_t>(unit.hosts.size());
            unit.hosts.push_back(instruction.callee);
            const auto& binding = bytecode_.hostBindings[instruction.callee];
            if (auto status = collectType(unit, binding.result); !status)
            {
                return status;
            }
            for (const auto& parameter : binding.parameters)
            {
                if (auto status = collectType(unit, parameter); !status)
                {
                    return status;
                }
            }
        }
    }
    else if (instruction.opcode == BytecodeOpcode::NativeCall)
    {
        if (instruction.callee >= unit.nativeMap.size())
        {
            return std::unexpected(makeError("native binding is outside the closure table", instruction.range));
        }
        if (unit.nativeMap[instruction.callee] == kNoLocalId)
        {
            unit.nativeMap[instruction.callee] = static_cast<std::uint32_t>(unit.natives.size());
            unit.natives.push_back(instruction.callee);
        }
    }
    else if (instruction.callee != kInvalidIrFunctionId)
    {
        if (instruction.callee >= functionOwners_.size())
        {
            return std::unexpected(makeError("instruction references an invalid closure function", instruction.range));
        }
        if (functionOwners_[instruction.callee] != unit.project)
        {
            if (auto status = ensureFunctionImport(unit, instruction.callee); !status)
            {
                return status;
            }
        }
    }
    if (instruction.global != kInvalidIrGlobalId)
    {
        if (instruction.global >= globalOwners_.size())
        {
            return std::unexpected(makeError("instruction references an invalid closure global", instruction.range));
        }
        if (globalOwners_[instruction.global] != unit.project)
        {
            if (auto status = ensureGlobalImport(unit, instruction.global); !status)
            {
                return status;
            }
        }
    }
    return {};
}

Status ProjectPartitionBuilder::collectPublicInterfaces(ProjectUnitState& unit)
{
    for (std::size_t index = 0; index < typed_.linkFunctionCount(); ++index)
    {
        const IrLinkFunction& link = typed_.linkFunction(index);
        if (!link.isGlobal || functionOwners_[link.function] != unit.project)
        {
            continue;
        }
        if (auto status = collectType(unit, link.returnType); !status)
        {
            return status;
        }
        if (link.ownerStruct != kInvalidIrStructId)
        {
            if (auto status = ensureStruct(unit, link.ownerStruct, 0); !status)
            {
                return status;
            }
        }
        for (std::uint32_t parameter = 0; parameter < link.parameterCount; ++parameter)
        {
            if (auto status = collectType(unit, typed_.linkFunctionParameter(link.parameterOffset + parameter).type);
                !status)
            {
                return status;
            }
        }
    }
    for (std::size_t index = 0; index < typed_.linkGlobalCount(); ++index)
    {
        const IrLinkGlobal& link = typed_.linkGlobal(index);
        if (!link.isGlobal || link.isConstant || globalOwners_[link.global] != unit.project)
        {
            continue;
        }
        if (auto status = collectType(unit, link.type); !status)
        {
            return status;
        }
    }
    return {};
}

Status ProjectPartitionBuilder::ensureArray(ProjectUnitState& unit, IrArrayId id, std::size_t depth)
{
    if (id == kInvalidIrArrayId)
    {
        return {};
    }
    if (id >= bytecode_.arrayTypes.size())
    {
        return std::unexpected(makeError("type references an invalid array"));
    }
    if (unit.arrayMap[id] != kNoLocalId)
    {
        return {};
    }
    if (auto status = assignLocal(unit.arrayMap, unit.arrays, id, "array"); !status)
    {
        return status;
    }
    return collectType(unit, bytecode_.arrayTypes[id].element, depth + 1);
}

Status ProjectPartitionBuilder::ensureMap(ProjectUnitState& unit, IrContainerId id, std::size_t depth)
{
    if (id == kInvalidIrContainerId)
    {
        return {};
    }
    if (id >= bytecode_.containerTypes.size())
    {
        return std::unexpected(makeError("type references an invalid map"));
    }
    if (unit.containerMap[id] != kNoLocalId)
    {
        return {};
    }
    if (auto status = assignLocal(unit.containerMap, unit.maps, id, "map"); !status)
    {
        return status;
    }
    const BytecodeContainerType& containerType = bytecode_.containerTypes[id];
    if (isMapContainerKind(containerType.kind))
    {
        if (auto status = collectType(unit, containerType.key, depth + 1); !status)
        {
            return status;
        }
    }
    return collectType(unit, containerType.value, depth + 1);
}

Status ProjectPartitionBuilder::ensureReference(ProjectUnitState& unit, IrReferenceId id, std::size_t depth)
{
    if (id == kInvalidIrReferenceId)
    {
        return {};
    }
    if (id >= bytecode_.referenceTypes.size())
    {
        return std::unexpected(makeError("type references an invalid reference"));
    }
    if (unit.referenceMap[id] != kNoLocalId)
    {
        return {};
    }
    if (auto status = assignLocal(unit.referenceMap, unit.references, id, "reference"); !status)
    {
        return status;
    }
    return collectType(unit, bytecode_.referenceTypes[id].target, depth + 1);
}

Status ProjectPartitionBuilder::ensureProviderAllowed(const ProjectUnitState& unit,
                                                      std::uint32_t provider,
                                                      std::string_view context) const
{
    if (provider >= projectCount_ || provider == unit.project ||
        !std::binary_search(
            dependencyReachability_[unit.project].begin(), dependencyReachability_[unit.project].end(), provider))
    {
        return std::unexpected(
            makeError(std::string(context) + " references a project outside its dependency closure"));
    }
    return {};
}

Status ProjectPartitionBuilder::ensureEnum(ProjectUnitState& unit, IrEnumId id, std::size_t)
{
    if (id == kInvalidIrEnumId)
    {
        return {};
    }
    if (id >= enumOwners_.size())
    {
        return std::unexpected(makeError("type references an invalid enum"));
    }
    if (typed_.enumType(id).libraryKind != runtime::LibraryEnumKind::None)
    {
        return unit.enumMap[id] == kNoLocalId ? assignLocal(unit.enumMap, unit.enums, id, "library enum") : Status{};
    }
    if (enumOwners_[id] == unit.project)
    {
        if (unit.enumMap[id] == kNoLocalId)
        {
            return std::unexpected(makeError("local enum has no compact ID"));
        }
        return {};
    }
    if (unit.enumImports[id] != kNoRecord)
    {
        return {};
    }
    if (auto status = ensureProviderAllowed(unit, enumOwners_[id], "external enum"); !status)
    {
        return status;
    }
    const IrLinkEnum& link = typed_.linkEnum(enumLinks_[id]);
    if (!link.isGlobal)
    {
        return std::unexpected(
            makeError("project bytecode references module-private external enum '" + std::string(link.name) + "'"));
    }
    const IrLinkModule& identity = module(link.module);
    auto added = addImportCandidate(unit,
                                    ImportCandidate{
                                        .kind = BytecodeLinkSymbolKind::Enum,
                                        .originalId = id,
                                        .providerProject = enumOwners_[id],
                                        .provider = std::string(identity.provider),
                                        .module = std::string(identity.name),
                                        .name = std::string(link.name),
                                    });
    if (!added)
    {
        return std::unexpected(std::move(added).error());
    }
    unit.enumImports[id] = *added;
    return {};
}

Status ProjectPartitionBuilder::ensureStruct(ProjectUnitState& unit, IrStructId id, std::size_t depth)
{
    if (id == kInvalidIrStructId)
    {
        return {};
    }
    if (id >= structOwners_.size())
    {
        return std::unexpected(makeError("type references an invalid struct"));
    }
    if (typed_.structType(id).libraryKind != runtime::LibraryStructKind::None)
    {
        if (unit.structMap[id] != kNoLocalId)
        {
            return {};
        }
        if (auto assigned = assignLocal(unit.structMap, unit.structs, id, "library struct"); !assigned)
        {
            return assigned;
        }
        for (const auto& field : bytecode_.structTypes[id].fields)
        {
            if (auto collected = collectType(unit, field, depth + 1); !collected)
            {
                return collected;
            }
        }
        return {};
    }
    if (structOwners_[id] == unit.project)
    {
        if (unit.structMap[id] == kNoLocalId)
        {
            return std::unexpected(makeError("local struct has no compact ID"));
        }
        return {};
    }
    if (unit.structImports[id] != kNoRecord)
    {
        return {};
    }
    if (auto status = ensureProviderAllowed(unit, structOwners_[id], "external struct"); !status)
    {
        return status;
    }
    const IrLinkStruct& link = typed_.linkStruct(structLinks_[id]);
    if (!link.isGlobal)
    {
        return std::unexpected(
            makeError("project bytecode references module-private external struct '" + std::string(link.name) + "'"));
    }
    const IrLinkModule& identity = module(link.module);
    auto added = addImportCandidate(unit,
                                    ImportCandidate{
                                        .kind = BytecodeLinkSymbolKind::Struct,
                                        .originalId = id,
                                        .providerProject = structOwners_[id],
                                        .provider = std::string(identity.provider),
                                        .module = std::string(identity.name),
                                        .name = std::string(link.name),
                                    });
    if (!added)
    {
        return std::unexpected(std::move(added).error());
    }
    // Mark the nominal before walking its interface so an invalid recursive
    // by-value graph cannot recurse through import discovery indefinitely.
    unit.structImports[id] = *added;
    for (std::uint32_t field = 0; field < link.fieldCount; ++field)
    {
        if (auto status = collectType(unit, typed_.linkStructField(link.fieldOffset + field).type, depth + 1); !status)
        {
            return status;
        }
    }
    return {};
}

Status ProjectPartitionBuilder::ensureFunctionImport(ProjectUnitState& unit, IrFunctionId id)
{
    if (id >= functionOwners_.size())
    {
        return std::unexpected(makeError("call references an invalid function"));
    }
    if (functionOwners_[id] == unit.project)
    {
        return {};
    }
    if (unit.functionImports[id] != kNoRecord)
    {
        return {};
    }
    if (auto status = ensureProviderAllowed(unit, functionOwners_[id], "external function"); !status)
    {
        return status;
    }
    if (functionLinks_[id] == kNoRecord)
    {
        return std::unexpected(makeError("project bytecode calls an external compiler-generated function"));
    }
    const IrLinkFunction& link = typed_.linkFunction(functionLinks_[id]);
    if (!link.isGlobal)
    {
        return std::unexpected(makeError("project bytecode calls module-private external function '" +
                                             std::string(typed_.function(id).name) + "'",
                                         typed_.function(id).range));
    }
    const IrLinkModule& identity = module(link.module);
    auto added = addImportCandidate(unit,
                                    ImportCandidate{
                                        .kind = BytecodeLinkSymbolKind::Function,
                                        .originalId = id,
                                        .providerProject = functionOwners_[id],
                                        .provider = std::string(identity.provider),
                                        .module = std::string(identity.name),
                                        .name = std::string(typed_.function(id).name),
                                        .method = link.ownerStruct != kInvalidIrStructId,
                                    });
    if (!added)
    {
        return std::unexpected(std::move(added).error());
    }
    unit.functionImports[id] = *added;
    if (auto status = collectType(unit, link.returnType); !status)
    {
        return status;
    }
    if (link.ownerStruct != kInvalidIrStructId)
    {
        if (auto status = ensureStruct(unit, link.ownerStruct, 0); !status)
        {
            return status;
        }
    }
    for (std::uint32_t parameter = 0; parameter < link.parameterCount; ++parameter)
    {
        if (auto status = collectType(unit, typed_.linkFunctionParameter(link.parameterOffset + parameter).type);
            !status)
        {
            return status;
        }
    }
    return {};
}

Status ProjectPartitionBuilder::ensureGlobalImport(ProjectUnitState& unit, IrGlobalId id)
{
    if (id >= globalOwners_.size())
    {
        return std::unexpected(makeError("instruction references an invalid global"));
    }
    if (globalOwners_[id] == unit.project)
    {
        return {};
    }
    if (unit.globalImports[id] != kNoRecord)
    {
        return {};
    }
    if (auto status = ensureProviderAllowed(unit, globalOwners_[id], "external global"); !status)
    {
        return status;
    }
    const IrLinkGlobal& link = typed_.linkGlobal(globalLinks_[id]);
    if (!link.isGlobal || link.isConstant)
    {
        return std::unexpected(
            makeError("project bytecode references module-private external global '" + std::string(link.name) + "'"));
    }
    const IrLinkModule& identity = module(link.module);
    auto added = addImportCandidate(unit,
                                    ImportCandidate{
                                        .kind = BytecodeLinkSymbolKind::Global,
                                        .originalId = id,
                                        .providerProject = globalOwners_[id],
                                        .provider = std::string(identity.provider),
                                        .module = std::string(identity.name),
                                        .name = std::string(link.name),
                                    });
    if (!added)
    {
        return std::unexpected(std::move(added).error());
    }
    unit.globalImports[id] = *added;
    return collectType(unit, link.type);
}

Status ProjectPartitionBuilder::ensureString(ProjectUnitState& unit, IrStringId id)
{
    if (id == kInvalidIrStringId)
    {
        return {};
    }
    if (id >= bytecode_.stringConstants.size())
    {
        return std::unexpected(makeError("instruction references an invalid string"));
    }
    if (unit.stringMap[id] != kNoLocalId)
    {
        return {};
    }
    const std::uint64_t valueBytes = bytecode_.stringConstants[id].size();
    if (unit.stringBytes > limits_.maximumStringBytes || valueBytes > limits_.maximumStringBytes - unit.stringBytes)
    {
        return std::unexpected(makeError("project string table exceeds the configured byte limit"));
    }
    if (auto status = assignLocal(unit.stringMap, unit.strings, id, "string"); !status)
    {
        return status;
    }
    unit.stringBytes += valueBytes;
    return {};
}

PartitionResult<std::size_t> ProjectPartitionBuilder::addImportCandidate(ProjectUnitState& unit,
                                                                         ImportCandidate candidate)
{
    if (unit.importCandidates.size() >= limits_.maximumEntriesPerTable ||
        unit.importCandidates.size() >= kBytecodeLocalIdMaximum)
    {
        return std::unexpected(makeError("project import table exceeds the configured or imported-ID limit"));
    }
    const std::size_t serial = unit.importCandidates.size();
    unit.importCandidates.push_back(std::move(candidate));
    return serial;
}

PartitionResult<std::uint32_t> ProjectPartitionBuilder::remapLocal(std::uint32_t id,
                                                                   const std::vector<std::uint32_t>& map,
                                                                   std::string_view context) const
{
    if (id == kNoLocalId)
    {
        return kNoLocalId;
    }
    if (id >= map.size() || map[id] == kNoLocalId)
    {
        return std::unexpected(makeError(std::string(context) + " has no compact local ID"));
    }
    return map[id];
}

PartitionResult<std::uint32_t> ProjectPartitionBuilder::remapEnum(const ProjectUnitState& unit, IrEnumId id) const
{
    if (id == kInvalidIrEnumId)
    {
        return kInvalidIrEnumId;
    }
    if (id >= enumOwners_.size())
    {
        return std::unexpected(makeError("enum ID is outside the closure"));
    }
    if (enumOwners_[id] == unit.project || typed_.enumType(id).libraryKind != runtime::LibraryEnumKind::None)
    {
        return remapLocal(id, unit.enumMap, "enum");
    }
    const std::size_t serial = unit.enumImports[id];
    if (serial == kNoRecord || serial >= unit.importPositions.size())
    {
        return std::unexpected(makeError("external enum has no import record"));
    }
    const std::size_t position = unit.importPositions[serial];
    if (position >= kBytecodeLocalIdMaximum)
    {
        return std::unexpected(makeError("enum import index is not encodable"));
    }
    return kBytecodeImportedIdMask | static_cast<std::uint32_t>(position);
}

PartitionResult<std::uint32_t> ProjectPartitionBuilder::remapStruct(const ProjectUnitState& unit, IrStructId id) const
{
    if (id == kInvalidIrStructId)
    {
        return kInvalidIrStructId;
    }
    if (id >= structOwners_.size())
    {
        return std::unexpected(makeError("struct ID is outside the closure"));
    }
    if (structOwners_[id] == unit.project || typed_.structType(id).libraryKind != runtime::LibraryStructKind::None)
    {
        return remapLocal(id, unit.structMap, "struct");
    }
    const std::size_t serial = unit.structImports[id];
    if (serial == kNoRecord || serial >= unit.importPositions.size())
    {
        return std::unexpected(makeError("external struct has no import record"));
    }
    const std::size_t position = unit.importPositions[serial];
    if (position >= kBytecodeLocalIdMaximum)
    {
        return std::unexpected(makeError("struct import index is not encodable"));
    }
    return kBytecodeImportedIdMask | static_cast<std::uint32_t>(position);
}

PartitionResult<std::uint32_t> ProjectPartitionBuilder::remapFunction(const ProjectUnitState& unit,
                                                                      IrFunctionId id) const
{
    if (id == kInvalidIrFunctionId)
    {
        return kInvalidIrFunctionId;
    }
    if (id >= functionOwners_.size())
    {
        return std::unexpected(makeError("function ID is outside the closure"));
    }
    if (functionOwners_[id] == unit.project)
    {
        return remapLocal(id, unit.functionMap, "function");
    }
    const std::size_t serial = unit.functionImports[id];
    if (serial == kNoRecord || serial >= unit.importPositions.size())
    {
        return std::unexpected(makeError("external function has no import record"));
    }
    const std::size_t position = unit.importPositions[serial];
    if (position >= kBytecodeLocalIdMaximum)
    {
        return std::unexpected(makeError("function import index is not encodable"));
    }
    return kBytecodeImportedIdMask | static_cast<std::uint32_t>(position);
}

PartitionResult<std::uint32_t> ProjectPartitionBuilder::remapGlobal(const ProjectUnitState& unit, IrGlobalId id) const
{
    if (id == kInvalidIrGlobalId)
    {
        return kInvalidIrGlobalId;
    }
    if (id >= globalOwners_.size())
    {
        return std::unexpected(makeError("global ID is outside the closure"));
    }
    if (globalOwners_[id] == unit.project)
    {
        return remapLocal(id, unit.globalMap, "global");
    }
    const std::size_t serial = unit.globalImports[id];
    if (serial == kNoRecord || serial >= unit.importPositions.size())
    {
        return std::unexpected(makeError("external global has no import record"));
    }
    const std::size_t position = unit.importPositions[serial];
    if (position >= kBytecodeLocalIdMaximum)
    {
        return std::unexpected(makeError("global import index is not encodable"));
    }
    return kBytecodeImportedIdMask | static_cast<std::uint32_t>(position);
}

PartitionResult<IrRegister> ProjectPartitionBuilder::remapRegister(const ProjectUnitState& unit, IrRegister id) const
{
    if (id == kInvalidIrRegister)
    {
        return kInvalidIrRegister;
    }
    auto mapped = remapLocal(id, unit.registerMap, "register");
    if (!mapped)
    {
        return std::unexpected(std::move(mapped).error());
    }
    return static_cast<IrRegister>(*mapped);
}

PartitionResult<IrTypeMetadata> ProjectPartitionBuilder::remapType(const ProjectUnitState& unit,
                                                                   IrTypeMetadata type) const
{
    auto enumType = remapEnum(unit, type.enumType);
    if (!enumType)
    {
        return std::unexpected(std::move(enumType).error());
    }
    auto structType = remapStruct(unit, type.structType);
    if (!structType)
    {
        return std::unexpected(std::move(structType).error());
    }
    auto arrayType = remapLocal(type.arrayType, unit.arrayMap, "array type");
    if (!arrayType)
    {
        return std::unexpected(std::move(arrayType).error());
    }
    auto containerType = remapLocal(type.containerType, unit.containerMap, "map type");
    if (!containerType)
    {
        return std::unexpected(std::move(containerType).error());
    }
    auto referenceType = remapLocal(type.referenceType, unit.referenceMap, "reference type");
    if (!referenceType)
    {
        return std::unexpected(std::move(referenceType).error());
    }
    type.enumType = static_cast<IrEnumId>(*enumType);
    type.structType = static_cast<IrStructId>(*structType);
    type.arrayType = static_cast<IrArrayId>(*arrayType);
    type.containerType = static_cast<IrContainerId>(*containerType);
    type.referenceType = static_cast<IrReferenceId>(*referenceType);
    return type;
}

PartitionResult<runtime::ResourceVector<std::byte>>
ProjectPartitionBuilder::encodeFunctionInterface(const ProjectUnitState& unit, const IrLinkFunction& link) const
{
    auto returnType = remapType(unit, link.returnType);
    if (!returnType)
    {
        return std::unexpected(std::move(returnType).error());
    }
    std::optional<IrTypeMetadata> owner;
    if (link.ownerStruct != kInvalidIrStructId)
    {
        auto ownerId = remapStruct(unit, link.ownerStruct);
        if (!ownerId)
        {
            return std::unexpected(std::move(ownerId).error());
        }
        owner = IrTypeMetadata{
            .type = ValueType::Struct,
            .structType = static_cast<IrStructId>(*ownerId),
        };
    }
    std::vector<BytecodeLinkNamedType> parameters;
    parameters.reserve(link.parameterCount);
    for (std::uint32_t index = 0; index < link.parameterCount; ++index)
    {
        const IrLinkNamedType& source = typed_.linkFunctionParameter(link.parameterOffset + index);
        auto type = remapType(unit, source.type);
        if (!type)
        {
            return std::unexpected(std::move(type).error());
        }
        parameters.push_back(BytecodeLinkNamedType{
            .name = std::string(source.name),
            .type = *type,
        });
    }
    auto encoded = encodeBytecodeFunctionLinkInterface(*returnType, owner, parameters, limits_);
    if (!encoded)
    {
        return std::unexpected(forwardInterfaceError("could not encode function link interface: ", encoded.error()));
    }
    return std::move(*encoded);
}

PartitionResult<runtime::ResourceVector<std::byte>>
ProjectPartitionBuilder::encodeGlobalInterface(const ProjectUnitState& unit, const IrLinkGlobal& link) const
{
    auto type = remapType(unit, link.type);
    if (!type)
    {
        return std::unexpected(std::move(type).error());
    }
    auto encoded = encodeBytecodeGlobalLinkInterface(*type, limits_);
    if (!encoded)
    {
        return std::unexpected(forwardInterfaceError("could not encode global link interface: ", encoded.error()));
    }
    return std::move(*encoded);
}

PartitionResult<runtime::ResourceVector<std::byte>>
ProjectPartitionBuilder::encodeEnumInterface(const IrLinkEnum& link) const
{
    if (link.type >= typed_.enumTypeCount())
    {
        return std::unexpected(makeError("enum interface has an invalid type"));
    }
    const IrEnumType& type = typed_.enumType(link.type);
    std::vector<BytecodeLinkEnumMember> members;
    members.reserve(link.memberCount);
    for (std::uint32_t index = 0; index < link.memberCount; ++index)
    {
        const IrLinkEnumMember& member = typed_.linkEnumMember(link.memberOffset + index);
        members.push_back(BytecodeLinkEnumMember{
            .name = std::string(member.name),
            .value = member.value,
        });
    }
    auto encoded = encodeBytecodeEnumLinkInterface(type.underlyingType, type.isFlags, members, limits_);
    if (!encoded)
    {
        return std::unexpected(forwardInterfaceError("could not encode enum link interface: ", encoded.error()));
    }
    return std::move(*encoded);
}

PartitionResult<runtime::ResourceVector<std::byte>>
ProjectPartitionBuilder::encodeStructInterface(const ProjectUnitState& unit, const IrLinkStruct& link) const
{
    std::vector<BytecodeLinkNamedType> fields;
    fields.reserve(link.fieldCount);
    for (std::uint32_t index = 0; index < link.fieldCount; ++index)
    {
        const IrLinkNamedType& source = typed_.linkStructField(link.fieldOffset + index);
        auto type = remapType(unit, source.type);
        if (!type)
        {
            return std::unexpected(std::move(type).error());
        }
        fields.push_back(BytecodeLinkNamedType{
            .name = std::string(source.name),
            .type = *type,
        });
    }
    auto encoded = encodeBytecodeStructLinkInterface(fields, limits_, typed_.structType(link.type).hostObject);
    if (!encoded)
    {
        return std::unexpected(forwardInterfaceError("could not encode struct link interface: ", encoded.error()));
    }
    return std::move(*encoded);
}

PartitionResult<BytecodeLinkSymbol> ProjectPartitionBuilder::encodeImportCandidate(const ProjectUnitState& unit,
                                                                                   std::size_t serial) const
{
    if (serial >= unit.importCandidates.size() || serial >= unit.importPositions.size())
    {
        return std::unexpected(makeError("invalid import candidate serial"));
    }
    const ImportCandidate& candidate = unit.importCandidates[serial];
    BytecodeLinkSymbol symbol{
        .kind = candidate.kind,
        .method = candidate.method,
        .provider = runtime::ResourceString(candidate.provider),
        .module = runtime::ResourceString(candidate.module),
        .name = runtime::ResourceString(candidate.name),
    };
    const std::size_t position = unit.importPositions[serial];
    if (candidate.kind == BytecodeLinkSymbolKind::UnitDependency)
    {
        symbol.targetId = kInvalidIrFunctionId;
        return symbol;
    }
    if (position >= kBytecodeLocalIdMaximum)
    {
        return std::unexpected(makeError("import index is not encodable"));
    }
    symbol.targetId = kBytecodeImportedIdMask | static_cast<std::uint32_t>(position);
    switch (candidate.kind)
    {
    case BytecodeLinkSymbolKind::Function:
    {
        const std::size_t linkIndex = functionLinks_[candidate.originalId];
        if (linkIndex == kNoRecord)
        {
            return std::unexpected(makeError("function import has no link identity"));
        }
        auto encoded = encodeFunctionInterface(unit, typed_.linkFunction(linkIndex));
        if (!encoded)
        {
            return std::unexpected(std::move(encoded).error());
        }
        symbol.interfaceBytes = std::move(*encoded);
        symbol.executionKind = typed_.function(candidate.originalId).kind;
        break;
    }
    case BytecodeLinkSymbolKind::Global:
    {
        const std::size_t linkIndex = globalLinks_[candidate.originalId];
        if (linkIndex == kNoRecord)
        {
            return std::unexpected(makeError("global import has no link identity"));
        }
        auto encoded = encodeGlobalInterface(unit, typed_.linkGlobal(linkIndex));
        if (!encoded)
        {
            return std::unexpected(std::move(encoded).error());
        }
        symbol.interfaceBytes = std::move(*encoded);
        break;
    }
    case BytecodeLinkSymbolKind::Enum:
    {
        const std::size_t linkIndex = enumLinks_[candidate.originalId];
        if (linkIndex == kNoRecord)
        {
            return std::unexpected(makeError("enum import has no link identity"));
        }
        auto encoded = encodeEnumInterface(typed_.linkEnum(linkIndex));
        if (!encoded)
        {
            return std::unexpected(std::move(encoded).error());
        }
        symbol.interfaceBytes = std::move(*encoded);
        break;
    }
    case BytecodeLinkSymbolKind::Struct:
    {
        const std::size_t linkIndex = structLinks_[candidate.originalId];
        if (linkIndex == kNoRecord)
        {
            return std::unexpected(makeError("struct import has no link identity"));
        }
        auto encoded = encodeStructInterface(unit, typed_.linkStruct(linkIndex));
        if (!encoded)
        {
            return std::unexpected(std::move(encoded).error());
        }
        symbol.interfaceBytes = std::move(*encoded);
        break;
    }
    case BytecodeLinkSymbolKind::UnitDependency:
        break;
    }
    return symbol;
}

Status ProjectPartitionBuilder::finalizeImports(ProjectUnitState& unit)
{
    unit.importOrder.resize(unit.importCandidates.size());
    for (std::size_t index = 0; index < unit.importOrder.size(); ++index)
    {
        unit.importOrder[index] = index;
    }
    std::sort(unit.importOrder.begin(),
              unit.importOrder.end(),
              [&](std::size_t left, std::size_t right)
              {
                  const ImportCandidate& a = unit.importCandidates[left];
                  const ImportCandidate& b = unit.importCandidates[right];
                  if (a.provider != b.provider)
                  {
                      return a.provider < b.provider;
                  }
                  if (a.module != b.module)
                  {
                      return a.module < b.module;
                  }
                  if (a.kind != b.kind)
                  {
                      return static_cast<std::uint32_t>(a.kind) < static_cast<std::uint32_t>(b.kind);
                  }
                  if (a.name != b.name)
                  {
                      return a.name < b.name;
                  }
                  if (a.method != b.method)
                  {
                      return a.method < b.method;
                  }
                  return a.originalId < b.originalId;
              });
    unit.importPositions.resize(unit.importCandidates.size(), kNoRecord);

    // Interface bytes contain imported nominal indices. Nominal record
    // positions are fixed by provider/module/kind/name; the only remaining
    // reorderable groups are callable overloads. Re-encode after each overload
    // ordering update and require a small deterministic fixed point.
    runtime::ResourceVector<BytecodeLinkSymbol> records;
    bool stable = false;
    for (std::size_t pass = 0; pass < 4; ++pass)
    {
        for (std::size_t position = 0; position < unit.importOrder.size(); ++position)
        {
            unit.importPositions[unit.importOrder[position]] = position;
        }

        records.clear();
        records.reserve(unit.importOrder.size());
        for (const std::size_t serial : unit.importOrder)
        {
            auto encoded = encodeImportCandidate(unit, serial);
            if (!encoded)
            {
                return std::unexpected(std::move(encoded).error());
            }
            records.push_back(std::move(*encoded));
        }
        std::vector<std::size_t> permutation(unit.importOrder.size());
        for (std::size_t index = 0; index < permutation.size(); ++index)
        {
            permutation[index] = index;
        }
        std::sort(permutation.begin(),
                  permutation.end(),
                  [&](std::size_t left, std::size_t right)
                  {
                      return symbolLess(records[left], records[right]);
                  });
        std::vector<std::size_t> reordered;
        reordered.reserve(unit.importOrder.size());
        for (const std::size_t index : permutation)
        {
            reordered.push_back(unit.importOrder[index]);
        }
        if (reordered == unit.importOrder)
        {
            stable = true;
            break;
        }
        unit.importOrder = std::move(reordered);
    }
    if (!stable)
    {
        return std::unexpected(makeError("canonical import ordering did not reach a stable encoding"));
    }

    for (std::size_t index = 1; index < records.size(); ++index)
    {
        if (!symbolLess(records[index - 1], records[index]))
        {
            return std::unexpected(makeError("project imports contain a duplicate public identity"));
        }
    }
    unit.imports.symbols = std::move(records);
    return {};
}

Status ProjectPartitionBuilder::buildProgram(ProjectUnitState& unit)
{
    BytecodeProgram& result = unit.program;
    if (rootKind_ == ProjectRootKind::Executable && unit.project == 0)
    {
        result.callLimits = bytecode_.callLimits;
    }
    for (const auto oldId : unit.natives)
    {
        result.nativeBindings.push_back(bytecode_.nativeBindings[oldId]);
    }
    result.hostBindings.reserve(unit.hosts.size());
    for (const auto oldId : unit.hosts)
    {
        auto binding = bytecode_.hostBindings[oldId];
        auto returned = remapType(unit, binding.result);
        if (!returned)
        {
            return std::unexpected(std::move(returned).error());
        }
        binding.result = *returned;
        for (auto& parameter : binding.parameters)
        {
            auto type = remapType(unit, parameter);
            if (!type)
            {
                return std::unexpected(std::move(type).error());
            }
            parameter = *type;
        }
        result.hostBindings.push_back(std::move(binding));
    }
    result.registerTypes.reserve(unit.registers.size());
    result.registerEnumTypes.reserve(unit.registers.size());
    result.registerStructTypes.reserve(unit.registers.size());
    result.registerArrayTypes.reserve(unit.registers.size());
    result.registerContainerTypes.reserve(unit.registers.size());
    result.registerReferenceTypes.reserve(unit.registers.size());
    for (const std::uint32_t oldId : unit.registers)
    {
        auto enumType = remapEnum(unit, bytecode_.registerEnumTypes[oldId]);
        if (!enumType)
        {
            return std::unexpected(std::move(enumType).error());
        }
        auto structure = remapStruct(unit, bytecode_.registerStructTypes[oldId]);
        if (!structure)
        {
            return std::unexpected(std::move(structure).error());
        }
        auto array = remapLocal(bytecode_.registerArrayTypes[oldId], unit.arrayMap, "register array");
        if (!array)
        {
            return std::unexpected(std::move(array).error());
        }
        auto containerType = remapLocal(bytecode_.registerContainerTypes[oldId], unit.containerMap, "register map");
        if (!containerType)
        {
            return std::unexpected(std::move(containerType).error());
        }
        auto reference = remapLocal(bytecode_.registerReferenceTypes[oldId], unit.referenceMap, "register reference");
        if (!reference)
        {
            return std::unexpected(std::move(reference).error());
        }
        result.registerTypes.push_back(bytecode_.registerTypes[oldId]);
        result.registerEnumTypes.push_back(static_cast<IrEnumId>(*enumType));
        result.registerStructTypes.push_back(static_cast<IrStructId>(*structure));
        result.registerArrayTypes.push_back(static_cast<IrArrayId>(*array));
        result.registerContainerTypes.push_back(static_cast<IrContainerId>(*containerType));
        result.registerReferenceTypes.push_back(static_cast<IrReferenceId>(*reference));
    }

    result.globalTypes.reserve(unit.globals.size());
    result.globalEnumTypes.reserve(unit.globals.size());
    result.globalStructTypes.reserve(unit.globals.size());
    result.globalArrayTypes.reserve(unit.globals.size());
    result.globalContainerTypes.reserve(unit.globals.size());
    result.globalReferenceTypes.reserve(unit.globals.size());
    for (const std::uint32_t oldId : unit.globals)
    {
        auto enumType = remapEnum(unit, bytecode_.globalEnumTypes[oldId]);
        if (!enumType)
        {
            return std::unexpected(std::move(enumType).error());
        }
        auto structure = remapStruct(unit, bytecode_.globalStructTypes[oldId]);
        if (!structure)
        {
            return std::unexpected(std::move(structure).error());
        }
        auto array = remapLocal(bytecode_.globalArrayTypes[oldId], unit.arrayMap, "global array");
        if (!array)
        {
            return std::unexpected(std::move(array).error());
        }
        auto containerType = remapLocal(bytecode_.globalContainerTypes[oldId], unit.containerMap, "global map");
        if (!containerType)
        {
            return std::unexpected(std::move(containerType).error());
        }
        auto reference = remapLocal(bytecode_.globalReferenceTypes[oldId], unit.referenceMap, "global reference");
        if (!reference)
        {
            return std::unexpected(std::move(reference).error());
        }
        result.globalTypes.push_back(bytecode_.globalTypes[oldId]);
        result.globalEnumTypes.push_back(static_cast<IrEnumId>(*enumType));
        result.globalStructTypes.push_back(static_cast<IrStructId>(*structure));
        result.globalArrayTypes.push_back(static_cast<IrArrayId>(*array));
        result.globalContainerTypes.push_back(static_cast<IrContainerId>(*containerType));
        result.globalReferenceTypes.push_back(static_cast<IrReferenceId>(*reference));
    }

    result.stringConstants.reserve(unit.strings.size());
    for (const std::uint32_t oldId : unit.strings)
    {
        result.stringConstants.push_back(bytecode_.stringConstants[oldId]);
    }

    result.enumTypes.reserve(unit.enums.size());
    for (const std::uint32_t oldId : unit.enums)
    {
        if (typed_.enumType(oldId).libraryKind == runtime::LibraryEnumKind::None)
        {
            result.enumTypes.push_back(std::move(bytecode_.enumTypes[oldId]));
        }
        else
        {
            result.enumTypes.push_back(bytecode_.enumTypes[oldId]);
        }
    }

    result.structTypes.reserve(unit.structs.size());
    for (const std::uint32_t oldId : unit.structs)
    {
        BytecodeStructType destination = typed_.structType(oldId).libraryKind == runtime::LibraryStructKind::None
                                             ? std::move(bytecode_.structTypes[oldId])
                                             : bytecode_.structTypes[oldId];
        for (IrTypeMetadata& field : destination.fields)
        {
            auto remapped = remapType(unit, field);
            if (!remapped)
            {
                return std::unexpected(std::move(remapped).error());
            }
            field = *remapped;
        }
        result.structTypes.push_back(std::move(destination));
    }

    result.arrayTypes.reserve(unit.arrays.size());
    for (const std::uint32_t oldId : unit.arrays)
    {
        BytecodeArrayType destination = bytecode_.arrayTypes[oldId];
        auto element = remapType(unit, destination.element);
        if (!element)
        {
            return std::unexpected(std::move(element).error());
        }
        destination.element = *element;
        result.arrayTypes.push_back(std::move(destination));
    }
    result.containerTypes.reserve(unit.maps.size());
    for (const std::uint32_t oldId : unit.maps)
    {
        BytecodeContainerType destination = bytecode_.containerTypes[oldId];
        auto key = remapType(unit, destination.key);
        if (!key)
        {
            return std::unexpected(std::move(key).error());
        }
        auto value = remapType(unit, destination.value);
        if (!value)
        {
            return std::unexpected(std::move(value).error());
        }
        destination.key = *key;
        destination.value = *value;
        result.containerTypes.push_back(std::move(destination));
    }
    result.referenceTypes.reserve(unit.references.size());
    for (const std::uint32_t oldId : unit.references)
    {
        BytecodeReferenceType destination = bytecode_.referenceTypes[oldId];
        auto target = remapType(unit, destination.target);
        if (!target)
        {
            return std::unexpected(std::move(target).error());
        }
        destination.target = *target;
        result.referenceTypes.push_back(std::move(destination));
    }

    result.fieldPathSteps.reserve(static_cast<std::size_t>(unit.fieldPathSteps));
    result.functions.reserve(unit.functions.size() + 1U);
    std::vector<IrFunctionId> initializers;
    for (const std::uint32_t oldId : unit.functions)
    {
        BytecodeFunction function = std::move(bytecode_.functions[oldId]);
        function.firstRegister = unit.localFunctionFirstRegisters[oldId];
        auto returnEnum = remapEnum(unit, function.returnEnumType);
        if (!returnEnum)
        {
            return std::unexpected(std::move(returnEnum).error());
        }
        auto returnStruct = remapStruct(unit, function.returnStructType);
        if (!returnStruct)
        {
            return std::unexpected(std::move(returnStruct).error());
        }
        auto returnArray = remapLocal(function.returnArrayType, unit.arrayMap, "function return array");
        if (!returnArray)
        {
            return std::unexpected(std::move(returnArray).error());
        }
        auto returnMap = remapLocal(function.returnContainerType, unit.containerMap, "function return map");
        if (!returnMap)
        {
            return std::unexpected(std::move(returnMap).error());
        }
        function.returnEnumType = static_cast<IrEnumId>(*returnEnum);
        function.returnStructType = static_cast<IrStructId>(*returnStruct);
        function.returnArrayType = static_cast<IrArrayId>(*returnArray);
        function.returnContainerType = static_cast<IrContainerId>(*returnMap);
        for (IrRegister& parameter : function.parameterRegisters)
        {
            auto remapped = remapRegister(unit, parameter);
            if (!remapped)
            {
                return std::unexpected(std::move(remapped).error());
            }
            parameter = *remapped;
        }

        if (function.concurrency)
        {
            const auto& source = *function.concurrency;
            auto metadata = std::allocate_shared<BytecodeConcurrency>(
                std::pmr::polymorphic_allocator<BytecodeConcurrency>(limits_.memoryResource), limits_.memoryResource);
            metadata->kind = source.kind;
            metadata->callees.reserve(source.callees.size());
            for (const auto callee : source.callees)
            {
                auto mapped = remapFunction(unit, callee);
                if (!mapped)
                {
                    return std::unexpected(std::move(mapped).error());
                }
                metadata->callees.push_back(*mapped);
            }
            metadata->liveRegisters.reserve(source.liveRegisters.size());
            for (const auto reg : source.liveRegisters)
            {
                auto mapped = remapRegister(unit, reg);
                if (!mapped)
                {
                    return std::unexpected(std::move(mapped).error());
                }
                metadata->liveRegisters.push_back(*mapped);
            }
            metadata->arguments.assign(source.arguments.begin(), source.arguments.end());
            metadata->suspensions.assign(source.suspensions.begin(), source.suspensions.end());
            metadata->cleanup.assign(source.cleanup.begin(), source.cleanup.end());
            function.concurrency = std::move(metadata);
        }

        for (BytecodeInstruction& instruction : function.instructions)
        {
            for (IrRegister* reg : {&instruction.result, &instruction.first, &instruction.second, &instruction.third})
            {
                auto remapped = remapRegister(unit, *reg);
                if (!remapped)
                {
                    return std::unexpected(std::move(remapped).error());
                }
                *reg = *remapped;
            }
            auto stringId = remapLocal(instruction.stringConstant, unit.stringMap, "string constant");
            if (!stringId)
            {
                return std::unexpected(std::move(stringId).error());
            }
            auto enumId = remapEnum(unit, instruction.enumType);
            if (!enumId)
            {
                return std::unexpected(std::move(enumId).error());
            }
            auto structId = remapStruct(unit, instruction.structType);
            if (!structId)
            {
                return std::unexpected(std::move(structId).error());
            }
            auto arrayId = remapLocal(instruction.arrayType, unit.arrayMap, "instruction array");
            if (!arrayId)
            {
                return std::unexpected(std::move(arrayId).error());
            }
            auto mapId = remapLocal(instruction.containerType, unit.containerMap, "instruction map");
            if (!mapId)
            {
                return std::unexpected(std::move(mapId).error());
            }
            auto referenceId = remapLocal(instruction.referenceType, unit.referenceMap, "instruction reference");
            if (!referenceId)
            {
                return std::unexpected(std::move(referenceId).error());
            }
            auto callee = instruction.opcode == BytecodeOpcode::NativeCall
                              ? remapLocal(instruction.callee, unit.nativeMap, "native binding")
                          : instruction.opcode == BytecodeOpcode::HostCall
                              ? remapLocal(instruction.callee, unit.hostMap, "host binding")
                              : remapFunction(unit, instruction.callee);
            if (!callee)
            {
                return std::unexpected(std::move(callee).error());
            }
            auto global = remapGlobal(unit, instruction.global);
            if (!global)
            {
                return std::unexpected(std::move(global).error());
            }
            instruction.stringConstant = static_cast<IrStringId>(*stringId);
            instruction.enumType = static_cast<IrEnumId>(*enumId);
            instruction.structType = static_cast<IrStructId>(*structId);
            instruction.arrayType = static_cast<IrArrayId>(*arrayId);
            instruction.containerType = static_cast<IrContainerId>(*mapId);
            instruction.referenceType = static_cast<IrReferenceId>(*referenceId);
            instruction.callee = static_cast<IrFunctionId>(*callee);
            instruction.global = static_cast<IrGlobalId>(*global);

            if (usesArgumentSlice(instruction.opcode))
            {
                if (!rangeFits(instruction.argumentOffset, instruction.argumentCount, bytecode_.callArguments.size()) ||
                    result.callArguments.size() > std::numeric_limits<std::uint32_t>::max() - instruction.argumentCount)
                {
                    return std::unexpected(
                        makeError("instruction argument slice cannot be compacted", instruction.range));
                }
                const std::uint32_t sourceOffset = instruction.argumentOffset;
                instruction.argumentOffset = static_cast<std::uint32_t>(result.callArguments.size());
                for (std::uint32_t argument = 0; argument < instruction.argumentCount; ++argument)
                {
                    auto remapped = remapRegister(unit, bytecode_.callArguments[sourceOffset + argument]);
                    if (!remapped)
                    {
                        return std::unexpected(std::move(remapped).error());
                    }
                    result.callArguments.push_back(*remapped);
                }
            }
            else if (instruction.opcode == BytecodeOpcode::LoadReferenceFieldPath)
            {
                if (!rangeFits(
                        instruction.argumentOffset, instruction.argumentCount, bytecode_.fieldPathSteps.size()) ||
                    result.fieldPathSteps.size() > unit.fieldPathSteps ||
                    instruction.argumentCount > unit.fieldPathSteps - result.fieldPathSteps.size())
                {
                    return std::unexpected(
                        makeError("instruction field path slice cannot be compacted", instruction.range));
                }
                const auto sourceOffset = instruction.argumentOffset;
                instruction.argumentOffset = static_cast<std::uint32_t>(result.fieldPathSteps.size());
                const auto firstStep = bytecode_.fieldPathSteps.begin() + sourceOffset;
                result.fieldPathSteps.insert(
                    result.fieldPathSteps.end(), firstStep, firstStep + instruction.argumentCount);
            }
            else if (instruction.opcode != BytecodeOpcode::AwaitAll)
            {
                instruction.argumentOffset = 0;
                instruction.argumentCount = 0;
            }
        }

        const IrFunctionId localId = static_cast<IrFunctionId>(result.functions.size());
        if (typed_.function(oldId).isEntry)
        {
            if (rootKind_ != ProjectRootKind::Executable || unit.project != 0 ||
                result.entryFunction != kInvalidIrFunctionId)
            {
                return std::unexpected(
                    makeError("entry function belongs to an invalid project unit", typed_.function(oldId).range));
            }
            result.entryFunction = localId;
        }
        if (typed_.function(oldId).isInitializer)
        {
            initializers.push_back(localId);
        }
        result.functions.push_back(std::move(function));
    }
    if (rootKind_ == ProjectRootKind::Executable && unit.project == 0 && result.entryFunction == kInvalidIrFunctionId)
    {
        return std::unexpected(makeError("project zero has no executable entry"));
    }
    if ((rootKind_ == ProjectRootKind::Library || unit.project != 0) && result.entryFunction != kInvalidIrFunctionId)
    {
        return std::unexpected(makeError("library unit contains an entry function"));
    }
    if (auto status = appendInitializerDispatcher(unit, initializers); !status)
    {
        return status;
    }
    return buildPublicMetadata(unit);
}

Status ProjectPartitionBuilder::buildPublicMetadata(ProjectUnitState& unit)
{
    if (rootKind_ != ProjectRootKind::Executable || unit.project != 0)
    {
        unit.program.publicFunctions.clear();
        unit.program.publicNominalTypes.clear();
        return {};
    }

    unit.program.publicNominalTypes.reserve(bytecode_.publicNominalTypes.size());
    for (const BytecodePublicNominalType& source : bytecode_.publicNominalTypes)
    {
        BytecodePublicNominalType destination = source;
        if (source.kind == BytecodePublicNominalKind::Struct)
        {
            auto id = remapStruct(unit, static_cast<IrStructId>(source.typeId));
            if (!id)
            {
                return std::unexpected(std::move(id).error());
            }
            destination.typeId = *id;
        }
        else
        {
            auto id = remapEnum(unit, static_cast<IrEnumId>(source.typeId));
            if (!id)
            {
                return std::unexpected(std::move(id).error());
            }
            destination.typeId = *id;
        }
        unit.program.publicNominalTypes.push_back(std::move(destination));
    }

    unit.program.publicFunctions.reserve(bytecode_.publicFunctions.size());
    for (const BytecodePublicFunction& source : bytecode_.publicFunctions)
    {
        BytecodePublicFunction destination = source;
        auto function = remapFunction(unit, source.function);
        if (!function)
        {
            return std::unexpected(std::move(function).error());
        }
        auto owner = remapStruct(unit, source.ownerStruct);
        if (!owner)
        {
            return std::unexpected(std::move(owner).error());
        }
        auto returnType = remapType(unit, source.returnType);
        if (!returnType)
        {
            return std::unexpected(std::move(returnType).error());
        }
        destination.function = *function;
        destination.ownerStruct = *owner;
        destination.returnType = *returnType;
        for (BytecodePublicArgument& argument : destination.arguments)
        {
            auto type = remapType(unit, argument.type);
            if (!type)
            {
                return std::unexpected(std::move(type).error());
            }
            argument.type = *type;
        }
        unit.program.publicFunctions.push_back(std::move(destination));
    }
    return {};
}

PartitionResult<BytecodeArtifact> ProjectPartitionBuilder::takeLibraryArtifact(ProjectUnitState& unit)
{
    if (unit.program.entryFunction != kInvalidIrFunctionId)
    {
        return std::unexpected(makeError("partitioned library '" + unit.name + "' contains an entry function"));
    }
    unit.program.publicFunctions.clear();
    unit.program.publicNominalTypes.clear();
    if (auto status = buildExports(unit); !status)
    {
        return std::unexpected(std::move(status).error());
    }
    BytecodeArtifact artifact{
        .kind = BytecodeArtifactKind::Library,
        .program = std::move(unit.program),
        .linkMetadata =
            BytecodeLinkMetadata{
                .imports = std::move(unit.imports),
                .exports = std::move(unit.exports),
            },
    };
    auto verified = verifyBytecodeLinkableArtifact(artifact, limits_);
    if (!verified)
    {
        const BytecodeProjectPartitionErrorKind kind = partitionErrorKind(verified.error().kind);
        if (kind != BytecodeProjectPartitionErrorKind::ValidationFailed)
        {
            return std::unexpected(makeNonAllocatingError(kind));
        }
        return std::unexpected(
            makeError("partitioned library '" + unit.name + "' failed link verification: " + verified.error().message,
                      verified.error().range));
    }
    return artifact;
}

Status ProjectPartitionBuilder::appendInitializerDispatcher(ProjectUnitState& unit,
                                                            std::span<const IrFunctionId> initializers)
{
    BytecodeProgram& program = unit.program;
    if (initializers.empty())
    {
        program.initializerFunction = kInvalidIrFunctionId;
        return {};
    }
    if (initializers.size() == 1)
    {
        program.initializerFunction = initializers.front();
        return {};
    }
    if (program.functions.size() >= limits_.maximumEntriesPerTable ||
        program.functions.size() > kBytecodeLocalIdMaximum || initializers.size() >= limits_.maximumEntriesPerTable)
    {
        return std::unexpected(makeError("project initializer dispatcher exceeds the configured limit"));
    }
    BytecodeFunction dispatcher;
    dispatcher.name = "<module-init-dispatch>";
    dispatcher.isInitializerDispatcher = true;
    dispatcher.entryOffset = 0;
    dispatcher.firstRegister = static_cast<IrRegister>(program.registerTypes.size());
    dispatcher.returnType = ValueType::Void;
    dispatcher.instructions.reserve(initializers.size() + 1U);
    if (program.callArguments.size() > std::numeric_limits<std::uint32_t>::max())
    {
        return std::unexpected(makeError("project initializer call-argument offset is not encodable"));
    }
    const std::uint32_t emptyArgumentOffset = static_cast<std::uint32_t>(program.callArguments.size());
    for (const IrFunctionId initializer : initializers)
    {
        dispatcher.instructions.push_back(BytecodeInstruction{
            .opcode = BytecodeOpcode::Call,
            .callee = initializer,
            .argumentOffset = emptyArgumentOffset,
        });
    }
    dispatcher.instructions.push_back(BytecodeInstruction{
        .opcode = BytecodeOpcode::Return,
    });
    program.initializerFunction = static_cast<IrFunctionId>(program.functions.size());
    program.functions.push_back(std::move(dispatcher));
    return {};
}

Status ProjectPartitionBuilder::addExport(ProjectUnitState& unit, BytecodeLinkSymbol symbol)
{
    if (unit.exports.symbols.size() >= limits_.maximumEntriesPerTable)
    {
        return std::unexpected(makeError("project export table exceeds the configured limit"));
    }
    unit.exports.symbols.push_back(std::move(symbol));
    return {};
}

Status ProjectPartitionBuilder::buildExports(ProjectUnitState& unit)
{
    for (std::size_t index = 0; index < typed_.linkFunctionCount(); ++index)
    {
        const IrLinkFunction& link = typed_.linkFunction(index);
        if (!link.isGlobal || functionOwners_[link.function] != unit.project)
        {
            continue;
        }
        auto interfaceBytes = encodeFunctionInterface(unit, link);
        if (!interfaceBytes)
        {
            return std::unexpected(std::move(interfaceBytes).error());
        }
        const IrLinkModule& identity = module(link.module);
        if (auto status = addExport(unit,
                                    BytecodeLinkSymbol{
                                        .kind = BytecodeLinkSymbolKind::Function,
                                        .method = link.ownerStruct != kInvalidIrStructId,
                                        .executionKind = typed_.function(link.function).kind,
                                        .targetId = unit.functionMap[link.function],
                                        .provider = runtime::ResourceString(unit.name),
                                        .module = runtime::ResourceString(identity.name),
                                        .name = runtime::ResourceString(typed_.function(link.function).name),
                                        .interfaceBytes = std::move(*interfaceBytes),
                                    });
            !status)
        {
            return status;
        }
    }
    for (std::size_t index = 0; index < typed_.linkGlobalCount(); ++index)
    {
        const IrLinkGlobal& link = typed_.linkGlobal(index);
        if (!link.isGlobal || link.isConstant || globalOwners_[link.global] != unit.project)
        {
            continue;
        }
        auto interfaceBytes = encodeGlobalInterface(unit, link);
        if (!interfaceBytes)
        {
            return std::unexpected(std::move(interfaceBytes).error());
        }
        const IrLinkModule& identity = module(link.module);
        if (auto status = addExport(unit,
                                    BytecodeLinkSymbol{
                                        .kind = BytecodeLinkSymbolKind::Global,
                                        .targetId = unit.globalMap[link.global],
                                        .provider = runtime::ResourceString(unit.name),
                                        .module = runtime::ResourceString(identity.name),
                                        .name = runtime::ResourceString(link.name),
                                        .interfaceBytes = std::move(*interfaceBytes),
                                    });
            !status)
        {
            return status;
        }
    }
    for (std::size_t index = 0; index < typed_.linkEnumCount(); ++index)
    {
        const IrLinkEnum& link = typed_.linkEnum(index);
        if (!link.isGlobal || enumOwners_[link.type] != unit.project)
        {
            continue;
        }
        auto interfaceBytes = encodeEnumInterface(link);
        if (!interfaceBytes)
        {
            return std::unexpected(std::move(interfaceBytes).error());
        }
        const IrLinkModule& identity = module(link.module);
        if (auto status = addExport(unit,
                                    BytecodeLinkSymbol{
                                        .kind = BytecodeLinkSymbolKind::Enum,
                                        .targetId = unit.enumMap[link.type],
                                        .provider = runtime::ResourceString(unit.name),
                                        .module = runtime::ResourceString(identity.name),
                                        .name = runtime::ResourceString(link.name),
                                        .interfaceBytes = std::move(*interfaceBytes),
                                    });
            !status)
        {
            return status;
        }
    }
    for (std::size_t index = 0; index < typed_.linkStructCount(); ++index)
    {
        const IrLinkStruct& link = typed_.linkStruct(index);
        if (!link.isGlobal || structOwners_[link.type] != unit.project)
        {
            continue;
        }
        auto interfaceBytes = encodeStructInterface(unit, link);
        if (!interfaceBytes)
        {
            return std::unexpected(std::move(interfaceBytes).error());
        }
        const IrLinkModule& identity = module(link.module);
        if (auto status = addExport(unit,
                                    BytecodeLinkSymbol{
                                        .kind = BytecodeLinkSymbolKind::Struct,
                                        .targetId = unit.structMap[link.type],
                                        .provider = runtime::ResourceString(unit.name),
                                        .module = runtime::ResourceString(identity.name),
                                        .name = runtime::ResourceString(link.name),
                                        .interfaceBytes = std::move(*interfaceBytes),
                                    });
            !status)
        {
            return status;
        }
    }

    std::sort(unit.exports.symbols.begin(), unit.exports.symbols.end(), symbolLess);
    for (std::size_t index = 1; index < unit.exports.symbols.size(); ++index)
    {
        if (!symbolLess(unit.exports.symbols[index - 1], unit.exports.symbols[index]))
        {
            return std::unexpected(makeError("project exports contain a duplicate public identity"));
        }
    }
    return {};
}

} // namespace

std::expected<BytecodeProjectPartition, BytecodeProjectPartitionError> partitionBytecodeProjectClosure(
    const TypedProgram& typedProgram, BytecodeProgram bytecodeProgram, BytecodeFileLimits limits) noexcept
{
    try
    {
        ProjectPartitionBuilder builder(typedProgram, std::move(bytecodeProgram), limits, ProjectRootKind::Executable);
        return builder.buildExecutable();
    }
    catch (const runtime::OperationFailure& failure)
    {
        return std::unexpected(makeNonAllocatingError(partitionErrorKind(failure.kind)));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeProjectPartitionErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeProjectPartitionErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeProjectPartitionErrorKind::InternalFailure));
    }
}

std::expected<BytecodeLibraryProjectPartition, BytecodeProjectPartitionError> partitionBytecodeLibraryProjectClosure(
    const TypedProgram& typedProgram, BytecodeProgram bytecodeProgram, BytecodeFileLimits limits) noexcept
{
    try
    {
        ProjectPartitionBuilder builder(typedProgram, std::move(bytecodeProgram), limits, ProjectRootKind::Library);
        return builder.buildLibrary();
    }
    catch (const runtime::OperationFailure& failure)
    {
        return std::unexpected(makeNonAllocatingError(partitionErrorKind(failure.kind)));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeProjectPartitionErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeProjectPartitionErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeProjectPartitionErrorKind::InternalFailure));
    }
}

} // namespace litrity
