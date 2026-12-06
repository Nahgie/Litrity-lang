#include "Runtime/OperationFailure.h"
#include "Bytecode/BytecodeLinkInterface.h"

#include "Bytecode/BytecodeLinker.h"
#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace litrity
{

namespace
{

using InterfaceResult = std::expected<runtime::ResourceVector<std::byte>, BytecodeLinkInterfaceError>;

BytecodeLinkInterfaceError
makeError(std::string message, BytecodeLinkInterfaceErrorKind kind = BytecodeLinkInterfaceErrorKind::ValidationFailed)
{
    return BytecodeLinkInterfaceError{
        .message = std::move(message),
        .kind = kind,
    };
}

constexpr BytecodeLinkInterfaceError makeNonAllocatingError(BytecodeLinkInterfaceErrorKind kind) noexcept
{
    return BytecodeLinkInterfaceError{.kind = kind};
}

BytecodeLinkInterfaceErrorKind interfaceErrorKind(BytecodeLinkErrorKind kind) noexcept
{
    switch (kind)
    {
    case BytecodeLinkErrorKind::ValidationFailed:
        return BytecodeLinkInterfaceErrorKind::ValidationFailed;
    case BytecodeLinkErrorKind::ResourceLimitExceeded:
        return BytecodeLinkInterfaceErrorKind::ResourceLimitExceeded;
    case BytecodeLinkErrorKind::OutOfMemory:
        return BytecodeLinkInterfaceErrorKind::OutOfMemory;
    case BytecodeLinkErrorKind::InternalFailure:
        return BytecodeLinkInterfaceErrorKind::InternalFailure;
    }
    return BytecodeLinkInterfaceErrorKind::InternalFailure;
}

bool checkedAdd(std::uint64_t& total, std::uint64_t value) noexcept
{
    if (total > std::numeric_limits<std::uint64_t>::max() - value)
    {
        return false;
    }
    total += value;
    return true;
}

std::uint32_t encodeValueType(ValueType type) noexcept
{
    switch (type)
    {
    case ValueType::Invalid:
        return 0;
    case ValueType::Void:
        return 1;
    case ValueType::Bool:
        return 2;
    case ValueType::I8:
        return 3;
    case ValueType::I16:
        return 4;
    case ValueType::I32:
        return 5;
    case ValueType::I64:
        return 6;
    case ValueType::U8:
        return 7;
    case ValueType::U16:
        return 8;
    case ValueType::U32:
        return 9;
    case ValueType::U64:
        return 10;
    case ValueType::F32:
        return 11;
    case ValueType::F64:
        return 12;
    case ValueType::Char:
        return 13;
    case ValueType::String:
        return 14;
    case ValueType::StringBytesView:
        return 15;
    case ValueType::StringCodepointsView:
        return 16;
    case ValueType::Struct:
        return 17;
    case ValueType::FixedArray:
        return 18;
    case ValueType::DynamicArray:
        return 19;
    case ValueType::Container:
        return 20;
    case ValueType::Reference:
        return 21;
    case ValueType::StringGraphemesView:
        return 22;
    }
    return std::numeric_limits<std::uint32_t>::max();
}

bool validNominalId(std::uint32_t id) noexcept
{
    return id != std::numeric_limits<std::uint32_t>::max();
}

bool validLocalStructuralId(std::uint32_t id) noexcept
{
    return id <= kBytecodeLocalIdMaximum;
}

bool noStructuralIds(const IrTypeMetadata& type) noexcept
{
    return type.structType == kInvalidIrStructId && type.arrayType == kInvalidIrArrayId &&
           type.containerType == kInvalidIrContainerId && type.referenceType == kInvalidIrReferenceId;
}

bool validateType(const IrTypeMetadata& type, bool allowInvalid, bool allowVoid) noexcept
{
    if (encodeValueType(type.type) == std::numeric_limits<std::uint32_t>::max())
    {
        return false;
    }

    if (type.type == ValueType::Invalid)
    {
        return allowInvalid && type.enumType == kInvalidIrEnumId && noStructuralIds(type);
    }
    if (type.type == ValueType::Void)
    {
        return allowVoid && type.enumType == kInvalidIrEnumId && noStructuralIds(type);
    }

    if (type.enumType != kInvalidIrEnumId && (!isIntegerType(type.type) || !validNominalId(type.enumType)))
    {
        return false;
    }

    switch (type.type)
    {
    case ValueType::Struct:
        return type.enumType == kInvalidIrEnumId && validNominalId(type.structType) &&
               type.arrayType == kInvalidIrArrayId && type.containerType == kInvalidIrContainerId &&
               type.referenceType == kInvalidIrReferenceId;
    case ValueType::FixedArray:
    case ValueType::DynamicArray:
        return type.enumType == kInvalidIrEnumId && type.structType == kInvalidIrStructId &&
               validLocalStructuralId(type.arrayType) && type.containerType == kInvalidIrContainerId &&
               type.referenceType == kInvalidIrReferenceId;
    case ValueType::Container:
        return type.enumType == kInvalidIrEnumId && type.structType == kInvalidIrStructId &&
               type.arrayType == kInvalidIrArrayId && validLocalStructuralId(type.containerType) &&
               type.referenceType == kInvalidIrReferenceId;
    case ValueType::Reference:
        return type.enumType == kInvalidIrEnumId && type.structType == kInvalidIrStructId &&
               type.arrayType == kInvalidIrArrayId && type.containerType == kInvalidIrContainerId &&
               validLocalStructuralId(type.referenceType);
    default:
        return noStructuralIds(type);
    }
}

struct Writer
{
    runtime::ResourceVector<std::byte> bytes;

    void u32(std::uint32_t value)
    {
        for (std::uint32_t shift = 0; shift < 32; shift += 8)
        {
            bytes.push_back(static_cast<std::byte>(value >> shift));
        }
    }

    void u64(std::uint64_t value)
    {
        for (std::uint32_t shift = 0; shift < 64; shift += 8)
        {
            bytes.push_back(static_cast<std::byte>(value >> shift));
        }
    }

    void text(std::string_view value)
    {
        const auto data = std::as_bytes(std::span(value.data(), value.size()));
        bytes.insert(bytes.end(), data.begin(), data.end());
    }

    void type(const IrTypeMetadata& value)
    {
        u32(encodeValueType(value.type));
        u32(value.enumType);
        u32(value.structType);
        u32(value.arrayType);
        u32(value.containerType);
        u32(value.referenceType);
    }
};

std::expected<std::uint64_t, BytecodeLinkInterfaceError>
validateNames(std::span<const BytecodeLinkNamedType> values, std::uint64_t fixedBytes, const BytecodeFileLimits& limits)
{
    if (values.size() > limits.maximumEntriesPerTable || values.size() > std::numeric_limits<std::uint32_t>::max())
    {
        return std::unexpected(makeError("link interface entry count exceeds the configured limit",
                                         BytecodeLinkInterfaceErrorKind::ResourceLimitExceeded));
    }
    std::uint64_t size = fixedBytes;
    std::uint64_t textBytes = 0;
    for (const BytecodeLinkNamedType& value : values)
    {
        if (!unicode::isValidUtf8(value.name) || value.name.size() > std::numeric_limits<std::uint32_t>::max() ||
            !validateType(value.type, false, false))
        {
            return std::unexpected(makeError("link interface contains an invalid name or type"));
        }
        if (!checkedAdd(textBytes, value.name.size()) || textBytes > limits.maximumStringBytes ||
            !checkedAdd(size, 28) || !checkedAdd(size, value.name.size()))
        {
            return std::unexpected(makeError("link interface exceeds its configured size limit",
                                             BytecodeLinkInterfaceErrorKind::ResourceLimitExceeded));
        }
    }
    if (size > std::numeric_limits<std::uint32_t>::max() || size > std::numeric_limits<std::size_t>::max())
    {
        return std::unexpected(makeError("link interface exceeds the format or host size limit",
                                         BytecodeLinkInterfaceErrorKind::ResourceLimitExceeded));
    }
    return size;
}

template <typename Build>
InterfaceResult buildInterface(std::uint64_t size, std::pmr::memory_resource* resource, Build&& build)
{
    try
    {
        if (!resource)
        {
            return std::unexpected(makeNonAllocatingError(BytecodeLinkInterfaceErrorKind::InternalFailure));
        }
        Writer writer{.bytes = runtime::ResourceVector<std::byte>(runtime::ResourceAllocator<std::byte>(resource))};
        writer.bytes.reserve(static_cast<std::size_t>(size));
        build(writer);
        return std::move(writer.bytes);
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeLinkInterfaceErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeLinkInterfaceErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeLinkInterfaceErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(makeNonAllocatingError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkInterfaceErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkInterfaceErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkInterfaceErrorKind::InternalFailure));
    }
}

template <typename Operation> InterfaceResult containInterfaceBoundary(Operation&& operation) noexcept
{
    try
    {
        return std::forward<Operation>(operation)();
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeLinkInterfaceErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeLinkInterfaceErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeLinkInterfaceErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(makeNonAllocatingError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkInterfaceErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkInterfaceErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkInterfaceErrorKind::InternalFailure));
    }
}

} // namespace

