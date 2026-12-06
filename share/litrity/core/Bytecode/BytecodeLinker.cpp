#include "Interop/NativeBindingFailure.h"
#include "Runtime/OperationFailure.h"
#include "Bytecode/BytecodeLinker.h"

#include "Bytecode/BytecodePublicMetadata.h"
#include "Bytecode/BytecodeVerifier.h"
#include "Compiler/LibraryTypeValidation.h"
#include "Bytecode/HostImportEncoding.h"
#include "Bytecode/ConcurrencyEncoding.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <queue>
#include <set>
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
std::expected<void, BytecodeLinkError>
verifyLinkableArtifact(const BytecodeArtifact& artifact, BytecodeFileLimits limits, bool buildRoot);

constexpr std::size_t kNoUnit = static_cast<std::size_t>(-1);
constexpr std::uint64_t kMaximumIdCount = std::numeric_limits<std::uint32_t>::max() - 1ULL;
constexpr std::uint64_t kMaximumU32Count = std::numeric_limits<std::uint32_t>::max();

BytecodeLinkError makeError(std::size_t unitIndex,
                            std::string_view unitName,
                            std::string message,
                            SourceRange range = {},
                            BytecodeLinkErrorKind kind = BytecodeLinkErrorKind::ValidationFailed)
{
    return BytecodeLinkError{
        .unitIndex = unitIndex,
        .unitName = std::string(unitName),
        .range = range,
        .message = std::move(message),
        .kind = kind,
    };
}

BytecodeLinkError makeNonAllocatingError(BytecodeLinkErrorKind kind) noexcept
{
    BytecodeLinkError error;
    error.kind = kind;
    return error;
}

BytecodeLinkErrorKind linkErrorKind(BytecodeFileErrorKind kind) noexcept
{
    switch (kind)
    {
    case BytecodeFileErrorKind::ResourceLimitExceeded:
        return BytecodeLinkErrorKind::ResourceLimitExceeded;
    case BytecodeFileErrorKind::OutOfMemory:
        return BytecodeLinkErrorKind::OutOfMemory;
    case BytecodeFileErrorKind::InternalFailure:
        return BytecodeLinkErrorKind::InternalFailure;
    default:
        return BytecodeLinkErrorKind::ValidationFailed;
    }
}

BytecodeLinkErrorKind linkErrorKind(BytecodeVerificationErrorKind kind) noexcept
{
    switch (kind)
    {
    case BytecodeVerificationErrorKind::ResourceLimitExceeded:
        return BytecodeLinkErrorKind::ResourceLimitExceeded;
    case BytecodeVerificationErrorKind::OutOfMemory:
        return BytecodeLinkErrorKind::OutOfMemory;
    case BytecodeVerificationErrorKind::InternalFailure:
        return BytecodeLinkErrorKind::InternalFailure;
    default:
        return BytecodeLinkErrorKind::ValidationFailed;
    }
}

std::string linkedVerificationMessage(const BytecodeVerificationError& error,
                                      const BytecodeLinkResult& result,
                                      std::span<const BytecodeLinkUnit> units)
{
    std::string message = "linked bytecode verification failed: " + error.message;
    for (const auto binding : {error.firstNativeBinding, error.secondNativeBinding})
    {
        if (binding >= result.program.nativeBindings.size())
        {
            continue;
        }
        const auto upper =
            std::ranges::upper_bound(result.unitOffsets, binding, {}, &BytecodeLinkOffsets::nativeBindingBase);
        if (upper == result.unitOffsets.begin())
        {
            continue;
        }
        const auto unit = static_cast<std::size_t>(upper - result.unitOffsets.begin() - 1);
        const auto& declaration = result.program.nativeBindings[binding];
        message += "; unit '" + units[unit].name + "': ";
        message.append(declaration.provider).append(" / ").append(declaration.declarationIdentity);
        message.append(" target '").append(declaration.target).append("'");
    }
    return message;
}

bool checkedAdd(std::uint64_t& total, std::uint64_t value, std::uint64_t limit) noexcept
{
    if (value > limit || total > limit - value)
    {
        return false;
    }
    total += static_cast<std::uint64_t>(value);
    return true;
}

std::uint32_t asU32(std::size_t value) noexcept
{
    return static_cast<std::uint32_t>(value);
}

template <typename Id> void addBase(Id& id, std::uint32_t base, Id invalid) noexcept
{
    if (id != invalid)
    {
        id = static_cast<Id>(id + base);
    }
}

struct ResolvedLinkId
{
    BytecodeLinkSymbolKind kind = BytecodeLinkSymbolKind::UnitDependency;
    std::uint32_t targetId = std::numeric_limits<std::uint32_t>::max();
};

template <typename Id>
void remapLinkId(Id& id,
                 std::uint32_t base,
                 Id invalid,
                 BytecodeLinkSymbolKind expectedKind,
                 std::span<const ResolvedLinkId> imports) noexcept
{
    if (id == invalid)
    {
        return;
    }
    const std::uint32_t encoded = static_cast<std::uint32_t>(id);
    if ((encoded & kBytecodeImportedIdMask) == 0)
    {
        id = static_cast<Id>(encoded + base);
        return;
    }
    const std::uint32_t importIndex = encoded & ~kBytecodeImportedIdMask;
    if (importIndex < imports.size() && imports[importIndex].kind == expectedKind)
    {
        id = static_cast<Id>(imports[importIndex].targetId);
    }
}

void remapType(IrTypeMetadata& type,
               const BytecodeLinkOffsets& offsets,
               std::span<const ResolvedLinkId> imports = {}) noexcept
{
    remapLinkId(type.enumType, offsets.enumBase, kInvalidIrEnumId, BytecodeLinkSymbolKind::Enum, imports);
    remapLinkId(type.structType, offsets.structBase, kInvalidIrStructId, BytecodeLinkSymbolKind::Struct, imports);
    addBase(type.arrayType, offsets.arrayBase, kInvalidIrArrayId);
    addBase(type.containerType, offsets.mapBase, kInvalidIrContainerId);
    addBase(type.referenceType, offsets.referenceBase, kInvalidIrReferenceId);
}

bool usesArgumentSlice(BytecodeOpcode opcode) noexcept
{
    switch (opcode)
    {
    case BytecodeOpcode::Call:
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
    case BytecodeOpcode::CreateOperation:
    case BytecodeOpcode::SpawnOperation:
    case BytecodeOpcode::GeneratorCreate:
        return true;
    default:
        return false;
    }
}

void remapInstruction(BytecodeInstruction& instruction,
                      const BytecodeLinkOffsets& offsets,
                      std::span<const ResolvedLinkId> imports = {}) noexcept
{
    addBase(instruction.result, offsets.registerBase, kInvalidIrRegister);
    addBase(instruction.first, offsets.registerBase, kInvalidIrRegister);
    addBase(instruction.second, offsets.registerBase, kInvalidIrRegister);
    addBase(instruction.third, offsets.registerBase, kInvalidIrRegister);
    addBase(instruction.stringConstant, offsets.stringBase, kInvalidIrStringId);
    remapLinkId(instruction.enumType, offsets.enumBase, kInvalidIrEnumId, BytecodeLinkSymbolKind::Enum, imports);
    remapLinkId(
        instruction.structType, offsets.structBase, kInvalidIrStructId, BytecodeLinkSymbolKind::Struct, imports);
    addBase(instruction.arrayType, offsets.arrayBase, kInvalidIrArrayId);
    addBase(instruction.containerType, offsets.mapBase, kInvalidIrContainerId);
    addBase(instruction.referenceType, offsets.referenceBase, kInvalidIrReferenceId);
    if (instruction.opcode == BytecodeOpcode::NativeCall)
    {
        addBase(instruction.callee, offsets.nativeBindingBase, kInvalidIrFunctionId);
    }
    else if (instruction.opcode == BytecodeOpcode::HostCall)
    {
        addBase(instruction.callee, offsets.hostBindingBase, kInvalidIrFunctionId);
    }
    else
    {
        remapLinkId(
            instruction.callee, offsets.functionBase, kInvalidIrFunctionId, BytecodeLinkSymbolKind::Function, imports);
    }
    remapLinkId(instruction.global, offsets.globalBase, kInvalidIrGlobalId, BytecodeLinkSymbolKind::Global, imports);
    if (usesArgumentSlice(instruction.opcode))
    {
        instruction.argumentOffset += offsets.callArgumentBase;
    }
    else if (instruction.opcode == BytecodeOpcode::LoadReferenceFieldPath)
    {
        instruction.argumentOffset += offsets.fieldPathStepBase;
    }
}

template <typename T, typename DestinationAllocator, typename SourceAllocator>
void appendMoved(std::vector<T, DestinationAllocator>& destination, std::vector<T, SourceAllocator>& source)
{
    destination.insert(
        destination.end(), std::make_move_iterator(source.begin()), std::make_move_iterator(source.end()));
}

struct CombinedCounts
{
    std::uint64_t registers = 0;
    std::uint64_t callArguments = 0;
    std::uint64_t fieldPathSteps = 0;
    std::uint64_t functions = 0;
    std::uint64_t globals = 0;
    std::uint64_t strings = 0;
    std::uint64_t enums = 0;
    std::uint64_t structs = 0;
    std::uint64_t arrays = 0;
    std::uint64_t maps = 0;
    std::uint64_t references = 0;
    std::uint64_t instructions = 0;
    std::uint64_t instructionBytes = 0;
    std::uint64_t stringBytes = 0;
    std::uint64_t enumValues = 0;
    std::uint64_t structFields = 0;
    std::uint64_t functionParameters = 0;
    std::uint64_t functionNameBytes = 0;
    std::uint64_t publicFunctionsBytes = 0;
    std::uint64_t nativeBindings = 0;
    std::uint64_t nativeBindingBytes = 0;
    std::uint64_t hostBindings = 0;
    std::uint64_t hostBindingBytes = 0;
    detail::ConcurrencyEncodingFootprint concurrency;
};

bool checkedMultiplyAdd(std::uint64_t& total, std::uint64_t count, std::uint64_t width) noexcept
{
    if (count != 0 && width > std::numeric_limits<std::uint64_t>::max() / count)
    {
        return false;
    }
    return checkedAdd(total, count * width, std::numeric_limits<std::uint64_t>::max());
}

bool checkedAlign(std::uint64_t& value, std::uint64_t alignment) noexcept
{
    const std::uint64_t remainder = value % alignment;
    return remainder == 0 || checkedAdd(value, alignment - remainder, std::numeric_limits<std::uint64_t>::max());
}

std::expected<std::uint64_t, BytecodeLinkError> encodedPublicFunctionsSize(const BytecodeProgram& program,
                                                                           const BytecodeFileLimits& limits)
{
    if (program.publicFunctions.empty() && program.publicNominalTypes.empty())
    {
        return 0;
    }
    if (program.publicFunctions.empty() && program.hostBindings.empty())
    {
        return std::unexpected(
            makeError(kNoUnit, {}, "public nominal metadata requires a public function or host import"));
    }
    if (program.publicFunctions.size() > limits.maximumEntriesPerTable ||
        program.publicNominalTypes.size() > limits.maximumEntriesPerTable)
    {
        return std::unexpected(makeError(kNoUnit, {}, "public-function metadata count exceeds the configured limit"));
    }

    // Keep these fixed widths synchronized with the stable PublicFunctions v1
    // records. IDs are fixed-width, so import remapping cannot change the size.
    std::uint64_t size = 24;
    std::uint64_t textBytes = 0;
    for (const BytecodePublicNominalType& nominal : program.publicNominalTypes)
    {
        std::uint64_t recordSize = 28;
        for (const std::size_t textSize :
             {nominal.provider.size(), nominal.module.size(), nominal.name.size(), nominal.memberNames.size()})
        {
            if (!checkedAdd(recordSize, textSize, std::numeric_limits<std::uint64_t>::max()) ||
                !checkedAdd(textBytes, textSize, limits.maximumStringBytes))
            {
                return std::unexpected(
                    makeError(kNoUnit, {}, "linked public nominal text exceeds the configured limit"));
            }
        }
        if (recordSize > std::numeric_limits<std::uint32_t>::max() ||
            !checkedAdd(size, recordSize, std::numeric_limits<std::uint64_t>::max()))
        {
            return std::unexpected(makeError(kNoUnit, {}, "linked public nominal record size overflows"));
        }
    }
    for (const BytecodePublicFunction& function : program.publicFunctions)
    {
        if (function.arguments.size() > limits.maximumEntriesPerTable)
        {
            return std::unexpected(
                makeError(kNoUnit, {}, "public-function argument count exceeds the configured limit"));
        }
        std::uint64_t recordSize = 52;
        if (!checkedMultiplyAdd(recordSize, function.arguments.size(), 32) ||
            !checkedAdd(recordSize, function.canonicalSignature.size(), std::numeric_limits<std::uint64_t>::max()) ||
            recordSize > std::numeric_limits<std::uint32_t>::max() ||
            !checkedAdd(size, recordSize, std::numeric_limits<std::uint64_t>::max()) ||
            !checkedAdd(textBytes, function.canonicalSignature.size(), limits.maximumStringBytes))
        {
            return std::unexpected(
                makeError(kNoUnit, {}, "linked public-function record exceeds the configured limit"));
        }
    }
    return size;
}

std::expected<void, BytecodeLinkError> validateCombinedFileSize(const CombinedCounts& counts,
                                                                const BytecodeFileLimits& limits)
{
    constexpr std::uint64_t kSectionAlignment = 8;
    std::uint64_t stringsSize = 4;
    std::uint64_t typesSize = 24;
    std::uint64_t globalsSize = 4;
    std::uint64_t functionsSize = 4;
    std::uint64_t codeSize = 32;
    std::uint64_t fieldPathsSize = 16;
    if (!checkedMultiplyAdd(stringsSize, counts.strings, 8) ||
        !checkedAdd(stringsSize, counts.stringBytes, std::numeric_limits<std::uint64_t>::max()) ||
        !checkedMultiplyAdd(typesSize, counts.registers, 24) || !checkedMultiplyAdd(typesSize, counts.enums, 24) ||
        !checkedMultiplyAdd(typesSize, counts.enumValues, 8) || !checkedMultiplyAdd(typesSize, counts.structs, 4) ||
        !checkedMultiplyAdd(typesSize, counts.structFields, 24) || !checkedMultiplyAdd(typesSize, counts.arrays, 40) ||
        !checkedMultiplyAdd(typesSize, counts.maps, 52) || !checkedMultiplyAdd(typesSize, counts.references, 32) ||
        !checkedMultiplyAdd(globalsSize, counts.globals, 24) ||
        !checkedMultiplyAdd(functionsSize, counts.functions, 4 + kBytecodeFunctionFixedRecordBytes) ||
        !checkedAdd(functionsSize, counts.functionNameBytes, std::numeric_limits<std::uint64_t>::max()) ||
        !checkedMultiplyAdd(functionsSize, counts.functionParameters, 4) ||
        !checkedMultiplyAdd(codeSize, counts.callArguments, 4) ||
        !checkedAdd(codeSize, counts.instructionBytes, std::numeric_limits<std::uint64_t>::max()) ||
        !checkedMultiplyAdd(fieldPathsSize, counts.fieldPathSteps, 24))
    {
        return std::unexpected(makeError(kNoUnit, {}, "linked .litb v1 section size overflows u64"));
    }

    const std::uint64_t sectionCount = 6 + (counts.publicFunctionsBytes == 0 ? 0 : 1) +
                                       (counts.nativeBindings == 0 ? 0 : 1) + (counts.hostBindings == 0 ? 0 : 1) +
                                       (counts.concurrency.encodedBytes == 0 ? 0 : 1) +
                                       (counts.fieldPathSteps == 0 ? 0 : 1);
    if (sectionCount > limits.maximumSections)
    {
        return std::unexpected(makeError(kNoUnit, {}, "linked bytecode section count exceeds the configured limit"));
    }
    std::uint64_t fileSize = 32;
    if (!checkedMultiplyAdd(fileSize, sectionCount, 32))
    {
        return std::unexpected(makeError(kNoUnit, {}, "linked .litb v1 section directory overflows u64"));
    }
    if (!checkedAlign(fileSize, kSectionAlignment))
    {
        return std::unexpected(makeError(kNoUnit, {}, "linked .litb v1 section directory overflows u64"));
    }
    for (const std::uint64_t sectionSize :
         {std::uint64_t{40}, stringsSize, typesSize, globalsSize, functionsSize, codeSize})
    {
        if (!checkedAdd(fileSize, sectionSize, std::numeric_limits<std::uint64_t>::max()) ||
            !checkedAlign(fileSize, kSectionAlignment))
        {
            return std::unexpected(makeError(kNoUnit, {}, "linked .litb v1 file size overflows u64"));
        }
    }
    if (counts.publicFunctionsBytes != 0 &&
        (!checkedAdd(fileSize, counts.publicFunctionsBytes, std::numeric_limits<std::uint64_t>::max()) ||
         !checkedAlign(fileSize, kSectionAlignment)))
    {
        return std::unexpected(makeError(kNoUnit, {}, "linked .litb v1 file size overflows u64"));
    }
    if (counts.nativeBindings != 0 &&
        (!checkedAdd(fileSize, counts.nativeBindingBytes + 8, std::numeric_limits<std::uint64_t>::max()) ||
         !checkedAlign(fileSize, kSectionAlignment)))
    {
        return std::unexpected(makeError(kNoUnit, {}, "linked native bindings size overflows"));
    }
    if (counts.hostBindings != 0 &&
        (!checkedAdd(fileSize, counts.hostBindingBytes, std::numeric_limits<std::uint64_t>::max()) ||
         !checkedAlign(fileSize, kSectionAlignment)))
    {
        return std::unexpected(makeError(kNoUnit, {}, "linked host bindings size overflows"));
    }
    if (counts.concurrency.encodedBytes != 0 &&
        (!checkedAdd(fileSize, counts.concurrency.encodedBytes, std::numeric_limits<std::uint64_t>::max()) ||
         !checkedAlign(fileSize, kSectionAlignment)))
    {
        return std::unexpected(makeError(kNoUnit, {}, "linked concurrency metadata size overflows"));
    }
    if (counts.fieldPathSteps != 0 &&
        (!checkedAdd(fileSize, fieldPathsSize, std::numeric_limits<std::uint64_t>::max()) ||
         !checkedAlign(fileSize, kSectionAlignment)))
    {
        return std::unexpected(makeError(kNoUnit, {}, "linked field path metadata size overflows"));
    }
    if (fileSize > limits.maximumFileBytes || fileSize > std::numeric_limits<std::size_t>::max())
    {
        return std::unexpected(makeError(kNoUnit, {}, "linked bytecode file exceeds the configured size limit"));
    }
    return {};
}

