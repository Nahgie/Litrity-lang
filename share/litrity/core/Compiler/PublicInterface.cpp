#include "Compiler/PublicInterface.h"
#include "Interop/HostSignature.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <new>
#include <stdexcept>
#include <tuple>
#include <cstddef>
#include <limits>
#include <cstdint>

namespace litrity
{
namespace
{
using Kind = PublicInterfaceErrorKind;

[[noreturn]] void invalid(const char* message)
{
    throw PublicInterfaceError{Kind::InvalidMetadata, message};
}

class Builder
{
public:
    Builder(const TypedProgram& typed, std::pmr::memory_resource* memory, PublicInterfaceLimits limits)
        : typed_(typed)
        , memory_(memory)
        , limits_(limits)
        , output_(memory)
        , visited_(typed.structTypeCount(), false, memory)
        , structs_(typed.structTypeCount(), nullptr, memory)
        , enums_(typed.enumTypeCount(), nullptr, memory)
        , structNominals_(typed.structTypeCount(), std::numeric_limits<std::size_t>::max(), memory)
        , enumNominals_(typed.enumTypeCount(), std::numeric_limits<std::size_t>::max(), memory)
        , modules_(typed.linkModuleCount(), false, memory)
    {
        for (std::size_t index = 0; index < typed.linkStructCount(); ++index)
        {
            charge();
            const auto& link = typed.linkStruct(index);
            if (link.type >= structs_.size() || structs_[link.type])
            {
                invalid("struct source identities are inconsistent");
            }
            structs_[link.type] = &link;
        }
        for (std::size_t index = 0; index < typed.linkEnumCount(); ++index)
        {
            charge();
            const auto& link = typed.linkEnum(index);
            if (link.type >= enums_.size() || enums_[link.type])
            {
                invalid("enum source identities are inconsistent");
            }
            enums_[link.type] = &link;
        }
    }

