#include "Compiler/TypedIR.h"

#include <cstdint>
#include <algorithm>
#include <bit>
#include <cstring>
#include <functional>
#include <limits>
#include <stdexcept>
#include <utility>

namespace litrity
{

void detail::InternIndex::reserve(std::size_t entries)
{
    if (entries <= slots_.size() / 2)
    {
        return;
    }
    std::size_t capacity = slots_.empty() ? 2 * kLinearLimit : slots_.size();
    while (entries > capacity / 2)
    {
        if (capacity > slots_.max_size() / 2)
        {
            throw std::length_error("IR interning index capacity exceeded");
        }
        capacity *= 2;
    }
    std::pmr::vector<Slot> replacement(capacity, slots_.get_allocator());
    const auto mask = capacity - 1;
    for (const auto& slot : slots_)
    {
        if (slot.id != kMissing)
        {
            auto position = slot.hash & mask;
            while (replacement[position].id != kMissing)
            {
                position = (position + 1) & mask;
            }
            replacement[position] = slot;
        }
    }
    slots_.swap(replacement);
}

void detail::InternIndex::insert(std::size_t hash, std::uint32_t id) noexcept
{
    const auto mask = slots_.size() - 1;
    auto position = hash & mask;
    while (slots_[position].id != kMissing)
    {
        position = (position + 1) & mask;
    }
    slots_[position] = Slot{hash, id};
}

namespace
{
[[nodiscard]] bool sameReferenceType(const IrReferenceType& existing, IrTypeMetadata target, bool readOnly) noexcept
{
    return existing.target.type == target.type && existing.target.enumType == target.enumType &&
           existing.target.structType == target.structType && existing.target.arrayType == target.arrayType &&
           existing.target.containerType == target.containerType &&
           existing.target.referenceType == target.referenceType && existing.readOnly == readOnly;
}

[[nodiscard]] std::size_t referenceTypeHash(IrTypeMetadata target, bool readOnly) noexcept
{
    // Hashes only select candidates; full metadata equality owns identity.
    std::size_t result = static_cast<std::size_t>(target.type);
    const auto append = [&](std::uint32_t part)
    {
        result ^= static_cast<std::size_t>(part) + static_cast<std::size_t>(std::uint32_t{0x9e3779b9}) + (result << 6) +
                  (result >> 2);
    };
    append(target.enumType);
    append(target.structType);
    append(target.arrayType);
    append(target.containerType);
    append(target.referenceType);
    append(readOnly ? 1U : 0U);
    return result;
}
}

std::string_view valueTypeName(ValueType type) noexcept
{
    switch (type)
    {
    case ValueType::Invalid:
        return "invalid";
    case ValueType::Void:
        return "void";
    case ValueType::Bool:
        return "bool";
    case ValueType::I8:
        return "i8";
    case ValueType::I16:
        return "i16";
    case ValueType::I32:
        return "i32";
    case ValueType::I64:
        return "i64";
    case ValueType::U8:
        return "u8";
    case ValueType::U16:
        return "u16";
    case ValueType::U32:
        return "u32";
    case ValueType::U64:
        return "u64";
    case ValueType::F32:
        return "f32";
    case ValueType::F64:
        return "f64";
    case ValueType::Char:
        return "char";
    case ValueType::String:
        return "string";
    case ValueType::StringBytesView:
        return "string.bytes view";
    case ValueType::StringCodepointsView:
        return "string.codepoints view";
    case ValueType::StringGraphemesView:
        return "string.graphemes view";
    case ValueType::Struct:
        return "struct";
    case ValueType::FixedArray:
        return "fixed array";
    case ValueType::DynamicArray:
        return "dynamic array";
    case ValueType::Container:
        return "container";
    case ValueType::ContainerCursor:
        return "<container cursor>";
    case ValueType::Reference:
        return "reference";
    }
    return "unknown";
}

bool isSignedIntegerType(ValueType type) noexcept
{
    return type == ValueType::I8 || type == ValueType::I16 || type == ValueType::I32 || type == ValueType::I64;
}

bool isUnsignedIntegerType(ValueType type) noexcept
{
    return type == ValueType::U8 || type == ValueType::U16 || type == ValueType::U32 || type == ValueType::U64;
}

bool isIntegerType(ValueType type) noexcept
{
    return isSignedIntegerType(type) || isUnsignedIntegerType(type);
}

bool isFloatingType(ValueType type) noexcept
{
    return type == ValueType::F32 || type == ValueType::F64;
}

std::uint32_t integerBitWidth(ValueType type) noexcept
{
    switch (type)
    {
    case ValueType::I8:
    case ValueType::U8:
        return 8;
    case ValueType::I16:
    case ValueType::U16:
        return 16;
    case ValueType::I32:
    case ValueType::U32:
        return 32;
    case ValueType::I64:
    case ValueType::U64:
        return 64;
    default:
        return 0;
    }
}

std::int64_t signedIntegerMinimum(ValueType type) noexcept
{
    switch (type)
    {
    case ValueType::I8:
        return std::numeric_limits<std::int8_t>::min();
    case ValueType::I16:
        return std::numeric_limits<std::int16_t>::min();
    case ValueType::I32:
        return std::numeric_limits<std::int32_t>::min();
    case ValueType::I64:
        return std::numeric_limits<std::int64_t>::min();
    default:
        return 0;
    }
}

std::int64_t signedIntegerMaximum(ValueType type) noexcept
{
    switch (type)
    {
    case ValueType::I8:
        return std::numeric_limits<std::int8_t>::max();
    case ValueType::I16:
        return std::numeric_limits<std::int16_t>::max();
    case ValueType::I32:
        return std::numeric_limits<std::int32_t>::max();
    case ValueType::I64:
        return std::numeric_limits<std::int64_t>::max();
    default:
        return 0;
    }
}

std::uint64_t unsignedIntegerMaximum(ValueType type) noexcept
{
    switch (type)
    {
    case ValueType::U8:
        return std::numeric_limits<std::uint8_t>::max();
    case ValueType::U16:
        return std::numeric_limits<std::uint16_t>::max();
    case ValueType::U32:
        return std::numeric_limits<std::uint32_t>::max();
    case ValueType::U64:
        return std::numeric_limits<std::uint64_t>::max();
    default:
        return 0;
    }
}

IrBlockId TypedProgram::addBlock(bool reachable)
{
    const auto id = static_cast<IrBlockId>(blocks_.size());
    blocks_.push_back(IrBlock{.reachable = reachable});
    return id;
}

bool TypedProgram::requiresConcurrency() const noexcept
{
    if (!suspensions_.empty())
    {
        return true;
    }
    if (!operations_.empty())
    {
        return true;
    }
    for (const auto& function : functions_)
    {
        if (function.kind != FunctionKind::Ordinary)
        {
            return true;
        }
    }
    for (const auto& instruction : instructions_)
    {
        if (instruction.opcode >= IrOpcode::CreateOperation && instruction.opcode <= IrOpcode::OperationScopeEnd)
        {
            return true;
        }
    }
    return false;
}

void TypedProgram::addSuspension(IrSuspension suspension,
                                 std::span<const IrRegister> live,
                                 std::span<const IrOperationId> cleanup)
{
    suspension.liveOffset = static_cast<std::uint32_t>(suspensionRegisters_.size());
    suspension.liveCount = static_cast<std::uint32_t>(live.size());
    suspension.cleanupOffset = static_cast<std::uint32_t>(suspensionCleanup_.size());
    suspension.cleanupCount = static_cast<std::uint32_t>(cleanup.size());
    suspensionRegisters_.insert(suspensionRegisters_.end(), live.begin(), live.end());
    suspensionCleanup_.insert(suspensionCleanup_.end(), cleanup.begin(), cleanup.end());
    suspensions_.push_back(suspension);
}

IrOperationId TypedProgram::addOperation(IrOperation operation)
{
    const auto id = static_cast<IrOperationId>(operations_.size());
    operations_.push_back(operation);
    return id;
}

std::uint32_t TypedProgram::appendOperationArguments(std::span<const IrOperationId> operations)
{
    const auto offset = static_cast<std::uint32_t>(operationArguments_.size());
    operationArguments_.insert(operationArguments_.end(), operations.begin(), operations.end());
    return offset;
}

IrRegister TypedProgram::addRegister(ValueType type)
{
    const auto id = registers_.size();
    if (id >= kInvalidIrRegister)
    {
        throw std::length_error("IR register ID capacity exceeded");
    }
    registers_.push_back({.type = type});
    return static_cast<IrRegister>(id);
}

IrRegister TypedProgram::addRegister(ValueType type,
                                     IrStructId structType,
                                     IrArrayId arrayType,
                                     IrContainerId containerType,
                                     IrReferenceId referenceType,
                                     IrEnumId enumType)
{
    const auto id = registers_.size();
    if (id >= kInvalidIrRegister)
    {
        throw std::length_error("IR register ID capacity exceeded");
    }
    const auto fields = static_cast<std::uint8_t>((enumType != kInvalidIrEnumId ? EnumField : 0) |
                                                  (structType != kInvalidIrStructId ? StructField : 0) |
                                                  (arrayType != kInvalidIrArrayId ? ArrayField : 0) |
                                                  (containerType != kInvalidIrContainerId ? ContainerField : 0) |
                                                  (referenceType != kInvalidIrReferenceId ? ReferenceField : 0));
    // Missing IDs are all ones, so a single supplied ID survives the AND unchanged.
    static_assert((kInvalidIrEnumId & kInvalidIrStructId & kInvalidIrArrayId & kInvalidIrContainerId &
                   kInvalidIrReferenceId) == std::numeric_limits<std::uint32_t>::max());
    std::uint32_t payload = enumType & structType & arrayType & containerType & referenceType;
    if (std::popcount(fields) > 1)
    {
        // Make publishing the register non-throwing after the extra row is appended.
        if (id == registers_.capacity())
        {
            const auto maximum = registers_.max_size();
            if (id == maximum)
            {
                throw std::length_error("IR register capacity exceeded");
            }
            registers_.reserve(id > maximum / 2 ? maximum : std::max<std::size_t>(1, id * 2));
        }
        payload = static_cast<std::uint32_t>(extendedRegisterTypes_.size());
        extendedRegisterTypes_.push_back({type, enumType, structType, arrayType, containerType, referenceType});
    }
    registers_.push_back({type, fields, payload});
    return static_cast<IrRegister>(id);
}

void TypedProgram::setRegisterType(IrRegister id, ValueType type)
{
    registers_[id].type = type;
}

void TypedProgram::reserveAdditionalInstructions(std::size_t count)
{
    const std::size_t maximum = instructions_.max_size();
    if (count > maximum - instructions_.size())
    {
        throw std::length_error("IR instruction capacity exceeded");
    }
    const std::size_t required = instructions_.size() + count;
    if (required > instructions_.capacity())
    {
        const std::size_t capacity = required > std::bit_floor(maximum) ? maximum : std::bit_ceil(required);
        instructions_.reserve(capacity);
    }
}

IrInstructionId TypedProgram::append(IrBlockId blockId, IrInstruction instruction)
{
    if (instructions_.size() == instructions_.capacity())
    {
        reserveAdditionalInstructions(1);
    }
    const auto id = static_cast<IrInstructionId>(instructions_.size());
    instructions_.push_back(instruction);

    IrBlock& targetBlock = blocks_[blockId];
    if (targetBlock.firstInstruction == kInvalidIrInstructionId)
    {
        targetBlock.firstInstruction = id;
    }
    else
    {
        instructions_[targetBlock.lastInstruction].next = id;
    }
    targetBlock.lastInstruction = id;

    if (instruction.opcode == IrOpcode::Jump || instruction.opcode == IrOpcode::Return)
    {
        targetBlock.terminated = true;
    }
    return id;
}

void TypedProgram::markReachable(IrBlockId blockId)
{
    blocks_[blockId].reachable = true;
}

std::uint32_t TypedProgram::addNativeBinding(interop::NativeBinding binding)
{
    for (std::size_t i = 0; i < nativeBindings_.size(); ++i)
    {
        if (nativeBindings_[i] == binding)
        {
            return static_cast<std::uint32_t>(i);
        }
    }
    if (nativeBindings_.size() >= std::numeric_limits<std::uint32_t>::max())
    {
        throw std::length_error("Native binding identity exceeds storage range");
    }
    const auto id = static_cast<std::uint32_t>(nativeBindings_.size());
    nativeBindings_.push_back(std::move(binding));
    return id;
}

IrNativeHeaderId TypedProgram::addNativeHeader(std::string_view provider, std::string_view include)
{
    const auto key = std::pair(provider, include);
    const auto found = std::ranges::lower_bound(nativeHeaders_,
                                                key,
                                                {},
                                                [](const IrNativeHeader& header)
                                                {
                                                    return std::pair(std::string_view(header.provider),
                                                                     std::string_view(header.include));
                                                });
    if (found == nativeHeaders_.end() || found->provider != provider || found->include != include)
    {
        if (nativeHeaders_.size() >= kInvalidIrNativeHeaderId)
        {
            throw std::length_error("Native header identity exceeds storage range");
        }
        if (nativeHeaders_.size() == 1)
        {
            // Earlier bindings all used the sole header. Materialize their IDs
            // before introducing a second origin, without copying any name bytes.
            nativeBindingFirstHeaders_.resize(nativeBindings_.size(), IrNativeHeaderId{0});
        }
        // Names live in the program arena, independent of vector growth and
        // import storage. Reuse an adjacent interned provider when available.
        std::string_view storedProvider;
        if (found != nativeHeaders_.end() && found->provider == provider)
        {
            storedProvider = found->provider;
        }
        else if (found != nativeHeaders_.begin() && (found - 1)->provider == provider)
        {
            storedProvider = (found - 1)->provider;
        }
        const auto providerBytes = storedProvider.empty() ? provider.size() : 0;
        if (include.size() > std::numeric_limits<std::size_t>::max() - providerBytes)
        {
            throw std::length_error("Native header provenance exceeds storage range");
        }
        const auto bytes = providerBytes + include.size();
        std::string_view storedInclude;
        if (bytes != 0)
        {
            auto* storage = static_cast<char*>(arena_.allocate(bytes, alignof(char)));
            if (providerBytes != 0)
            {
                std::ranges::copy(provider, storage);
                storedProvider = {storage, providerBytes};
            }
            std::ranges::copy(include, storage + providerBytes);
            storedInclude = {storage + providerBytes, include.size()};
        }
        const auto id = static_cast<IrNativeHeaderId>(nativeHeaders_.size());
        nativeHeaders_.insert(found, {storedProvider, storedInclude, id});
        return id;
    }
    return found->id;
}

void TypedProgram::addNativeBindingHeader(std::uint32_t binding, IrNativeHeaderId header)
{
    if (binding >= nativeBindings_.size() || header >= nativeHeaders_.size())
    {
        throw std::out_of_range("Native binding header identity is invalid");
    }
    if (nativeHeaders_.size() == 1)
    {
        return;
    }
    if (binding >= nativeBindingFirstHeaders_.size())
    {
        // Earlier unassigned bindings retain the same invalid origin until one is attached.
        nativeBindingFirstHeaders_.resize(static_cast<std::size_t>(binding) + 1, kInvalidIrNativeHeaderId);
    }
    auto& first = nativeBindingFirstHeaders_[binding];
    if (first == kInvalidIrNativeHeaderId)
    {
        first = header;
        return;
    }
    if (first == header)
    {
        return;
    }
    const auto key = std::pair(binding, header);
    const auto found = std::ranges::lower_bound(nativeBindingExtraHeaders_,
                                                key,
                                                {},
                                                [](const IrNativeBindingHeader& origin)
                                                {
                                                    return std::pair(origin.binding, origin.header);
                                                });
    if (found == nativeBindingExtraHeaders_.end() || found->binding != binding || found->header != header)
    {
        nativeBindingExtraHeaders_.insert(found, {binding, header});
    }
}

IrFunctionId TypedProgram::addFunction(IrFunction function)
{
    if (!function.name.empty())
    {
        functionNames_.emplace_back(function.name);
        function.name = functionNames_.back();
    }
    const auto id = static_cast<IrFunctionId>(functions_.size());
    functions_.push_back(function);
    return id;
}

void TypedProgram::setFunction(IrFunctionId id, const IrFunction& function)
{
    auto& stored = functions_[id];
    auto ownedName = stored.name;
    if (ownedName != function.name)
    {
        ownedName =
            function.name.empty() ? std::string_view{} : std::string_view(functionNames_.emplace_back(function.name));
    }
    stored = function;
    stored.name = ownedName;
}

std::uint32_t TypedProgram::appendParameterRegister(IrRegister reg)
{
    const auto offset = static_cast<std::uint32_t>(parameterRegisters_.size());
    parameterRegisters_.push_back(reg);
    return offset;
}

std::uint32_t TypedProgram::appendFieldPathStep(IrFieldPathStep step)
{
    if (fieldPathSteps_.size() >= std::numeric_limits<std::uint32_t>::max())
    {
        throw std::length_error("field-path step table exceeds the u32 range");
    }
    const auto offset = static_cast<std::uint32_t>(fieldPathSteps_.size());
    fieldPathSteps_.push_back(step);
    return offset;
}

const IrFieldPathStep& TypedProgram::fieldPathStep(std::uint32_t index) const
{
    return fieldPathSteps_[index];
}

std::size_t TypedProgram::fieldPathStepCount() const noexcept
{
    return fieldPathSteps_.size();
}

std::uint32_t TypedProgram::appendCallArguments(std::span<const IrRegister> arguments)
{
    const auto offset = static_cast<std::uint32_t>(callArguments_.size());
    callArguments_.insert(callArguments_.end(), arguments.begin(), arguments.end());
    return offset;
}

IrGlobalId TypedProgram::addGlobal(ValueType type,
                                   IrStructId structType,
                                   IrArrayId arrayType,
                                   IrContainerId containerType,
                                   IrReferenceId referenceType,
                                   IrEnumId enumType)
{
    const auto id = static_cast<IrGlobalId>(globalTypes_.size());
    globalTypes_.push_back(type);
    globalEnumTypes_.push_back(enumType);
    globalStructTypes_.push_back(structType);
    globalArrayTypes_.push_back(arrayType);
    globalContainerTypes_.push_back(containerType);
    globalReferenceTypes_.push_back(referenceType);
    return id;
}

IrStringId TypedProgram::addStringConstant(std::string_view value)
{
    const auto count = stringConstants_.size();
    if (stringIndex_.empty())
    {
        for (IrStringId id = 0; id < count; ++id)
        {
            if (stringConstants_[id] == value)
            {
                return id;
            }
        }
        if (count >= detail::InternIndex::kLinearLimit)
        {
            stringIndex_.reserve(count + 1);
            for (IrStringId id = 0; id < count; ++id)
            {
                stringIndex_.insert(std::hash<std::string_view>{}(stringConstants_[id]), id);
            }
        }
    }
    const bool indexed = !stringIndex_.empty();
    std::size_t hash = 0;
    if (indexed)
    {
        hash = std::hash<std::string_view>{}(value);
        const auto existing = stringIndex_.find(hash,
                                                [&](std::uint32_t id) noexcept
                                                {
                                                    return stringConstants_[id] == value;
                                                });
        if (existing != detail::InternIndex::kMissing)
        {
            return existing;
        }
        stringIndex_.reserve(count + 1);
    }
    if (count >= detail::InternIndex::kMissing)
    {
        throw std::length_error("IR string ID capacity exceeded");
    }
    const auto id = static_cast<IrStringId>(count);
    // Prepare view storage before allocating immutable bytes. Existing views
    // point into the arena, so growth and substring inputs cannot invalidate them.
    if (count == stringConstants_.capacity())
    {
        const auto maximum = stringConstants_.max_size();
        const auto growth = std::min(count / 2, maximum - count);
        stringConstants_.reserve(std::max(count + 1, count + growth));
    }
    std::string_view captured;
    if (!value.empty())
    {
        auto* bytes = static_cast<char*>(arena_.allocate(value.size(), alignof(char)));
        std::memcpy(bytes, value.data(), value.size());
        captured = std::string_view(bytes, value.size());
    }
    stringConstants_.push_back(captured);
    if (indexed)
    {
        stringIndex_.insert(hash, id);
    }
    return id;
}

IrEnumId TypedProgram::addEnumType(std::string_view name,
                                   ValueType underlyingType,
                                   bool isFlags,
                                   const std::vector<std::uint64_t>& values,
                                   std::uint64_t knownBits,
                                   runtime::LibraryEnumKind libraryKind)
{
    const auto id = static_cast<IrEnumId>(enumTypes_.size());
    const auto offset = static_cast<std::uint32_t>(enumValues_.size());
    enumTypeNames_.emplace_back(name);
    enumValues_.insert(enumValues_.end(), values.begin(), values.end());
    enumTypes_.push_back(IrEnumType{
        .name = enumTypeNames_.back(),
        .underlyingType = underlyingType,
        .valueOffset = offset,
        .valueCount = static_cast<std::uint32_t>(values.size()),
        .knownBits = knownBits,
        .isFlags = isFlags,
        .libraryKind = libraryKind,
    });
    return id;
}

IrStructId TypedProgram::addStructType(std::string_view name,
                                       const std::vector<IrTypeMetadata>& fields,
                                       interop::HostObjectType hostObject,
                                       runtime::LibraryStructKind libraryKind)
{
    const auto id = static_cast<IrStructId>(structTypes_.size());
    const auto offset = static_cast<std::uint32_t>(structFieldTypes_.size());
    structTypeNames_.emplace_back(name);
    structFieldTypes_.insert(structFieldTypes_.end(), fields.begin(), fields.end());
    structTypes_.push_back(IrStructType{
        .name = structTypeNames_.back(),
        .fieldOffset = offset,
        .fieldCount = static_cast<std::uint32_t>(fields.size()),
        .hostObject = hostObject,
        .libraryKind = libraryKind,
    });
    return id;
}

IrArrayId TypedProgram::addArrayType(IrTypeMetadata element, std::uint64_t length, bool dynamic)
{
    const auto id = static_cast<IrArrayId>(arrayTypes_.size());
    arrayTypes_.push_back(IrArrayType{
        .element = element,
        .length = length,
        .dynamic = dynamic,
    });
    return id;
}

IrContainerId TypedProgram::addContainerType(ContainerKind kind, IrTypeMetadata key, IrTypeMetadata value)
{
    const auto id = static_cast<IrContainerId>(containerTypes_.size());
    containerTypes_.push_back(IrContainerType{.kind = kind, .key = key, .value = value});
    return id;
}

IrReferenceId TypedProgram::addReferenceType(IrTypeMetadata target, bool readOnly)
{
    const auto count = referenceTypes_.size();
    if (referenceIndex_.empty())
    {
        for (IrReferenceId id = 0; id < count; ++id)
        {
            if (sameReferenceType(referenceTypes_[id], target, readOnly))
            {
                return id;
            }
        }
        if (count >= detail::InternIndex::kLinearLimit)
        {
            referenceIndex_.reserve(count + 1);
            for (IrReferenceId id = 0; id < count; ++id)
            {
                const auto& type = referenceTypes_[id];
                referenceIndex_.insert(referenceTypeHash(type.target, type.readOnly), id);
            }
        }
    }
    const bool indexed = !referenceIndex_.empty();
    const auto hash = indexed ? referenceTypeHash(target, readOnly) : 0;
    if (indexed)
    {
        const auto existing = referenceIndex_.find(hash,
                                                   [&](std::uint32_t id) noexcept
                                                   {
                                                       return sameReferenceType(referenceTypes_[id], target, readOnly);
                                                   });
        if (existing != detail::InternIndex::kMissing)
        {
            return existing;
        }
        referenceIndex_.reserve(count + 1);
    }
    if (count >= detail::InternIndex::kMissing)
    {
        throw std::length_error("IR reference ID capacity exceeded");
    }
    const auto id = static_cast<IrReferenceId>(count);
    referenceTypes_.push_back(IrReferenceType{.target = target, .readOnly = readOnly});
    if (indexed)
    {
        referenceIndex_.insert(hash, id);
    }
    return id;
}

void TypedProgram::addDebugVariable(
    IrRegister reg, std::string_view name, SourceRange range, IrTypeMetadata type, bool parameter)
{
    debugVariableNames_.emplace_back(name);
    debugVariables_.push_back(IrDebugVariable{
        .reg = reg,
        .name = debugVariableNames_.back(),
        .range = range,
        .type = type,
        .parameter = parameter,
    });
}

void TypedProgram::addLinkModule(std::string_view name, std::string_view provider, std::uint32_t project)
{
    linkNames_.emplace_back(name);
    const std::string_view storedName = linkNames_.back();
    linkNames_.emplace_back(provider);
    linkModules_.push_back(IrLinkModule{
        .name = storedName,
        .provider = linkNames_.back(),
        .project = project,
    });
}

void TypedProgram::addLinkProjectDependency(std::uint32_t consumerProject, std::uint32_t providerProject)
{
    linkProjectDependencies_.push_back(IrLinkProjectDependency{
        .consumerProject = consumerProject,
        .providerProject = providerProject,
    });
}

void TypedProgram::addLinkFunction(IrLinkFunction function, std::span<const IrLinkNamedType> parameters)
{
    function.parameterOffset = static_cast<std::uint32_t>(linkFunctionParameters_.size());
    function.parameterCount = static_cast<std::uint32_t>(parameters.size());
    for (const IrLinkNamedType& parameter : parameters)
    {
        linkNames_.emplace_back(parameter.name);
        linkFunctionParameters_.push_back(IrLinkNamedType{
            .name = linkNames_.back(),
            .type = parameter.type,
        });
    }
    linkFunctions_.push_back(function);
}

void TypedProgram::addLinkGlobal(IrLinkGlobal global)
{
    linkNames_.emplace_back(global.name);
    global.name = linkNames_.back();
    linkGlobals_.push_back(global);
}

void TypedProgram::addLinkEnum(IrLinkEnum type, std::span<const IrLinkEnumMember> members)
{
    // Preserve isGlobal verbatim; link-interface emission must never infer
    // nominal visibility from reachability or declaration presence.
    linkNames_.emplace_back(type.name);
    type.name = linkNames_.back();
    type.memberOffset = static_cast<std::uint32_t>(linkEnumMembers_.size());
    type.memberCount = static_cast<std::uint32_t>(members.size());
    for (const IrLinkEnumMember& member : members)
    {
        linkNames_.emplace_back(member.name);
        linkEnumMembers_.push_back(IrLinkEnumMember{
            .name = linkNames_.back(),
            .value = member.value,
        });
    }
    linkEnums_.push_back(type);
}

void TypedProgram::addLinkStruct(IrLinkStruct type, std::span<const IrLinkNamedType> fields)
{
    // Preserve isGlobal verbatim for the same explicit nominal export rule.
    linkNames_.emplace_back(type.name);
    type.name = linkNames_.back();
    if (!type.provider.empty())
    {
        linkNames_.emplace_back(type.provider);
        type.provider = linkNames_.back();
    }
    type.fieldOffset = static_cast<std::uint32_t>(linkStructFields_.size());
    type.fieldCount = static_cast<std::uint32_t>(fields.size());
    for (const IrLinkNamedType& field : fields)
    {
        linkNames_.emplace_back(field.name);
        linkStructFields_.push_back(IrLinkNamedType{
            .name = linkNames_.back(),
            .type = field.type,
        });
    }
    linkStructs_.push_back(type);
}

const IrFunction& TypedProgram::function(IrFunctionId id) const
{
    return functions_[id];
}

IrRegister TypedProgram::parameterRegister(std::uint32_t index) const
{
    return parameterRegisters_[index];
}

IrRegister TypedProgram::callArgument(std::uint32_t index) const
{
    return callArguments_[index];
}

const IrBlock& TypedProgram::block(IrBlockId id) const
{
    return blocks_[id];
}

IrBlock& TypedProgram::block(IrBlockId id)
{
    return blocks_[id];
}

const IrInstruction& TypedProgram::instruction(IrInstructionId id) const
{
    return instructions_[id];
}

void TypedProgram::finalizeReferenceProjection(IrInstructionId id,
                                               IrRegister first,
                                               IrRegister result,
                                               IrReferenceId referenceType)
{
    if (id >= instructions_.size() || result >= registerCount() || referenceType >= referenceTypeCount() ||
        registerType(result) != ValueType::Reference || registerReferenceType(result) != referenceType)
    {
        throw std::logic_error("invalid finalized reference projection");
    }
    auto& target = instructions_[id];
    switch (target.opcode)
    {
    case IrOpcode::MakeReference:
    case IrOpcode::ReferenceArrayElement:
    case IrOpcode::ReferenceStructField:
    case IrOpcode::ReferenceContainerElement:
        target.first = first;
        target.result = result;
        target.referenceType = referenceType;
        return;
    default:
        throw std::logic_error("finalizing a non-reference instruction");
    }
}

std::size_t TypedProgram::instructionCount() const noexcept
{
    return instructions_.size();
}

ValueType TypedProgram::registerType(IrRegister id) const
{
    return registers_[id].type;
}

bool TypedProgram::registerTypesMatch(IrRegister left, IrRegister right) const noexcept
{
    if (left >= registers_.size() || right >= registers_.size())
    {
        return false;
    }
    const auto& lhs = registers_[left];
    const auto& rhs = registers_[right];
    if (lhs.type != rhs.type || lhs.fields != rhs.fields)
    {
        return false;
    }
    if (lhs.fields == 0 || lhs.payload == rhs.payload)
    {
        return true;
    }
    // Different extended rows can describe the same type. registerMetadata
    // uses the current base type even after setRegisterType changes it.
    return !std::has_single_bit(lhs.fields) && registerMetadata(left) == registerMetadata(right);
}

IrTypeMetadata TypedProgram::registerMetadata(IrRegister id) const
{
    const auto& reg = registers_[id];
    IrTypeMetadata result{.type = reg.type};
    switch (reg.fields)
    {
    case 0:
        break;
    case EnumField:
        result.enumType = reg.payload;
        break;
    case StructField:
        result.structType = reg.payload;
        break;
    case ArrayField:
        result.arrayType = reg.payload;
        break;
    case ContainerField:
        result.containerType = reg.payload;
        break;
    case ReferenceField:
        result.referenceType = reg.payload;
        break;
    default:
        result = extendedRegisterTypes_[reg.payload];
        result.type = reg.type;
        break;
    }
    return result;
}

std::uint32_t
TypedProgram::registerField(IrRegister id, RegisterField field, std::uint32_t IrTypeMetadata::* member) const
{
    const auto& reg = registers_[id];
    if ((reg.fields & field) == 0)
    {
        return std::numeric_limits<std::uint32_t>::max();
    }
    return reg.fields == field ? reg.payload : extendedRegisterTypes_[reg.payload].*member;
}

IrEnumId TypedProgram::registerEnumType(IrRegister id) const
{
    return registerField(id, EnumField, &IrTypeMetadata::enumType);
}

IrStructId TypedProgram::registerStructType(IrRegister id) const
{
    return registerField(id, StructField, &IrTypeMetadata::structType);
}

IrArrayId TypedProgram::registerArrayType(IrRegister id) const
{
    return registerField(id, ArrayField, &IrTypeMetadata::arrayType);
}

IrContainerId TypedProgram::registerContainerType(IrRegister id) const
{
    return registerField(id, ContainerField, &IrTypeMetadata::containerType);
}

IrReferenceId TypedProgram::registerReferenceType(IrRegister id) const
{
    return registerField(id, ReferenceField, &IrTypeMetadata::referenceType);
}

std::size_t TypedProgram::blockCount() const noexcept
{
    return blocks_.size();
}

std::size_t TypedProgram::registerCount() const noexcept
{
    return registers_.size();
}

std::size_t TypedProgram::functionCount() const noexcept
{
    return functions_.size();
}

std::size_t TypedProgram::parameterRegisterCount() const noexcept
{
    return parameterRegisters_.size();
}

std::size_t TypedProgram::callArgumentCount() const noexcept
{
    return callArguments_.size();
}

ValueType TypedProgram::globalType(IrGlobalId id) const
{
    return globalTypes_[id];
}

IrEnumId TypedProgram::globalEnumType(IrGlobalId id) const
{
    return globalEnumTypes_[id];
}

IrStructId TypedProgram::globalStructType(IrGlobalId id) const
{
    return globalStructTypes_[id];
}

IrArrayId TypedProgram::globalArrayType(IrGlobalId id) const
{
    return globalArrayTypes_[id];
}

IrContainerId TypedProgram::globalContainerType(IrGlobalId id) const
{
    return globalContainerTypes_[id];
}

IrReferenceId TypedProgram::globalReferenceType(IrGlobalId id) const
{
    return globalReferenceTypes_[id];
}

std::size_t TypedProgram::globalCount() const noexcept
{
    return globalTypes_.size();
}

std::string_view TypedProgram::stringConstant(IrStringId id) const
{
    return stringConstants_[id];
}

std::size_t TypedProgram::stringConstantCount() const noexcept
{
    return stringConstants_.size();
}

const IrEnumType& TypedProgram::enumType(IrEnumId id) const
{
    return enumTypes_[id];
}

std::uint64_t TypedProgram::enumValue(std::uint32_t index) const
{
    return enumValues_[index];
}

std::size_t TypedProgram::enumTypeCount() const noexcept
{
    return enumTypes_.size();
}

std::size_t TypedProgram::enumValueCount() const noexcept
{
    return enumValues_.size();
}

const IrStructType& TypedProgram::structType(IrStructId id) const
{
    return structTypes_[id];
}

const IrTypeMetadata& TypedProgram::structFieldType(std::uint32_t index) const
{
    return structFieldTypes_[index];
}

std::size_t TypedProgram::structTypeCount() const noexcept
{
    return structTypes_.size();
}

std::size_t TypedProgram::structFieldTypeCount() const noexcept
{
    return structFieldTypes_.size();
}

const IrArrayType& TypedProgram::arrayType(IrArrayId id) const
{
    return arrayTypes_[id];
}

std::size_t TypedProgram::arrayTypeCount() const noexcept
{
    return arrayTypes_.size();
}

const IrContainerType& TypedProgram::containerType(IrContainerId id) const
{
    return containerTypes_[id];
}

std::size_t TypedProgram::containerTypeCount() const noexcept
{
    return containerTypes_.size();
}

const IrReferenceType& TypedProgram::referenceType(IrReferenceId id) const
{
    return referenceTypes_[id];
}

std::size_t TypedProgram::referenceTypeCount() const noexcept
{
    return referenceTypes_.size();
}

const IrDebugVariable& TypedProgram::debugVariable(std::size_t index) const
{
    return debugVariables_[index];
}

std::size_t TypedProgram::debugVariableCount() const noexcept
{
    return debugVariables_.size();
}

const IrLinkModule& TypedProgram::linkModule(std::size_t index) const
{
    return linkModules_[index];
}

std::size_t TypedProgram::linkModuleCount() const noexcept
{
    return linkModules_.size();
}

const IrLinkProjectDependency& TypedProgram::linkProjectDependency(std::size_t index) const
{
    return linkProjectDependencies_[index];
}

std::size_t TypedProgram::linkProjectDependencyCount() const noexcept
{
    return linkProjectDependencies_.size();
}

const IrLinkFunction& TypedProgram::linkFunction(std::size_t index) const
{
    return linkFunctions_[index];
}

std::size_t TypedProgram::linkFunctionCount() const noexcept
{
    return linkFunctions_.size();
}

const IrLinkNamedType& TypedProgram::linkFunctionParameter(std::size_t index) const
{
    return linkFunctionParameters_[index];
}

std::size_t TypedProgram::linkFunctionParameterCount() const noexcept
{
    return linkFunctionParameters_.size();
}

const IrLinkGlobal& TypedProgram::linkGlobal(std::size_t index) const
{
    return linkGlobals_[index];
}

std::size_t TypedProgram::linkGlobalCount() const noexcept
{
    return linkGlobals_.size();
}

const IrLinkEnum& TypedProgram::linkEnum(std::size_t index) const
{
    return linkEnums_[index];
}

std::size_t TypedProgram::linkEnumCount() const noexcept
{
    return linkEnums_.size();
}

const IrLinkEnumMember& TypedProgram::linkEnumMember(std::size_t index) const
{
    return linkEnumMembers_[index];
}

std::size_t TypedProgram::linkEnumMemberCount() const noexcept
{
    return linkEnumMembers_.size();
}

const IrLinkStruct& TypedProgram::linkStruct(std::size_t index) const
{
    return linkStructs_[index];
}

std::size_t TypedProgram::linkStructCount() const noexcept
{
    return linkStructs_.size();
}

const IrLinkNamedType& TypedProgram::linkStructField(std::size_t index) const
{
    return linkStructFields_[index];
}

std::size_t TypedProgram::linkStructFieldCount() const noexcept
{
    return linkStructFields_.size();
}

std::uint32_t TypedProgram::addHostBinding(const IrHostBinding& binding)
{
    IrHostBinding copy(&arena_);
    copy.provider.assign(binding.provider);
    copy.signature.assign(binding.signature);
    copy.parameters.assign(binding.parameters.begin(), binding.parameters.end());
    copy.result = binding.result;
    copy.effects = binding.effects;
    copy.executor = binding.executor;
    const auto id = static_cast<std::uint32_t>(hostBindings_.size());
    hostBindings_.push_back(std::move(copy));
    return id;
}

} // namespace litrity