std::expected<CombinedCounts, BytecodeLinkError>
validateUnits(const std::vector<BytecodeLinkUnit>& units,
              std::size_t& initializerCount,
              const BytecodeFileLimits& limits,
              bool verifyUnits = true,
              std::optional<std::uint64_t> rootPublicFunctionsBytes = std::nullopt)
{
    if (units.empty())
    {
        return std::unexpected(makeError(kNoUnit, {}, "bytecode link requires an executable root unit"));
    }

    CombinedCounts counts;
    initializerCount = 0;
    for (std::size_t index = 0; index < units.size(); ++index)
    {
        const BytecodeLinkUnit& unit = units[index];
        const bool root = index + 1 == units.size();
        if (!root && unit.program.entryFunction != kInvalidIrFunctionId)
        {
            return std::unexpected(makeError(index, unit.name, "library bytecode unit declares an entry function"));
        }

        if (verifyUnits)
        {
            const auto verified = verifyBytecodeProgram(unit.program, root, limits.verifierLimits);
            if (!verified)
            {
                return std::unexpected(makeError(index,
                                                 unit.name,
                                                 "bytecode unit verification failed: " + verified.error().message,
                                                 verified.error().range,
                                                 linkErrorKind(verified.error().kind)));
            }
        }
        const auto encoding = validateBytecodeArtifactEncoding(
            root ? BytecodeArtifactKind::Executable : BytecodeArtifactKind::Library, unit.program, limits);
        if (!encoding)
        {
            return std::unexpected(makeError(index,
                                             unit.name,
                                             "bytecode unit cannot be encoded: " + encoding.error().message,
                                             {},
                                             linkErrorKind(encoding.error().kind)));
        }
        if (unit.program.initializerFunction != kInvalidIrFunctionId)
        {
            ++initializerCount;
        }

        const auto concurrency =
            detail::concurrencyEncodingFootprint(unit.program.functions,
                                                 {.maximumBytes = limits.maximumFileBytes,
                                                  .maximumDecodedBytes = limits.maximumDecodedConcurrencyBytes,
                                                  .maximumEntries = limits.maximumEntriesPerTable,
                                                  .resource = limits.memoryResource});
        if (!concurrency)
        {
            return std::unexpected(makeError(index,
                                             unit.name,
                                             "invalid or oversized concurrency metadata",
                                             {},
                                             concurrency.error() == detail::ConcurrencyEncodingError::ResourceLimit
                                                 ? BytecodeLinkErrorKind::ResourceLimitExceeded
                                                 : BytecodeLinkErrorKind::ValidationFailed));
        }
        if (concurrency->encodedBytes != 0)
        {
            const std::uint64_t encoded = concurrency->encodedBytes - (counts.concurrency.encodedBytes == 0 ? 0 : 16);
            if (!checkedAdd(counts.concurrency.encodedBytes, encoded, limits.maximumFileBytes) ||
                !checkedAdd(
                    counts.concurrency.decodedBytes, concurrency->decodedBytes, limits.maximumDecodedConcurrencyBytes))
            {
                return std::unexpected(makeError(index,
                                                 unit.name,
                                                 "linked concurrency metadata exceeds the configured limit",
                                                 {},
                                                 BytecodeLinkErrorKind::ResourceLimitExceeded));
            }
            for (std::size_t table = 0; table < counts.concurrency.entries.size(); ++table)
            {
                if (!checkedAdd(
                        counts.concurrency.entries[table], concurrency->entries[table], limits.maximumEntriesPerTable))
                {
                    return std::unexpected(makeError(index,
                                                     unit.name,
                                                     "linked concurrency entry table exceeds the configured limit",
                                                     {},
                                                     BytecodeLinkErrorKind::ResourceLimitExceeded));
                }
            }
        }

        const auto addIdCount = [&](std::uint64_t& total,
                                    std::size_t value,
                                    std::string_view table) -> std::expected<void, BytecodeLinkError>
        {
            const std::uint64_t limit = std::min<std::uint64_t>(kMaximumIdCount, limits.maximumEntriesPerTable);
            if (!checkedAdd(total, value, limit))
            {
                return std::unexpected(makeError(
                    index, unit.name, "linked " + std::string(table) + " exceeds the configured entry limit"));
            }
            return {};
        };
        if (auto added = addIdCount(counts.registers, unit.program.registerTypes.size(), "register table"); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto added = addIdCount(counts.functions, unit.program.functions.size(), "function table"); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto added = addIdCount(counts.globals, unit.program.globalTypes.size(), "global table"); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto added = addIdCount(counts.strings, unit.program.stringConstants.size(), "string table"); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto added = addIdCount(counts.nativeBindings, unit.program.nativeBindings.size(), "native binding table");
            !added)
        {
            return std::unexpected(added.error());
        }
        if (!root && !unit.program.hostBindings.empty())
        {
            return std::unexpected(
                makeError(index, unit.name, "typed host imports belong to the executable build root"));
        }
        if (auto added = addIdCount(counts.hostBindings, unit.program.hostBindings.size(), "host binding table");
            !added)
        {
            return std::unexpected(added.error());
        }
        if (!unit.program.hostBindings.empty())
        {
            const auto size = hostImportsEncodedSize(
                unit.program.hostBindings,
                {.maximumBytes =
                     static_cast<std::size_t>(std::min<std::uint64_t>({limits.maximumFileBytes,
                                                                       std::uint64_t{16} * 1024U * 1024U,
                                                                       std::numeric_limits<std::size_t>::max()})),
                 .maximumBindings = std::min<std::uint32_t>(limits.maximumEntriesPerTable, 65'536),
                 .maximumStringBytes = static_cast<std::size_t>(
                     std::min<std::uint64_t>(limits.maximumStringBytes, std::numeric_limits<std::size_t>::max())),
                 .resource = limits.memoryResource});
            if (!size)
            {
                return std::unexpected(makeError(index, unit.name, "invalid or oversized host import encoding"));
            }
            counts.hostBindingBytes = *size;
        }
        if (counts.nativeBindings > interop::kMaximumNativeDeclarations)
        {
            return std::unexpected(makeError(index, unit.name, "linked native binding count exceeds limit"));
        }
        for (const auto& binding : unit.program.nativeBindings)
        {
            // NB11 includes the explicit native threading policy in every row.
            std::uint64_t bytes = 37;
            const auto addText = [&](std::string_view text)
            {
                return checkedAdd(bytes, text.size(), interop::kMaximumNativeDeclarationBytes);
            };
            if (const auto valid = interop::validateNativeBinding(binding); !valid)
            {
                interop::detail::propagateNativeBindingFailure(valid.error().kind);
                return std::unexpected(makeError(index, unit.name, "invalid or oversized native binding"));
            }
            if (!addText(binding.provider) || !addText(binding.declarationIdentity) ||
                !addText(binding.qualifiedName) || !addText(binding.symbol) || !addText(binding.nativeResult) ||
                !addText(binding.target))
            {
                return std::unexpected(makeError(index, unit.name, "invalid or oversized native binding"));
            }
            for (const auto& parameter : binding.nativeParameters)
            {
                if (!checkedAdd(bytes, 5, interop::kMaximumNativeDeclarationBytes) || !addText(parameter))
                {
                    return std::unexpected(makeError(index, unit.name, "native parameter payload exceeds limit"));
                }
            }
            for (const auto& length : binding.lengths)
            {
                if (!checkedAdd(bytes, 9, interop::kMaximumNativeDeclarationBytes) || !addText(length.nativeType))
                {
                    return std::unexpected(makeError(index, unit.name, "native length payload exceeds limit"));
                }
            }
            if (interop::nativeReturnedTextType(binding.result) &&
                (!checkedAdd(bytes,
                             interop::nativeTextCounted(binding.result) ? 14 : 10,
                             interop::kMaximumNativeDeclarationBytes) ||
                 !addText(binding.releaseName)))
            {
                return std::unexpected(makeError(index, unit.name, "native return payload exceeds limit"));
            }
            if (!checkedAdd(counts.nativeBindingBytes, bytes, interop::kMaximumNativeDeclarationBytes - 8))
            {
                return std::unexpected(makeError(index, unit.name, "linked native bindings payload exceeds limit"));
            }
        }
        if (auto added = addIdCount(counts.enums, unit.program.enumTypes.size(), "enum table"); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto added = addIdCount(counts.structs, unit.program.structTypes.size(), "struct table"); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto added = addIdCount(counts.arrays, unit.program.arrayTypes.size(), "array table"); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto added = addIdCount(counts.maps, unit.program.containerTypes.size(), "map table"); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto added = addIdCount(counts.references, unit.program.referenceTypes.size(), "reference table"); !added)
        {
            return std::unexpected(added.error());
        }

        if (!checkedAdd(counts.callArguments,
                        unit.program.callArguments.size(),
                        std::min<std::uint64_t>(kMaximumU32Count, limits.maximumEntriesPerTable)))
        {
            return std::unexpected(
                makeError(index, unit.name, "linked call argument table exceeds the u32 offset limit"));
        }
        if (!checkedAdd(counts.fieldPathSteps,
                        unit.program.fieldPathSteps.size(),
                        std::min<std::uint64_t>(kMaximumU32Count, limits.maximumEntriesPerTable)) ||
            counts.fieldPathSteps > unit.program.fieldPathSteps.max_size() ||
            counts.fieldPathSteps > limits.maximumDecodedFieldPathBytes / sizeof(IrFieldPathStep))
        {
            return std::unexpected(makeError(index,
                                             unit.name,
                                             "linked field path table exceeds its storage limit",
                                             {},
                                             BytecodeLinkErrorKind::ResourceLimitExceeded));
        }
        for (const BytecodeFunction& function : unit.program.functions)
        {
            if (!checkedAdd(counts.instructions,
                            function.instructions.size(),
                            std::min<std::uint64_t>(kMaximumU32Count, limits.maximumEntriesPerTable)))
            {
                return std::unexpected(
                    makeError(index, unit.name, "linked instruction table exceeds the .litb v1 u32 limit"));
            }
            for (const BytecodeInstruction& instruction : function.instructions)
            {
                const std::uint8_t recordSize = encodedBytecodeInstructionSize(instruction);
                if (recordSize == 0 ||
                    !checkedAdd(counts.instructionBytes, recordSize, std::numeric_limits<std::uint64_t>::max()))
                {
                    return std::unexpected(makeError(index, unit.name, "linked COD1 instruction size overflows u64"));
                }
            }
        }

        for (const auto& value : unit.program.stringConstants)
        {
            if (!checkedAdd(counts.stringBytes, value.size(), limits.maximumStringBytes))
            {
                return std::unexpected(
                    makeError(index, unit.name, "linked string table exceeds the configured byte limit"));
            }
        }
        for (const BytecodeEnumType& type : unit.program.enumTypes)
        {
            if (!checkedAdd(counts.enumValues, type.values.size(), std::numeric_limits<std::uint64_t>::max()))
            {
                return std::unexpected(makeError(index, unit.name, "linked enum value size overflows u64"));
            }
        }
        for (const BytecodeStructType& type : unit.program.structTypes)
        {
            if (!checkedAdd(counts.structFields, type.fields.size(), std::numeric_limits<std::uint64_t>::max()))
            {
                return std::unexpected(makeError(index, unit.name, "linked struct field size overflows u64"));
            }
        }
        for (const BytecodeFunction& function : unit.program.functions)
        {
            if (!checkedAdd(counts.functionParameters,
                            function.parameterRegisters.size(),
                            std::numeric_limits<std::uint64_t>::max()) ||
                !checkedAdd(counts.functionNameBytes, function.name.size(), std::numeric_limits<std::uint64_t>::max()))
            {
                return std::unexpected(makeError(index, unit.name, "linked function metadata size overflows u64"));
            }
        }
    }

    if (initializerCount > 1)
    {
        const std::uint64_t entryLimit = std::min<std::uint64_t>(kMaximumIdCount, limits.maximumEntriesPerTable);
        const std::uint64_t countLimit = std::min<std::uint64_t>(kMaximumU32Count, limits.maximumEntriesPerTable);
        constexpr std::string_view kDispatcherName = "<linked-init>";
        if (!checkedAdd(counts.functions, 1, entryLimit) ||
            !checkedAdd(counts.instructions, initializerCount + 1, countLimit) ||
            !checkedMultiplyAdd(
                counts.instructionBytes, initializerCount, encodedBytecodeInstructionSize(BytecodeOpcode::Call)) ||
            !checkedAdd(counts.instructionBytes,
                        encodedBytecodeInstructionSize(BytecodeOpcode::Return),
                        std::numeric_limits<std::uint64_t>::max()) ||
            !checkedAdd(counts.functionNameBytes, kDispatcherName.size(), std::numeric_limits<std::uint64_t>::max()))
        {
            return std::unexpected(makeError(kNoUnit, {}, "linked initializer dispatcher exceeds a u32 table limit"));
        }
    }
    std::uint64_t decodedInstructionBytes = 0;
    if (counts.instructions != 0 &&
        sizeof(BytecodeInstruction) > std::numeric_limits<std::uint64_t>::max() / counts.instructions)
    {
        return std::unexpected(makeError(kNoUnit, {}, "linked decoded-instruction size overflows u64"));
    }
    decodedInstructionBytes = counts.instructions * static_cast<std::uint64_t>(sizeof(BytecodeInstruction));
    if (decodedInstructionBytes > limits.maximumDecodedInstructionBytes)
    {
        return std::unexpected(
            makeError(kNoUnit, {}, "linked decoded-instruction storage exceeds the configured limit"));
    }
    if (rootPublicFunctionsBytes)
    {
        counts.publicFunctionsBytes = *rootPublicFunctionsBytes;
    }
    else
    {
        auto publicSize = encodedPublicFunctionsSize(units.back().program, limits);
        if (!publicSize)
        {
            return std::unexpected(publicSize.error());
        }
        counts.publicFunctionsBytes = *publicSize;
    }
    if (auto valid = validateCombinedFileSize(counts, limits); !valid)
    {
        return std::unexpected(valid.error());
    }
    return counts;
}

void reserveResult(BytecodeProgram& program, const CombinedCounts& counts)
{
    const auto reserve = [](auto& values, std::uint64_t count)
    {
        values.reserve(static_cast<std::size_t>(count));
    };
    reserve(program.registerTypes, counts.registers);
    reserve(program.registerEnumTypes, counts.registers);
    reserve(program.registerStructTypes, counts.registers);
    reserve(program.registerArrayTypes, counts.registers);
    reserve(program.registerContainerTypes, counts.registers);
    reserve(program.registerReferenceTypes, counts.registers);
    reserve(program.callArguments, counts.callArguments);
    reserve(program.fieldPathSteps, counts.fieldPathSteps);
    reserve(program.functions, counts.functions);
    reserve(program.globalTypes, counts.globals);
    reserve(program.globalEnumTypes, counts.globals);
    reserve(program.globalStructTypes, counts.globals);
    reserve(program.globalArrayTypes, counts.globals);
    reserve(program.globalContainerTypes, counts.globals);
    reserve(program.globalReferenceTypes, counts.globals);
    reserve(program.stringConstants, counts.strings);
    reserve(program.nativeBindings, counts.nativeBindings);
    reserve(program.hostBindings, counts.hostBindings);
    reserve(program.enumTypes, counts.enums);
    reserve(program.structTypes, counts.structs);
    reserve(program.arrayTypes, counts.arrays);
    reserve(program.containerTypes, counts.maps);
    reserve(program.referenceTypes, counts.references);
}

void remapUnit(BytecodeProgram& program,
               const BytecodeLinkOffsets& offsets,
               std::span<const ResolvedLinkId> imports,
               std::pmr::memory_resource* resource)
{
    for (IrEnumId& id : program.registerEnumTypes)
    {
        remapLinkId(id, offsets.enumBase, kInvalidIrEnumId, BytecodeLinkSymbolKind::Enum, imports);
    }
    for (IrStructId& id : program.registerStructTypes)
    {
        remapLinkId(id, offsets.structBase, kInvalidIrStructId, BytecodeLinkSymbolKind::Struct, imports);
    }
    for (IrArrayId& id : program.registerArrayTypes)
    {
        addBase(id, offsets.arrayBase, kInvalidIrArrayId);
    }
    for (IrContainerId& id : program.registerContainerTypes)
    {
        addBase(id, offsets.mapBase, kInvalidIrContainerId);
    }
    for (IrReferenceId& id : program.registerReferenceTypes)
    {
        addBase(id, offsets.referenceBase, kInvalidIrReferenceId);
    }
    for (IrRegister& reg : program.callArguments)
    {
        addBase(reg, offsets.registerBase, kInvalidIrRegister);
    }

    for (IrEnumId& id : program.globalEnumTypes)
    {
        remapLinkId(id, offsets.enumBase, kInvalidIrEnumId, BytecodeLinkSymbolKind::Enum, imports);
    }
    for (IrStructId& id : program.globalStructTypes)
    {
        remapLinkId(id, offsets.structBase, kInvalidIrStructId, BytecodeLinkSymbolKind::Struct, imports);
    }
    for (IrArrayId& id : program.globalArrayTypes)
    {
        addBase(id, offsets.arrayBase, kInvalidIrArrayId);
    }
    for (IrContainerId& id : program.globalContainerTypes)
    {
        addBase(id, offsets.mapBase, kInvalidIrContainerId);
    }
    for (IrReferenceId& id : program.globalReferenceTypes)
    {
        addBase(id, offsets.referenceBase, kInvalidIrReferenceId);
    }

    for (BytecodeStructType& type : program.structTypes)
    {
        for (IrTypeMetadata& field : type.fields)
        {
            remapType(field, offsets, imports);
        }
    }
    for (BytecodeArrayType& type : program.arrayTypes)
    {
        remapType(type.element, offsets, imports);
    }
    for (BytecodeContainerType& type : program.containerTypes)
    {
        remapType(type.key, offsets, imports);
        remapType(type.value, offsets, imports);
    }
    for (BytecodeReferenceType& type : program.referenceTypes)
    {
        remapType(type.target, offsets, imports);
    }
    for (auto& binding : program.hostBindings)
    {
        remapType(binding.result, offsets, imports);
        for (auto& parameter : binding.parameters)
        {
            remapType(parameter, offsets, imports);
        }
    }

    for (BytecodePublicNominalType& nominal : program.publicNominalTypes)
    {
        if (nominal.kind == BytecodePublicNominalKind::Struct)
        {
            remapLinkId(nominal.typeId,
                        offsets.structBase,
                        std::numeric_limits<std::uint32_t>::max(),
                        BytecodeLinkSymbolKind::Struct,
                        imports);
        }
        else
        {
            remapLinkId(nominal.typeId,
                        offsets.enumBase,
                        std::numeric_limits<std::uint32_t>::max(),
                        BytecodeLinkSymbolKind::Enum,
                        imports);
        }
    }
    for (BytecodePublicFunction& publicFunction : program.publicFunctions)
    {
        remapLinkId(publicFunction.function,
                    offsets.functionBase,
                    kInvalidIrFunctionId,
                    BytecodeLinkSymbolKind::Function,
                    imports);
        remapLinkId(publicFunction.ownerStruct,
                    offsets.structBase,
                    kInvalidIrStructId,
                    BytecodeLinkSymbolKind::Struct,
                    imports);
        remapType(publicFunction.returnType, offsets, imports);
        for (BytecodePublicArgument& argument : publicFunction.arguments)
        {
            remapType(argument.type, offsets, imports);
        }
    }

    for (BytecodeFunction& function : program.functions)
    {
        addBase(function.firstRegister, offsets.registerBase, kInvalidIrRegister);
        remapLinkId(function.returnEnumType, offsets.enumBase, kInvalidIrEnumId, BytecodeLinkSymbolKind::Enum, imports);
        remapLinkId(
            function.returnStructType, offsets.structBase, kInvalidIrStructId, BytecodeLinkSymbolKind::Struct, imports);
        addBase(function.returnArrayType, offsets.arrayBase, kInvalidIrArrayId);
        addBase(function.returnContainerType, offsets.mapBase, kInvalidIrContainerId);
        for (IrRegister& parameter : function.parameterRegisters)
        {
            addBase(parameter, offsets.registerBase, kInvalidIrRegister);
        }
        for (BytecodeInstruction& instruction : function.instructions)
        {
            remapInstruction(instruction, offsets, imports);
        }
        if (function.concurrency)
        {
            const auto& source = *function.concurrency;
            auto remapped = std::allocate_shared<BytecodeConcurrency>(
                std::pmr::polymorphic_allocator<BytecodeConcurrency>(resource), resource);
            remapped->kind = source.kind;
            remapped->callees.assign(source.callees.begin(), source.callees.end());
            for (auto& callee : remapped->callees)
            {
                remapLinkId(
                    callee, offsets.functionBase, kInvalidIrFunctionId, BytecodeLinkSymbolKind::Function, imports);
            }
            remapped->arguments.assign(source.arguments.begin(), source.arguments.end());
            remapped->suspensions.assign(source.suspensions.begin(), source.suspensions.end());
            remapped->liveRegisters.assign(source.liveRegisters.begin(), source.liveRegisters.end());
            for (auto& reg : remapped->liveRegisters)
            {
                addBase(reg, offsets.registerBase, kInvalidIrRegister);
            }
            remapped->cleanup.assign(source.cleanup.begin(), source.cleanup.end());
            function.concurrency = std::move(remapped);
        }
    }

    addBase(program.entryFunction, offsets.functionBase, kInvalidIrFunctionId);
    addBase(program.initializerFunction, offsets.functionBase, kInvalidIrFunctionId);
}

constexpr std::uint64_t kInvalidStructuralToken = std::numeric_limits<std::uint64_t>::max();
constexpr std::uint64_t kOpaqueStructuralTokenMask = std::uint64_t{1} << 63U;

struct StructuralMetadataKey
{
    std::uint32_t type = 0;
    std::uint32_t enumType = kInvalidIrEnumId;
    std::uint32_t structType = kInvalidIrStructId;
    std::uint64_t arrayToken = kInvalidStructuralToken;
    std::uint64_t mapToken = kInvalidStructuralToken;
    std::uint64_t referenceToken = kInvalidStructuralToken;

    [[nodiscard]] bool operator<(const StructuralMetadataKey& other) const noexcept
    {
        if (type != other.type)
        {
            return type < other.type;
        }
        if (enumType != other.enumType)
        {
            return enumType < other.enumType;
        }
        if (structType != other.structType)
        {
            return structType < other.structType;
        }
        if (arrayToken != other.arrayToken)
        {
            return arrayToken < other.arrayToken;
        }
        if (mapToken != other.mapToken)
        {
            return mapToken < other.mapToken;
        }
        return referenceToken < other.referenceToken;
    }
};

enum class StructuralNodeKind : std::uint8_t
{
    Array,
    Map,
    Reference,
};

struct StructuralNodeKey
{
    StructuralNodeKind kind = StructuralNodeKind::Array;
    ContainerKind containerKind = ContainerKind::Invalid;
    bool flag = false;
    std::uint64_t extent = 0;
    StructuralMetadataKey first;
    StructuralMetadataKey second;

    [[nodiscard]] bool operator<(const StructuralNodeKey& other) const noexcept
    {
        if (kind != other.kind)
        {
            return static_cast<std::uint8_t>(kind) < static_cast<std::uint8_t>(other.kind);
        }
        if (containerKind != other.containerKind)
        {
            return containerKind < other.containerKind;
        }
        if (flag != other.flag)
        {
            return flag < other.flag;
        }
        if (extent != other.extent)
        {
            return extent < other.extent;
        }
        if (first < other.first)
        {
            return true;
        }
        if (other.first < first)
        {
            return false;
        }
        return second < other.second;
    }
};

struct StructuralTypeRemap
{
    std::vector<IrEnumId> enums;
    std::vector<IrStructId> structs;
    std::vector<IrArrayId> arrays;
    std::vector<IrContainerId> maps;
    std::vector<IrReferenceId> references;
};

std::expected<StructuralTypeRemap, BytecodeLinkError>
makeCanonicalStructuralTypeRemap(std::span<const BytecodeLinkUnit> units)
{
    std::size_t enumCount = 0;
    std::size_t structCount = 0;
    std::vector<const BytecodeArrayType*> arrays;
    std::vector<const BytecodeContainerType*> maps;
    std::vector<const BytecodeReferenceType*> references;
    for (const BytecodeLinkUnit& unit : units)
    {
        enumCount += unit.program.enumTypes.size();
        structCount += unit.program.structTypes.size();
        for (const BytecodeArrayType& type : unit.program.arrayTypes)
        {
            arrays.push_back(&type);
        }
        for (const BytecodeContainerType& type : unit.program.containerTypes)
        {
            maps.push_back(&type);
        }
        for (const BytecodeReferenceType& type : unit.program.referenceTypes)
        {
            references.push_back(&type);
        }
    }

    const std::size_t arrayBase = 0;
    const std::size_t mapBase = arrays.size();
    const std::size_t referenceBase = mapBase + maps.size();
    const std::size_t nodeCount = referenceBase + references.size();
    StructuralTypeRemap result{
        .arrays = std::vector<IrArrayId>(arrays.size()),
        .maps = std::vector<IrContainerId>(maps.size()),
        .references = std::vector<IrReferenceId>(references.size()),
    };
    result.enums.reserve(enumCount);
    result.structs.reserve(structCount);
    std::array<IrEnumId, static_cast<std::size_t>(runtime::LibraryEnumKind::Count)> libraryEnums;
    std::array<IrStructId, static_cast<std::size_t>(runtime::LibraryStructKind::Count)> libraryStructs;
    libraryEnums.fill(kInvalidIrEnumId);
    libraryStructs.fill(kInvalidIrStructId);
    for (const auto& unit : units)
    {
        for (const auto& type : unit.program.enumTypes)
        {
            const auto id = static_cast<IrEnumId>(result.enums.size());
            auto representative = id;
            if (type.libraryKind != runtime::LibraryEnumKind::None)
            {
                auto& first = libraryEnums[static_cast<std::size_t>(type.libraryKind)];
                if (first == kInvalidIrEnumId)
                {
                    first = id;
                }
                representative = first;
            }
            result.enums.push_back(representative);
        }
        for (const auto& type : unit.program.structTypes)
        {
            const auto id = static_cast<IrStructId>(result.structs.size());
            auto representative = id;
            if (type.libraryKind != runtime::LibraryStructKind::None)
            {
                auto& first = libraryStructs[static_cast<std::size_t>(type.libraryKind)];
                if (first == kInvalidIrStructId)
                {
                    first = id;
                }
                representative = first;
            }
            result.structs.push_back(representative);
        }
    }
    if (nodeCount == 0)
    {
        return result;
    }

    // Structural records have at most two LinkTypes and therefore at most six
    // structural dependencies. Kahn's leaf-first walk interns every acyclic
    // graph in O(records + edges). Nodes in or depending on a cycle retain a
    // unique opaque identity; public link interfaces already reject such a
    // cycle, so no required cross-unit identity is lost.
    std::vector<std::array<std::size_t, 6>> dependencies(nodeCount);
    std::vector<std::uint8_t> dependencyCounts(nodeCount, 0);
    std::vector<std::size_t> reverseCounts(nodeCount, 0);
    const auto addDependency = [&](std::size_t node, std::size_t dependency)
    {
        dependencies[node][dependencyCounts[node]++] = dependency;
        ++reverseCounts[dependency];
    };
    const auto addMetadataDependencies = [&](std::size_t node, const IrTypeMetadata& metadata) -> bool
    {
        if (metadata.arrayType != kInvalidIrArrayId)
        {
            if (metadata.arrayType >= arrays.size())
            {
                return false;
            }
            addDependency(node, arrayBase + metadata.arrayType);
        }
        if (metadata.containerType != kInvalidIrContainerId)
        {
            if (metadata.containerType >= maps.size())
            {
                return false;
            }
            addDependency(node, mapBase + metadata.containerType);
        }
        if (metadata.referenceType != kInvalidIrReferenceId)
        {
            if (metadata.referenceType >= references.size())
            {
                return false;
            }
            addDependency(node, referenceBase + metadata.referenceType);
        }
        return true;
    };
    for (std::size_t index = 0; index < arrays.size(); ++index)
    {
        if (!addMetadataDependencies(arrayBase + index, arrays[index]->element))
        {
            return std::unexpected(makeError(kNoUnit, {}, "remapped array type graph is out of range"));
        }
    }
    for (std::size_t index = 0; index < maps.size(); ++index)
    {
        if (!addMetadataDependencies(mapBase + index, maps[index]->key) ||
            !addMetadataDependencies(mapBase + index, maps[index]->value))
        {
            return std::unexpected(makeError(kNoUnit, {}, "remapped map type graph is out of range"));
        }
    }
    for (std::size_t index = 0; index < references.size(); ++index)
    {
        if (!addMetadataDependencies(referenceBase + index, references[index]->target))
        {
            return std::unexpected(makeError(kNoUnit, {}, "remapped reference type graph is out of range"));
        }
    }

    std::vector<std::size_t> reverseOffsets(nodeCount + 1, 0);
    auto reversePositions = std::move(reverseCounts);
    for (std::size_t index = 0; index < nodeCount; ++index)
    {
        reverseOffsets[index + 1] = reverseOffsets[index] + reversePositions[index];
        reversePositions[index] = reverseOffsets[index];
    }
    std::vector<std::size_t> reverseEdges(reverseOffsets.back());
    for (std::size_t node = 0; node < nodeCount; ++node)
    {
        for (std::uint8_t index = 0; index < dependencyCounts[node]; ++index)
        {
            const std::size_t dependency = dependencies[node][index];
            reverseEdges[reversePositions[dependency]++] = node;
        }
    }

    // A node becomes ready only once. A min-heap preserves the original index tie-break.
    std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>> ready;
    for (std::size_t node = 0; node < nodeCount; ++node)
    {
        if (dependencyCounts[node] == 0)
        {
            ready.push(node);
        }
    }
    std::vector<std::uint64_t> tokens(nodeCount, kInvalidStructuralToken);
    std::map<StructuralNodeKey, std::uint64_t> interned;
    std::uint64_t nextToken = 0;
    const auto dependencyToken = [&](std::size_t dependency)
    {
        return tokens[dependency];
    };
    const auto metadataKey = [&](const IrTypeMetadata& metadata)
    {
        return StructuralMetadataKey{
            .type = static_cast<std::uint32_t>(metadata.type),
            .enumType = metadata.enumType == kInvalidIrEnumId ? kInvalidIrEnumId : result.enums[metadata.enumType],
            .structType =
                metadata.structType == kInvalidIrStructId ? kInvalidIrStructId : result.structs[metadata.structType],
            .arrayToken = metadata.arrayType == kInvalidIrArrayId ? kInvalidStructuralToken
                                                                  : dependencyToken(arrayBase + metadata.arrayType),
            .mapToken = metadata.containerType == kInvalidIrContainerId
                            ? kInvalidStructuralToken
                            : dependencyToken(mapBase + metadata.containerType),
            .referenceToken = metadata.referenceType == kInvalidIrReferenceId
                                  ? kInvalidStructuralToken
                                  : dependencyToken(referenceBase + metadata.referenceType),
        };
    };
    while (!ready.empty())
    {
        const std::size_t node = ready.top();
        ready.pop();
        StructuralNodeKey key;
        if (node < mapBase)
        {
            const BytecodeArrayType& type = *arrays[node - arrayBase];
            key.kind = StructuralNodeKind::Array;
            key.flag = type.dynamic;
            key.extent = type.length;
            key.first = metadataKey(type.element);
        }
        else if (node < referenceBase)
        {
            const BytecodeContainerType& type = *maps[node - mapBase];
            key.kind = StructuralNodeKind::Map;
            key.containerKind = type.kind;
            key.first = metadataKey(type.key);
            key.second = metadataKey(type.value);
        }
        else
        {
            const BytecodeReferenceType& type = *references[node - referenceBase];
            key.kind = StructuralNodeKind::Reference;
            key.flag = type.readOnly;
            key.first = metadataKey(type.target);
        }
        const auto [position, inserted] = interned.emplace(key, nextToken);
        if (inserted)
        {
            ++nextToken;
        }
        tokens[node] = position->second;

        for (std::size_t edge = reverseOffsets[node]; edge < reverseOffsets[node + 1]; ++edge)
        {
            const std::size_t parent = reverseEdges[edge];
            if (--dependencyCounts[parent] == 0)
            {
                ready.push(parent);
            }
        }
    }

    for (std::size_t node = 0; node < nodeCount; ++node)
    {
        if (tokens[node] == kInvalidStructuralToken)
        {
            tokens[node] = kOpaqueStructuralTokenMask | node;
        }
    }
    std::map<std::uint64_t, std::size_t> representatives;
    for (std::size_t node = 0; node < nodeCount; ++node)
    {
        const auto [position, inserted] = representatives.emplace(tokens[node], node);
        if (!inserted && node < position->second)
        {
            position->second = node;
        }
    }
    for (std::size_t index = 0; index < arrays.size(); ++index)
    {
        const std::size_t representative = representatives.find(tokens[arrayBase + index])->second;
        if (representative >= mapBase)
        {
            return std::unexpected(makeError(kNoUnit, {}, "array structural identity changed kind"));
        }
        result.arrays[index] = static_cast<IrArrayId>(representative - arrayBase);
    }
    for (std::size_t index = 0; index < maps.size(); ++index)
    {
        const std::size_t representative = representatives.find(tokens[mapBase + index])->second;
        if (representative < mapBase || representative >= referenceBase)
        {
            return std::unexpected(makeError(kNoUnit, {}, "map structural identity changed kind"));
        }
        result.maps[index] = static_cast<IrContainerId>(representative - mapBase);
    }
    for (std::size_t index = 0; index < references.size(); ++index)
    {
        const std::size_t representative = representatives.find(tokens[referenceBase + index])->second;
        if (representative < referenceBase)
        {
            return std::unexpected(makeError(kNoUnit, {}, "reference structural identity changed kind"));
        }
        result.references[index] = static_cast<IrReferenceId>(representative - referenceBase);
    }
    return result;
}

template <typename Id> void applyStructuralId(Id& id, std::span<const Id> representatives, Id invalid) noexcept
{
    if (id != invalid && id < representatives.size())
    {
        id = representatives[id];
    }
}

void applyStructuralTypeRemap(IrTypeMetadata& type, const StructuralTypeRemap& representatives) noexcept
{
    applyStructuralId(type.enumType, std::span<const IrEnumId>(representatives.enums), kInvalidIrEnumId);
    applyStructuralId(type.structType, std::span<const IrStructId>(representatives.structs), kInvalidIrStructId);
    applyStructuralId(type.arrayType, std::span<const IrArrayId>(representatives.arrays), kInvalidIrArrayId);
    applyStructuralId(type.containerType, std::span<const IrContainerId>(representatives.maps), kInvalidIrContainerId);
    applyStructuralId(
        type.referenceType, std::span<const IrReferenceId>(representatives.references), kInvalidIrReferenceId);
}

void applyStructuralTypeRemap(BytecodeProgram& program, const StructuralTypeRemap& representatives) noexcept
{
    for (auto& id : program.registerEnumTypes)
    {
        applyStructuralId(id, std::span<const IrEnumId>(representatives.enums), kInvalidIrEnumId);
    }
    for (auto& id : program.registerStructTypes)
    {
        applyStructuralId(id, std::span<const IrStructId>(representatives.structs), kInvalidIrStructId);
    }
    for (auto& id : program.globalEnumTypes)
    {
        applyStructuralId(id, std::span<const IrEnumId>(representatives.enums), kInvalidIrEnumId);
    }
    for (auto& id : program.globalStructTypes)
    {
        applyStructuralId(id, std::span<const IrStructId>(representatives.structs), kInvalidIrStructId);
    }
    for (IrArrayId& id : program.registerArrayTypes)
    {
        applyStructuralId(id, std::span<const IrArrayId>(representatives.arrays), kInvalidIrArrayId);
    }
    for (IrContainerId& id : program.registerContainerTypes)
    {
        applyStructuralId(id, std::span<const IrContainerId>(representatives.maps), kInvalidIrContainerId);
    }
    for (IrReferenceId& id : program.registerReferenceTypes)
    {
        applyStructuralId(id, std::span<const IrReferenceId>(representatives.references), kInvalidIrReferenceId);
    }
    for (IrArrayId& id : program.globalArrayTypes)
    {
        applyStructuralId(id, std::span<const IrArrayId>(representatives.arrays), kInvalidIrArrayId);
    }
    for (IrContainerId& id : program.globalContainerTypes)
    {
        applyStructuralId(id, std::span<const IrContainerId>(representatives.maps), kInvalidIrContainerId);
    }
    for (IrReferenceId& id : program.globalReferenceTypes)
    {
        applyStructuralId(id, std::span<const IrReferenceId>(representatives.references), kInvalidIrReferenceId);
    }
    for (BytecodeStructType& type : program.structTypes)
    {
        for (IrTypeMetadata& field : type.fields)
        {
            applyStructuralTypeRemap(field, representatives);
        }
    }
    for (BytecodeArrayType& type : program.arrayTypes)
    {
        applyStructuralTypeRemap(type.element, representatives);
    }
    for (BytecodeContainerType& type : program.containerTypes)
    {
        applyStructuralTypeRemap(type.key, representatives);
        applyStructuralTypeRemap(type.value, representatives);
    }
    for (BytecodeReferenceType& type : program.referenceTypes)
    {
        applyStructuralTypeRemap(type.target, representatives);
    }
    for (BytecodeFunction& function : program.functions)
    {
        applyStructuralId(function.returnEnumType, std::span<const IrEnumId>(representatives.enums), kInvalidIrEnumId);
        applyStructuralId(
            function.returnStructType, std::span<const IrStructId>(representatives.structs), kInvalidIrStructId);
        applyStructuralId(
            function.returnArrayType, std::span<const IrArrayId>(representatives.arrays), kInvalidIrArrayId);
        applyStructuralId(
            function.returnContainerType, std::span<const IrContainerId>(representatives.maps), kInvalidIrContainerId);
        for (BytecodeInstruction& instruction : function.instructions)
        {
            applyStructuralId(instruction.enumType, std::span<const IrEnumId>(representatives.enums), kInvalidIrEnumId);
            applyStructuralId(
                instruction.structType, std::span<const IrStructId>(representatives.structs), kInvalidIrStructId);
            applyStructuralId(
                instruction.arrayType, std::span<const IrArrayId>(representatives.arrays), kInvalidIrArrayId);
            applyStructuralId(
                instruction.containerType, std::span<const IrContainerId>(representatives.maps), kInvalidIrContainerId);
            applyStructuralId(instruction.referenceType,
                              std::span<const IrReferenceId>(representatives.references),
                              kInvalidIrReferenceId);
        }
    }
    for (BytecodePublicFunction& publicFunction : program.publicFunctions)
    {
        applyStructuralTypeRemap(publicFunction.returnType, representatives);
        for (BytecodePublicArgument& argument : publicFunction.arguments)
        {
            applyStructuralTypeRemap(argument.type, representatives);
        }
    }
    for (auto& binding : program.hostBindings)
    {
        applyStructuralTypeRemap(binding.result, representatives);
        for (auto& parameter : binding.parameters)
        {
            applyStructuralTypeRemap(parameter, representatives);
        }
    }
}

void appendUnit(BytecodeProgram& result, BytecodeProgram& unit)
{
    appendMoved(result.registerTypes, unit.registerTypes);
    appendMoved(result.registerEnumTypes, unit.registerEnumTypes);
    appendMoved(result.registerStructTypes, unit.registerStructTypes);
    appendMoved(result.registerArrayTypes, unit.registerArrayTypes);
    appendMoved(result.registerContainerTypes, unit.registerContainerTypes);
    appendMoved(result.registerReferenceTypes, unit.registerReferenceTypes);
    appendMoved(result.callArguments, unit.callArguments);
    appendMoved(result.fieldPathSteps, unit.fieldPathSteps);
    appendMoved(result.functions, unit.functions);
    appendMoved(result.globalTypes, unit.globalTypes);
    appendMoved(result.globalEnumTypes, unit.globalEnumTypes);
    appendMoved(result.globalStructTypes, unit.globalStructTypes);
    appendMoved(result.globalArrayTypes, unit.globalArrayTypes);
    appendMoved(result.globalContainerTypes, unit.globalContainerTypes);
    appendMoved(result.globalReferenceTypes, unit.globalReferenceTypes);
    appendMoved(result.stringConstants, unit.stringConstants);
    appendMoved(result.nativeBindings, unit.nativeBindings);
    appendMoved(result.hostBindings, unit.hostBindings);
    appendMoved(result.enumTypes, unit.enumTypes);
    appendMoved(result.structTypes, unit.structTypes);
    appendMoved(result.arrayTypes, unit.arrayTypes);
    appendMoved(result.containerTypes, unit.containerTypes);
    appendMoved(result.referenceTypes, unit.referenceTypes);
    appendMoved(result.publicNominalTypes, unit.publicNominalTypes);
    appendMoved(result.publicFunctions, unit.publicFunctions);
}

void stripUnprovenSourceRanges(BytecodeProgram& program) noexcept
{
    for (auto& step : program.fieldPathSteps)
    {
        step.sourceId = kInvalidSourceId;
        step.beginOffset = 0;
        step.endOffset = 0;
    }
    for (BytecodeFunction& function : program.functions)
    {
        function.range = {};
        for (BytecodeInstruction& instruction : function.instructions)
        {
            instruction.range = {};
        }
    }
}

void stripUnprovenSourceRanges(std::span<BytecodeLinkUnit> units) noexcept
{
    for (BytecodeLinkUnit& unit : units)
    {
        stripUnprovenSourceRanges(unit.program);
    }
}

void addInitializerDispatcher(BytecodeProgram& program, const std::vector<IrFunctionId>& initializers)
{
    if (initializers.empty())
    {
        program.initializerFunction = kInvalidIrFunctionId;
        return;
    }
    if (initializers.size() == 1)
    {
        program.initializerFunction = initializers.front();
        return;
    }

    BytecodeFunction dispatcher;
    dispatcher.name = "<linked-init>";
    dispatcher.isInitializerDispatcher = true;
    dispatcher.entryOffset = 0;
    dispatcher.firstRegister = asU32(program.registerTypes.size());
    dispatcher.registerCount = 0;
    dispatcher.returnType = ValueType::Void;
    dispatcher.instructions.reserve(initializers.size() + 1);
    for (const IrFunctionId initializer : initializers)
    {
        BytecodeInstruction call;
        call.opcode = BytecodeOpcode::Call;
        call.callee = initializer;
        call.argumentOffset = asU32(program.callArguments.size());
        call.argumentCount = 0;
        dispatcher.instructions.push_back(call);
    }
    BytecodeInstruction returnInstruction;
    returnInstruction.opcode = BytecodeOpcode::Return;
    dispatcher.instructions.push_back(returnInstruction);

    program.initializerFunction = asU32(program.functions.size());
    program.functions.push_back(std::move(dispatcher));
}

std::uint32_t readLinkU32(std::span<const std::byte> bytes, std::size_t offset) noexcept
{
    std::uint32_t value = 0;
    for (std::uint32_t index = 0; index < 4; ++index)
    {
        value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[offset + index])) << (index * 8U);
    }
    return value;
}