    PublicInterface build(std::uint32_t root)
    {
        for (std::size_t index = 0; index < typed_.linkFunctionCount(); ++index)
        {
            charge();
            const auto& link = typed_.linkFunction(index);
            if (!link.isGlobal)
            {
                continue;
            }
            const auto& module = moduleAt(link.module);
            if (module.project != root)
            {
                continue;
            }
            if (link.function >= typed_.functionCount())
            {
                invalid("public function references an invalid Typed IR function");
            }
            const auto& function = typed_.function(link.function);
            if (function.isEntry || function.isInitializer)
            {
                invalid("entry and initializer functions cannot appear in the public function table");
            }
            if (function.module != link.module ||
                link.returnType != IrTypeMetadata{.type = function.returnType,
                                                  .enumType = function.returnEnumType,
                                                  .structType = function.returnStructType,
                                                  .arrayType = function.returnArrayType,
                                                  .containerType = function.returnContainerType} ||
                (link.ownerStruct == kInvalidIrStructId && (link.isStaticMethod || link.isConstMethod)) ||
                (link.isStaticMethod && link.isConstMethod))
            {
                invalid("public callable identity does not match its Typed IR function");
            }
            PublicFunction exposed{
                .canonicalSignature = string(),
                .function = link.function,
                .ownerStruct = link.ownerStruct,
                .executionKind = function.kind,
                .returnType = link.returnType,
                .arguments =
                    runtime::ResourceVector<PublicArgument>{runtime::ResourceAllocator<PublicArgument>{memory_}},
            };
            append(exposed.canonicalSignature, module.name);
            append(exposed.canonicalSignature, "::");
            if (link.ownerStruct != kInvalidIrStructId)
            {
                const auto& owner = structLink(link.ownerStruct);
                if (!owner.isGlobal || owner.module != link.module)
                {
                    invalid("public method owner is not an explicitly global struct");
                }
                ensure({.type = ValueType::Struct, .structType = link.ownerStruct});
                append(exposed.canonicalSignature, owner.name);
                append(exposed.canonicalSignature, ".");
                exposed.kind = link.isStaticMethod  ? PublicFunctionKind::StaticMethod
                               : link.isConstMethod ? PublicFunctionKind::ConstInstanceMethod
                                                    : PublicFunctionKind::MutableInstanceMethod;
                if (!link.isStaticMethod)
                {
                    exposed.arguments.push_back(
                        {link.isConstMethod ? PublicArgumentMode::ConstReceiver : PublicArgumentMode::MutableReceiver,
                         {.type = ValueType::Struct, .structType = link.ownerStruct}});
                }
            }
            if (link.returnType.type != ValueType::Void)
            {
                ensure(link.returnType);
            }
            else if (link.returnType != IrTypeMetadata{.type = ValueType::Void})
            {
                invalid("public void return has type IDs");
            }
            if (link.parameterOffset > typed_.linkFunctionParameterCount() ||
                link.parameterCount > typed_.linkFunctionParameterCount() - link.parameterOffset)
            {
                invalid("public parameter slice is invalid");
            }
            const auto firstDeclared = exposed.arguments.size();
            for (std::uint32_t parameter = 0; parameter < link.parameterCount; ++parameter)
            {
                auto type = typed_.linkFunctionParameter(link.parameterOffset + parameter).type;
                auto mode = PublicArgumentMode::Value;
                if (type.type == ValueType::Reference)
                {
                    if (type != IrTypeMetadata{.type = ValueType::Reference, .referenceType = type.referenceType})
                    {
                        invalid("public reference parameter contains unrelated type IDs");
                    }
                    if (type.referenceType >= typed_.referenceTypeCount())
                    {
                        invalid("public parameter has an invalid reference type");
                    }
                    const auto& reference = typed_.referenceType(type.referenceType);
                    type = reference.target;
                    mode =
                        reference.readOnly ? PublicArgumentMode::ConstReference : PublicArgumentMode::MutableReference;
                }
                ensure(type);
                exposed.arguments.push_back({mode, type});
            }
            if (function.parameterCount != exposed.arguments.size() ||
                function.parameterOffset > typed_.parameterRegisterCount() ||
                function.parameterCount > typed_.parameterRegisterCount() - function.parameterOffset)
            {
                invalid("public parameter count does not match its Typed IR function");
            }
            for (std::uint32_t argumentIndex = 0; argumentIndex < function.parameterCount; ++argumentIndex)
            {
                const auto reg = typed_.parameterRegister(function.parameterOffset + argumentIndex);
                if (reg >= typed_.registerCount())
                {
                    invalid("public parameter register is invalid");
                }
                auto actual = typed_.registerMetadata(reg);
                const auto& argument = exposed.arguments[argumentIndex];
                if (argument.mode != PublicArgumentMode::Value)
                {
                    if (actual != IrTypeMetadata{.type = ValueType::Reference, .referenceType = actual.referenceType} ||
                        actual.referenceType >= typed_.referenceTypeCount())
                    {
                        invalid("public borrowed parameter has an invalid reference register");
                    }
                    const auto& reference = typed_.referenceType(actual.referenceType);
                    const bool readOnly = argument.mode == PublicArgumentMode::ConstReference ||
                                          argument.mode == PublicArgumentMode::ConstReceiver;
                    if (reference.readOnly != readOnly)
                    {
                        invalid("public parameter reference mutability is inconsistent");
                    }
                    actual = reference.target;
                }
                if (actual != argument.type)
                {
                    invalid("public parameter type does not match its Typed IR register");
                }
            }
            append(exposed.canonicalSignature, function.name);
            append(exposed.canonicalSignature, "(");
            for (std::size_t parameter = firstDeclared; parameter < exposed.arguments.size(); ++parameter)
            {
                if (parameter != firstDeclared)
                {
                    append(exposed.canonicalSignature, ",");
                }
                const auto& argument = exposed.arguments[parameter];
                if (argument.mode == PublicArgumentMode::MutableReference)
                {
                    append(exposed.canonicalSignature, "ref_");
                }
                if (argument.mode == PublicArgumentMode::ConstReference)
                {
                    append(exposed.canonicalSignature, "cref_");
                }
                token(exposed.canonicalSignature, argument.type);
            }
            append(exposed.canonicalSignature, ")->");
            if (link.returnType.type == ValueType::Void)
            {
                append(exposed.canonicalSignature, "v");
            }
            else
            {
                token(exposed.canonicalSignature, link.returnType);
            }
            // Only canonical syntax is needed here. Keep the shared parser's
            // exact limits without allocating a second signature and type tree.
            const auto validated =
                interop::validateModuleSignature(exposed.canonicalSignature, {.memoryResource = memory_});
            if (!validated)
            {
                if (validated.error() == interop::HostSignatureError::ResourceLimit)
                {
                    throw std::length_error("public signature limit");
                }
                invalid("public function identity is not canonical");
            }
            output_.functions.push_back(std::move(exposed));
        }
        for (const auto& binding : typed_.hostBindings())
        {
            charge();
            if (!interop::isCanonicalHostProvider(binding.provider) ||
                !interop::supportsHostEffects(binding.executor, binding.effects))
            {
                invalid("host import provider, effects or executor is invalid");
            }
            auto signature = interop::parseHostSignature(binding.signature, {.memoryResource = memory_});
            if (!signature)
            {
                if (signature.error() == interop::HostSignatureError::OutOfMemory)
                {
                    throw std::bad_alloc{};
                }
                if (signature.error() == interop::HostSignatureError::ResourceLimit)
                {
                    throw std::length_error("host signature limit");
                }
                invalid("host import signature is not canonical");
            }
            if (signature->callable().find('.') != std::string_view::npos ||
                signature->arguments.size() != binding.parameters.size())
            {
                invalid("host import owner or parameter count is inconsistent");
            }
            if (binding.result.type != ValueType::Void)
            {
                ensure(binding.result);
            }
            else if (binding.result != IrTypeMetadata{.type = ValueType::Void})
            {
                invalid("host void result has type IDs");
            }
            const auto matches = [&](IrTypeMetadata type, interop::HostTypeId id)
            {
                auto rendered = string();
                if (type.type == ValueType::Void)
                {
                    append(rendered, "v");
                }
                else
                {
                    token(rendered, type);
                }
                const auto& node = signature->types[id];
                if (std::string_view(signature->text).substr(node.begin, node.end - node.begin) != rendered)
                {
                    invalid("host signature does not match its exact type metadata");
                }
            };
            matches(binding.result, signature->result);
            for (std::size_t parameter = 0; parameter < binding.parameters.size(); ++parameter)
            {
                auto type = binding.parameters[parameter];
                auto mode = interop::HostArgumentMode::Value;
                if (type.type == ValueType::Reference)
                {
                    if (type != IrTypeMetadata{.type = ValueType::Reference, .referenceType = type.referenceType} ||
                        type.referenceType >= typed_.referenceTypeCount())
                    {
                        invalid("host parameter has an invalid reference ID");
                    }
                    const auto& reference = typed_.referenceType(type.referenceType);
                    type = reference.target;
                    mode = reference.readOnly ? interop::HostArgumentMode::ConstReference
                                              : interop::HostArgumentMode::MutableReference;
                }
                ensure(type);
                if (signature->arguments[parameter].mode != mode)
                {
                    invalid("host parameter reference mode is inconsistent");
                }
                matches(type, signature->arguments[parameter].type);
            }
        }
        std::ranges::sort(output_.nominalTypes,
                          [](const auto& a, const auto& b)
                          {
                              return std::tie(a.provider, a.module, a.name, a.kind, a.typeId) <
                                     std::tie(b.provider, b.module, b.name, b.kind, b.typeId);
                          });
        std::ranges::sort(output_.functions, {}, &PublicFunction::canonicalSignature);
        for (std::size_t index = 1; index < output_.functions.size(); ++index)
        {
            const std::string_view previous(output_.functions[index - 1].canonicalSignature);
            const std::string_view current(output_.functions[index].canonicalSignature);
            if (previous.substr(0, previous.rfind(")->") + 1) == current.substr(0, current.rfind(")->") + 1))
            {
                invalid("public function table contains a duplicate or return-only overload");
            }
        }
        for (std::size_t index = 1; index < output_.nominalTypes.size(); ++index)
        {
            const auto& previous = output_.nominalTypes[index - 1];
            const auto& current = output_.nominalTypes[index];
            if (previous.provider == current.provider && previous.module == current.module &&
                previous.name == current.name)
            {
                invalid("public nominal source identity is ambiguous");
            }
        }
        return std::move(output_);
    }

private:
    void charge()
    {
        if (work_ >= limits_.maximumWork)
        {
            throw std::length_error("public interface traversal limit");
        }
        ++work_;
    }