InterfaceResult encodeBytecodeFunctionLinkInterface(IrTypeMetadata returnType,
                                                    std::optional<IrTypeMetadata> ownerType,
                                                    std::span<const BytecodeLinkNamedType> parameters,
                                                    BytecodeFileLimits limits) noexcept
{
    return containInterfaceBoundary(
        [&]() -> InterfaceResult
        {
            if (!validateType(returnType, false, true) ||
                (ownerType && (!validateType(*ownerType, false, false) || ownerType->type != ValueType::Struct)))
            {
                return std::unexpected(makeError("function link interface contains an invalid return or owner type"));
            }
            auto size = validateNames(parameters, 52, limits);
            if (!size)
            {
                return std::unexpected(size.error());
            }
            return buildInterface(*size,
                                  limits.memoryResource,
                                  [&](Writer& writer)
                                  {
                                      writer.type(returnType);
                                      writer.type(ownerType.value_or(IrTypeMetadata{}));
                                      writer.u32(static_cast<std::uint32_t>(parameters.size()));
                                      for (const BytecodeLinkNamedType& parameter : parameters)
                                      {
                                          writer.u32(static_cast<std::uint32_t>(parameter.name.size()));
                                          writer.text(parameter.name);
                                          writer.type(parameter.type);
                                      }
                                  });
        });
}