struct PublicSymbolKey
{
    std::string provider;
    std::string module;
    std::uint32_t kind = 0;
    std::string name;
    bool method = false;
    std::vector<std::byte> overload;

    [[nodiscard]] bool operator<(const PublicSymbolKey& other) const noexcept
    {
        if (provider != other.provider)
        {
            return provider < other.provider;
        }
        if (module != other.module)
        {
            return module < other.module;
        }
        if (kind != other.kind)
        {
            return kind < other.kind;
        }
        if (name != other.name)
        {
            return name < other.name;
        }
        if (method != other.method)
        {
            return method < other.method;
        }
        return overload < other.overload;
    }
};

struct CanonicalUnitContext
{
    const BytecodeArtifact* artifact = nullptr;
    std::vector<const BytecodeLinkSymbol*> localEnums;
    std::vector<const BytecodeLinkSymbol*> localStructs;
};

std::expected<CanonicalUnitContext, std::string> makeCanonicalUnitContext(const BytecodeArtifact& artifact)
{
    CanonicalUnitContext result{
        .artifact = &artifact,
        .localEnums = std::vector<const BytecodeLinkSymbol*>(artifact.program.enumTypes.size(), nullptr),
        .localStructs = std::vector<const BytecodeLinkSymbol*>(artifact.program.structTypes.size(), nullptr),
    };
    for (const BytecodeLinkSymbol& symbol : artifact.linkMetadata->exports.symbols)
    {
        std::vector<const BytecodeLinkSymbol*>* targets = nullptr;
        if (symbol.kind == BytecodeLinkSymbolKind::Enum)
        {
            targets = &result.localEnums;
        }
        else if (symbol.kind == BytecodeLinkSymbolKind::Struct)
        {
            targets = &result.localStructs;
        }
        else
        {
            continue;
        }
        if (symbol.targetId >= targets->size())
        {
            return std::unexpected("nominal export target is outside its local type table");
        }
        if ((*targets)[symbol.targetId] != nullptr)
        {
            return std::unexpected("one local nominal type has more than one public identity");
        }
        (*targets)[symbol.targetId] = &symbol;
    }
    return result;
}

class CanonicalWriter
{
public:
    explicit CanonicalWriter(std::uint64_t limit)
        : limit_(limit)
    {
    }

    bool u32(std::uint32_t value)
    {
        if (!reserve(4))
        {
            return false;
        }
        for (std::uint32_t shift = 0; shift < 32; shift += 8)
        {
            bytes_.push_back(static_cast<std::byte>(value >> shift));
        }
        return true;
    }

    bool u64(std::uint64_t value)
    {
        if (!reserve(8))
        {
            return false;
        }
        for (std::uint32_t shift = 0; shift < 64; shift += 8)
        {
            bytes_.push_back(static_cast<std::byte>(value >> shift));
        }
        return true;
    }