    runtime::ResourceString string() const
    {
        return runtime::ResourceString{runtime::ResourceAllocator<char>{memory_}};
    }

    void append(runtime::ResourceString& text, std::string_view part)
    {
        if (part.size() > limits_.maximumBytes - bytes_)
        {
            throw std::length_error("public interface byte limit");
        }
        bytes_ += part.size();
        text.append(part);
    }

    void decimal(runtime::ResourceString& text, std::uint64_t value)
    {
        std::array<char, 20> buffer{};
        const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
        append(text, {buffer.data(), static_cast<std::size_t>(result.ptr - buffer.data())});
    }

    const IrLinkModule& moduleAt(std::uint32_t id)
    {
        if (id >= typed_.linkModuleCount())
        {
            invalid("public identity references an invalid module");
        }
        const auto& module = typed_.linkModule(id);
        if (modules_[id])
        {
            return module;
        }
        if (!interop::isCanonicalHostProvider(module.provider))
        {
            invalid("public provider identity is invalid");
        }
        std::string_view name = module.name;
        for (;;)
        {
            charge();
            const auto dot = name.find('.');
            if (!interop::isCanonicalHostIdentifier(name.substr(0, dot)))
            {
                invalid("public module identity is invalid");
            }
            if (dot == std::string_view::npos)
            {
                break;
            }
            name.remove_prefix(dot + 1);
        }
        modules_[id] = true;
        return module;
    }