InterfaceResult encodeBytecodeGlobalLinkInterface(IrTypeMetadata valueType, BytecodeFileLimits limits) noexcept
{
    return containInterfaceBoundary(
        [&]() -> InterfaceResult
        {
            if (!validateType(valueType, false, false))
            {
                return std::unexpected(makeError("global link interface type is invalid"));
            }
            return buildInterface(24,
                                  limits.memoryResource,
                                  [&](Writer& writer)
                                  {
                                      writer.type(valueType);
                                  });
        });
}

InterfaceResult encodeBytecodeEnumLinkInterface(ValueType underlyingType,
                                                bool isFlags,
                                                std::span<const BytecodeLinkEnumMember> members,
                                                BytecodeFileLimits limits) noexcept
{
    return containInterfaceBoundary(
        [&]() -> InterfaceResult
        {
            if (!isIntegerType(underlyingType) || members.size() > limits.maximumEntriesPerTable ||
                members.size() > std::numeric_limits<std::uint32_t>::max())
            {
                return std::unexpected(makeError("enum link interface header exceeds the canonical contract"));
            }
            std::uint64_t size = 16;
            std::uint64_t textBytes = 0;
            for (const BytecodeLinkEnumMember& member : members)
            {
                if (!unicode::isValidUtf8(member.name) ||
                    member.name.size() > std::numeric_limits<std::uint32_t>::max() ||
                    !checkedAdd(textBytes, member.name.size()) || textBytes > limits.maximumStringBytes ||
                    !checkedAdd(size, 12) || !checkedAdd(size, member.name.size()))
                {
                    return std::unexpected(makeError("enum link interface member exceeds the canonical contract"));
                }
            }
            if (size > std::numeric_limits<std::uint32_t>::max() || size > std::numeric_limits<std::size_t>::max())
            {
                return std::unexpected(makeError("enum link interface is too large",
                                                 BytecodeLinkInterfaceErrorKind::ResourceLimitExceeded));
            }

            return buildInterface(size,
                                  limits.memoryResource,
                                  [&](Writer& writer)
                                  {
                                      writer.u32(encodeValueType(underlyingType));
                                      writer.u32(isFlags ? 1U : 0U);
                                      writer.u32(static_cast<std::uint32_t>(members.size()));
                                      writer.u32(0);
                                      for (const BytecodeLinkEnumMember& member : members)
                                      {
                                          writer.u32(static_cast<std::uint32_t>(member.name.size()));
                                          writer.text(member.name);
                                          writer.u64(member.value);
                                      }
                                  });
        });
}