    bool text(std::string_view value)
    {
        if (value.size() > std::numeric_limits<std::uint32_t>::max() ||
            !u32(static_cast<std::uint32_t>(value.size())) || !reserve(value.size()))
        {
            return false;
        }
        const auto bytes = std::as_bytes(std::span(value.data(), value.size()));
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
        return true;
    }

    bool raw(std::span<const std::byte> value)
    {
        if (!reserve(value.size()))
        {
            return false;
        }
        bytes_.insert(bytes_.end(), value.begin(), value.end());
        return true;
    }

    [[nodiscard]] const std::vector<std::byte>& bytes() const noexcept
    {
        return bytes_;
    }

    [[nodiscard]] std::vector<std::byte> take() noexcept
    {
        return std::move(bytes_);
    }

private:
    bool reserve(std::uint64_t amount) const noexcept
    {
        return amount <= limit_ && bytes_.size() <= limit_ - amount &&
               amount <= std::numeric_limits<std::size_t>::max() - bytes_.size();
    }

    std::uint64_t limit_ = 0;
    std::vector<std::byte> bytes_;
};

class LinkInterfaceReader
{
public:
    explicit LinkInterfaceReader(std::span<const std::byte> bytes)
        : bytes_(bytes)
    {
    }

    std::uint32_t u32()
    {
        const std::uint32_t result = readLinkU32(bytes_, offset_);
        offset_ += 4;
        return result;
    }

    std::uint64_t u64()
    {
        std::uint64_t result = 0;
        for (std::uint32_t index = 0; index < 8; ++index)
        {
            result |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(bytes_[offset_ + index]))
                      << (index * 8U);
        }
        offset_ += 8;
        return result;
    }

    IrTypeMetadata type()
    {
        IrTypeMetadata result;
        result.type = static_cast<ValueType>(u32());
        result.enumType = u32();
        result.structType = u32();
        result.arrayType = u32();
        result.containerType = u32();
        result.referenceType = u32();
        return result;
    }

    std::string_view text()
    {
        const std::uint32_t size = u32();
        const char* begin = reinterpret_cast<const char*>(bytes_.data() + offset_);
        offset_ += size;
        return std::string_view(begin, size);
    }

private:
    std::span<const std::byte> bytes_;
    std::size_t offset_ = 0;
};

bool noLinkStructuralIds(const IrTypeMetadata& type) noexcept
{
    return type.structType == kInvalidIrStructId && type.arrayType == kInvalidIrArrayId &&
           type.containerType == kInvalidIrContainerId && type.referenceType == kInvalidIrReferenceId;
}

bool validLinkTypeShape(const IrTypeMetadata& type, bool allowInvalid, bool allowVoid) noexcept
{
    if (type.type == ValueType::Invalid)
    {
        return allowInvalid && type.enumType == kInvalidIrEnumId && noLinkStructuralIds(type);
    }
    if (type.type == ValueType::Void)
    {
        return allowVoid && type.enumType == kInvalidIrEnumId && noLinkStructuralIds(type);
    }
    if (type.enumType != kInvalidIrEnumId && !isIntegerType(type.type))
    {
        return false;
    }

    switch (type.type)
    {
    case ValueType::Bool:
    case ValueType::I8:
    case ValueType::I16:
    case ValueType::I32:
    case ValueType::I64:
    case ValueType::U8:
    case ValueType::U16:
    case ValueType::U32:
    case ValueType::U64:
    case ValueType::F32:
    case ValueType::F64:
    case ValueType::Char:
    case ValueType::String:
    case ValueType::StringBytesView:
    case ValueType::StringCodepointsView:
    case ValueType::StringGraphemesView:
        return noLinkStructuralIds(type);
    case ValueType::Struct:
        return type.enumType == kInvalidIrEnumId && type.structType != kInvalidIrStructId &&
               type.arrayType == kInvalidIrArrayId && type.containerType == kInvalidIrContainerId &&
               type.referenceType == kInvalidIrReferenceId;
    case ValueType::FixedArray:
    case ValueType::DynamicArray:
        return type.enumType == kInvalidIrEnumId && type.structType == kInvalidIrStructId &&
               type.arrayType <= kBytecodeLocalIdMaximum && type.containerType == kInvalidIrContainerId &&
               type.referenceType == kInvalidIrReferenceId;
    case ValueType::Container:
        return type.enumType == kInvalidIrEnumId && type.structType == kInvalidIrStructId &&
               type.arrayType == kInvalidIrArrayId && type.containerType <= kBytecodeLocalIdMaximum &&
               type.referenceType == kInvalidIrReferenceId;
    case ValueType::Reference:
        return type.enumType == kInvalidIrEnumId && type.structType == kInvalidIrStructId &&
               type.arrayType == kInvalidIrArrayId && type.containerType == kInvalidIrContainerId &&
               type.referenceType <= kBytecodeLocalIdMaximum;
    case ValueType::Invalid:
    case ValueType::Void:
    case ValueType::ContainerCursor:
        break;
    }
    return false;
}

struct StructuralTypeVisit
{
    ValueType kind = ValueType::Invalid;
    std::uint32_t id = 0;
};

using CanonicalResult = std::expected<void, std::string>;

CanonicalResult appendNominalIdentity(const CanonicalUnitContext& context,
                                      BytecodeLinkSymbolKind expectedKind,
                                      std::uint32_t id,
                                      CanonicalWriter& writer)
{
    if ((id & kBytecodeImportedIdMask) == 0)
    {
        const auto& program = context.artifact->program;
        const auto kind =
            expectedKind == BytecodeLinkSymbolKind::Enum
                ? (id < program.enumTypes.size() ? static_cast<std::uint32_t>(program.enumTypes[id].libraryKind) : 0U)
                : (id < program.structTypes.size() ? static_cast<std::uint32_t>(program.structTypes[id].libraryKind)
                                                   : 0U);
        if (kind != 0)
        {
            if (!writer.u32(static_cast<std::uint32_t>(expectedKind)) || !writer.u32(1) || !writer.u32(kind))
            {
                return std::unexpected("canonical library identity exceeds its resource limit");
            }
            return {};
        }
    }
    const BytecodeLinkSymbol* identity = nullptr;
    if ((id & kBytecodeImportedIdMask) != 0)
    {
        const std::uint32_t importIndex = id & ~kBytecodeImportedIdMask;
        const auto& imports = context.artifact->linkMetadata->imports.symbols;
        if (importIndex >= imports.size() || imports[importIndex].kind != expectedKind)
        {
            return std::unexpected("canonical type references an invalid nominal import");
        }
        identity = &imports[importIndex];
    }
    else
    {
        const auto& identities =
            expectedKind == BytecodeLinkSymbolKind::Enum ? context.localEnums : context.localStructs;
        if (id >= identities.size() || identities[id] == nullptr)
        {
            return std::unexpected("public interface references a nominal type without a public identity");
        }
        identity = identities[id];
    }
    if (!writer.u32(static_cast<std::uint32_t>(expectedKind)) || !writer.u32(0) || !writer.text(identity->provider) ||
        !writer.text(identity->module) || !writer.text(identity->name))
    {
        return std::unexpected("canonical public interface exceeds its resource limit");
    }
    return {};
}

CanonicalResult appendCanonicalType(const CanonicalUnitContext& context,
                                    const IrTypeMetadata& type,
                                    CanonicalWriter& writer,
                                    std::vector<StructuralTypeVisit>& visits,
                                    std::size_t depth)
{
    constexpr std::size_t kMaximumCanonicalTypeDepth = 256;
    if (depth > kMaximumCanonicalTypeDepth)
    {
        return std::unexpected("public type graph exceeds the canonical depth limit");
    }
    if (!validLinkTypeShape(type, true, true))
    {
        return std::unexpected("canonical LinkType has an invalid tagged shape");
    }
    if (!writer.u32(static_cast<std::uint32_t>(type.type)))
    {
        return std::unexpected("canonical public interface exceeds its resource limit");
    }

    if (type.enumType != kInvalidIrEnumId)
    {
        if (!writer.u32(1))
        {
            return std::unexpected("canonical public interface exceeds its resource limit");
        }
        if (auto nominal = appendNominalIdentity(context, BytecodeLinkSymbolKind::Enum, type.enumType, writer);
            !nominal)
        {
            return nominal;
        }
    }
    else if (!writer.u32(0))
    {
        return std::unexpected("canonical public interface exceeds its resource limit");
    }

    const BytecodeProgram& program = context.artifact->program;
    StructuralTypeVisit visit;
    IrTypeMetadata first;
    IrTypeMetadata second;
    bool hasSecond = false;
    switch (type.type)
    {
    case ValueType::Struct:
        return appendNominalIdentity(context, BytecodeLinkSymbolKind::Struct, type.structType, writer);
    case ValueType::FixedArray:
    case ValueType::DynamicArray:
    {
        if (type.arrayType >= program.arrayTypes.size())
        {
            return std::unexpected("canonical LinkType references an out-of-range array type");
        }
        visit = StructuralTypeVisit{.kind = type.type, .id = type.arrayType};
        const BytecodeArrayType& array = program.arrayTypes[type.arrayType];
        if (!writer.u64(array.length) || !writer.u32(array.dynamic ? 1U : 0U))
        {
            return std::unexpected("canonical public interface exceeds its resource limit");
        }
        first = array.element;
        break;
    }
    case ValueType::Container:
    {
        if (type.containerType >= program.containerTypes.size())
        {
            return std::unexpected("canonical LinkType references an out-of-range map type");
        }
        visit = StructuralTypeVisit{.kind = type.type, .id = type.containerType};
        const BytecodeContainerType& map = program.containerTypes[type.containerType];
        if (!writer.u32(static_cast<std::uint32_t>(map.kind)))
        {
            return std::unexpected("canonical public interface exceeds its resource limit");
        }
        first = isMapContainerKind(map.kind) ? map.key : map.value;
        second = map.value;
        hasSecond = isMapContainerKind(map.kind);
        break;
    }
    case ValueType::Reference:
    {
        if (type.referenceType >= program.referenceTypes.size())
        {
            return std::unexpected("canonical LinkType references an out-of-range reference type");
        }
        visit = StructuralTypeVisit{.kind = type.type, .id = type.referenceType};
        const BytecodeReferenceType& reference = program.referenceTypes[type.referenceType];
        if (!writer.u32(reference.readOnly ? 1U : 0U))
        {
            return std::unexpected("canonical public interface exceeds its resource limit");
        }
        first = reference.target;
        break;
    }
    default:
        return {};
    }

    const auto cyclic = std::find_if(visits.begin(),
                                     visits.end(),
                                     [&](const StructuralTypeVisit& active)
                                     {
                                         return active.kind == visit.kind && active.id == visit.id;
                                     });
    if (cyclic != visits.end())
    {
        return std::unexpected("public interface contains a cyclic structural type graph");
    }
    visits.push_back(visit);
    auto nested = appendCanonicalType(context, first, writer, visits, depth + 1);
    if (nested && hasSecond)
    {
        nested = appendCanonicalType(context, second, writer, visits, depth + 1);
    }
    visits.pop_back();
    return nested;
}

struct CanonicalizedLinkSymbol
{
    std::vector<std::byte> overloadKey;
    std::vector<std::byte> interfaceBytes;
};

std::expected<CanonicalizedLinkSymbol, std::string> canonicalizeLinkSymbol(const CanonicalUnitContext& context,
                                                                           const BytecodeLinkSymbol& symbol,
                                                                           const BytecodeFileLimits& limits)
{
    const std::uint64_t maximumBytes = std::min<std::uint64_t>(
        std::min<std::uint64_t>(limits.maximumFileBytes, limits.verifierLimits.maximumScratchBytes / 2U),
        std::numeric_limits<std::size_t>::max());
    CanonicalWriter full(maximumBytes);
    CanonicalWriter overload(maximumBytes);
    LinkInterfaceReader reader(symbol.interfaceBytes);
    std::vector<StructuralTypeVisit> visits;

    const auto appendType = [&](const IrTypeMetadata& type, CanonicalWriter& output)
    {
        visits.clear();
        return appendCanonicalType(context, type, output, visits, 0);
    };

    switch (symbol.kind)
    {
    case BytecodeLinkSymbolKind::Function:
    {
        const IrTypeMetadata returnType = reader.type();
        const IrTypeMetadata ownerType = reader.type();
        const std::uint32_t parameterCount = reader.u32();
        if (!full.u32(static_cast<std::uint32_t>(symbol.executionKind)))
        {
            return std::unexpected("canonical function kind exceeds its resource limit");
        }
        if (auto result = appendType(returnType, full); !result)
        {
            return std::unexpected(result.error());
        }
        if (auto result = appendType(ownerType, full); !result)
        {
            return std::unexpected(result.error());
        }
        if (auto result = appendType(ownerType, overload); !result)
        {
            return std::unexpected(result.error());
        }
        if (!full.u32(parameterCount) || !overload.u32(parameterCount))
        {
            return std::unexpected("canonical public interface exceeds its resource limit");
        }
        for (std::uint32_t index = 0; index < parameterCount; ++index)
        {
            const std::string_view name = reader.text();
            const IrTypeMetadata type = reader.type();
            if (!full.text(name))
            {
                return std::unexpected("canonical public interface exceeds its resource limit");
            }
            if (auto result = appendType(type, full); !result)
            {
                return std::unexpected(result.error());
            }
            if (auto result = appendType(type, overload); !result)
            {
                return std::unexpected(result.error());
            }
        }
        break;
    }
    case BytecodeLinkSymbolKind::Global:
        if (auto result = appendType(reader.type(), full); !result)
        {
            return std::unexpected(result.error());
        }
        break;
    case BytecodeLinkSymbolKind::Enum:
        if (!full.raw(symbol.interfaceBytes))
        {
            return std::unexpected("canonical public interface exceeds its resource limit");
        }
        break;
    case BytecodeLinkSymbolKind::Struct:
    {
        const std::uint32_t fieldCount = reader.u32();
        const std::uint32_t hostObject = reader.u32();
        if (!full.u32(fieldCount) || !full.u32(hostObject))
        {
            return std::unexpected("canonical public interface exceeds its resource limit");
        }
        for (std::uint32_t index = 0; index < fieldCount; ++index)
        {
            const std::string_view name = reader.text();
            const IrTypeMetadata type = reader.type();
            if (!full.text(name))
            {
                return std::unexpected("canonical public interface exceeds its resource limit");
            }
            if (auto result = appendType(type, full); !result)
            {
                return std::unexpected(result.error());
            }
        }
        break;
    }
    case BytecodeLinkSymbolKind::UnitDependency:
        break;
    }
    return CanonicalizedLinkSymbol{
        .overloadKey = overload.take(),
        .interfaceBytes = full.take(),
    };
}

std::expected<std::vector<std::byte>, std::string>
canonicalTargetType(const CanonicalUnitContext& context, IrTypeMetadata type, const BytecodeFileLimits& limits)
{
    CanonicalWriter writer(std::min<std::uint64_t>(
        std::min<std::uint64_t>(limits.maximumFileBytes, limits.verifierLimits.maximumScratchBytes),
        std::numeric_limits<std::size_t>::max()));
    std::vector<StructuralTypeVisit> visits;
    if (auto result = appendCanonicalType(context, type, writer, visits, 0); !result)
    {
        return std::unexpected(result.error());
    }
    return writer.take();
}

std::expected<void, std::string> requireSameTargetType(const CanonicalUnitContext& context,
                                                       IrTypeMetadata declared,
                                                       IrTypeMetadata stored,
                                                       const BytecodeFileLimits& limits,
                                                       std::string_view description)
{
    auto declaredBytes = canonicalTargetType(context, declared, limits);
    if (!declaredBytes)
    {
        return std::unexpected(declaredBytes.error());
    }
    auto storedBytes = canonicalTargetType(context, stored, limits);
    if (!storedBytes)
    {
        return std::unexpected(storedBytes.error());
    }
    if (*declaredBytes != *storedBytes)
    {
        return std::unexpected(std::string(description) + " does not match its exported bytecode target");
    }
    return {};
}

IrTypeMetadata storedRegisterType(const BytecodeProgram& program, IrRegister reg) noexcept
{
    return IrTypeMetadata{
        .type = program.registerTypes[reg],
        .enumType = program.registerEnumTypes[reg],
        .structType = program.registerStructTypes[reg],
        .arrayType = program.registerArrayTypes[reg],
        .containerType = program.registerContainerTypes[reg],
        .referenceType = program.registerReferenceTypes[reg],
    };
}

std::expected<void, std::string> verifyExportTargetInterface(const CanonicalUnitContext& context,
                                                             const BytecodeLinkSymbol& symbol,
                                                             const BytecodeFileLimits& limits)
{
    const BytecodeProgram& program = context.artifact->program;
    LinkInterfaceReader reader(symbol.interfaceBytes);
    switch (symbol.kind)
    {
    case BytecodeLinkSymbolKind::Function:
    {
        const BytecodeFunction& function = program.functions[symbol.targetId];
        if (symbol.executionKind != (function.concurrency ? function.concurrency->kind : FunctionKind::Ordinary))
        {
            return std::unexpected("function execution kind does not match its exported bytecode target");
        }
        const IrTypeMetadata declaredReturn = reader.type();
        const IrTypeMetadata owner = reader.type();
        const std::uint32_t parameterCount = reader.u32();
        if (auto result = requireSameTargetType(context,
                                                declaredReturn,
                                                IrTypeMetadata{
                                                    .type = function.returnType,
                                                    .enumType = function.returnEnumType,
                                                    .structType = function.returnStructType,
                                                    .arrayType = function.returnArrayType,
                                                    .containerType = function.returnContainerType,
                                                },
                                                limits,
                                                "function return type");
            !result)
        {
            return result;
        }

        std::size_t parameterOffset = 0;
        if (symbol.method && function.parameterRegisters.size() == static_cast<std::size_t>(parameterCount) + 1U)
        {
            const IrRegister self = function.parameterRegisters.front();
            const IrTypeMetadata selfType = storedRegisterType(program, self);
            if (selfType.type != ValueType::Reference || selfType.referenceType >= program.referenceTypes.size())
            {
                return std::unexpected("instance method target has no valid self reference parameter");
            }
            if (auto result = requireSameTargetType(
                    context, owner, program.referenceTypes[selfType.referenceType].target, limits, "method owner type");
                !result)
            {
                return result;
            }
            parameterOffset = 1;
        }
        else if (function.parameterRegisters.size() != parameterCount)
        {
            return std::unexpected("function parameter count does not match its exported bytecode target");
        }

        for (std::uint32_t index = 0; index < parameterCount; ++index)
        {
            static_cast<void>(reader.text());
            const IrTypeMetadata declared = reader.type();
            const IrRegister reg = function.parameterRegisters[parameterOffset + static_cast<std::size_t>(index)];
            if (auto result = requireSameTargetType(
                    context, declared, storedRegisterType(program, reg), limits, "function parameter type");
                !result)
            {
                return result;
            }
        }
        return {};
    }
    case BytecodeLinkSymbolKind::Global:
    {
        const std::size_t target = symbol.targetId;
        return requireSameTargetType(context,
                                     reader.type(),
                                     IrTypeMetadata{
                                         .type = program.globalTypes[target],
                                         .enumType = program.globalEnumTypes[target],
                                         .structType = program.globalStructTypes[target],
                                         .arrayType = program.globalArrayTypes[target],
                                         .containerType = program.globalContainerTypes[target],
                                         .referenceType = program.globalReferenceTypes[target],
                                     },
                                     limits,
                                     "global type");
    }
    case BytecodeLinkSymbolKind::Enum:
    {
        const BytecodeEnumType& type = program.enumTypes[symbol.targetId];
        const ValueType underlyingType = static_cast<ValueType>(reader.u32());
        const bool isFlags = reader.u32() != 0;
        const std::uint32_t memberCount = reader.u32();
        static_cast<void>(reader.u32());
        if (type.libraryKind != runtime::LibraryEnumKind::None || underlyingType != type.underlyingType ||
            isFlags != type.isFlags || memberCount != type.values.size())
        {
            return std::unexpected("enum interface does not match its exported bytecode target");
        }
        for (std::uint32_t index = 0; index < memberCount; ++index)
        {
            static_cast<void>(reader.text());
            if (reader.u64() != type.values[index])
            {
                return std::unexpected("enum member value does not match its exported bytecode target");
            }
        }
        return {};
    }
    case BytecodeLinkSymbolKind::Struct:
    {
        const BytecodeStructType& type = program.structTypes[symbol.targetId];
        const std::uint32_t fieldCount = reader.u32();
        const std::uint32_t hostObject = reader.u32();
        if (type.libraryKind != runtime::LibraryStructKind::None || fieldCount != type.fields.size() ||
            hostObject != interop::hostObjectTypeBits(type.hostObject))
        {
            return std::unexpected("struct field count does not match its exported bytecode target");
        }
        for (std::uint32_t index = 0; index < fieldCount; ++index)
        {
            static_cast<void>(reader.text());
            if (auto result =
                    requireSameTargetType(context, reader.type(), type.fields[index], limits, "struct field type");
                !result)
            {
                return result;
            }
        }
        return {};
    }
    case BytecodeLinkSymbolKind::UnitDependency:
        return std::unexpected("unit dependency may not be exported");
    }
    return std::unexpected("export has an unknown symbol kind");
}

PublicSymbolKey publicSymbolKey(const BytecodeLinkSymbol& symbol, std::vector<std::byte> overload)
{
    return PublicSymbolKey{
        .provider = std::string(symbol.provider),
        .module = std::string(symbol.module),
        .kind = static_cast<std::uint32_t>(symbol.kind),
        .name = std::string(symbol.name),
        .method = symbol.method,
        .overload = std::move(overload),
    };
}