    const IrLinkStruct& structLink(IrStructId id)
    {
        if (id >= structs_.size() || !structs_[id])
        {
            invalid("public struct has no source identity");
        }
        return *structs_[id];
    }

    void nominal(PublicNominalKind kind, std::uint32_t id, std::uint32_t moduleId, std::string_view name)
    {
        if (!interop::isCanonicalHostIdentifier(name))
        {
            invalid("public nominal name is invalid");
        }
        const auto& module = moduleAt(moduleId);
        auto provider = module.provider;
        if (kind == PublicNominalKind::Struct && !structs_[id]->provider.empty())
        {
            if (typed_.structType(id).hostObject.kind == interop::HostObjectKind::None ||
                !interop::isCanonicalHostProvider(structs_[id]->provider))
            {
                invalid("host object provider identity is invalid");
            }
            provider = structs_[id]->provider;
        }
        auto& storedIndex = kind == PublicNominalKind::Struct ? structNominals_[id] : enumNominals_[id];
        if (storedIndex != std::numeric_limits<std::size_t>::max())
        {
            const auto& value = output_.nominalTypes[storedIndex];
            if (value.provider != provider || value.module != module.name || value.name != name)
            {
                invalid("public nominal type has conflicting source identities");
            }
            return;
        }
        PublicNominalType value{.kind = kind,
                                .typeId = id,
                                .provider = string(),
                                .module = string(),
                                .name = string(),
                                .memberNames = string(),
                                .hasMemberNames = true};
        append(value.provider, provider);
        append(value.module, module.name);
        append(value.name, name);
        const auto member = [&](std::string_view name)
        {
            charge();
            if (!interop::isCanonicalHostIdentifier(name))
            {
                invalid("public member name is invalid");
            }
            append(value.memberNames, name);
            append(value.memberNames, std::string_view("\0", 1));
        };
        if (kind == PublicNominalKind::Struct)
        {
            const auto& link = *structs_[id];
            const auto& type = typed_.structType(id);
            if (link.fieldCount != type.fieldCount || link.fieldOffset > typed_.linkStructFieldCount() ||
                link.fieldCount > typed_.linkStructFieldCount() - link.fieldOffset ||
                type.fieldOffset > typed_.structFieldTypeCount() ||
                type.fieldCount > typed_.structFieldTypeCount() - type.fieldOffset)
            {
                invalid("public struct member identity slice is invalid");
            }
            for (std::uint32_t i = 0; i < link.fieldCount; ++i)
            {
                const auto& field = typed_.linkStructField(link.fieldOffset + i);
                if (field.type != typed_.structFieldType(type.fieldOffset + i))
                {
                    invalid("public struct member type is inconsistent");
                }
                member(field.name);
            }
        }
        else
        {
            const auto& link = *enums_[id];
            const auto& type = typed_.enumType(id);
            if (link.memberCount != type.valueCount || link.memberOffset > typed_.linkEnumMemberCount() ||
                link.memberCount > typed_.linkEnumMemberCount() - link.memberOffset ||
                type.valueOffset > typed_.enumValueCount() ||
                type.valueCount > typed_.enumValueCount() - type.valueOffset)
            {
                invalid("public enum member identity slice is invalid");
            }
            for (std::uint32_t i = 0; i < link.memberCount; ++i)
            {
                const auto& item = typed_.linkEnumMember(link.memberOffset + i);
                if (item.value != typed_.enumValue(type.valueOffset + i))
                {
                    invalid("public enum member value is inconsistent");
                }
                member(item.name);
            }
        }
        storedIndex = output_.nominalTypes.size();
        output_.nominalTypes.push_back(std::move(value));
    }