InterfaceResult encodeBytecodeStructLinkInterface(std::span<const BytecodeLinkNamedType> fields,
                                                  BytecodeFileLimits limits,
                                                  interop::HostObjectType hostObject) noexcept
{
    return containInterfaceBoundary(
        [&]() -> InterfaceResult
        {
            if (!interop::validHostObjectType(hostObject) ||
                (hostObject.kind != interop::HostObjectKind::None && !fields.empty()))
            {
                return std::unexpected(makeError("invalid opaque host object link contract"));
            }
            auto size = validateNames(fields, 8, limits);
            if (!size)
            {
                return std::unexpected(size.error());
            }
            return buildInterface(*size,
                                  limits.memoryResource,
                                  [&](Writer& writer)
                                  {
                                      writer.u32(static_cast<std::uint32_t>(fields.size()));
                                      writer.u32(interop::hostObjectTypeBits(hostObject));
                                      for (const BytecodeLinkNamedType& field : fields)
                                      {
                                          writer.u32(static_cast<std::uint32_t>(field.name.size()));
                                          writer.text(field.name);
                                          writer.type(field.type);
                                      }
                                  });
        });
}

std::expected<BytecodeArtifact, BytecodeLinkInterfaceError>
buildBytecodeLinkableLibraryArtifact(const TypedProgram& typedProgram,
                                     BytecodeProgram program,
                                     std::uint32_t project,
                                     BytecodeFileLimits limits) noexcept
{
    try
    {
        program.publicFunctions.clear();
        program.publicNominalTypes.clear();
        if (program.entryFunction != kInvalidIrFunctionId)
        {
            return std::unexpected(makeError("a linkable library unit may not contain an entry function"));
        }
        if (typedProgram.linkProjectDependencyCount() != 0)
        {
            return std::unexpected(
                makeError("dependency closure must be partitioned before building a linkable library"));
        }

        std::string unitName;
        for (std::size_t index = 0; index < typedProgram.linkModuleCount(); ++index)
        {
            const IrLinkModule& module = typedProgram.linkModule(index);
            if (module.project != project)
            {
                return std::unexpected(makeError("Typed IR contains more than one project unit"));
            }
            if (unitName.empty())
            {
                unitName = module.provider;
            }
            if (unitName != module.provider)
            {
                return std::unexpected(makeError("one project unit has inconsistent provider identities"));
            }
        }
        if (unitName.empty())
        {
            return std::unexpected(makeError("linkable library has no project provider identity"));
        }

        BytecodeLinkMetadata metadata;
        metadata.imports.unitName = unitName;
        metadata.exports.unitName = unitName;

        const auto moduleIdentity =
            [&](std::uint32_t module) -> std::expected<const IrLinkModule*, BytecodeLinkInterfaceError>
        {
            if (module >= typedProgram.linkModuleCount())
            {
                return std::unexpected(makeError("link symbol references an invalid source module"));
            }
            const IrLinkModule& identity = typedProgram.linkModule(module);
            if (identity.project != project || identity.provider != unitName)
            {
                return std::unexpected(makeError("link symbol belongs to a different project unit"));
            }
            return &identity;
        };

        for (std::size_t index = 0; index < typedProgram.linkFunctionCount(); ++index)
        {
            const IrLinkFunction& link = typedProgram.linkFunction(index);
            if (!link.isGlobal)
            {
                continue;
            }
            auto module = moduleIdentity(link.module);
            if (!module)
            {
                return std::unexpected(module.error());
            }
            if (link.function >= program.functions.size() || link.function >= typedProgram.functionCount())
            {
                return std::unexpected(makeError("link function target is outside the bytecode table"));
            }

            std::vector<BytecodeLinkNamedType> parameters;
            parameters.reserve(link.parameterCount);
            for (std::uint32_t parameter = 0; parameter < link.parameterCount; ++parameter)
            {
                const IrLinkNamedType& source = typedProgram.linkFunctionParameter(link.parameterOffset + parameter);
                parameters.push_back(BytecodeLinkNamedType{
                    .name = std::string(source.name),
                    .type = source.type,
                });
            }
            std::optional<IrTypeMetadata> owner;
            if (link.ownerStruct != kInvalidIrStructId)
            {
                owner = IrTypeMetadata{
                    .type = ValueType::Struct,
                    .structType = link.ownerStruct,
                };
            }
            auto interfaceBytes = encodeBytecodeFunctionLinkInterface(link.returnType, owner, parameters, limits);
            if (!interfaceBytes)
            {
                return std::unexpected(interfaceBytes.error());
            }
            metadata.exports.symbols.push_back(BytecodeLinkSymbol{
                .kind = BytecodeLinkSymbolKind::Function,
                .method = owner.has_value(),
                .executionKind = typedProgram.function(link.function).kind,
                .targetId = link.function,
                .provider = runtime::ResourceString(unitName),
                .module = runtime::ResourceString((*module)->name),
                .name = program.functions[link.function].name,
                .interfaceBytes = std::move(*interfaceBytes),
            });
        }

        for (std::size_t index = 0; index < typedProgram.linkGlobalCount(); ++index)
        {
            const IrLinkGlobal& link = typedProgram.linkGlobal(index);
            if (!link.isGlobal || link.isConstant)
            {
                continue;
            }
            auto module = moduleIdentity(link.module);
            if (!module)
            {
                return std::unexpected(module.error());
            }
            if (link.global >= program.globalTypes.size())
            {
                return std::unexpected(makeError("link global target is outside the bytecode table"));
            }
            auto interfaceBytes = encodeBytecodeGlobalLinkInterface(link.type, limits);
            if (!interfaceBytes)
            {
                return std::unexpected(interfaceBytes.error());
            }
            metadata.exports.symbols.push_back(BytecodeLinkSymbol{
                .kind = BytecodeLinkSymbolKind::Global,
                .targetId = link.global,
                .provider = runtime::ResourceString(unitName),
                .module = runtime::ResourceString((*module)->name),
                .name = runtime::ResourceString(link.name),
                .interfaceBytes = std::move(*interfaceBytes),
            });
        }

        for (std::size_t index = 0; index < typedProgram.linkEnumCount(); ++index)
        {
            const IrLinkEnum& link = typedProgram.linkEnum(index);
            if (!link.isGlobal)
            {
                continue;
            }
            auto module = moduleIdentity(link.module);
            if (!module)
            {
                return std::unexpected(module.error());
            }
            if (link.type >= program.enumTypes.size())
            {
                return std::unexpected(makeError("link enum target is outside the bytecode table"));
            }

            std::vector<BytecodeLinkEnumMember> members;
            members.reserve(link.memberCount);
            for (std::uint32_t member = 0; member < link.memberCount; ++member)
            {
                const IrLinkEnumMember& source = typedProgram.linkEnumMember(link.memberOffset + member);
                members.push_back(BytecodeLinkEnumMember{
                    .name = std::string(source.name),
                    .value = source.value,
                });
            }
            const BytecodeEnumType& target = program.enumTypes[link.type];
            auto interfaceBytes =
                encodeBytecodeEnumLinkInterface(target.underlyingType, target.isFlags, members, limits);
            if (!interfaceBytes)
            {
                return std::unexpected(interfaceBytes.error());
            }
            metadata.exports.symbols.push_back(BytecodeLinkSymbol{
                .kind = BytecodeLinkSymbolKind::Enum,
                .targetId = link.type,
                .provider = runtime::ResourceString(unitName),
                .module = runtime::ResourceString((*module)->name),
                .name = runtime::ResourceString(link.name),
                .interfaceBytes = std::move(*interfaceBytes),
            });
        }

        for (std::size_t index = 0; index < typedProgram.linkStructCount(); ++index)
        {
            const IrLinkStruct& link = typedProgram.linkStruct(index);
            if (!link.isGlobal)
            {
                continue;
            }
            auto module = moduleIdentity(link.module);
            if (!module)
            {
                return std::unexpected(module.error());
            }
            if (link.type >= program.structTypes.size())
            {
                return std::unexpected(makeError("link struct target is outside the bytecode table"));
            }

            std::vector<BytecodeLinkNamedType> fields;
            fields.reserve(link.fieldCount);
            for (std::uint32_t field = 0; field < link.fieldCount; ++field)
            {
                const IrLinkNamedType& source = typedProgram.linkStructField(link.fieldOffset + field);
                fields.push_back(BytecodeLinkNamedType{
                    .name = std::string(source.name),
                    .type = source.type,
                });
            }
            auto interfaceBytes =
                encodeBytecodeStructLinkInterface(fields, limits, program.structTypes[link.type].hostObject);
            if (!interfaceBytes)
            {
                return std::unexpected(interfaceBytes.error());
            }
            metadata.exports.symbols.push_back(BytecodeLinkSymbol{
                .kind = BytecodeLinkSymbolKind::Struct,
                .targetId = link.type,
                .provider = runtime::ResourceString(unitName),
                .module = runtime::ResourceString((*module)->name),
                .name = runtime::ResourceString(link.name),
                .interfaceBytes = std::move(*interfaceBytes),
            });
        }

        std::sort(metadata.exports.symbols.begin(),
                  metadata.exports.symbols.end(),
                  [](const BytecodeLinkSymbol& left, const BytecodeLinkSymbol& right)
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
                  });

        BytecodeArtifact artifact{
            .kind = BytecodeArtifactKind::Library,
            .program = std::move(program),
            .linkMetadata = std::move(metadata),
        };
        auto verified = verifyBytecodeLinkableArtifact(artifact, limits);
        if (!verified)
        {
            const BytecodeLinkInterfaceErrorKind kind = interfaceErrorKind(verified.error().kind);
            if (kind != BytecodeLinkInterfaceErrorKind::ValidationFailed)
            {
                return std::unexpected(makeNonAllocatingError(kind));
            }
            return std::unexpected(
                makeError("generated linkable library verification failed: " + verified.error().message));
        }
        return artifact;
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeLinkInterfaceErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeLinkInterfaceErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeLinkInterfaceErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(makeNonAllocatingError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkInterfaceErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkInterfaceErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(makeNonAllocatingError(BytecodeLinkInterfaceErrorKind::InternalFailure));
    }
}

} // namespace litrity