bool exportTargetInRange(const BytecodeProgram& program, const BytecodeLinkSymbol& symbol) noexcept
{
    switch (symbol.kind)
    {
    case BytecodeLinkSymbolKind::Function:
        return symbol.targetId < program.functions.size();
    case BytecodeLinkSymbolKind::Global:
        return symbol.targetId < program.globalTypes.size();
    case BytecodeLinkSymbolKind::Enum:
        return symbol.targetId < program.enumTypes.size();
    case BytecodeLinkSymbolKind::Struct:
        return symbol.targetId < program.structTypes.size();
    case BytecodeLinkSymbolKind::UnitDependency:
        return false;
    }
    return false;
}

struct ExportLocation
{
    std::size_t unitIndex = kNoUnit;
    std::size_t exportIndex = kNoUnit;
    std::vector<std::byte> canonicalInterface;
};

struct LinkUseError
{
    BytecodeLinkErrorKind kind = BytecodeLinkErrorKind::ValidationFailed;
    std::string message;

    LinkUseError(const char* value)
        : message(value)
    {
    }

    LinkUseError(std::string value)
        : message(std::move(value))
    {
    }

    LinkUseError(BytecodeLinkErrorKind errorKind, std::string value)
        : kind(errorKind)
        , message(std::move(value))
    {
    }
};

using LinkUseResult = std::expected<void, LinkUseError>;

LinkUseResult validateLinkReference(std::uint32_t id,
                                    std::size_t localCount,
                                    BytecodeLinkSymbolKind expectedKind,
                                    const BytecodeLinkSection& imports,
                                    std::string_view context)
{
    if (id == std::numeric_limits<std::uint32_t>::max())
    {
        return {};
    }
    if ((id & kBytecodeImportedIdMask) == 0)
    {
        if (id < localCount)
        {
            return {};
        }
        return std::unexpected(std::string(context) + " references an out-of-range local id");
    }

    const std::uint32_t importIndex = id & ~kBytecodeImportedIdMask;
    if (importIndex >= imports.symbols.size())
    {
        return std::unexpected(std::string(context) + " references a missing import record");
    }
    if (imports.symbols[importIndex].kind != expectedKind)
    {
        return std::unexpected(std::string(context) + " uses an import record of the wrong symbol kind");
    }
    return {};
}

LinkUseResult validateLocalReference(std::uint32_t id, std::size_t localCount, std::string_view context)
{
    if (id == std::numeric_limits<std::uint32_t>::max())
    {
        return {};
    }
    if ((id & kBytecodeImportedIdMask) != 0)
    {
        return std::unexpected(std::string(context) + " uses a forbidden imported structural id");
    }
    if (id >= localCount)
    {
        return std::unexpected(std::string(context) + " references an out-of-range local id");
    }
    return {};
}

LinkUseResult validateLinkTypeUses(const IrTypeMetadata& type,
                                   const BytecodeProgram& program,
                                   const BytecodeLinkSection& imports,
                                   std::string_view context)
{
    if (auto result = validateLinkReference(
            type.enumType, program.enumTypes.size(), BytecodeLinkSymbolKind::Enum, imports, context);
        !result)
    {
        return result;
    }
    if (auto result = validateLinkReference(
            type.structType, program.structTypes.size(), BytecodeLinkSymbolKind::Struct, imports, context);
        !result)
    {
        return result;
    }
    if (auto result = validateLocalReference(type.arrayType, program.arrayTypes.size(), context); !result)
    {
        return result;
    }
    if (auto result = validateLocalReference(type.containerType, program.containerTypes.size(), context); !result)
    {
        return result;
    }
    return validateLocalReference(type.referenceType, program.referenceTypes.size(), context);
}

class LinkableTypeVerificationBudget
{
public:
    explicit LinkableTypeVerificationBudget(BytecodeVerifierLimits limits) noexcept
        : remainingWork_(limits.maximumWorkUnits)
        , maximumScratchBytes_(limits.maximumScratchBytes)
    {
    }

    [[nodiscard]] bool consume(std::uint64_t work) noexcept
    {
        if (work > remainingWork_)
        {
            return false;
        }
        remainingWork_ -= work;
        return true;
    }

    [[nodiscard]] bool permitsScratch(std::uint64_t count, std::uint64_t width) const noexcept
    {
        return count == 0 || (width <= maximumScratchBytes_ / count);
    }

    [[nodiscard]] bool permitsScratch(std::uint64_t bytes) const noexcept
    {
        return bytes <= maximumScratchBytes_;
    }

private:
    std::uint64_t remainingWork_ = 0;
    std::uint64_t maximumScratchBytes_ = 0;
};

LinkUseResult consumeLinkableTypeWork(LinkableTypeVerificationBudget& budget, std::uint64_t work)
{
    if (budget.consume(work))
    {
        return {};
    }
    return std::unexpected(LinkUseError{BytecodeLinkErrorKind::ResourceLimitExceeded,
                                        "linkable type verification work exceeds the configured limit"});
}

bool ordinaryLinkEnumValueFits(ValueType type, std::uint64_t value) noexcept
{
    if (isUnsignedIntegerType(type))
    {
        return value <= unsignedIntegerMaximum(type);
    }
    if (!isSignedIntegerType(type))
    {
        return false;
    }

    const std::uint64_t maximum = static_cast<std::uint64_t>(signedIntegerMaximum(type));
    const std::uint64_t signExtendedMinimum = static_cast<std::uint64_t>(signedIntegerMinimum(type));
    return value <= maximum || value >= signExtendedMinimum;
}

bool linkFlagsValueFits(ValueType type, std::uint64_t value) noexcept
{
    if (isUnsignedIntegerType(type))
    {
        return value <= unsignedIntegerMaximum(type);
    }
    return isSignedIntegerType(type) && value <= static_cast<std::uint64_t>(signedIntegerMaximum(type));
}

LinkUseResult
verifyLinkableEnumDefinition(const BytecodeEnumType& type, std::size_t id, LinkableTypeVerificationBudget& budget)
{
    const std::string context = "enum type " + std::to_string(id);
    if (auto work = consumeLinkableTypeWork(budget, 1); !work)
    {
        return work;
    }
    if (!isIntegerType(type.underlyingType))
    {
        return std::unexpected(context + " does not have an integer underlying type");
    }
    if (type.values.empty())
    {
        return std::unexpected(context + " has no members");
    }

    if (!detail::libraryEnumSchemaMatches(type.libraryKind,
                                          type.underlyingType,
                                          type.isFlags,
                                          type.knownBits,
                                          type.values.size(),
                                          [&](std::size_t index)
                                          {
                                              return type.values[index];
                                          }))
    {
        return std::unexpected("invalid library enum metadata");
    }
    if (!type.isFlags)
    {
        if (type.knownBits != 0)
        {
            return std::unexpected(context + " has flags metadata on an ordinary enum");
        }
        if (!budget.permitsScratch(type.values.size(), sizeof(std::uint64_t)))
        {
            return std::unexpected(
                LinkUseError{BytecodeLinkErrorKind::ResourceLimitExceeded,
                             "linkable type verification scratch memory exceeds the configured limit"});
        }
        std::uint64_t sortWork = 0;
        for (std::uint64_t width = type.values.size(); width > 1; width = (width + 1U) / 2U)
        {
            if (sortWork > std::numeric_limits<std::uint64_t>::max() - type.values.size())
            {
                return std::unexpected("linkable type verification work size overflows u64");
            }
            sortWork += type.values.size();
        }
        if (!checkedAdd(sortWork, type.values.size(), std::numeric_limits<std::uint64_t>::max()))
        {
            return std::unexpected("linkable type verification work size overflows u64");
        }
        if (auto work = consumeLinkableTypeWork(budget, sortWork); !work)
        {
            return work;
        }
        auto orderedValues = type.values;
        std::sort(orderedValues.begin(), orderedValues.end());
        if (std::adjacent_find(orderedValues.begin(), orderedValues.end()) != orderedValues.end())
        {
            return std::unexpected(context + " contains duplicate member values");
        }
        for (const std::uint64_t value : type.values)
        {
            if (!ordinaryLinkEnumValueFits(type.underlyingType, value))
            {
                return std::unexpected(context + " contains a member outside its underlying type");
            }
        }
        return {};
    }

    if (!linkFlagsValueFits(type.underlyingType, type.knownBits))
    {
        return std::unexpected(context + " has known bits outside its underlying type");
    }
    if (auto work = consumeLinkableTypeWork(budget, type.values.size()); !work)
    {
        return work;
    }
    std::uint64_t reconstructedKnownBits = 0;
    for (const std::uint64_t value : type.values)
    {
        if (!linkFlagsValueFits(type.underlyingType, value))
        {
            return std::unexpected(context + " contains a member outside its underlying type");
        }
        if (value == 0)
        {
            continue;
        }
        if ((value & (value - 1U)) == 0)
        {
            reconstructedKnownBits |= value;
            continue;
        }
        if ((value & ~reconstructedKnownBits) != 0)
        {
            return std::unexpected(context + " contains a composite member with an unknown bit");
        }
    }
    if (reconstructedKnownBits != type.knownBits)
    {
        return std::unexpected(context + " has inconsistent known-bits metadata");
    }
    return {};
}

LinkUseResult validateLinkableTypeMetadata(const IrTypeMetadata& type,
                                           const BytecodeProgram& program,
                                           const BytecodeLinkSection& imports,
                                           std::string_view context,
                                           bool allowInvalid = false,
                                           bool allowVoid = false,
                                           bool allowCursor = false)
{
    if (auto uses = validateLinkTypeUses(type, program, imports, context); !uses)
    {
        return uses;
    }
    if (allowCursor && type.type == ValueType::ContainerCursor)
    {
        IrTypeMetadata container = type;
        container.type = ValueType::Container;
        if (!validLinkTypeShape(container, false, false))
        {
            return std::unexpected(std::string(context) + " has invalid private cursor metadata");
        }
        return {};
    }
    if (!validLinkTypeShape(type, allowInvalid, allowVoid))
    {
        return std::unexpected(std::string(context) + " has metadata incompatible with its value type");
    }

    if (type.enumType != kInvalidIrEnumId)
    {
        ValueType underlyingType = ValueType::Invalid;
        if ((type.enumType & kBytecodeImportedIdMask) == 0)
        {
            underlyingType = program.enumTypes[type.enumType].underlyingType;
        }
        else
        {
            const std::uint32_t importIndex = type.enumType & ~kBytecodeImportedIdMask;
            LinkInterfaceReader reader(imports.symbols[importIndex].interfaceBytes);
            underlyingType = static_cast<ValueType>(reader.u32());
        }
        if (underlyingType != type.type)
        {
            return std::unexpected(std::string(context) + " has enum metadata with a mismatched underlying type");
        }
    }

    if (type.type == ValueType::FixedArray || type.type == ValueType::DynamicArray)
    {
        if (program.arrayTypes[type.arrayType].dynamic != (type.type == ValueType::DynamicArray))
        {
            return std::unexpected(std::string(context) + " has array metadata with mismatched storage kind");
        }
    }
    return {};
}

struct LinkableLayoutVisit
{
    std::uint8_t kind = 0;
    std::size_t id = 0;
    std::size_t nextEdge = 0;
};

LinkUseResult verifyLinkableFiniteValueLayouts(const BytecodeProgram& program, LinkableTypeVerificationBudget& budget)
{
    const std::uint64_t structCount = program.structTypes.size();
    const std::uint64_t arrayCount = program.arrayTypes.size();
    if (arrayCount > std::numeric_limits<std::uint64_t>::max() - structCount)
    {
        return std::unexpected("linkable aggregate count overflows u64");
    }
    const std::uint64_t containerCount = program.containerTypes.size();
    if (containerCount > std::numeric_limits<std::uint64_t>::max() - structCount - arrayCount)
    {
        return std::unexpected("linkable aggregate count overflows u64");
    }
    const std::uint64_t aggregateCount = structCount + arrayCount + containerCount;
    if (aggregateCount > std::numeric_limits<std::size_t>::max())
    {
        return std::unexpected("linkable aggregate count exceeds the host container limit");
    }
    std::uint64_t scratchBytes = 0;
    if (!checkedMultiplyAdd(scratchBytes, structCount, sizeof(std::uint8_t)) ||
        !checkedMultiplyAdd(scratchBytes, arrayCount, sizeof(std::uint8_t)) ||
        !checkedMultiplyAdd(scratchBytes, containerCount, sizeof(std::uint8_t)) ||
        !checkedMultiplyAdd(scratchBytes, aggregateCount, sizeof(LinkableLayoutVisit)))
    {
        return std::unexpected("linkable type verification scratch-memory size overflows u64");
    }
    if (!budget.permitsScratch(scratchBytes))
    {
        return std::unexpected(LinkUseError{BytecodeLinkErrorKind::ResourceLimitExceeded,
                                            "linkable type verification scratch memory exceeds the configured limit"});
    }

    std::vector<std::uint8_t> structStates(program.structTypes.size(), 0);
    std::vector<std::uint8_t> arrayStates(program.arrayTypes.size(), 0);
    std::vector<std::uint8_t> containerStates(program.containerTypes.size(), 0);
    std::vector<LinkableLayoutVisit> stack;
    stack.reserve(static_cast<std::size_t>(aggregateCount));

    const auto state = [&](std::uint8_t kind, std::size_t id) -> std::uint8_t&
    {
        return kind == 2 ? containerStates[id] : kind == 1 ? arrayStates[id] : structStates[id];
    };
    const auto push = [&](std::uint8_t kind, std::size_t id)
    {
        state(kind, id) = 1;
        stack.push_back(LinkableLayoutVisit{.kind = kind, .id = id});
    };
    const auto visitFrom = [&](std::uint8_t rootKind, std::size_t rootId) -> LinkUseResult
    {
        if (state(rootKind, rootId) != 0)
        {
            return {};
        }
        if (auto work = consumeLinkableTypeWork(budget, 1); !work)
        {
            return work;
        }
        push(rootKind, rootId);
        while (!stack.empty())
        {
            if (auto work = consumeLinkableTypeWork(budget, 1); !work)
            {
                return work;
            }
            LinkableLayoutVisit& current = stack.back();
            const IrTypeMetadata* edge = nullptr;
            if (current.kind == 1)
            {
                const BytecodeArrayType& array = program.arrayTypes[current.id];
                if (current.nextEdge++ == 0)
                {
                    edge = &array.element;
                }
            }
            else if (current.kind == 2)
            {
                const auto& container = program.containerTypes[current.id];
                if (isMapContainerKind(container.kind) && current.nextEdge == 0)
                {
                    edge = &container.key;
                }
                else if (current.nextEdge < 2)
                {
                    edge = &container.value;
                    current.nextEdge = 1;
                }
                ++current.nextEdge;
            }
            else
            {
                const auto& fields = program.structTypes[current.id].fields;
                if (current.nextEdge < fields.size())
                {
                    edge = &fields[current.nextEdge++];
                }
            }

            if (edge == nullptr)
            {
                state(current.kind, current.id) = 2;
                stack.pop_back();
                continue;
            }

            std::uint8_t edgeKind = 0;
            std::size_t edgeId = 0;
            switch (edge->type)
            {
            case ValueType::Struct:
                if ((edge->structType & kBytecodeImportedIdMask) != 0)
                {
                    continue;
                }
                edgeId = edge->structType;
                break;
            case ValueType::FixedArray:
            case ValueType::DynamicArray:
                edgeKind = 1;
                edgeId = edge->arrayType;
                break;
            case ValueType::Container:
                edgeKind = 2;
                edgeId = edge->containerType;
                break;
            default:
                continue;
            }

            const std::uint8_t edgeState = state(edgeKind, edgeId);
            if (edgeState == 1)
            {
                return std::unexpected("recursive by-value aggregate layout cycle is not allowed");
            }
            if (edgeState == 0)
            {
                push(edgeKind, edgeId);
            }
        }
        return {};
    };

    for (std::size_t id = 0; id < program.structTypes.size(); ++id)
    {
        if (auto result = visitFrom(0, id); !result)
        {
            return result;
        }
    }
    for (std::size_t id = 0; id < program.arrayTypes.size(); ++id)
    {
        if (auto result = visitFrom(1, id); !result)
        {
            return result;
        }
    }
    for (std::size_t id = 0; id < program.containerTypes.size(); ++id)
    {
        auto result = visitFrom(2, id);
        if (!result)
        {
            return result;
        }
    }
    return {};
}

LinkUseResult validatePublicLinkUses(const BytecodeProgram& program, const BytecodeLinkSection& imports)
{
    for (const BytecodePublicNominalType& nominal : program.publicNominalTypes)
    {
        const auto kind = nominal.kind == BytecodePublicNominalKind::Struct ? BytecodeLinkSymbolKind::Struct
                                                                            : BytecodeLinkSymbolKind::Enum;
        const std::size_t localCount =
            kind == BytecodeLinkSymbolKind::Struct ? program.structTypes.size() : program.enumTypes.size();
        if (auto result = validateLinkReference(nominal.typeId, localCount, kind, imports, "public nominal identity");
            !result)
        {
            return result;
        }
        if ((nominal.typeId & kBytecodeImportedIdMask) != 0)
        {
            const std::uint32_t importIndex = nominal.typeId & ~kBytecodeImportedIdMask;
            const BytecodeLinkSymbol& imported = imports.symbols[importIndex];
            if (std::string_view(nominal.provider) != imported.provider ||
                std::string_view(nominal.module) != imported.module || std::string_view(nominal.name) != imported.name)
            {
                return std::unexpected("public nominal identity does not match its import record");
            }
            if (kind == BytecodeLinkSymbolKind::Enum)
            {
                if (imported.interfaceBytes.size() < 8)
                {
                    return std::unexpected("public enum import interface is truncated");
                }
                LinkInterfaceReader interface(imported.interfaceBytes);
                static_cast<void>(interface.u32());
                const bool importedFlags = interface.u32() != 0;
                if (importedFlags != (nominal.kind == BytecodePublicNominalKind::FlagsEnum))
                {
                    return std::unexpected("public enum kind does not match its import interface");
                }
            }
            if (nominal.hasMemberNames)
            {
                // Link interfaces have already passed structural validation.
                LinkInterfaceReader interface(imported.interfaceBytes);
                if (kind == BytecodeLinkSymbolKind::Enum)
                {
                    static_cast<void>(interface.u32());
                    static_cast<void>(interface.u32());
                }
                const auto count = interface.u32();
                static_cast<void>(interface.u32());
                std::string_view names(nominal.memberNames);
                for (std::uint32_t member = 0; member < count; ++member)
                {
                    const auto name = interface.text();
                    if (names.size() <= name.size() || names.substr(0, name.size()) != name ||
                        names[name.size()] != '\0')
                    {
                        return std::unexpected("public member identity does not match its import interface");
                    }
                    names.remove_prefix(name.size() + 1);
                    if (kind == BytecodeLinkSymbolKind::Enum)
                    {
                        static_cast<void>(interface.u64());
                    }
                    else
                    {
                        static_cast<void>(interface.type());
                    }
                }
                if (!names.empty())
                {
                    return std::unexpected("public member identity has extra imported names");
                }
            }
        }
    }
    for (const BytecodePublicFunction& function : program.publicFunctions)
    {
        if (auto result = validateLocalReference(function.function, program.functions.size(), "public root function");
            !result)
        {
            return result;
        }
        if (auto result =
                validateLocalReference(function.ownerStruct, program.structTypes.size(), "public method owner");
            !result)
        {
            return result;
        }
        if (auto result = validateLinkTypeUses(function.returnType, program, imports, "public function return type");
            !result)
        {
            return result;
        }
        for (const BytecodePublicArgument& argument : function.arguments)
        {
            if (auto result = validateLinkTypeUses(argument.type, program, imports, "public function argument type");
                !result)
            {
                return result;
            }
        }
    }
    return {};
}

LinkUseResult validateLinkInterfaceType(const IrTypeMetadata& type,
                                        const BytecodeProgram& program,
                                        const BytecodeLinkSection& imports,
                                        std::string_view context,
                                        bool allowInvalid = false,
                                        bool allowVoid = false)
{
    if (!validLinkTypeShape(type, allowInvalid, allowVoid))
    {
        return std::unexpected(std::string(context) + " has an invalid LinkType shape");
    }
    return validateLinkTypeUses(type, program, imports, context);
}

LinkUseResult validateLinkSymbolInterfaceUses(const BytecodeLinkSymbol& symbol,
                                              const BytecodeProgram& program,
                                              const BytecodeLinkSection& imports,
                                              std::string_view sectionName)
{
    if (symbol.kind == BytecodeLinkSymbolKind::UnitDependency)
    {
        return {};
    }

    const std::string context = std::string(sectionName) + " symbol '" + std::string(symbol.name) + "'";
    LinkInterfaceReader reader(symbol.interfaceBytes);
    switch (symbol.kind)
    {
    case BytecodeLinkSymbolKind::Function:
    {
        const IrTypeMetadata returnType = reader.type();
        const IrTypeMetadata ownerType = reader.type();
        const std::uint32_t parameterCount = reader.u32();
        if (auto result =
                validateLinkInterfaceType(returnType, program, imports, context + " return type", false, true);
            !result)
        {
            return result;
        }
        if (symbol.method)
        {
            if (ownerType.type != ValueType::Struct)
            {
                return std::unexpected(context + " method owner is not a struct LinkType");
            }
            if (auto result = validateLinkInterfaceType(ownerType, program, imports, context + " method owner");
                !result)
            {
                return result;
            }
        }
        else if (ownerType.type != ValueType::Invalid || !validLinkTypeShape(ownerType, true, false))
        {
            return std::unexpected(context + " non-method owner is not the all-invalid LinkType");
        }

        for (std::uint32_t index = 0; index < parameterCount; ++index)
        {
            static_cast<void>(reader.text());
            if (auto result = validateLinkInterfaceType(
                    reader.type(), program, imports, context + " parameter " + std::to_string(index));
                !result)
            {
                return result;
            }
        }
        return {};
    }
    case BytecodeLinkSymbolKind::Global:
        return validateLinkInterfaceType(reader.type(), program, imports, context + " value type");
    case BytecodeLinkSymbolKind::Enum:
        return {};
    case BytecodeLinkSymbolKind::Struct:
    {
        const std::uint32_t fieldCount = reader.u32();
        static_cast<void>(reader.u32());
        for (std::uint32_t index = 0; index < fieldCount; ++index)
        {
            static_cast<void>(reader.text());
            if (auto result = validateLinkInterfaceType(
                    reader.type(), program, imports, context + " field " + std::to_string(index));
                !result)
            {
                return result;
            }
        }
        return {};
    }
    case BytecodeLinkSymbolKind::UnitDependency:
        return {};
    }
    return std::unexpected(context + " has an unknown symbol kind");
}