    void ensure(IrTypeMetadata type, std::uint32_t depth = 0)
    {
        charge();
        if (depth > 128)
        {
            throw std::length_error("public type graph exceeds the recursion limit");
        }
        IrTypeMetadata expected{.type = type.type};
        if (type.enumType != kInvalidIrEnumId)
        {
            expected.enumType = type.enumType;
            if (type != expected || type.enumType >= typed_.enumTypeCount() ||
                typed_.enumType(type.enumType).underlyingType != type.type)
            {
                invalid("public enum metadata is inconsistent");
            }
            if (typed_.enumType(type.enumType).libraryKind != runtime::LibraryEnumKind::None)
            {
                return;
            }
            if (!enums_[type.enumType])
            {
                invalid("public enum has no source identity");
            }
            const auto& link = *enums_[type.enumType];
            if (!link.isGlobal)
            {
                invalid("public callable exposes a module-private enum");
            }
            nominal(typed_.enumType(type.enumType).isFlags ? PublicNominalKind::FlagsEnum : PublicNominalKind::Enum,
                    type.enumType,
                    link.module,
                    link.name);
            return;
        }
        if (type.type == ValueType::Struct)
        {
            expected.structType = type.structType;
            if (type != expected || type.structType >= typed_.structTypeCount())
            {
                invalid("public struct type is invalid");
            }
            if (typed_.structType(type.structType).libraryKind != runtime::LibraryStructKind::None)
            {
                return;
            }
            const auto& link = structLink(type.structType);
            if (!link.isGlobal)
            {
                invalid("public callable exposes a module-private struct");
            }
            nominal(PublicNominalKind::Struct, type.structType, link.module, link.name);
            if (visited_[type.structType])
            {
                return;
            }
            visited_[type.structType] = true;
            const auto& structure = typed_.structType(type.structType);
            if (structure.fieldOffset > typed_.structFieldTypeCount() ||
                structure.fieldCount > typed_.structFieldTypeCount() - structure.fieldOffset)
            {
                invalid("public struct field slice is invalid");
            }
            for (std::uint32_t field = 0; field < structure.fieldCount; ++field)
            {
                ensure(typed_.structFieldType(structure.fieldOffset + field), depth + 1);
            }
            return;
        }
        if (type.type == ValueType::FixedArray || type.type == ValueType::DynamicArray)
        {
            expected.arrayType = type.arrayType;
            if (type != expected || type.arrayType >= typed_.arrayTypeCount())
            {
                invalid("public array type is invalid");
            }
            const auto& array = typed_.arrayType(type.arrayType);
            if (array.dynamic != (type.type == ValueType::DynamicArray) ||
                (array.dynamic ? array.length != 0 : array.length == 0))
            {
                invalid("public array metadata is inconsistent");
            }
            ensure(array.element, depth + 1);
            return;
        }
        if (type.type == ValueType::Container)
        {
            expected.containerType = type.containerType;
            if (type != expected || type.containerType >= typed_.containerTypeCount())
            {
                invalid("public map type is invalid");
            }
            const auto& container = typed_.containerType(type.containerType);
            if (!isValidContainerKind(container.kind))
            {
                invalid("public container family is invalid");
            }
            if (isMapContainerKind(container.kind))
            {
                ensure(container.key, depth + 1);
            }
            else if (container.key != IrTypeMetadata{})
            {
                invalid("public unary container contains unused key metadata");
            }
            ensure(container.value, depth + 1);
            return;
        }
        if (type != expected || scalarToken(type.type).empty())
        {
            invalid("value type is not supported by the module interface signature");
        }
    }

    static std::string_view scalarToken(ValueType type)
    {
        switch (type)
        {
        case ValueType::Bool:
            return "b8";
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
            return "c32";
        case ValueType::String:
            return "str";
        default:
            return {};
        }
    }

