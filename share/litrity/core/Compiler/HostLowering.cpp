#include "Compiler/SemanticAnalyzer.h"

#include <algorithm>
#include <unordered_map>
#include <cstdint>
#include <limits>

namespace litrity
{
namespace
{
bool same(const IrTypeMetadata& a, const IrTypeMetadata& b) noexcept
{
    return a.type == b.type && a.enumType == b.enumType && a.structType == b.structType && a.arrayType == b.arrayType &&
           a.containerType == b.containerType && a.referenceType == b.referenceType;
}

std::string nominalToken(const IrLinkModule& module, std::string_view name)
{
    std::string token = "nom_p" + std::to_string(module.provider.size()) + "_" + std::string(module.provider) + "_m" +
                        std::to_string(1 + std::ranges::count(module.name, '.'));
    std::string_view tail = module.name;
    for (;;)
    {
        const auto dot = tail.find('.');
        const auto part = tail.substr(0, dot);
        token += "_n" + std::to_string(part.size()) + "_" + std::string(part);
        if (dot == std::string_view::npos)
        {
            break;
        }
        tail.remove_prefix(dot + 1);
    }
    return token + "_n" + std::to_string(name.size()) + "_" + std::string(name);
}
}

bool SemanticAnalyzer::declareHostTypes()
{
    if (!hostBindings_)
    {
        return true;
    }
    std::unordered_map<std::string_view, ModuleId> modules;
    for (const auto& module : hostModules_)
    {
        modules.emplace(module.name, module.module);
    }
    for (const auto location : hostBindings_->objectTypes)
    {
        const auto& type = hostBindings_->objectType(location);
        const auto module = modules.find(type.module);
        if (module == modules.end())
        {
            error(DiagnosticCode::InternalFailure, {}, "host object type has no generated module");
            continue;
        }
        if (structs_.size() >= kInvalidIrStructId)
        {
            error(DiagnosticCode::HostBindingIndexLimitExceeded, {}, "host object type table exceeds its index limit");
            return false;
        }
        const auto id = static_cast<IrStructId>(structs_.size());
        auto& structure = structs_.emplace_back();
        structure.irStruct = id;
        structure.name = type.name;
        structure.module = module->second;
        structure.isGlobal = true;
        structure.hostObject = {type.immutable ? interop::HostObjectKind::Immutable : interop::HostObjectKind::Unique,
                                type.executor};
        structure.provider = hostBindings_->descriptors[location.descriptor].provider;
    }
    return !diagnostics_.hasErrors();
}

bool SemanticAnalyzer::declareHostFunctions()
{
    using namespace interop;
    if (!hostBindings_ || hostBindings_->functions.empty())
    {
        return true;
    }
    std::unordered_map<std::string_view, ModuleId> modules;
    modules.reserve(hostModules_.size());
    for (const auto& module : hostModules_)
    {
        modules.emplace(module.name, module.module);
    }
    std::unordered_map<std::string, IrTypeMetadata> nominals;
    for (const auto& enumeration : enums_)
    {
        if (enumeration.isGlobal && enumeration.module < program_.linkModuleCount())
        {
            nominals.emplace(nominalToken(program_.linkModule(enumeration.module), enumeration.name),
                             IrTypeMetadata{.type = enumeration.underlyingType, .enumType = enumeration.irEnum});
        }
    }
    for (const auto& structure : structs_)
    {
        if (structure.isGlobal && structure.module < program_.linkModuleCount())
        {
            auto module = program_.linkModule(structure.module);
            if (!structure.provider.empty())
            {
                module.provider = structure.provider;
            }
            nominals.emplace(nominalToken(module, structure.name),
                             IrTypeMetadata{.type = ValueType::Struct, .structType = structure.irStruct});
        }
    }

    for (const auto location : hostBindings_->functions)
    {
        const auto& descriptor = hostBindings_->function(location);
        const auto& parsed = descriptor.signature;
        const auto reject = [&](DiagnosticCode code, std::string_view why)
        {
            error(code, {}, "host binding '" + std::string(parsed.text) + "': " + std::string(why));
        };
        const auto module = modules.find(parsed.module());
        if (module == modules.end())
        {
            reject(DiagnosticCode::InternalFailure, "missing generated module identity");
            continue;
        }
        if (parsed.callable().find('.') != std::string_view::npos)
        {
            reject(DiagnosticCode::UnsupportedHostMethodBinding,
                   "method query requires a supported generated owner contract");
            continue;
        }
        if (!supportsHostEffects(descriptor.executor, descriptor.effects))
        {
            reject(DiagnosticCode::UnsupportedHostBindingEffects,
                   "executor and blocking effects are not a supported host binding combination");
            continue;
        }

        std::vector<IrTypeMetadata> types;
        types.reserve(parsed.types.size());
        bool invalid = false;
        for (const auto& node : parsed.types)
        {
            IrTypeMetadata type;
            switch (node.kind)
            {
            case HostTypeKind::Scalar:
                type.type = node.scalar;
                break;
            case HostTypeKind::Nominal:
            {
                const auto spelling = std::string_view(parsed.text).substr(node.begin, node.end - node.begin);
                const auto found = nominals.find(std::string(spelling));
                if (found == nominals.end())
                {
                    reject(DiagnosticCode::UnresolvedHostBindingType,
                           "nominal identity does not resolve to an exact global source type");
                    invalid = true;
                }
                else
                {
                    type = found->second;
                }
                break;
            }
            case HostTypeKind::FixedArray:
            case HostTypeKind::DynamicArray:
            {
                const auto element = types.at(node.first);
                const bool dynamic = node.kind == HostTypeKind::DynamicArray;
                type.type = dynamic ? ValueType::DynamicArray : ValueType::FixedArray;
                if (node.length > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
                {
                    reject(DiagnosticCode::InvalidFixedArrayLength,
                           "fixed array length exceeds the language index range");
                    invalid = true;
                    break;
                }
                const auto found = std::ranges::find_if(arrays_,
                                                        [&](const auto& array)
                                                        {
                                                            return array.dynamic == dynamic &&
                                                                   array.length == node.length &&
                                                                   same(array.element, element);
                                                        });
                if (found != arrays_.end())
                {
                    type.arrayType = found->irArray;
                }
                else
                {
                    type.arrayType = program_.addArrayType(element, node.length, dynamic);
                    arrays_.push_back({.irArray = type.arrayType,
                                       .type = type.type,
                                       .element = element,
                                       .length = node.length,
                                       .dynamic = dynamic});
                }
                break;
            }
            case HostTypeKind::Map:
            {
                const auto key = types.at(node.first);
                const auto value = types.at(node.second);
                if ((!isIntegerType(key.type) && key.type != ValueType::Char && key.type != ValueType::String) ||
                    value.type == ValueType::Container || value.type == ValueType::DynamicArray)
                {
                    reject(DiagnosticCode::InvalidHostMapType,
                           "map key/value violates the ordinary language type restrictions");
                    invalid = true;
                    break;
                }
                type.type = ValueType::Container;
                type.containerType = internContainerType(ContainerKind::FlatMap, key, value);
                break;
            }
            }
            if (invalid)
            {
                break;
            }
            types.push_back(type);
        }
        if (invalid)
        {
            continue;
        }
        IrHostBinding binding;
        binding.provider.assign(hostBindings_->descriptors[location.descriptor].provider);
        binding.signature.assign(parsed.text);
        binding.result = types.at(parsed.result);
        binding.effects = descriptor.effects;
        binding.executor = descriptor.executor;
        FunctionSignature function;
        function.name = parsed.callable();
        function.module = module->second;
        function.isGlobal = true;
        function.kind = descriptor.executor == HostExecutor::Blocking ? FunctionKind::Async : FunctionKind::Ordinary;
        function.returnType = binding.result.type;
        function.returnEnumType = binding.result.enumType;
        function.returnStructType = binding.result.structType;
        function.returnArrayType = binding.result.arrayType;
        function.returnContainerType = binding.result.containerType;
        function.parameters.reserve(parsed.arguments.size());
        binding.parameters.reserve(parsed.arguments.size());
        for (const auto& argument : parsed.arguments)
        {
            auto type = types.at(argument.type);
            if (argument.mode != HostArgumentMode::Value)
            {
                type = {.type = ValueType::Reference,
                        .referenceType =
                            program_.addReferenceType(type, argument.mode == HostArgumentMode::ConstReference)};
            }
            binding.parameters.push_back(type);
            function.parameters.push_back(type);
        }
        function.hostDeclaration = static_cast<std::uint32_t>(hostDeclarations_.size());
        hostDeclarations_.push_back(std::move(binding));
        functions_.push_back(std::move(function));
    }
    return !diagnostics_.hasErrors();
}

void SemanticAnalyzer::lowerHostAsyncFunction(FunctionSignature& signature)
{
    if (signature.irFunction == kInvalidIrFunctionId)
    {
        return; // Unused imports remain unresolved and pay no runtime cost.
    }
    const auto& stub = program_.function(signature.irFunction);
    const auto& binding = hostDeclarations_[signature.hostDeclaration];
    signature.hostBinding = program_.addHostBinding(binding);
    const auto block = program_.addBlock(true);
    const auto firstRegister = static_cast<IrRegister>(program_.registerCount());
    const auto parameterOffset = static_cast<std::uint32_t>(program_.parameterRegisterCount());
    std::vector<IrRegister> arguments;
    arguments.reserve(binding.parameters.size());
    for (const auto& type : binding.parameters)
    {
        const auto reg = program_.addRegister(
            type.type, type.structType, type.arrayType, type.containerType, type.referenceType, type.enumType);
        program_.appendParameterRegister(reg);
        arguments.push_back(reg);
    }
    const auto& type = binding.result;
    const auto result =
        type.type == ValueType::Void
            ? kInvalidIrRegister
            : program_.addRegister(
                  type.type, type.structType, type.arrayType, type.containerType, type.referenceType, type.enumType);
    program_.append(block,
                    {.opcode = IrOpcode::HostCall,
                     .range = stub.range,
                     .result = result,
                     .callee = signature.hostBinding,
                     .argumentOffset = program_.appendCallArguments(arguments),
                     .argumentCount = static_cast<std::uint32_t>(arguments.size())});
    program_.append(block, {.opcode = IrOpcode::Return, .range = stub.range, .first = result});
    auto function = stub;
    function.firstBlock = function.entryBlock = block;
    function.blockCount = 1;
    function.firstRegister = firstRegister;
    function.registerCount = static_cast<std::uint32_t>(program_.registerCount() - firstRegister);
    function.parameterOffset = parameterOffset;
    function.parameterCount = static_cast<std::uint32_t>(arguments.size());
    program_.setFunction(signature.irFunction, function);
}
}