LinkUseResult validateLinkInterfaceUses(const BytecodeArtifact& artifact)
{
    const BytecodeLinkSection& imports = artifact.linkMetadata->imports;
    for (const BytecodeLinkSymbol& symbol : imports.symbols)
    {
        if (auto result = validateLinkSymbolInterfaceUses(symbol, artifact.program, imports, "import"); !result)
        {
            return result;
        }
    }
    for (const BytecodeLinkSymbol& symbol : artifact.linkMetadata->exports.symbols)
    {
        if (auto result = validateLinkSymbolInterfaceUses(symbol, artifact.program, imports, "export"); !result)
        {
            return result;
        }
    }
    return {};
}

LinkUseResult consumeLinkableMetadataVerificationResources(const BytecodeArtifact& artifact,
                                                           LinkableTypeVerificationBudget& budget)
{
    const BytecodeLinkMetadata& metadata = *artifact.linkMetadata;
    std::uint64_t structuralCount = 0;
    const auto addUnbounded = [&](std::uint64_t value)
    {
        return checkedAdd(structuralCount, value, std::numeric_limits<std::uint64_t>::max());
    };
    if (!addUnbounded(artifact.program.structTypes.size()) || !addUnbounded(artifact.program.arrayTypes.size()) ||
        !addUnbounded(artifact.program.containerTypes.size()) || !addUnbounded(artifact.program.referenceTypes.size()))
    {
        return std::unexpected(LinkUseError{BytecodeLinkErrorKind::ResourceLimitExceeded,
                                            "linkable metadata verification structural count overflows u64"});
    }

    const std::uint64_t depth = structuralCount >= 256U ? 257U : structuralCount + 1U;
    if (depth > std::numeric_limits<std::uint64_t>::max() / depth)
    {
        return std::unexpected(LinkUseError{BytecodeLinkErrorKind::ResourceLimitExceeded,
                                            "linkable metadata verification work size overflows u64"});
    }
    const std::uint64_t canonicalFactor = depth * depth;
    std::uint64_t metadataBytes = 1;
    std::uint64_t maximumSymbolBytes = 0;
    const auto accountSection = [&](const BytecodeLinkSection& section) -> bool
    {
        for (const BytecodeLinkSymbol& symbol : section.symbols)
        {
            std::uint64_t symbolBytes = 1;
            if (!checkedAdd(symbolBytes, symbol.interfaceBytes.size(), std::numeric_limits<std::uint64_t>::max()) ||
                !checkedAdd(symbolBytes, symbol.provider.size(), std::numeric_limits<std::uint64_t>::max()) ||
                !checkedAdd(symbolBytes, symbol.module.size(), std::numeric_limits<std::uint64_t>::max()) ||
                !checkedAdd(symbolBytes, symbol.name.size(), std::numeric_limits<std::uint64_t>::max()))
            {
                return false;
            }
            maximumSymbolBytes = std::max(maximumSymbolBytes, symbolBytes);
            if (symbolBytes > std::numeric_limits<std::uint64_t>::max() / canonicalFactor ||
                !checkedAdd(metadataBytes, symbolBytes * canonicalFactor, std::numeric_limits<std::uint64_t>::max()))
            {
                return false;
            }
        }
        return true;
    };
    if (!accountSection(metadata.imports) || !accountSection(metadata.exports))
    {
        return std::unexpected(LinkUseError{BytecodeLinkErrorKind::ResourceLimitExceeded,
                                            "linkable metadata verification work size overflows u64"});
    }
    if (auto work = consumeLinkableTypeWork(budget, metadataBytes); !work)
    {
        return work;
    }

    std::uint64_t scratchBytes = 0;
    if (!checkedMultiplyAdd(scratchBytes, artifact.program.enumTypes.size(), sizeof(const BytecodeLinkSymbol*)) ||
        !checkedMultiplyAdd(scratchBytes, artifact.program.structTypes.size(), sizeof(const BytecodeLinkSymbol*)) ||
        !checkedMultiplyAdd(scratchBytes, depth, sizeof(StructuralTypeVisit)) ||
        (maximumSymbolBytes != 0 && (!checkedMultiplyAdd(scratchBytes, maximumSymbolBytes, canonicalFactor) ||
                                     !checkedMultiplyAdd(scratchBytes, maximumSymbolBytes, canonicalFactor))))
    {
        return std::unexpected(LinkUseError{BytecodeLinkErrorKind::ResourceLimitExceeded,
                                            "linkable metadata verification scratch-memory size overflows u64"});
    }
    if (!budget.permitsScratch(scratchBytes))
    {
        return std::unexpected(
            LinkUseError{BytecodeLinkErrorKind::ResourceLimitExceeded,
                         "linkable metadata verification scratch memory exceeds the configured limit"});
    }
    return {};
}

LinkUseResult validateLinkableFieldPath(const BytecodeProgram& program,
                                        const BytecodeLinkSection& imports,
                                        const BytecodeInstruction& instruction,
                                        LinkableTypeVerificationBudget& budget)
{
    const auto mismatch = []() -> LinkUseResult
    {
        return std::unexpected("field path operands do not match their exact scalar read contract");
    };
    if (instruction.first >= program.registerTypes.size() || instruction.result >= program.registerTypes.size() ||
        program.registerTypes[instruction.first] != ValueType::Reference || instruction.argumentCount == 0 ||
        static_cast<std::uint64_t>(instruction.argumentOffset) + instruction.argumentCount >
            program.fieldPathSteps.size() ||
        instruction.second != kInvalidIrRegister || instruction.third != kInvalidIrRegister ||
        instruction.immediate != 0 || instruction.unsignedImmediate != 0 ||
        std::bit_cast<std::uint64_t>(instruction.floatImmediate) != 0 ||
        instruction.stringConstant != kInvalidIrStringId || instruction.enumType != kInvalidIrEnumId ||
        instruction.structType != kInvalidIrStructId || instruction.arrayType != kInvalidIrArrayId ||
        instruction.containerType != kInvalidIrContainerId || instruction.referenceType != kInvalidIrReferenceId ||
        instruction.fieldIndex != 0 || instruction.target != kInvalidBytecodeOffset ||
        instruction.callee != kInvalidIrFunctionId || instruction.global != kInvalidIrGlobalId ||
        instruction.operation != kInvalidIrOperationId)
    {
        return mismatch();
    }
    const auto referenceId = program.registerReferenceTypes[instruction.first];
    if (referenceId >= program.referenceTypes.size())
    {
        return mismatch();
    }
    if (auto work = consumeLinkableTypeWork(budget, instruction.argumentCount); !work)
    {
        return work;
    }
    auto selected = program.referenceTypes[referenceId].target;
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto field = program.fieldPathSteps[instruction.argumentOffset + index].fieldIndex;
        if (selected.type != ValueType::Struct || selected.structType == kInvalidIrStructId)
        {
            return mismatch();
        }
        if ((selected.structType & kBytecodeImportedIdMask) == 0)
        {
            if (selected.structType >= program.structTypes.size() ||
                field >= program.structTypes[selected.structType].fields.size())
            {
                return mismatch();
            }
            selected = program.structTypes[selected.structType].fields[field];
        }
        else
        {
            const std::uint32_t imported = selected.structType & ~kBytecodeImportedIdMask;
            if (imported >= imports.symbols.size() || imports.symbols[imported].kind != BytecodeLinkSymbolKind::Struct)
            {
                return mismatch();
            }
            // Encoding preflight has validated every interface record. Imported
            // nominal fields remain available before providers are resolved.
            LinkInterfaceReader reader(imports.symbols[imported].interfaceBytes);
            const auto count = reader.u32();
            static_cast<void>(reader.u32());
            if (field >= count)
            {
                return mismatch();
            }
            if (auto work = consumeLinkableTypeWork(budget, static_cast<std::uint64_t>(field) + 1); !work)
            {
                return work;
            }
            for (std::uint32_t member = 0; member <= field; ++member)
            {
                static_cast<void>(reader.text());
                selected = reader.type();
            }
        }
    }
    const auto result = instruction.result;
    if ((selected.type != ValueType::Bool && selected.type != ValueType::Char && !isIntegerType(selected.type) &&
         !isFloatingType(selected.type)) ||
        selected.type != program.registerTypes[result] || selected.enumType != program.registerEnumTypes[result] ||
        selected.structType != program.registerStructTypes[result] ||
        selected.arrayType != program.registerArrayTypes[result] ||
        selected.containerType != program.registerContainerTypes[result] ||
        selected.referenceType != program.registerReferenceTypes[result])
    {
        return mismatch();
    }
    return {};
}

