#include "Runtime/PhysicalSize.h"
#include "Bytecode/BytecodePublicMetadata.h"
#include "Interop/HostSignature.h"

#include "Bytecode/BytecodeFile.h"
#include "Compiler/TypedIR.h"
#include "Runtime/VerificationBuffer.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace litrity
{

namespace
{

using Result = std::expected<void, std::string>;

[[nodiscard]] bool identifier(std::string_view value) noexcept
{
    return interop::isCanonicalHostIdentifier(value);
}

[[nodiscard]] bool providerName(std::string_view value) noexcept
{
    return interop::isCanonicalHostProvider(value);
}

void moduleComponents(std::string_view module, runtime::VerificationBuffer<std::string_view>& result)
{
    // Preflight charges one view per component, without overlapping growth buffers.
    result.resize(static_cast<std::size_t>(std::ranges::count(module, '.')) + 1);
    std::size_t begin = 0;
    std::size_t index = 0;
    while (begin <= module.size())
    {
        const std::size_t end = module.find('.', begin);
        const std::string_view component =
            module.substr(begin, end == std::string_view::npos ? module.size() - begin : end - begin);
        if (!identifier(component))
        {
            result.clear();
            return;
        }
        result[index++] = component;
        if (end == std::string_view::npos)
        {
            break;
        }
        begin = end + 1;
    }
}

[[nodiscard]] bool canonicalModule(std::string_view module) noexcept
{
    while (true)
    {
        const auto dot = module.find('.');
        if (!identifier(module.substr(0, dot)))
        {
            return false;
        }
        if (dot == std::string_view::npos)
        {
            return true;
        }
        module.remove_prefix(dot + 1);
    }
}

[[nodiscard]] bool localId(std::uint32_t id, std::size_t size, bool allowImported) noexcept
{
    if (id == std::numeric_limits<std::uint32_t>::max())
    {
        return false;
    }
    if (allowImported && (id & kBytecodeImportedIdMask) != 0)
    {
        return true;
    }
    return id <= kBytecodeLocalIdMaximum && id < size;
}

[[nodiscard]] bool metadataEqual(const IrTypeMetadata& left, const IrTypeMetadata& right) noexcept
{
    return left.type == right.type && left.enumType == right.enumType && left.structType == right.structType &&
           left.arrayType == right.arrayType && left.containerType == right.containerType &&
           left.referenceType == right.referenceType;
}

[[nodiscard]] const BytecodePublicNominalType*
findNominal(const BytecodeProgram& program, BytecodePublicNominalKind kind, std::uint32_t id) noexcept
{
    for (const BytecodePublicNominalType& nominal : program.publicNominalTypes)
    {
        if (nominal.kind == kind && nominal.typeId == id)
        {
            return &nominal;
        }
    }
    return nullptr;
}

[[nodiscard]] Result checkNoUnusedIds(
    const IrTypeMetadata& type, bool enumUsed, bool structUsed, bool arrayUsed, bool mapUsed, bool referenceUsed)
{
    if ((!enumUsed && type.enumType != kInvalidIrEnumId) || (!structUsed && type.structType != kInvalidIrStructId) ||
        (!arrayUsed && type.arrayType != kInvalidIrArrayId) ||
        (!mapUsed && type.containerType != kInvalidIrContainerId) ||
        (!referenceUsed && type.referenceType != kInvalidIrReferenceId))
    {
        return std::unexpected("public type metadata contains an ID for another type kind");
    }
    return {};
}

void appendDecimal(std::pmr::string& output, std::uint64_t value)
{
    char buffer[20];
    const auto converted = std::to_chars(std::begin(buffer), std::end(buffer), value);
    output.append(buffer, converted.ptr);
}

[[nodiscard]] std::expected<std::pmr::string, std::string>
typeToken(const BytecodeProgram& program,
          const IrTypeMetadata& type,
          bool allowImported,
          std::pmr::vector<std::pair<BytecodePublicNominalKind, std::uint32_t>>* usedNominals,
          std::pmr::memory_resource* resource = std::pmr::get_default_resource(),
          std::uint32_t depth = 0,
          std::uint64_t* remainingWork = nullptr)
{
    std::uint64_t localWork = std::uint64_t{4} * 1024U * 1024U;
    if (!remainingWork)
    {
        remainingWork = &localWork;
    }
    if (*remainingWork == 0)
    {
        return std::unexpected("public type graph exceeds its work limit");
    }
    --*remainingWork;
    if (depth > 128)
    {
        return std::unexpected("public type graph exceeds the recursion limit");
    }

    if (type.enumType != kInvalidIrEnumId)
    {
        if (!localId(type.enumType, program.enumTypes.size(), allowImported))
        {
            return std::unexpected("public type references an invalid enum ID");
        }
        if ((type.enumType & kBytecodeImportedIdMask) == 0 &&
            program.enumTypes[type.enumType].underlyingType != type.type)
        {
            return std::unexpected("public enum metadata has the wrong underlying value type");
        }
        if (auto ids = checkNoUnusedIds(type, true, false, false, false, false); !ids)
        {
            return std::unexpected(ids.error());
        }
        if ((type.enumType & kBytecodeImportedIdMask) == 0)
        {
            const auto library = program.enumTypes[type.enumType].libraryKind;
            if (library != runtime::LibraryEnumKind::None)
            {
                const auto token = runtime::libraryEnumToken(library);
                if (token.empty())
                {
                    return std::unexpected("unknown public library enum identity");
                }
                return std::pmr::string(token, resource);
            }
        }
        BytecodePublicNominalKind kind = BytecodePublicNominalKind::Enum;
        const BytecodePublicNominalType* nominal = nullptr;
        if ((type.enumType & kBytecodeImportedIdMask) == 0)
        {
            kind = program.enumTypes[type.enumType].isFlags ? BytecodePublicNominalKind::FlagsEnum
                                                            : BytecodePublicNominalKind::Enum;
            nominal = findNominal(program, kind, type.enumType);
        }
        else
        {
            const auto* enumeration = findNominal(program, BytecodePublicNominalKind::Enum, type.enumType);
            const auto* flags = findNominal(program, BytecodePublicNominalKind::FlagsEnum, type.enumType);
            if ((enumeration == nullptr) == (flags == nullptr))
            {
                return std::unexpected("imported public enum must have exactly one nominal kind");
            }
            nominal = enumeration != nullptr ? enumeration : flags;
            kind = enumeration != nullptr ? BytecodePublicNominalKind::Enum : BytecodePublicNominalKind::FlagsEnum;
        }
        if (nominal == nullptr)
        {
            return std::unexpected("public enum is missing its stable nominal identity");
        }
        if (usedNominals != nullptr)
        {
            usedNominals->emplace_back(kind, type.enumType);
        }
        runtime::VerificationBuffer<std::string_view> components(resource);
        moduleComponents(nominal->module, components);
        if (!providerName(nominal->provider) || components.empty() || !identifier(nominal->name))
        {
            return std::unexpected("public enum nominal identity is not canonical ASCII");
        }
        std::pmr::string token("nom_p", resource);
        appendDecimal(token, nominal->provider.size());
        token += '_';
        token += nominal->provider;
        token += "_m";
        appendDecimal(token, components.size());
        for (const std::string_view component : components)
        {
            token += "_n";
            appendDecimal(token, component.size());
            token += '_';
            token += component;
        }
        token += "_n";
        appendDecimal(token, nominal->name.size());
        token += '_';
        token += nominal->name;
        return token;
    }

    if (type.type == ValueType::Struct)
    {
        if (!localId(type.structType, program.structTypes.size(), allowImported))
        {
            return std::unexpected("public type references an invalid struct ID");
        }
        if (auto ids = checkNoUnusedIds(type, false, true, false, false, false); !ids)
        {
            return std::unexpected(ids.error());
        }
        if ((type.structType & kBytecodeImportedIdMask) == 0)
        {
            const auto library = program.structTypes[type.structType].libraryKind;
            if (library != runtime::LibraryStructKind::None)
            {
                const auto token = runtime::libraryStructToken(library);
                if (token.empty())
                {
                    return std::unexpected("unknown public library struct identity");
                }
                return std::pmr::string(token, resource);
            }
        }
        const auto* nominal = findNominal(program, BytecodePublicNominalKind::Struct, type.structType);
        if (nominal == nullptr)
        {
            return std::unexpected("public struct is missing its stable nominal identity");
        }
        if (usedNominals != nullptr)
        {
            usedNominals->emplace_back(BytecodePublicNominalKind::Struct, type.structType);
        }
        runtime::VerificationBuffer<std::string_view> components(resource);
        moduleComponents(nominal->module, components);
        if (!providerName(nominal->provider) || components.empty() || !identifier(nominal->name))
        {
            return std::unexpected("public struct nominal identity is not canonical ASCII");
        }
        std::pmr::string token("nom_p", resource);
        appendDecimal(token, nominal->provider.size());
        token += '_';
        token += nominal->provider;
        token += "_m";
        appendDecimal(token, components.size());
        for (const std::string_view component : components)
        {
            token += "_n";
            appendDecimal(token, component.size());
            token += '_';
            token += component;
        }
        token += "_n";
        appendDecimal(token, nominal->name.size());
        token += '_';
        token += nominal->name;
        return token;
    }

    if (type.type == ValueType::FixedArray || type.type == ValueType::DynamicArray)
    {
        if (!localId(type.arrayType, program.arrayTypes.size(), allowImported))
        {
            return std::unexpected("public type references an invalid array ID");
        }
        if (auto ids = checkNoUnusedIds(type, false, false, true, false, false); !ids)
        {
            return std::unexpected(ids.error());
        }
        if ((type.arrayType & kBytecodeImportedIdMask) != 0)
        {
            return std::unexpected("an unresolved imported structural type cannot be canonicalized");
        }
        const BytecodeArrayType& array = program.arrayTypes[type.arrayType];
        if (array.dynamic != (type.type == ValueType::DynamicArray) || (array.dynamic && array.length != 0) ||
            (!array.dynamic && array.length == 0))
        {
            return std::unexpected("public array metadata is inconsistent");
        }
        auto element =
            typeToken(program, array.element, allowImported, usedNominals, resource, depth + 1, remainingWork);
        if (!element)
        {
            return std::unexpected(element.error());
        }
        std::pmr::string token(array.dynamic ? "dyn_" : "fix", resource);
        if (!array.dynamic)
        {
            appendDecimal(token, array.length);
            token += '_';
        }
        if (static_cast<std::uint64_t>(token.size()) + element->size() >
            runtime::physicalSizeLimit(std::uint64_t{1024} * 1024U))
        {
            return std::unexpected("public type token exceeds its byte limit");
        }
        token += *element;
        return token;
    }

    if (type.type == ValueType::Container)
    {
        if (!localId(type.containerType, program.containerTypes.size(), allowImported))
        {
            return std::unexpected("public type references an invalid map ID");
        }
        if (auto ids = checkNoUnusedIds(type, false, false, false, true, false); !ids)
        {
            return std::unexpected(ids.error());
        }
        if ((type.containerType & kBytecodeImportedIdMask) != 0)
        {
            return std::unexpected("an unresolved imported structural type cannot be canonicalized");
        }
        const BytecodeContainerType& map = program.containerTypes[type.containerType];
        if (!isValidContainerKind(map.kind))
        {
            return std::unexpected("public container signature has an invalid family");
        }
        const bool hasKey = isMapContainerKind(map.kind);
        if (!hasKey && map.key != IrTypeMetadata{})
        {
            return std::unexpected("public unary container has unexpected key metadata");
        }
        std::pmr::string key(resource);
        if (hasKey)
        {
            auto encodedKey =
                typeToken(program, map.key, allowImported, usedNominals, resource, depth + 1, remainingWork);
            if (!encodedKey)
            {
                return std::unexpected(encodedKey.error());
            }
            key = std::move(*encodedKey);
        }
        auto value = typeToken(program, map.value, allowImported, usedNominals, resource, depth + 1, remainingWork);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        const auto kind = static_cast<std::uint32_t>(map.kind);
        const std::size_t prefix = map.kind == ContainerKind::FlatMap ? 5U : 5U + (kind >= 10U) + hasKey;
        if (static_cast<std::uint64_t>(key.size()) + value->size() >
            runtime::physicalSizeLimit(std::uint64_t{1024} * 1024U) - prefix)
        {
            return std::unexpected("public type token exceeds its byte limit");
        }
        std::pmr::string token(resource);
        token.reserve(prefix + key.size() + value->size());
        if (map.kind == ContainerKind::FlatMap)
        {
            token += "map_";
        }
        else
        {
            token += "con";
            if (kind >= 10U)
            {
                token += '1';
            }
            token += static_cast<char>('0' + kind % 10U);
            token += '_';
        }
        if (hasKey)
        {
            token += key;
            token += '_';
        }
        token += *value;
        return token;
    }

    if (type.type == ValueType::Reference)
    {
        return std::unexpected("reference is legal only as a top-level invocation mode");
    }
    if (type.type == ValueType::Void || type.type == ValueType::Invalid || isStringViewType(type.type))
    {
        return std::unexpected("value type is not supported by the module interface signature");
    }
    if (auto ids = checkNoUnusedIds(type, false, false, false, false, false); !ids)
    {
        return std::unexpected(ids.error());
    }

    switch (type.type)
    {
    case ValueType::Bool:
        return std::pmr::string("b8", resource);
    case ValueType::I8:
        return std::pmr::string("i8", resource);
    case ValueType::I16:
        return std::pmr::string("i16", resource);
    case ValueType::I32:
        return std::pmr::string("i32", resource);
    case ValueType::I64:
        return std::pmr::string("i64", resource);
    case ValueType::U8:
        return std::pmr::string("u8", resource);
    case ValueType::U16:
        return std::pmr::string("u16", resource);
    case ValueType::U32:
        return std::pmr::string("u32", resource);
    case ValueType::U64:
        return std::pmr::string("u64", resource);
    case ValueType::F32:
        return std::pmr::string("f32", resource);
    case ValueType::F64:
        return std::pmr::string("f64", resource);
    case ValueType::Char:
        return std::pmr::string("c32", resource);
    case ValueType::String:
        return std::pmr::string("str", resource);
    default:
        return std::unexpected("value type is not supported by the module interface signature");
    }
}

struct SignatureHead
{
    std::string_view module;
    std::string_view owner;
    std::string_view function;
};

// Match the metadata against the stored spelling without allocating a second signature.
// Retain a mismatch while validating the remaining argument and return metadata.
class SignatureMatch
{
public:
    explicit SignatureMatch(std::string_view remaining) noexcept
        : remaining_(remaining)
    {
    }

    void consume(std::string_view text) noexcept
    {
        if (remaining_.starts_with(text))
        {
            remaining_.remove_prefix(text.size());
        }
        else
        {
            matched_ = false;
        }
    }

    [[nodiscard]] bool complete() const noexcept
    {
        return matched_ && remaining_.empty();
    }

private:
    std::string_view remaining_;
    bool matched_ = true;
};

[[nodiscard]] std::expected<SignatureHead, std::string> signatureHead(std::string_view signature)
{
    const std::size_t separator = signature.find("::");
    const std::size_t open = signature.find('(', separator == std::string_view::npos ? 0 : separator + 2);
    if (separator == std::string_view::npos || open == std::string_view::npos || separator == 0 ||
        open <= separator + 2 || signature.find("::", separator + 2) != std::string_view::npos)
    {
        return std::unexpected("public function signature has an invalid callable head");
    }
    const std::string_view module = signature.substr(0, separator);
    const std::string_view callable = signature.substr(separator + 2, open - separator - 2);
    const std::size_t dot = callable.find('.');
    SignatureHead result{.module = module};
    if (dot == std::string_view::npos)
    {
        result.function = callable;
    }
    else
    {
        if (callable.find('.', dot + 1) != std::string_view::npos)
        {
            return std::unexpected("public function signature has an invalid method head");
        }
        result.owner = callable.substr(0, dot);
        result.function = callable.substr(dot + 1);
    }
    if (!canonicalModule(result.module) || !identifier(result.function) ||
        (!result.owner.empty() && !identifier(result.owner)))
    {
        return std::unexpected("public function signature head is not canonical ASCII");
    }
    return result;
}

[[nodiscard]] IrTypeMetadata registerMetadata(const BytecodeProgram& program, IrRegister reg)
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

[[nodiscard]] bool nominalLess(const BytecodePublicNominalType& left, const BytecodePublicNominalType& right) noexcept
{
    if (left.provider != right.provider)
    {
        return left.provider < right.provider;
    }
    if (left.module != right.module)
    {
        return left.module < right.module;
    }
    if (left.name != right.name)
    {
        return left.name < right.name;
    }
    if (left.kind != right.kind)
    {
        return static_cast<std::uint8_t>(left.kind) < static_cast<std::uint8_t>(right.kind);
    }
    return left.typeId < right.typeId;
}

} // namespace

std::expected<void, std::string>
buildBytecodePublicMetadata(const TypedProgram& typed, BytecodeProgram& program, std::uint32_t rootProject)
{
    auto* resource = program.publicFunctions.get_allocator().resource();
    auto exposed = buildPublicInterface(typed, rootProject, resource);
    if (!exposed)
    {
        if (exposed.error().kind == PublicInterfaceErrorKind::OutOfMemory)
        {
            throw std::bad_alloc{};
        }
        if (exposed.error().kind == PublicInterfaceErrorKind::ResourceLimit)
        {
            throw std::length_error(exposed.error().message);
        }
        return std::unexpected(exposed.error().message);
    }
    program.publicFunctions = std::move(exposed->functions);
    program.publicNominalTypes = std::move(exposed->nominalTypes);
    return verifyBytecodePublicMetadata(program, false, resource);
}

std::expected<void, std::string>
verifyBytecodePublicMetadata(const BytecodeProgram& program, bool allowImportedIds, std::pmr::memory_resource* resource)
{
    if (!resource)
    {
        return std::unexpected("null public metadata allocation resource");
    }
    const std::size_t registerCount = program.registerTypes.size();
    if (program.registerEnumTypes.size() != registerCount || program.registerStructTypes.size() != registerCount ||
        program.registerArrayTypes.size() != registerCount || program.registerContainerTypes.size() != registerCount ||
        program.registerReferenceTypes.size() != registerCount)
    {
        return std::unexpected("public metadata cannot inspect inconsistent register type arrays");
    }

    for (std::size_t index = 0; index < program.publicNominalTypes.size(); ++index)
    {
        const BytecodePublicNominalType& nominal = program.publicNominalTypes[index];
        if (nominal.kind != BytecodePublicNominalKind::Enum && nominal.kind != BytecodePublicNominalKind::FlagsEnum &&
            nominal.kind != BytecodePublicNominalKind::Struct)
        {
            return std::unexpected("public nominal table contains an invalid kind");
        }
        if (!providerName(nominal.provider) || !canonicalModule(nominal.module) || !identifier(nominal.name))
        {
            return std::unexpected("public nominal identity is not canonical ASCII");
        }
        if (nominal.kind == BytecodePublicNominalKind::Struct)
        {
            if (!localId(nominal.typeId, program.structTypes.size(), allowImportedIds))
            {
                return std::unexpected("public nominal table references an invalid struct ID");
            }
        }
        else
        {
            if (!localId(nominal.typeId, program.enumTypes.size(), allowImportedIds))
            {
                return std::unexpected("public nominal table references an invalid enum ID");
            }
            if ((nominal.typeId & kBytecodeImportedIdMask) == 0 &&
                program.enumTypes[nominal.typeId].isFlags != (nominal.kind == BytecodePublicNominalKind::FlagsEnum))
            {
                return std::unexpected("public enum nominal kind does not match its domain");
            }
        }
        if (index != 0 && !nominalLess(program.publicNominalTypes[index - 1], nominal))
        {
            return std::unexpected("public nominal table is duplicate or not canonical");
        }
        if (!nominal.hasMemberNames && !nominal.memberNames.empty())
        {
            return std::unexpected("legacy nominal identity unexpectedly carries member names");
        }
        if (nominal.hasMemberNames)
        {
            std::pmr::vector<std::string_view> names(resource);
            std::string_view remaining(nominal.memberNames);
            names.reserve(static_cast<std::size_t>(std::ranges::count(remaining, '\0')));
            while (!remaining.empty())
            {
                const auto end = remaining.find('\0');
                if (end == std::string_view::npos || !identifier(remaining.substr(0, end)))
                {
                    return std::unexpected("public member names are not canonical terminated identifiers");
                }
                names.push_back(remaining.substr(0, end));
                remaining.remove_prefix(end + 1);
            }
            if ((nominal.typeId & kBytecodeImportedIdMask) == 0)
            {
                const auto expected = nominal.kind == BytecodePublicNominalKind::Struct
                                          ? program.structTypes[nominal.typeId].fields.size()
                                          : program.enumTypes[nominal.typeId].values.size();
                if (names.size() != expected)
                {
                    return std::unexpected("public member names do not match the type member count");
                }
            }
            std::ranges::sort(names);
            if (std::ranges::adjacent_find(names) != names.end())
            {
                return std::unexpected("public member names contain a duplicate");
            }
        }
    }

    std::pmr::vector<std::pair<BytecodePublicNominalKind, std::uint32_t>> usedNominals(resource);
    for (std::size_t index = 0; index < program.publicFunctions.size(); ++index)
    {
        const BytecodePublicFunction& publicFunction = program.publicFunctions[index];
        if (index != 0 && program.publicFunctions[index - 1].canonicalSignature >= publicFunction.canonicalSignature)
        {
            return std::unexpected("public function table is duplicate or not canonical");
        }
        if (publicFunction.function >= program.functions.size())
        {
            return std::unexpected("public function references an invalid function ID");
        }
        if (publicFunction.function == program.entryFunction || publicFunction.function == program.initializerFunction)
        {
            return std::unexpected("entry and initializer functions cannot appear in the public function table");
        }
        if (publicFunction.kind < BytecodePublicFunctionKind::Free ||
            publicFunction.kind > BytecodePublicFunctionKind::ConstInstanceMethod)
        {
            return std::unexpected("public function has an invalid callable kind");
        }
        auto head = signatureHead(publicFunction.canonicalSignature);
        if (!head)
        {
            return std::unexpected(head.error());
        }
        const BytecodeFunction& target = program.functions[publicFunction.function];
        if (target.isInitializerDispatcher)
        {
            return std::unexpected("initializer dispatchers cannot appear in the public function table");
        }
        const auto execution = target.concurrency ? target.concurrency->kind : FunctionKind::Ordinary;
        if (publicFunction.executionKind > FunctionKind::Generator || publicFunction.executionKind != execution)
        {
            return std::unexpected("public execution kind does not match its bytecode function");
        }
        if (head->function != target.name)
        {
            return std::unexpected("public signature name does not match its bytecode function");
        }

        const bool method = publicFunction.kind != BytecodePublicFunctionKind::Free;
        const bool instance = publicFunction.kind == BytecodePublicFunctionKind::MutableInstanceMethod ||
                              publicFunction.kind == BytecodePublicFunctionKind::ConstInstanceMethod;
        if (method != (publicFunction.ownerStruct != kInvalidIrStructId) || method != !head->owner.empty())
        {
            return std::unexpected("public method owner metadata is inconsistent");
        }
        if (method)
        {
            if (!localId(publicFunction.ownerStruct, program.structTypes.size(), allowImportedIds))
            {
                return std::unexpected("public method has an invalid owner struct ID");
            }
            const auto* owner = findNominal(program, BytecodePublicNominalKind::Struct, publicFunction.ownerStruct);
            if (owner == nullptr || owner->name != head->owner || owner->module != head->module)
            {
                return std::unexpected("public method owner identity is inconsistent");
            }
            usedNominals.emplace_back(BytecodePublicNominalKind::Struct, publicFunction.ownerStruct);
        }

        if (publicFunction.returnType.type == ValueType::Void)
        {
            const IrTypeMetadata expected{.type = ValueType::Void};
            if (!metadataEqual(publicFunction.returnType, expected) || target.returnType != ValueType::Void)
            {
                return std::unexpected("public void return metadata is inconsistent");
            }
        }
        else
        {
            auto token = typeToken(program, publicFunction.returnType, allowImportedIds, &usedNominals, resource);
            if (!token)
            {
                return std::unexpected(token.error());
            }
            if (target.returnType != publicFunction.returnType.type ||
                target.returnEnumType != publicFunction.returnType.enumType ||
                target.returnStructType != publicFunction.returnType.structType ||
                target.returnArrayType != publicFunction.returnType.arrayType ||
                target.returnContainerType != publicFunction.returnType.containerType)
            {
                return std::unexpected("public return metadata does not match its function");
            }
        }

        const std::size_t expectedArguments = target.parameterRegisters.size();
        if (publicFunction.arguments.size() != expectedArguments)
        {
            return std::unexpected("public invocation argument count does not match its function");
        }
        SignatureMatch spelling(std::string_view(publicFunction.canonicalSignature).substr(head->module.size()));
        spelling.consume("::");
        if (method)
        {
            spelling.consume(head->owner);
            spelling.consume(".");
        }
        spelling.consume(target.name);
        spelling.consume("(");
        const std::size_t firstDeclared = instance ? 1U : 0U;
        for (std::size_t argumentIndex = 0; argumentIndex < publicFunction.arguments.size(); ++argumentIndex)
        {
            const BytecodePublicArgument& argument = publicFunction.arguments[argumentIndex];
            const IrRegister reg = target.parameterRegisters[argumentIndex];
            if (reg >= program.registerTypes.size())
            {
                return std::unexpected("public function parameter register is invalid");
            }

            if (argumentIndex < firstDeclared)
            {
                const auto expectedMode = publicFunction.kind == BytecodePublicFunctionKind::ConstInstanceMethod
                                              ? BytecodePublicArgumentMode::ConstReceiver
                                              : BytecodePublicArgumentMode::MutableReceiver;
                if (argument.mode != expectedMode || argument.type.type != ValueType::Struct ||
                    argument.type.structType != publicFunction.ownerStruct)
                {
                    return std::unexpected("public instance receiver metadata is inconsistent");
                }
            }
            else if (argument.mode != BytecodePublicArgumentMode::Value &&
                     argument.mode != BytecodePublicArgumentMode::MutableReference &&
                     argument.mode != BytecodePublicArgumentMode::ConstReference)
            {
                return std::unexpected("public declared argument has an invalid mode");
            }

            if (argument.mode == BytecodePublicArgumentMode::Value)
            {
                const IrTypeMetadata actual = registerMetadata(program, reg);
                if (actual.type != argument.type.type || actual.enumType != argument.type.enumType ||
                    actual.structType != argument.type.structType || actual.arrayType != argument.type.arrayType ||
                    actual.containerType != argument.type.containerType ||
                    actual.referenceType != kInvalidIrReferenceId)
                {
                    return std::unexpected("public value argument does not match its parameter register");
                }
            }
            else
            {
                if (program.registerTypes[reg] != ValueType::Reference ||
                    program.registerReferenceTypes[reg] >= program.referenceTypes.size())
                {
                    return std::unexpected("public borrowed argument is not a reference parameter");
                }
                const BytecodeReferenceType& reference = program.referenceTypes[program.registerReferenceTypes[reg]];
                const bool readOnly = argument.mode == BytecodePublicArgumentMode::ConstReference ||
                                      argument.mode == BytecodePublicArgumentMode::ConstReceiver;
                if (reference.readOnly != readOnly || !metadataEqual(reference.target, argument.type))
                {
                    return std::unexpected("public borrowed argument does not match its reference parameter");
                }
            }

            auto token = typeToken(program, argument.type, allowImportedIds, &usedNominals, resource);
            if (!token)
            {
                return std::unexpected(token.error());
            }
            if (argumentIndex >= firstDeclared)
            {
                if (argumentIndex != firstDeclared)
                {
                    spelling.consume(",");
                }
                if (argument.mode == BytecodePublicArgumentMode::MutableReference)
                {
                    spelling.consume("ref_");
                }
                if (argument.mode == BytecodePublicArgumentMode::ConstReference)
                {
                    spelling.consume("cref_");
                }
                spelling.consume(*token);
            }
        }
        spelling.consume(")->");
        if (publicFunction.returnType.type == ValueType::Void)
        {
            spelling.consume("v");
        }
        else
        {
            auto token = typeToken(program, publicFunction.returnType, allowImportedIds, nullptr, resource);
            if (!token)
            {
                return std::unexpected(token.error());
            }
            spelling.consume(*token);
        }
        if (!spelling.complete())
        {
            return std::unexpected("public function signature is not the canonical typed spelling");
        }
    }

    // Host imports are ordered by call-site IDs, not signature order. Sort
    // borrowed keys only for duplicate/return-only-overload rejection.
    if (program.hostBindings.size() > 65'536)
    {
        return std::unexpected("too many host imports");
    }
    std::pmr::vector<std::string_view> hostKeys(resource);
    hostKeys.reserve(program.hostBindings.size());
    for (const auto& binding : program.hostBindings)
    {
        if (binding.provider.size() > std::uint64_t{1024} * 1024U ||
            binding.signature.size() > std::uint64_t{1024} * 1024U || binding.parameters.size() > 1024 ||
            !providerName(binding.provider) || !isCanonicalHostSignature(binding.signature))
        {
            return std::unexpected("host import identity is not canonical or exceeds limits");
        }
        if (!interop::supportsHostEffects(binding.executor, binding.effects))
        {
            return std::unexpected("host import requires unsupported effects or executor");
        }
        auto head = signatureHead(binding.signature);
        if (!head || !head->owner.empty())
        {
            return std::unexpected("host import has an invalid or unsupported owner");
        }
        SignatureMatch spelling(std::string_view(binding.signature).substr(head->module.size()));
        spelling.consume("::");
        spelling.consume(head->function);
        spelling.consume("(");
        for (std::size_t index = 0; index < binding.parameters.size(); ++index)
        {
            if (index != 0)
            {
                spelling.consume(",");
            }
            auto type = binding.parameters[index];
            if (type.type == ValueType::Reference)
            {
                if (auto ids = checkNoUnusedIds(type, false, false, false, false, true); !ids)
                {
                    return std::unexpected(ids.error());
                }
                if (type.referenceType >= program.referenceTypes.size())
                {
                    return std::unexpected("host parameter reference ID is invalid");
                }
                const auto& reference = program.referenceTypes[type.referenceType];
                spelling.consume(reference.readOnly ? "cref_" : "ref_");
                type = reference.target;
            }
            auto token = typeToken(program, type, allowImportedIds, &usedNominals, resource);
            if (!token)
            {
                return std::unexpected(token.error());
            }
            spelling.consume(*token);
        }
        spelling.consume(")->");
        if (binding.result.type == ValueType::Void)
        {
            if (!metadataEqual(binding.result, IrTypeMetadata{.type = ValueType::Void}))
            {
                return std::unexpected("host void result contains unrelated type IDs");
            }
            spelling.consume("v");
        }
        else
        {
            auto token = typeToken(program, binding.result, allowImportedIds, &usedNominals, resource);
            if (!token)
            {
                return std::unexpected(token.error());
            }
            spelling.consume(*token);
        }
        if (!spelling.complete())
        {
            return std::unexpected("host import signature does not match its exact type metadata");
        }
        const std::string_view signature(binding.signature);
        hostKeys.push_back(signature.substr(0, signature.rfind(")->") + 1));
    }
    std::sort(hostKeys.begin(), hostKeys.end());
    if (std::adjacent_find(hostKeys.begin(), hostKeys.end()) != hostKeys.end())
    {
        return std::unexpected("host import contains a duplicate or conflicting call identity");
    }

    // Public nominal reachability includes fields, not just the signature's
    // outer nominal token. Inspect each local struct once; recursive value
    // graphs and duplicate references cannot cause unbounded traversal.
    std::pmr::vector<bool> visitedStructs(program.structTypes.size(), false, resource);
    std::uint64_t fieldWork = 0;
    for (std::size_t index = 0; index < usedNominals.size(); ++index)
    {
        if (index > std::uint64_t{4} * 1024U * 1024U)
        {
            return std::unexpected("public nominal traversal exceeds its work limit");
        }
        const auto [kind, id] = usedNominals[index];
        if (kind != BytecodePublicNominalKind::Struct || (id & kBytecodeImportedIdMask) != 0)
        {
            continue;
        }
        if (id >= program.structTypes.size())
        {
            return std::unexpected("public field has an invalid struct ID");
        }
        if (visitedStructs[id])
        {
            continue;
        }
        visitedStructs[id] = true;
        const auto& structure = program.structTypes[id];
        for (const auto& field : structure.fields)
        {
            if (++fieldWork > std::uint64_t{4} * 1024U * 1024U)
            {
                return std::unexpected("public field traversal exceeds its work limit");
            }
            auto token = typeToken(program, field, allowImportedIds, &usedNominals, resource);
            if (!token)
            {
                return std::unexpected(token.error());
            }
        }
    }

    std::sort(usedNominals.begin(), usedNominals.end());
    usedNominals.erase(std::unique(usedNominals.begin(), usedNominals.end()), usedNominals.end());
    if (usedNominals.size() != program.publicNominalTypes.size())
    {
        return std::unexpected("public nominal table contains an unused identity");
    }
    for (const BytecodePublicNominalType& nominal : program.publicNominalTypes)
    {
        if (!std::binary_search(usedNominals.begin(), usedNominals.end(), std::pair{nominal.kind, nominal.typeId}))
        {
            return std::unexpected("public nominal table contains an unused identity");
        }
    }
    return {};
}

} // namespace litrity