    void token(runtime::ResourceString& text, IrTypeMetadata type, std::uint32_t depth = 0)
    {
        charge();
        if (depth > 128)
        {
            throw std::length_error("public type token recursion limit");
        }
        if (type.enumType != kInvalidIrEnumId || type.type == ValueType::Struct)
        {
            const auto libraryToken = type.type == ValueType::Struct
                                          ? runtime::libraryStructToken(typed_.structType(type.structType).libraryKind)
                                          : runtime::libraryEnumToken(typed_.enumType(type.enumType).libraryKind);
            if (!libraryToken.empty())
            {
                append(text, libraryToken);
                return;
            }
            const auto index =
                type.type == ValueType::Struct ? structNominals_[type.structType] : enumNominals_[type.enumType];
            if (index == std::numeric_limits<std::size_t>::max())
            {
                invalid("public type is missing its nominal identity");
            }
            const auto& item = output_.nominalTypes[index];
            append(text, "nom_p");
            decimal(text, item.provider.size());
            append(text, "_");
            append(text, item.provider);
            append(text, "_m");
            decimal(text, 1 + static_cast<std::uint64_t>(std::ranges::count(item.module, '.')));
            std::string_view module(item.module);
            for (;;)
            {
                const auto dot = module.find('.');
                const auto component = module.substr(0, dot);
                append(text, "_n");
                decimal(text, component.size());
                append(text, "_");
                append(text, component);
                if (dot == std::string_view::npos)
                {
                    break;
                }
                module.remove_prefix(dot + 1);
            }
            append(text, "_n");
            decimal(text, item.name.size());
            append(text, "_");
            append(text, item.name);
            return;
        }
        if (type.type == ValueType::FixedArray || type.type == ValueType::DynamicArray)
        {
            const auto& array = typed_.arrayType(type.arrayType);
            append(text, array.dynamic ? "dyn_" : "fix");
            if (!array.dynamic)
            {
                decimal(text, array.length);
                append(text, "_");
            }
            token(text, array.element, depth + 1);
            return;
        }
        if (type.type == ValueType::Container)
        {
            const auto& container = typed_.containerType(type.containerType);
            if (container.kind == ContainerKind::FlatMap)
            {
                append(text, "map_");
            }
            else
            {
                append(text, "con");
                decimal(text, static_cast<std::uint64_t>(container.kind));
                append(text, "_");
            }
            if (isMapContainerKind(container.kind))
            {
                token(text, container.key, depth + 1);
                append(text, "_");
            }
            token(text, container.value, depth + 1);
            return;
        }
        append(text, scalarToken(type.type));
    }

    const TypedProgram& typed_;
    std::pmr::memory_resource* memory_;
    PublicInterfaceLimits limits_;
    PublicInterface output_;
    std::pmr::vector<bool> visited_;
    std::pmr::vector<const IrLinkStruct*> structs_;
    std::pmr::vector<const IrLinkEnum*> enums_;
    std::pmr::vector<std::size_t> structNominals_;
    std::pmr::vector<std::size_t> enumNominals_;
    std::pmr::vector<bool> modules_;
    std::uint64_t work_ = 0;
    std::size_t bytes_ = 0;
};
}

std::expected<PublicInterface, PublicInterfaceError> buildPublicInterface(const TypedProgram& program,
                                                                          std::uint32_t root,
                                                                          std::pmr::memory_resource* resource,
                                                                          PublicInterfaceLimits limits) noexcept
{
    if (!resource)
    {
        return std::unexpected(PublicInterfaceError{Kind::InvalidMetadata, "null public metadata allocation resource"});
    }
    if (program.structTypeCount() > limits.maximumWork || program.enumTypeCount() > limits.maximumWork ||
        program.linkModuleCount() > limits.maximumWork)
    {
        return std::unexpected(PublicInterfaceError{Kind::ResourceLimit, "public struct table exceeds its work limit"});
    }
    try
    {
        return Builder(program, resource, limits).build(root);
    }
    catch (const PublicInterfaceError& error)
    {
        return std::unexpected(error);
    }
    catch (const runtime::OperationFailure& cause)
    {
        return std::unexpected(publicInterfaceFailure(cause));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(PublicInterfaceError{Kind::OutOfMemory, "out of memory"});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(PublicInterfaceError{Kind::ResourceLimit, "public interface resource limit exceeded"});
    }
    catch (...)
    {
        return std::unexpected(PublicInterfaceError{Kind::InternalFailure, "internal public interface failure"});
    }
}
}