LinkUseResult validateLinkableProgramIds(const BytecodeProgram& program,
                                         const BytecodeLinkSection& imports,
                                         LinkableTypeVerificationBudget& budget)
{
    const std::size_t registerCount = program.registerTypes.size();
    if (program.registerEnumTypes.size() != registerCount || program.registerStructTypes.size() != registerCount ||
        program.registerArrayTypes.size() != registerCount || program.registerContainerTypes.size() != registerCount ||
        program.registerReferenceTypes.size() != registerCount)
    {
        return std::unexpected("register metadata array lengths do not match");
    }
    const std::size_t globalCount = program.globalTypes.size();
    if (program.globalEnumTypes.size() != globalCount || program.globalStructTypes.size() != globalCount ||
        program.globalArrayTypes.size() != globalCount || program.globalContainerTypes.size() != globalCount ||
        program.globalReferenceTypes.size() != globalCount)
    {
        return std::unexpected("global metadata array lengths do not match");
    }

    for (std::size_t id = 0; id < program.enumTypes.size(); ++id)
    {
        if (auto result = verifyLinkableEnumDefinition(program.enumTypes[id], id, budget); !result)
        {
            return result;
        }
    }
    if (auto work = consumeLinkableTypeWork(budget, registerCount); !work)
    {
        return work;
    }
    for (std::size_t index = 0; index < registerCount; ++index)
    {
        if (auto result = validateLinkableTypeMetadata(
                IrTypeMetadata{
                    .type = program.registerTypes[index],
                    .enumType = program.registerEnumTypes[index],
                    .structType = program.registerStructTypes[index],
                    .arrayType = program.registerArrayTypes[index],
                    .containerType = program.registerContainerTypes[index],
                    .referenceType = program.registerReferenceTypes[index],
                },
                program,
                imports,
                "register type",
                false,
                false,
                true);
            !result)
        {
            return result;
        }
    }
    if (auto work = consumeLinkableTypeWork(budget, globalCount); !work)
    {
        return work;
    }
    for (std::size_t index = 0; index < globalCount; ++index)
    {
        if (auto result = validateLinkableTypeMetadata(
                IrTypeMetadata{
                    .type = program.globalTypes[index],
                    .enumType = program.globalEnumTypes[index],
                    .structType = program.globalStructTypes[index],
                    .arrayType = program.globalArrayTypes[index],
                    .containerType = program.globalContainerTypes[index],
                    .referenceType = program.globalReferenceTypes[index],
                },
                program,
                imports,
                "global type");
            !result)
        {
            return result;
        }
        if (program.globalTypes[index] == ValueType::Reference)
        {
            return std::unexpected("global type may not store a reference");
        }
    }
    for (std::size_t id = 0; id < program.structTypes.size(); ++id)
    {
        const auto& fields = program.structTypes[id].fields;
        const auto hostObject = program.structTypes[id].hostObject;
        if (!interop::validHostObjectType(hostObject) ||
            (hostObject.kind != interop::HostObjectKind::None && !fields.empty()))
        {
            return std::unexpected("invalid opaque host object type contract");
        }
        if (!detail::libraryStructSchemaMatches(
                program.structTypes[id].libraryKind,
                hostObject,
                fields.size(),
                [&](std::size_t index)
                {
                    return fields[index];
                },
                [&](IrArrayId array) -> const BytecodeArrayType*
                {
                    return array < program.arrayTypes.size() ? &program.arrayTypes[array] : nullptr;
                },
                [&](IrEnumId enumeration)
                {
                    return enumeration < program.enumTypes.size() ? program.enumTypes[enumeration].libraryKind
                                                                  : runtime::LibraryEnumKind::None;
                },
                [&](IrStructId structure)
                {
                    return structure < program.structTypes.size() ? program.structTypes[structure].libraryKind
                                                                  : runtime::LibraryStructKind::None;
                }))
        {
            return std::unexpected("invalid library struct metadata");
        }
        if (auto work = consumeLinkableTypeWork(budget, static_cast<std::uint64_t>(fields.size()) + 1U); !work)
        {
            return work;
        }
        for (std::size_t index = 0; index < fields.size(); ++index)
        {
            const std::string context = "struct type " + std::to_string(id) + " field " + std::to_string(index);
            if (auto result = validateLinkableTypeMetadata(fields[index], program, imports, context); !result)
            {
                return result;
            }
            if (fields[index].type == ValueType::Reference || isStringViewType(fields[index].type) ||
                fields[index].type == ValueType::ContainerCursor)
            {
                return std::unexpected(context + " may not store a reference, string view, or private cursor");
            }
        }
    }
    for (std::size_t id = 0; id < program.arrayTypes.size(); ++id)
    {
        if (auto work = consumeLinkableTypeWork(budget, 1); !work)
        {
            return work;
        }
        const BytecodeArrayType& type = program.arrayTypes[id];
        if (auto result = validateLinkableTypeMetadata(
                type.element, program, imports, "array type " + std::to_string(id) + " element");
            !result)
        {
            return result;
        }
        if (type.element.type == ValueType::Reference)
        {
            return std::unexpected("array type " + std::to_string(id) + " may not store reference elements");
        }
        if (type.dynamic && type.length != 0)
        {
            return std::unexpected("dynamic array type " + std::to_string(id) + " has a nonzero fixed length");
        }
    }
    for (std::size_t id = 0; id < program.containerTypes.size(); ++id)
    {
        if (auto work = consumeLinkableTypeWork(budget, 1); !work)
        {
            return work;
        }
        const BytecodeContainerType& type = program.containerTypes[id];
        if (!isValidContainerKind(type.kind))
        {
            return std::unexpected("container type " + std::to_string(id) + " has an invalid kind");
        }
        if (isMapContainerKind(type.kind))
        {
            if (auto result = validateLinkableTypeMetadata(
                    type.key, program, imports, "container type " + std::to_string(id) + " key");
                !result)
            {
                return result;
            }
        }
        else if (type.key != IrTypeMetadata{})
        {
            return std::unexpected("container type " + std::to_string(id) + " must have absent key metadata");
        }
        if (auto result = validateLinkableTypeMetadata(
                type.value, program, imports, "container type " + std::to_string(id) + " value");
            !result)
        {
            return result;
        }
        if (isMapContainerKind(type.kind) || isSetContainerKind(type.kind))
        {
            const IrTypeMetadata& key = isMapContainerKind(type.kind) ? type.key : type.value;
            if (!isIntegerType(key.type) && key.type != ValueType::Char && key.type != ValueType::String)
            {
                return std::unexpected("container type " + std::to_string(id) + " has a forbidden key type");
            }
        }
        if (type.value.type == ValueType::Reference || isStringViewType(type.value.type) ||
            type.value.type == ValueType::DynamicArray || type.value.type == ValueType::Container)
        {
            return std::unexpected("container type " + std::to_string(id) + " has a forbidden direct value type");
        }
    }
    for (std::size_t id = 0; id < program.referenceTypes.size(); ++id)
    {
        if (auto work = consumeLinkableTypeWork(budget, 1); !work)
        {
            return work;
        }
        const BytecodeReferenceType& type = program.referenceTypes[id];
        if (auto result = validateLinkableTypeMetadata(
                type.target, program, imports, "reference type " + std::to_string(id) + " target");
            !result)
        {
            return result;
        }
        if (type.target.type == ValueType::Reference)
        {
            return std::unexpected("reference type " + std::to_string(id) + " may not target another reference");
        }
    }
    if (auto layouts = verifyLinkableFiniteValueLayouts(program, budget); !layouts)
    {
        return layouts;
    }
    if (auto work = consumeLinkableTypeWork(budget, program.callArguments.size()); !work)
    {
        return work;
    }
    if (auto work = consumeLinkableTypeWork(budget, program.fieldPathSteps.size()); !work)
    {
        return work;
    }
    for (const auto& step : program.fieldPathSteps)
    {
        if (step.beginOffset > step.endOffset ||
            (step.sourceId == kInvalidSourceId && (step.beginOffset != 0 || step.endOffset != 0)))
        {
            return std::unexpected("field path source range is not canonical");
        }
    }
    if (program.hostBindings.size() > 65'536)
    {
        return std::unexpected("host import table exceeds its count limit");
    }
    for (const auto& binding : program.hostBindings)
    {
        if (binding.parameters.size() > 1024)
        {
            return std::unexpected("host import parameter count exceeds its limit");
        }
        if (auto work = consumeLinkableTypeWork(budget, binding.parameters.size() + 1); !work)
        {
            return work;
        }
        if (binding.result.type == ValueType::Reference)
        {
            return std::unexpected("host import may not return a reference");
        }
        if (auto result = validateLinkableTypeMetadata(binding.result, program, imports, "host result", false, true);
            !result)
        {
            return result;
        }
        for (const auto& parameter : binding.parameters)
        {
            if (auto result = validateLinkableTypeMetadata(parameter, program, imports, "host parameter"); !result)
            {
                return result;
            }
        }
    }
    for (const IrRegister reg : program.callArguments)
    {
        if (auto result = validateLocalReference(reg, registerCount, "call argument register"); !result)
        {
            return result;
        }
    }
    if (program.entryFunction != kInvalidIrFunctionId)
    {
        return std::unexpected("linkable library declares an entry function");
    }
    if (auto result =
            validateLocalReference(program.initializerFunction, program.functions.size(), "initializer function");
        !result)
    {
        return result;
    }
    if (program.initializerFunction != kInvalidIrFunctionId)
    {
        const BytecodeFunction& initializer = program.functions[program.initializerFunction];
        const IrTypeMetadata returnType{
            .type = initializer.returnType,
            .enumType = initializer.returnEnumType,
            .structType = initializer.returnStructType,
            .arrayType = initializer.returnArrayType,
            .containerType = initializer.returnContainerType,
        };
        if (initializer.returnType != ValueType::Void || !validLinkTypeShape(returnType, false, true) ||
            !initializer.parameterRegisters.empty())
        {
            return std::unexpected("linkable library initializer must be a parameterless void function");
        }
    }

    for (const BytecodeFunction& function : program.functions)
    {
        std::uint64_t functionWork = 1;
        if (!checkedAdd(functionWork, function.parameterRegisters.size(), std::numeric_limits<std::uint64_t>::max()) ||
            !checkedAdd(functionWork, function.instructions.size(), std::numeric_limits<std::uint64_t>::max()))
        {
            return std::unexpected("linkable bytecode verification work size overflows u64");
        }
        if (auto work = consumeLinkableTypeWork(budget, functionWork); !work)
        {
            return work;
        }
        if (function.firstRegister == kInvalidIrRegister || function.firstRegister > registerCount ||
            function.registerCount > registerCount - function.firstRegister)
        {
            return std::unexpected("function register slice is outside the local register table");
        }
        if (auto result = validateLinkableTypeMetadata(
                IrTypeMetadata{
                    .type = function.returnType,
                    .enumType = function.returnEnumType,
                    .structType = function.returnStructType,
                    .arrayType = function.returnArrayType,
                    .containerType = function.returnContainerType,
                },
                program,
                imports,
                "function return type",
                false,
                true);
            !result)
        {
            return result;
        }
        if (function.parameterRegisters.size() > 1)
        {
            if (!budget.permitsScratch(function.parameterRegisters.size(), sizeof(IrRegister)))
            {
                return std::unexpected(LinkUseError{
                    BytecodeLinkErrorKind::ResourceLimitExceeded,
                    "linkable function parameter verification scratch memory exceeds the configured limit"});
            }
            std::uint64_t sortWork = 0;
            for (std::uint64_t width = function.parameterRegisters.size(); width > 1; width = (width + 1U) / 2U)
            {
                if (!checkedAdd(
                        sortWork, function.parameterRegisters.size(), std::numeric_limits<std::uint64_t>::max()))
                {
                    return std::unexpected(
                        LinkUseError{BytecodeLinkErrorKind::ResourceLimitExceeded,
                                     "linkable function parameter verification work size overflows u64"});
                }
            }
            if (auto work = consumeLinkableTypeWork(budget, sortWork); !work)
            {
                return work;
            }
            auto orderedParameters = function.parameterRegisters;
            std::sort(orderedParameters.begin(), orderedParameters.end());
            if (std::adjacent_find(orderedParameters.begin(), orderedParameters.end()) != orderedParameters.end())
            {
                return std::unexpected("function parameter register list contains a duplicate");
            }
        }
        for (const IrRegister parameter : function.parameterRegisters)
        {
            if (auto result = validateLocalReference(parameter, registerCount, "function parameter register"); !result)
            {
                return result;
            }
            if (parameter < function.firstRegister ||
                static_cast<std::uint64_t>(parameter - function.firstRegister) >= function.registerCount)
            {
                return std::unexpected("function parameter register is outside its function register slice");
            }
            if (program.registerTypes[parameter] == ValueType::ContainerCursor)
            {
                return std::unexpected("private container cursor cannot be a function parameter");
            }
        }
        if (function.concurrency)
        {
            const auto& metadata = *function.concurrency;
            if (auto work = consumeLinkableTypeWork(budget,
                                                    static_cast<std::uint64_t>(metadata.callees.size()) +
                                                        metadata.arguments.size() + metadata.liveRegisters.size() +
                                                        metadata.cleanup.size() + metadata.suspensions.size());
                !work)
            {
                return work;
            }
            for (const auto callee : metadata.callees)
            {
                if (callee == kInvalidIrFunctionId)
                {
                    return std::unexpected("operation metadata has an invalid callee");
                }
                if (auto valid = validateLinkReference(callee,
                                                       program.functions.size(),
                                                       BytecodeLinkSymbolKind::Function,
                                                       imports,
                                                       "operation callee");
                    !valid)
                {
                    return valid;
                }
            }
            for (const auto reg : metadata.liveRegisters)
            {
                if (reg < function.firstRegister ||
                    static_cast<std::uint64_t>(reg) >=
                        static_cast<std::uint64_t>(function.firstRegister) + function.registerCount)
                {
                    return std::unexpected("suspension register is outside its owning function");
                }
            }
            for (const auto operation : metadata.arguments)
            {
                if (operation >= metadata.callees.size())
                {
                    return std::unexpected("aggregate metadata operation is outside its owning function");
                }
            }
            for (const auto operation : metadata.cleanup)
            {
                if (operation >= metadata.callees.size())
                {
                    return std::unexpected("cleanup metadata operation is outside its owning function");
                }
            }
            for (const auto& point : metadata.suspensions)
            {
                if (point.instruction >= function.instructions.size() || point.resume >= function.instructions.size() ||
                    static_cast<std::uint64_t>(point.liveOffset) + point.liveCount > metadata.liveRegisters.size() ||
                    static_cast<std::uint64_t>(point.cleanupOffset) + point.cleanupCount > metadata.cleanup.size())
                {
                    return std::unexpected("suspension metadata slice is outside its owning function");
                }
            }
        }
        for (const BytecodeInstruction& instruction : function.instructions)
        {
            if (!validReferenceRole(instruction.opcode, instruction.referenceRole))
            {
                return std::unexpected("invalid linkable reference role");
            }
            for (const IrRegister reg : {instruction.result, instruction.first, instruction.second, instruction.third})
            {
                if (auto result = validateLocalReference(reg, registerCount, "instruction register"); !result)
                {
                    return result;
                }
            }
            if (auto result = validateLocalReference(
                    instruction.stringConstant, program.stringConstants.size(), "instruction string constant");
                !result)
            {
                return result;
            }
            if (auto result = validateLinkReference(instruction.enumType,
                                                    program.enumTypes.size(),
                                                    BytecodeLinkSymbolKind::Enum,
                                                    imports,
                                                    "instruction enum type");
                !result)
            {
                return result;
            }
            if (auto result = validateLinkReference(instruction.structType,
                                                    program.structTypes.size(),
                                                    BytecodeLinkSymbolKind::Struct,
                                                    imports,
                                                    "instruction struct type");
                !result)
            {
                return result;
            }
            if (auto result =
                    validateLocalReference(instruction.arrayType, program.arrayTypes.size(), "instruction array type");
                !result)
            {
                return result;
            }
            if (auto result = validateLocalReference(
                    instruction.containerType, program.containerTypes.size(), "instruction map type");
                !result)
            {
                return result;
            }
            if (auto result = validateLocalReference(
                    instruction.referenceType, program.referenceTypes.size(), "instruction reference type");
                !result)
            {
                return result;
            }
            if (instruction.opcode == BytecodeOpcode::HostCall &&
                (instruction.callee >= program.hostBindings.size() ||
                 instruction.argumentCount != program.hostBindings[instruction.callee].parameters.size()))
            {
                return std::unexpected("host call binding index or arity is invalid");
            }
            if (auto result =
                    instruction.opcode == BytecodeOpcode::NativeCall
                        ? validateLocalReference(instruction.callee, program.nativeBindings.size(), "native binding")
                    : instruction.opcode == BytecodeOpcode::HostCall
                        ? validateLocalReference(instruction.callee, program.hostBindings.size(), "host binding")
                        : validateLinkReference(instruction.callee,
                                                program.functions.size(),
                                                BytecodeLinkSymbolKind::Function,
                                                imports,
                                                "instruction callee");
                !result)
            {
                return result;
            }
            switch (instruction.opcode)
            {
            case BytecodeOpcode::Call:
            case BytecodeOpcode::CreateOperation:
            case BytecodeOpcode::SpawnOperation:
            case BytecodeOpcode::GeneratorCreate:
            {
                if (instruction.callee == kInvalidIrFunctionId)
                {
                    return std::unexpected("linkable call has an invalid callee");
                }
                const auto calleeKind =
                    (instruction.callee & kBytecodeImportedIdMask)
                        ? imports.symbols[instruction.callee & ~kBytecodeImportedIdMask].executionKind
                    : program.functions[instruction.callee].concurrency
                        ? program.functions[instruction.callee].concurrency->kind
                        : FunctionKind::Ordinary;
                if ((instruction.opcode == BytecodeOpcode::Call && calleeKind != FunctionKind::Ordinary) ||
                    (instruction.opcode == BytecodeOpcode::CreateOperation && calleeKind != FunctionKind::Async) ||
                    (instruction.opcode == BytecodeOpcode::SpawnOperation && calleeKind == FunctionKind::Generator) ||
                    (instruction.opcode == BytecodeOpcode::GeneratorCreate && calleeKind != FunctionKind::Generator))
                {
                    return std::unexpected("linkable call disagrees with its target execution kind");
                }
                if (instruction.opcode != BytecodeOpcode::Call &&
                    (!function.concurrency || instruction.operation >= function.concurrency->callees.size() ||
                     function.concurrency->callees[instruction.operation] != instruction.callee))
                {
                    return std::unexpected("linkable operation callee disagrees with its owning metadata");
                }
                break;
            }
            default:
                break;
            }
            if (auto result = validateLinkReference(instruction.global,
                                                    program.globalTypes.size(),
                                                    BytecodeLinkSymbolKind::Global,
                                                    imports,
                                                    "instruction global");
                !result)
            {
                return result;
            }
            if (usesArgumentSlice(instruction.opcode) &&
                static_cast<std::uint64_t>(instruction.argumentOffset) + instruction.argumentCount >
                    program.callArguments.size())
            {
                return std::unexpected("instruction argument slice is outside the local table");
            }
            if (instruction.opcode == BytecodeOpcode::LoadReferenceFieldPath)
            {
                if (auto path = validateLinkableFieldPath(program, imports, instruction, budget); !path)
                {
                    return path;
                }
            }
        }
    }
    return {};
}

void advanceOffsets(BytecodeLinkOffsets& offsets, const BytecodeProgram& program) noexcept
{
    offsets.registerBase += asU32(program.registerTypes.size());
    offsets.callArgumentBase += asU32(program.callArguments.size());
    offsets.fieldPathStepBase += asU32(program.fieldPathSteps.size());
    offsets.functionBase += asU32(program.functions.size());
    offsets.globalBase += asU32(program.globalTypes.size());
    offsets.stringBase += asU32(program.stringConstants.size());
    offsets.enumBase += asU32(program.enumTypes.size());
    offsets.structBase += asU32(program.structTypes.size());
    offsets.arrayBase += asU32(program.arrayTypes.size());
    offsets.mapBase += asU32(program.containerTypes.size());
    offsets.referenceBase += asU32(program.referenceTypes.size());
    offsets.nativeBindingBase += asU32(program.nativeBindings.size());
    offsets.hostBindingBase += asU32(program.hostBindings.size());
}

std::uint32_t finalExportTarget(const BytecodeLinkSymbol& symbol, const BytecodeLinkOffsets& offsets) noexcept
{
    switch (symbol.kind)
    {
    case BytecodeLinkSymbolKind::Function:
        return offsets.functionBase + symbol.targetId;
    case BytecodeLinkSymbolKind::Global:
        return offsets.globalBase + symbol.targetId;
    case BytecodeLinkSymbolKind::Enum:
        return offsets.enumBase + symbol.targetId;
    case BytecodeLinkSymbolKind::Struct:
        return offsets.structBase + symbol.targetId;
    case BytecodeLinkSymbolKind::UnitDependency:
        return std::numeric_limits<std::uint32_t>::max();
    }
    return std::numeric_limits<std::uint32_t>::max();
}

struct VerifiedBytecodeLinkRoot
{
    BytecodeArtifact artifact;
    IrFunctionId entryFunction = kInvalidIrFunctionId;
    IrFunctionId initializerFunction = kInvalidIrFunctionId;
};

std::expected<VerifiedBytecodeLinkRoot, BytecodeLinkError> prepareBytecodeLinkRoot(BytecodeLinkRoot root,
                                                                                   const BytecodeFileLimits& limits)
{
    if (std::string_view(root.imports.unitName) != root.name)
    {
        return std::unexpected(
            makeError(kNoUnit, root.name, "executable root name does not match its Imports unit name"));
    }
    if (root.program.entryFunction != kInvalidIrFunctionId || root.program.initializerFunction != kInvalidIrFunctionId)
    {
        return std::unexpected(makeError(
            kNoUnit, root.name, "unresolved executable root program must not expose entry or initializer functions"));
    }
    if (root.entryFunction == kInvalidIrFunctionId || root.entryFunction >= root.program.functions.size())
    {
        return std::unexpected(makeError(kNoUnit, root.name, "executable root has no valid entry function"));
    }
    if (root.initializerFunction != kInvalidIrFunctionId && root.initializerFunction >= root.program.functions.size())
    {
        return std::unexpected(makeError(kNoUnit, root.name, "executable root has an invalid initializer function"));
    }

    const IrFunctionId entryFunction = root.entryFunction;
    const IrFunctionId initializerFunction = root.initializerFunction;
    auto publicNominalTypes = std::move(root.program.publicNominalTypes);
    auto publicFunctions = std::move(root.program.publicFunctions);
    root.program.initializerFunction = initializerFunction;
    BytecodeLinkMetadata metadata;
    metadata.imports = std::move(root.imports);
    metadata.exports.unitName = root.name;
    BytecodeArtifact artifact{
        .kind = BytecodeArtifactKind::Library,
        .program = std::move(root.program),
        .linkMetadata = std::move(metadata),
    };
    if (auto verified = verifyLinkableArtifact(artifact, limits, true); !verified)
    {
        return std::unexpected(makeError(kNoUnit,
                                         root.name,
                                         "executable root import verification failed: " + verified.error().message,
                                         verified.error().range,
                                         verified.error().kind));
    }
    artifact.program.publicNominalTypes = std::move(publicNominalTypes);
    artifact.program.publicFunctions = std::move(publicFunctions);
    if (auto verified = verifyBytecodePublicMetadata(artifact.program, true); !verified)
    {
        return std::unexpected(
            makeError(kNoUnit, root.name, "executable root public metadata verification failed: " + verified.error()));
    }
    if (auto uses = validatePublicLinkUses(artifact.program, artifact.linkMetadata->imports); !uses)
    {
        return std::unexpected(makeError(
            kNoUnit, root.name, "executable root public metadata ID verification failed: " + uses.error().message));
    }
    artifact.program.initializerFunction = kInvalidIrFunctionId;
    return VerifiedBytecodeLinkRoot{
        .artifact = std::move(artifact),
        .entryFunction = entryFunction,
        .initializerFunction = initializerFunction,
    };
}

std::expected<std::vector<BytecodeResolvedImport>, BytecodeLinkError> resolveBytecodeRootImports(
    std::span<const BytecodeArtifact> libraries, const BytecodeArtifact& root, const BytecodeFileLimits& limits)
{
    const auto& rootName = root.linkMetadata->imports.unitName;
    std::map<std::string_view, std::size_t> providers;
    std::vector<CanonicalUnitContext> canonicalContexts;
    canonicalContexts.reserve(libraries.size());
    for (std::size_t unitIndex = 0; unitIndex < libraries.size(); ++unitIndex)
    {
        const BytecodeArtifact& artifact = libraries[unitIndex];
        const auto& unitName = artifact.linkMetadata->imports.unitName;
        if (!providers.emplace(unitName, unitIndex).second)
        {
            return std::unexpected(makeError(unitIndex, unitName, "duplicate link unit provider name"));
        }
        auto context = makeCanonicalUnitContext(artifact);
        if (!context)
        {
            return std::unexpected(makeError(unitIndex, unitName, "invalid nominal link identity: " + context.error()));
        }
        canonicalContexts.push_back(std::move(*context));
    }

    std::map<PublicSymbolKey, ExportLocation> exports;
    for (std::size_t unitIndex = 0; unitIndex < libraries.size(); ++unitIndex)
    {
        const BytecodeArtifact& artifact = libraries[unitIndex];
        const BytecodeLinkSection& section = artifact.linkMetadata->exports;
        for (std::size_t exportIndex = 0; exportIndex < section.symbols.size(); ++exportIndex)
        {
            const BytecodeLinkSymbol& symbol = section.symbols[exportIndex];
            if (!exportTargetInRange(artifact.program, symbol))
            {
                return std::unexpected(
                    makeError(unitIndex, section.unitName, "export target is outside its kind-specific local table"));
            }
            auto canonical = canonicalizeLinkSymbol(canonicalContexts[unitIndex], symbol, limits);
            if (!canonical)
            {
                return std::unexpected(
                    makeError(unitIndex, section.unitName, "invalid canonical export interface: " + canonical.error()));
            }
            const auto [existing, inserted] =
                exports.emplace(publicSymbolKey(symbol, std::move(canonical->overloadKey)),
                                ExportLocation{
                                    .unitIndex = unitIndex,
                                    .exportIndex = exportIndex,
                                    .canonicalInterface = std::move(canonical->interfaceBytes),
                                });
            static_cast<void>(existing);
            if (!inserted)
            {
                return std::unexpected(makeError(unitIndex, section.unitName, "duplicate public export identity"));
            }
        }
    }

    auto rootContext = makeCanonicalUnitContext(root);
    if (!rootContext)
    {
        return std::unexpected(
            makeError(libraries.size(), rootName, "invalid executable root nominal identity: " + rootContext.error()));
    }

    std::vector<BytecodeResolvedImport> result;
    const BytecodeLinkSection& imports = root.linkMetadata->imports;
    result.reserve(imports.symbols.size());
    for (std::size_t importIndex = 0; importIndex < imports.symbols.size(); ++importIndex)
    {
        const BytecodeLinkSymbol& symbol = imports.symbols[importIndex];
        const auto provider = providers.find(symbol.provider);
        if (provider == providers.end())
        {
            return std::unexpected(makeError(
                libraries.size(), rootName, "missing link unit provider '" + std::string(symbol.provider) + "'"));
        }
        if (symbol.kind == BytecodeLinkSymbolKind::UnitDependency)
        {
            result.push_back(BytecodeResolvedImport{
                .consumerUnitIndex = libraries.size(),
                .importIndex = importIndex,
                .providerUnitIndex = provider->second,
                .exportIndex = kInvalidBytecodeLinkRecord,
            });
            continue;
        }

        auto canonical = canonicalizeLinkSymbol(*rootContext, symbol, limits);
        if (!canonical)
        {
            return std::unexpected(
                makeError(libraries.size(),
                          rootName,
                          "invalid canonical executable root import interface: " + canonical.error()));
        }
        const auto exported = exports.find(publicSymbolKey(symbol, std::move(canonical->overloadKey)));
        if (exported == exports.end())
        {
            return std::unexpected(
                makeError(libraries.size(), rootName, "missing exported symbol for an executable root import"));
        }
        if (exported->second.canonicalInterface != canonical->interfaceBytes)
        {
            return std::unexpected(
                makeError(libraries.size(), rootName, "executable root import and export interfaces are incompatible"));
        }
        result.push_back(BytecodeResolvedImport{
            .consumerUnitIndex = libraries.size(),
            .importIndex = importIndex,
            .providerUnitIndex = exported->second.unitIndex,
            .exportIndex = exported->second.exportIndex,
        });
    }
    return result;
}

std::expected<void, BytecodeLinkError>
verifyLinkableArtifact(const BytecodeArtifact& artifact, BytecodeFileLimits limits, bool buildRoot)
{
    try
    {
        if (artifact.kind != BytecodeArtifactKind::Library || !artifact.linkMetadata)
        {
            return std::unexpected(makeError(kNoUnit, {}, "artifact is not a format-1.1 linkable library"));
        }
        const auto& unitName = artifact.linkMetadata->imports.unitName;
        if (!buildRoot && !artifact.program.hostBindings.empty())
        {
            return std::unexpected(
                makeError(kNoUnit, unitName, "typed host imports belong to the executable build root"));
        }
        LinkableTypeVerificationBudget budget(limits.verifierLimits);
        if (auto work = consumeLinkableTypeWork(budget, 1); !work)
        {
            return std::unexpected(makeError(kNoUnit,
                                             unitName,
                                             "linkable bytecode verification failed: " + work.error().message,
                                             {},
                                             work.error().kind));
        }
        if (auto encoding = validateBytecodeArtifactEncoding(artifact, limits); !encoding)
        {
            return std::unexpected(makeError(kNoUnit,
                                             unitName,
                                             "linkable library metadata is invalid: " + encoding.error().message,
                                             {},
                                             linkErrorKind(encoding.error().kind)));
        }
        if (auto work =
                consumeLinkableTypeWork(budget, interop::nativeBindingConsistencyWork(artifact.program.nativeBindings));
            !work)
        {
            return std::unexpected(makeError(kNoUnit, unitName, work.error().message, {}, work.error().kind));
        }
        if (!budget.permitsScratch(artifact.program.nativeBindings.size() * 2 * sizeof(std::uint32_t)))
        {
            return std::unexpected(makeError(
                kNoUnit, unitName, "Native closure scratch limit", {}, BytecodeLinkErrorKind::ResourceLimitExceeded));
        }
        if (const auto valid = interop::validateNativeBindingConsistency(artifact.program.nativeBindings,
                                                                         limits.verifierLimits.memoryResource);
            !valid)
        {
            interop::detail::propagateNativeBindingFailure(valid.error().kind);
            return std::unexpected(
                makeError(kNoUnit, unitName, "conflicting Native targets or declarations in library"));
        }
        if (auto uses = validateLinkableProgramIds(artifact.program, artifact.linkMetadata->imports, budget); !uses)
        {
            return std::unexpected(makeError(kNoUnit,
                                             unitName,
                                             "linkable bytecode id verification failed: " + uses.error().message,
                                             {},
                                             uses.error().kind));
        }
        if (auto resources = consumeLinkableMetadataVerificationResources(artifact, budget); !resources)
        {
            return std::unexpected(makeError(kNoUnit,
                                             unitName,
                                             "linkable metadata verification failed: " + resources.error().message,
                                             {},
                                             resources.error().kind));
        }
        if (auto interfaces = validateLinkInterfaceUses(artifact); !interfaces)
        {
            return std::unexpected(makeError(kNoUnit,
                                             unitName,
                                             "link interface verification failed: " + interfaces.error().message,
                                             {},
                                             interfaces.error().kind));
        }
        auto canonicalContext = makeCanonicalUnitContext(artifact);
        if (!canonicalContext)
        {
            return std::unexpected(
                makeError(kNoUnit, unitName, "invalid nominal link identity: " + canonicalContext.error()));
        }
        for (const BytecodeLinkSymbol& symbol : artifact.linkMetadata->imports.symbols)
        {
            if (symbol.kind == BytecodeLinkSymbolKind::UnitDependency)
            {
                continue;
            }
            if (auto canonical = canonicalizeLinkSymbol(*canonicalContext, symbol, limits); !canonical)
            {
                return std::unexpected(
                    makeError(kNoUnit, unitName, "invalid canonical import interface: " + canonical.error()));
            }
        }
        for (const BytecodeLinkSymbol& symbol : artifact.linkMetadata->exports.symbols)
        {
            if (!exportTargetInRange(artifact.program, symbol))
            {
                return std::unexpected(
                    makeError(kNoUnit, unitName, "export target is outside its kind-specific local table"));
            }
            if (auto canonical = canonicalizeLinkSymbol(*canonicalContext, symbol, limits); !canonical)
            {
                return std::unexpected(
                    makeError(kNoUnit, unitName, "invalid canonical export interface: " + canonical.error()));
            }
            if (auto target = verifyExportTargetInterface(*canonicalContext, symbol, limits); !target)
            {
                return std::unexpected(
                    makeError(kNoUnit, unitName, "export target interface verification failed: " + target.error()));
            }
        }
        return {};
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeLinkErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeLinkErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeLinkErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(makeNonAllocatingError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::InternalFailure));
    }
}

} // namespace

std::expected<void, BytecodeLinkError> verifyBytecodeLinkableArtifact(const BytecodeArtifact& artifact,
                                                                      BytecodeFileLimits limits)
{
    return verifyLinkableArtifact(artifact, limits, false);
}

std::expected<BytecodeLinkMetadataResolution, BytecodeLinkError>
resolveBytecodeLinkMetadata(std::span<const BytecodeArtifact> libraries, BytecodeFileLimits limits)
{
    try
    {
        if (libraries.empty())
        {
            return std::unexpected(makeError(kNoUnit, {}, "link metadata resolution requires at least one library"));
        }
        if (libraries.size() > limits.maximumEntriesPerTable)
        {
            return std::unexpected(makeError(kNoUnit,
                                             {},
                                             "link metadata closure exceeds the configured unit limit",
                                             {},
                                             BytecodeLinkErrorKind::ResourceLimitExceeded));
        }

        std::map<std::string_view, std::size_t> providers;
        std::uint64_t closureRecordCount = 0;
        for (std::size_t unitIndex = 0; unitIndex < libraries.size(); ++unitIndex)
        {
            const BytecodeArtifact& artifact = libraries[unitIndex];
            if (artifact.kind != BytecodeArtifactKind::Library || !artifact.linkMetadata)
            {
                return std::unexpected(
                    makeError(unitIndex, {}, "metadata resolver input is not a format-1.1 linkable library"));
            }
            if (!checkedAdd(
                    closureRecordCount, artifact.linkMetadata->imports.symbols.size(), limits.maximumEntriesPerTable) ||
                !checkedAdd(
                    closureRecordCount, artifact.linkMetadata->exports.symbols.size(), limits.maximumEntriesPerTable))
            {
                return std::unexpected(makeError(unitIndex,
                                                 artifact.linkMetadata->imports.unitName,
                                                 "link metadata closure exceeds the configured record limit",
                                                 {},
                                                 BytecodeLinkErrorKind::ResourceLimitExceeded));
            }
            if (auto verified = verifyBytecodeLinkableArtifact(artifact, limits); !verified)
            {
                return std::unexpected(makeError(unitIndex,
                                                 artifact.linkMetadata->imports.unitName,
                                                 verified.error().message,
                                                 verified.error().range,
                                                 verified.error().kind));
            }
            const auto& unitName = artifact.linkMetadata->imports.unitName;
            if (!providers.emplace(unitName, unitIndex).second)
            {
                return std::unexpected(makeError(unitIndex, unitName, "duplicate link unit provider name"));
            }
        }

        std::vector<CanonicalUnitContext> canonicalContexts;
        canonicalContexts.reserve(libraries.size());
        for (std::size_t unitIndex = 0; unitIndex < libraries.size(); ++unitIndex)
        {
            auto context = makeCanonicalUnitContext(libraries[unitIndex]);
            if (!context)
            {
                return std::unexpected(makeError(unitIndex,
                                                 libraries[unitIndex].linkMetadata->imports.unitName,
                                                 "invalid nominal link identity: " + context.error()));
            }
            canonicalContexts.push_back(std::move(*context));
        }

        std::map<PublicSymbolKey, ExportLocation> exports;
        for (std::size_t unitIndex = 0; unitIndex < libraries.size(); ++unitIndex)
        {
            const BytecodeArtifact& artifact = libraries[unitIndex];
            const BytecodeLinkSection& section = artifact.linkMetadata->exports;
            for (std::size_t exportIndex = 0; exportIndex < section.symbols.size(); ++exportIndex)
            {
                const BytecodeLinkSymbol& symbol = section.symbols[exportIndex];
                if (!exportTargetInRange(artifact.program, symbol))
                {
                    return std::unexpected(makeError(
                        unitIndex, section.unitName, "export target is outside its kind-specific local table"));
                }
                auto canonical = canonicalizeLinkSymbol(canonicalContexts[unitIndex], symbol, limits);
                if (!canonical)
                {
                    return std::unexpected(makeError(
                        unitIndex, section.unitName, "invalid canonical export interface: " + canonical.error()));
                }
                const auto [existing, inserted] =
                    exports.emplace(publicSymbolKey(symbol, std::move(canonical->overloadKey)),
                                    ExportLocation{
                                        .unitIndex = unitIndex,
                                        .exportIndex = exportIndex,
                                        .canonicalInterface = std::move(canonical->interfaceBytes),
                                    });
                if (!inserted)
                {
                    return std::unexpected(makeError(unitIndex, section.unitName, "duplicate public export identity"));
                }
            }
        }

        BytecodeLinkMetadataResolution result;
        std::vector<std::vector<std::size_t>> dependencyProviders(libraries.size());
        std::vector<std::vector<std::size_t>> initializationConsumers(libraries.size());
        std::vector<std::size_t> indegrees(libraries.size(), 0);

        for (std::size_t unitIndex = 0; unitIndex < libraries.size(); ++unitIndex)
        {
            const BytecodeLinkSection& imports = libraries[unitIndex].linkMetadata->imports;
            for (std::size_t importIndex = 0; importIndex < imports.symbols.size(); ++importIndex)
            {
                const BytecodeLinkSymbol& symbol = imports.symbols[importIndex];
                const auto provider = providers.find(symbol.provider);
                if (provider == providers.end())
                {
                    return std::unexpected(
                        makeError(unitIndex,
                                  imports.unitName,
                                  "missing link unit provider '" + std::string(symbol.provider) + "'"));
                }

                if (symbol.kind == BytecodeLinkSymbolKind::UnitDependency)
                {
                    result.imports.push_back(BytecodeResolvedImport{
                        .consumerUnitIndex = unitIndex,
                        .importIndex = importIndex,
                        .providerUnitIndex = provider->second,
                        .exportIndex = kInvalidBytecodeLinkRecord,
                    });
                    dependencyProviders[unitIndex].push_back(provider->second);
                    continue;
                }

                auto canonical = canonicalizeLinkSymbol(canonicalContexts[unitIndex], symbol, limits);
                if (!canonical)
                {
                    return std::unexpected(makeError(
                        unitIndex, imports.unitName, "invalid canonical import interface: " + canonical.error()));
                }
                const auto exported = exports.find(publicSymbolKey(symbol, std::move(canonical->overloadKey)));
                if (exported == exports.end())
                {
                    return std::unexpected(
                        makeError(unitIndex, imports.unitName, "missing exported symbol for an import"));
                }
                if (exported->second.canonicalInterface != canonical->interfaceBytes)
                {
                    return std::unexpected(
                        makeError(unitIndex, imports.unitName, "import and export interfaces are incompatible"));
                }
                result.imports.push_back(BytecodeResolvedImport{
                    .consumerUnitIndex = unitIndex,
                    .importIndex = importIndex,
                    .providerUnitIndex = exported->second.unitIndex,
                    .exportIndex = exported->second.exportIndex,
                });
            }
        }

        // A project with no initializer can still carry a dependency edge
        // between two projects that do initialize. Walk through no-initializer
        // bridges and stop at the first initializer on each path: that reached
        // initializer's own walk carries the remaining transitive constraint.
        // This bounds needless closure expansion, preserves harmless all-no-init
        // cycles, and still rejects every cycle that contains an initializer.
        std::uint64_t initializerGraphWork = 0;
        const auto consumeInitializerWork = [&]()
        {
            return checkedAdd(initializerGraphWork, 1, limits.maximumEntriesPerTable);
        };
        std::vector<std::size_t> visitedBy;
        std::vector<std::size_t> pending;
        for (std::size_t consumer = 0; consumer < libraries.size(); ++consumer)
        {
            if (libraries[consumer].program.initializerFunction == kInvalidIrFunctionId ||
                dependencyProviders[consumer].empty())
            {
                continue;
            }
            // The consumer index is unique to this walk. Only reached providers need a new mark.
            if (visitedBy.empty())
            {
                visitedBy.resize(libraries.size(), kNoUnit);
            }
            for (const std::size_t provider : dependencyProviders[consumer])
            {
                if (visitedBy[provider] != consumer)
                {
                    visitedBy[provider] = consumer;
                    pending.push_back(provider);
                }
            }
            while (!pending.empty())
            {
                const std::size_t provider = pending.back();
                pending.pop_back();
                if (!consumeInitializerWork())
                {
                    return std::unexpected(
                        makeError(consumer,
                                  libraries[consumer].linkMetadata->imports.unitName,
                                  "initializer dependency traversal exceeds the configured work limit",
                                  {},
                                  BytecodeLinkErrorKind::ResourceLimitExceeded));
                }
                if (libraries[provider].program.initializerFunction != kInvalidIrFunctionId)
                {
                    if (!consumeInitializerWork())
                    {
                        return std::unexpected(
                            makeError(consumer,
                                      libraries[consumer].linkMetadata->imports.unitName,
                                      "initializer dependency constraints exceed the configured work limit",
                                      {},
                                      BytecodeLinkErrorKind::ResourceLimitExceeded));
                    }
                    initializationConsumers[provider].push_back(consumer);
                    ++indegrees[consumer];
                    continue;
                }
                for (const std::size_t transitive : dependencyProviders[provider])
                {
                    if (visitedBy[transitive] != consumer)
                    {
                        visitedBy[transitive] = consumer;
                        pending.push_back(transitive);
                    }
                }
            }
        }

        result.canonicalUnitOrder.reserve(libraries.size());
        if (std::ranges::all_of(indegrees,
                                [](std::size_t degree)
                                {
                                    return degree == 0;
                                }))
        {
            // Provider names are unique and the map is already in the required tie-break order.
            for (const auto& provider : providers)
            {
                result.canonicalUnitOrder.push_back(provider.second);
            }
            return result;
        }
        const auto byUnitName = [&](std::size_t left, std::size_t right)
        {
            const auto& leftName = libraries[left].linkMetadata->imports.unitName;
            const auto& rightName = libraries[right].linkMetadata->imports.unitName;
            if (leftName != rightName)
            {
                return leftName < rightName;
            }
            return left < right;
        };
        std::set<std::size_t, decltype(byUnitName)> ready(byUnitName);
        for (std::size_t unitIndex = 0; unitIndex < libraries.size(); ++unitIndex)
        {
            if (indegrees[unitIndex] == 0)
            {
                ready.insert(unitIndex);
            }
        }
        while (!ready.empty())
        {
            const std::size_t provider = *ready.begin();
            ready.erase(ready.begin());
            result.canonicalUnitOrder.push_back(provider);
            for (const std::size_t consumer : initializationConsumers[provider])
            {
                if (--indegrees[consumer] == 0)
                {
                    ready.insert(consumer);
                }
            }
        }
        if (result.canonicalUnitOrder.size() != libraries.size())
        {
            return std::unexpected(makeError(kNoUnit, {}, "static initialization dependencies contain no safe order"));
        }
        return result;
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeLinkErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeLinkErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeLinkErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(makeNonAllocatingError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::InternalFailure));
    }
}

std::expected<BytecodeLinkResult, BytecodeLinkError> linkBytecodeArtifacts(std::vector<BytecodeArtifact> libraries,
                                                                           BytecodeLinkUnit executableRoot,
                                                                           BytecodeFileLimits limits)
{
    try
    {
        BytecodeLinkSection imports;
        imports.unitName = executableRoot.name;
        const IrFunctionId entryFunction = executableRoot.program.entryFunction;
        const IrFunctionId initializerFunction = executableRoot.program.initializerFunction;
        executableRoot.program.entryFunction = kInvalidIrFunctionId;
        executableRoot.program.initializerFunction = kInvalidIrFunctionId;
        return linkBytecodeArtifacts(std::move(libraries),
                                     BytecodeLinkRoot{
                                         .name = std::move(executableRoot.name),
                                         .program = std::move(executableRoot.program),
                                         .entryFunction = entryFunction,
                                         .initializerFunction = initializerFunction,
                                         .imports = std::move(imports),
                                     },
                                     limits);
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeLinkErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeLinkErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeLinkErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(makeNonAllocatingError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::InternalFailure));
    }
}

std::expected<BytecodeLinkResult, BytecodeLinkError> linkBytecodeArtifacts(std::vector<BytecodeArtifact> libraries,
                                                                           BytecodeLinkRoot executableRoot,
                                                                           BytecodeFileLimits limits)
{
    try
    {
        auto verifiedRoot = prepareBytecodeLinkRoot(std::move(executableRoot), limits);
        if (!verifiedRoot)
        {
            return std::unexpected(verifiedRoot.error());
        }

        BytecodeLinkMetadataResolution resolution;
        if (!libraries.empty())
        {
            auto resolvedLibraries = resolveBytecodeLinkMetadata(libraries, limits);
            if (!resolvedLibraries)
            {
                return std::unexpected(resolvedLibraries.error());
            }
            resolution = std::move(*resolvedLibraries);
            const auto& rootName = verifiedRoot->artifact.linkMetadata->imports.unitName;
            for (std::size_t unitIndex = 0; unitIndex < libraries.size(); ++unitIndex)
            {
                if (libraries[unitIndex].linkMetadata->imports.unitName == rootName)
                {
                    return std::unexpected(
                        makeError(unitIndex, rootName, "executable root name collides with a library provider name"));
                }
            }
        }
        auto rootImports = resolveBytecodeRootImports(libraries, verifiedRoot->artifact, limits);
        if (!rootImports)
        {
            return std::unexpected(rootImports.error());
        }

        std::vector<std::size_t> canonicalPosition(libraries.size());
        std::vector<BytecodeLinkUnit> units;
        units.reserve(libraries.size() + 1);
        for (std::size_t position = 0; position < resolution.canonicalUnitOrder.size(); ++position)
        {
            const std::size_t inputIndex = resolution.canonicalUnitOrder[position];
            canonicalPosition[inputIndex] = position;
            units.emplace_back(std::string(libraries[inputIndex].linkMetadata->imports.unitName),
                               std::move(libraries[inputIndex].program));
        }
        verifiedRoot->artifact.program.entryFunction = verifiedRoot->entryFunction;
        verifiedRoot->artifact.program.initializerFunction = verifiedRoot->initializerFunction;
        units.emplace_back(std::string(verifiedRoot->artifact.linkMetadata->imports.unitName),
                           std::move(verifiedRoot->artifact.program));

        // The unresolved root metadata was already verified against its import
        // table above. Core encoding preflight only accepts final local IDs, so
        // keep this optional section out of the pre-remap encoding check and
        // restore it before ID remapping. Its fixed-width IDs make the exact
        // final section size computable before allocating combined tables.
        auto rootPublicSize = encodedPublicFunctionsSize(units.back().program, limits);
        if (!rootPublicSize)
        {
            return std::unexpected(rootPublicSize.error());
        }
        auto rootPublicNominals = std::move(units.back().program.publicNominalTypes);
        auto rootPublicFunctions = std::move(units.back().program.publicFunctions);
        std::size_t initializerCount = 0;
        auto counts = validateUnits(units, initializerCount, limits, false, *rootPublicSize);
        if (!counts)
        {
            return std::unexpected(counts.error());
        }
        units.back().program.publicNominalTypes = std::move(rootPublicNominals);
        units.back().program.publicFunctions = std::move(rootPublicFunctions);
        stripUnprovenSourceRanges(units);

        std::vector<BytecodeLinkOffsets> offsets;
        offsets.reserve(units.size());
        BytecodeLinkOffsets running;
        for (const BytecodeLinkUnit& unit : units)
        {
            offsets.push_back(running);
            advanceOffsets(running, unit.program);
        }

        std::vector<std::vector<ResolvedLinkId>> resolvedIds(libraries.size());
        for (std::size_t unitIndex = 0; unitIndex < libraries.size(); ++unitIndex)
        {
            resolvedIds[unitIndex].resize(libraries[unitIndex].linkMetadata->imports.symbols.size());
        }
        for (const BytecodeResolvedImport& imported : resolution.imports)
        {
            if (imported.exportIndex == kInvalidBytecodeLinkRecord)
            {
                continue;
            }
            const BytecodeLinkSymbol& target =
                libraries[imported.providerUnitIndex].linkMetadata->exports.symbols[imported.exportIndex];
            const std::size_t providerPosition = canonicalPosition[imported.providerUnitIndex];
            resolvedIds[imported.consumerUnitIndex][imported.importIndex] = ResolvedLinkId{
                .kind = target.kind,
                .targetId = finalExportTarget(target, offsets[providerPosition]),
            };
        }
        std::vector<ResolvedLinkId> resolvedRootIds(verifiedRoot->artifact.linkMetadata->imports.symbols.size());
        for (const BytecodeResolvedImport& imported : *rootImports)
        {
            if (imported.exportIndex == kInvalidBytecodeLinkRecord)
            {
                continue;
            }
            const BytecodeLinkSymbol& target =
                libraries[imported.providerUnitIndex].linkMetadata->exports.symbols[imported.exportIndex];
            const std::size_t providerPosition = canonicalPosition[imported.providerUnitIndex];
            resolvedRootIds[imported.importIndex] = ResolvedLinkId{
                .kind = target.kind,
                .targetId = finalExportTarget(target, offsets[providerPosition]),
            };
        }

        BytecodeLinkResult result;
        result.unitOffsets = offsets;
        reserveResult(result.program, *counts);
        std::vector<IrFunctionId> initializers;
        initializers.reserve(initializerCount);

        for (std::size_t position = 0; position < units.size(); ++position)
        {
            BytecodeProgram& program = units[position].program;
            if (position < libraries.size())
            {
                const std::size_t inputIndex = resolution.canonicalUnitOrder[position];
                remapUnit(program, offsets[position], resolvedIds[inputIndex], limits.memoryResource);
            }
            else
            {
                remapUnit(program, offsets[position], resolvedRootIds, limits.memoryResource);
            }
        }
        auto structuralTypes = makeCanonicalStructuralTypeRemap(units);
        if (!structuralTypes)
        {
            return std::unexpected(structuralTypes.error());
        }
        for (BytecodeLinkUnit& unit : units)
        {
            applyStructuralTypeRemap(unit.program, *structuralTypes);
        }

        for (std::size_t position = 0; position < units.size(); ++position)
        {
            BytecodeProgram& program = units[position].program;
            if (program.initializerFunction != kInvalidIrFunctionId)
            {
                initializers.push_back(program.initializerFunction);
            }
            if (position + 1 == units.size())
            {
                result.program.entryFunction = program.entryFunction;
                result.program.callLimits = program.callLimits;
            }
            appendUnit(result.program, program);
        }

        addInitializerDispatcher(result.program, initializers);
        const auto verified = verifyBytecodeProgram(result.program, true, limits.verifierLimits);
        if (!verified)
        {
            return std::unexpected(makeError(kNoUnit,
                                             {},
                                             linkedVerificationMessage(verified.error(), result, units),
                                             verified.error().range,
                                             linkErrorKind(verified.error().kind)));
        }
        const auto encoding =
            validateBytecodeArtifactEncoding(BytecodeArtifactKind::Executable, result.program, limits);
        if (!encoding)
        {
            return std::unexpected(
                makeError(kNoUnit,
                          {},
                          "statically linked bytecode cannot be encoded: " + encoding.error().message,
                          {},
                          linkErrorKind(encoding.error().kind)));
        }
        return result;
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeLinkErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeLinkErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeLinkErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(makeNonAllocatingError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::InternalFailure));
    }
}

std::expected<BytecodeLinkResult, BytecodeLinkError> linkBytecodePrograms(std::vector<BytecodeLinkUnit> units)
{
    return linkBytecodePrograms(std::move(units), BytecodeFileLimits{});
}

std::expected<BytecodeLinkResult, BytecodeLinkError> linkBytecodePrograms(std::vector<BytecodeLinkUnit> units,
                                                                          BytecodeFileLimits limits)
{
    try
    {
        std::size_t initializerCount = 0;
        auto counts = validateUnits(units, initializerCount, limits);
        if (!counts)
        {
            return std::unexpected(counts.error());
        }
        stripUnprovenSourceRanges(units);

        BytecodeLinkResult result;
        result.unitOffsets.reserve(units.size());
        reserveResult(result.program, *counts);
        std::vector<IrFunctionId> initializers;
        initializers.reserve(initializerCount);

        BytecodeLinkOffsets runningOffsets;
        for (std::size_t index = 0; index < units.size(); ++index)
        {
            BytecodeProgram& program = units[index].program;
            result.unitOffsets.push_back(runningOffsets);
            remapUnit(program, runningOffsets, {}, limits.memoryResource);
            advanceOffsets(runningOffsets, program);
        }
        auto structuralTypes = makeCanonicalStructuralTypeRemap(units);
        if (!structuralTypes)
        {
            return std::unexpected(structuralTypes.error());
        }
        for (BytecodeLinkUnit& unit : units)
        {
            applyStructuralTypeRemap(unit.program, *structuralTypes);
        }

        for (std::size_t index = 0; index < units.size(); ++index)
        {
            BytecodeProgram& program = units[index].program;
            if (program.initializerFunction != kInvalidIrFunctionId)
            {
                initializers.push_back(program.initializerFunction);
            }
            if (index + 1 == units.size())
            {
                result.program.entryFunction = program.entryFunction;
                result.program.callLimits = program.callLimits;
            }
            appendUnit(result.program, program);
        }

        addInitializerDispatcher(result.program, initializers);
        const auto verified = verifyBytecodeProgram(result.program, true, limits.verifierLimits);
        if (!verified)
        {
            return std::unexpected(makeError(kNoUnit,
                                             {},
                                             linkedVerificationMessage(verified.error(), result, units),
                                             verified.error().range,
                                             linkErrorKind(verified.error().kind)));
        }
        const auto encoding =
            validateBytecodeArtifactEncoding(BytecodeArtifactKind::Executable, result.program, limits);
        if (!encoding)
        {
            return std::unexpected(makeError(kNoUnit,
                                             {},
                                             "linked bytecode cannot be encoded: " + encoding.error().message,
                                             {},
                                             linkErrorKind(encoding.error().kind)));
        }
        return result;
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeLinkErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeLinkErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeLinkErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(makeNonAllocatingError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkErrorKind::InternalFailure));
    }
}

} // namespace litrity
