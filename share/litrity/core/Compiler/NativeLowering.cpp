#include "Runtime/UnicodeCore.h"
#include "Compiler/SemanticAnalyzer.h"
#include "Interop/NativeBindingFailure.h"
#include "Compiler/NativeTypes.h"
#include "Compiler/EditorIndex.h"
#include "Interop/NativeConnection.h"
#include "Interop/NativeReferenceStorage.h"

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <utility>
#include <cstdint>

namespace litrity
{
const NativeModuleImport* SemanticAnalyzer::findNativeAlias(std::string_view name) const noexcept
{
    for (const auto& imported : nativeImports_)
    {
        if (imported.module == currentModule_ && !imported.alias.empty() && imported.alias == name)
        {
            return &imported;
        }
    }
    return nullptr;
}

void SemanticAnalyzer::validateNativeAliases()
{
    if (nativeImports_.size() > 1)
    {
        struct NameOrigin
        {
            const NativeModuleImport* imported;
            std::string_view name;
        };

        std::vector<NameOrigin> names;
        for (const auto& imported : nativeImports_)
        {
            for (const auto& declaration : imported.source.declarations->declarations)
            {
                if (stop_.stop_requested())
                {
                    return;
                }
                if (declaration.kind == interop::NativeDeclarationKind::Function)
                {
                    names.push_back({&imported, declaration.qualifiedName});
                }
            }
        }
        const auto key = [](const NameOrigin& origin)
        {
            return std::tuple(origin.imported->module, origin.name, origin.imported->include);
        };
        std::ranges::sort(names, {}, key);
        for (std::size_t first = 0; first < names.size();)
        {
            auto end = first + 1;
            while (end < names.size() && names[end].imported->module == names[first].imported->module &&
                   names[end].name == names[first].name)
            {
                ++end;
            }
            if (names[first].imported->include != names[end - 1].imported->include)
            {
                for (auto index = first; index < end; ++index)
                {
                    if (names[index].imported->alias.empty())
                    {
                        error(DiagnosticCode::NativeBindingMetadataConflict,
                              names[index].imported->range,
                              "native function path '" + std::string(names[index].name) +
                                  "' is declared by different headers; use distinct using aliases for both headers");
                        break;
                    }
                }
            }
            first = end;
        }
    }
    std::vector<const NativeModuleImport*> aliases;
    for (const auto& imported : nativeImports_)
    {
        if (stop_.stop_requested())
        {
            return;
        }
        if (!imported.alias.empty())
        {
            aliases.push_back(&imported);
        }
    }
    if (aliases.empty())
    {
        return;
    }
    const auto key = [](const NativeModuleImport* imported)
    {
        return std::pair(imported->module, imported->alias);
    };
    std::ranges::sort(aliases, {}, key);
    for (std::size_t index = 1; index < aliases.size(); ++index)
    {
        if (key(aliases[index - 1]) == key(aliases[index]) && aliases[index - 1]->include != aliases[index]->include)
        {
            error(DiagnosticCode::DuplicateModuleSymbol,
                  aliases[index]->aliasRange,
                  "native include alias names more than one header: '" + std::string(aliases[index]->alias) + "'");
        }
    }
    const auto check = [&](ModuleId module, std::string_view name, SourceRange range)
    {
        const auto desired = std::pair(module, name);
        const auto found = std::ranges::lower_bound(aliases, desired, {}, key);
        if (found != aliases.end() && key(*found) == desired)
        {
            error(DiagnosticCode::ConflictingDeclarationKind,
                  range,
                  "declaration conflicts with native include alias '" + std::string(name) + "'");
        }
    };
    const auto checkDeclarations = [&](const auto& declarations)
    {
        for (const auto& declaration : declarations)
        {
            if (stop_.stop_requested())
            {
                return;
            }
            check(declaration.module, declaration.name, declaration.nameRange);
        }
    };
    checkDeclarations(ast_.globals());
    checkDeclarations(ast_.enums());
    checkDeclarations(ast_.structs());
    for (const auto& function : ast_.functions())
    {
        if (stop_.stop_requested())
        {
            return;
        }
        if (function.ownerTypeName.empty())
        {
            check(function.module, function.name, function.nameRange);
        }
    }
    for (const auto& include : ast_.includes())
    {
        if (stop_.stop_requested())
        {
            return;
        }
        check(include.module, include.finalName, include.range);
    }
    for (const auto& include : ast_.nativeIncludes())
    {
        if (include.alias.empty())
        {
            check(include.module, "native", include.range);
        }
    }
}

void SemanticAnalyzer::collectEditorNativeCandidates()
{
    if (!editorIndex_ || nativeImports_.empty())
    {
        return;
    }
    using namespace interop;
    std::map<std::pair<ModuleId, std::string_view>, std::vector<NativeBindingSource>> groups;
    std::size_t declarationCount = 0;
    std::size_t parameterCount = 0;
    for (std::size_t index = 0; index < nativeImports_.size(); ++index)
    {
        if (stop_.stop_requested())
        {
            return;
        }
        auto source = nativeImports_[index].source;
        if (index >= EditorIndex::kMaximumEntries ||
            source.declarations->declarations.size() > EditorIndex::kMaximumEntries - declarationCount)
        {
            editorIndex_->invalidate();
            return;
        }
        declarationCount += source.declarations->declarations.size();
        source.sourceIndex = index;
        groups[{nativeImports_[index].module, nativeImports_[index].alias}].push_back(source);
    }
    std::uint64_t remainingWork = EditorIndex::kMaximumCandidateWork;
    for (const auto& [scope, sources] : groups)
    {
        const auto [module, alias] = scope;
        const auto include = std::ranges::find_if(ast_.nativeIncludes(),
                                                  [&](const NativeIncludeDecl& declaration)
                                                  {
                                                      return declaration.module == module && declaration.alias == alias;
                                                  });
        if (include == ast_.nativeIncludes().end())
        {
            continue;
        }
        if (!alias.empty())
        {
            editorIndex_->declare(include->aliasRange,
                                  {},
                                  false,
                                  EditorBindingKind::NativeNamespace,
                                  std::numeric_limits<std::uint32_t>::max(),
                                  module);
            for (auto repeated = include + 1; repeated != ast_.nativeIncludes().end(); ++repeated)
            {
                if (repeated->module == module && repeated->alias == alias)
                {
                    editorIndex_->use(repeated->aliasRange, include->aliasRange);
                }
            }
        }
        std::set<std::pair<std::string_view, std::vector<NativeValueType>>> signatures;
        std::size_t moduleDeclarations = 0;
        std::size_t maximumParameters = 1;
        for (const auto& source : sources)
        {
            moduleDeclarations += source.declarations->declarations.size();
            for (const auto& declaration : source.declarations->declarations)
            {
                if (stop_.stop_requested())
                {
                    return;
                }
                if (declaration.parameters.size() > EditorIndex::kMaximumEntries - parameterCount)
                {
                    editorIndex_->invalidate();
                    return;
                }
                parameterCount += declaration.parameters.size();
                maximumParameters = std::max(maximumParameters, declaration.parameters.size());
                const auto contracts = nativeParameterConnections(source, declaration);
                std::vector<NativeValueType> parameters;
                parameters.reserve(declaration.parameters.size());
                bool valid = true;
                for (std::size_t index = 0; index < declaration.parameters.size(); ++index)
                {
                    if (stop_.stop_requested())
                    {
                        return;
                    }
                    if (!contracts.empty() && contracts[index].kind == NativeConnectionKind::Length)
                    {
                        continue;
                    }
                    const auto type = nativeParameterType(source, declaration, index);
                    if (!type)
                    {
                        interop::detail::propagateNativeBindingFailure(type.error().kind);
                        valid = false;
                        break;
                    }
                    parameters.push_back(*type);
                }
                if (valid)
                {
                    signatures.emplace(declaration.qualifiedName, std::move(parameters));
                }
            }
        }
        for (const auto& [name, parameters] : signatures)
        {
            if (stop_.stop_requested())
            {
                return;
            }
            if (moduleDeclarations > remainingWork / maximumParameters)
            {
                editorIndex_->invalidate();
                return;
            }
            remainingWork -= static_cast<std::uint64_t>(moduleDeclarations) * maximumParameters;
            auto binding = resolveNativeBinding(sources, name, parameters);
            if (!binding)
            {
                interop::detail::propagateNativeBindingFailure(binding.error().kind);
                continue;
            }
            editorIndex_->nativeCandidate(
                include->range.sourceId, module, std::move(*binding), alias.empty() ? "native" : alias);
        }
    }
}

IrNativeHeaderId SemanticAnalyzer::recordNativeHeader(std::size_t index)
{
    auto* cached = &firstNativeHeader_;
    if (index != 0)
    {
        if (index > otherNativeHeaders_.size())
        {
            otherNativeHeaders_.resize(index, kInvalidIrNativeHeaderId);
        }
        cached = &otherNativeHeaders_[index - 1];
    }
    if (*cached != kInvalidIrNativeHeaderId)
    {
        return *cached;
    }
    const auto& imported = nativeImports_[index];
    const auto id = program_.addNativeHeader(imported.source.provider, imported.include);
    // Publish only after owned provenance storage succeeds. The borrowed
    // import set is immutable during analysis; no runtime cache.
    *cached = id;
    return id;
}

std::optional<SemanticAnalyzer::TypedValue> SemanticAnalyzer::lowerNativeCall(const Expr& expr)
{
    using namespace interop;
    const Expr* owner = &ast_.expr(expr.first);
    std::vector<std::string_view> path;
    while (owner->kind == ExprKind::Member)
    {
        path.push_back(owner->text);
        owner = &ast_.expr(owner->first);
    }
    if (path.empty() || owner->kind != ExprKind::Name || findSymbol(owner->text) != nullptr ||
        findGlobal(owner->text) != nullptr)
    {
        return std::nullopt;
    }
    std::vector<NativeBindingSource> sources;
    for (std::size_t index = 0; index < nativeImports_.size(); ++index)
    {
        const auto& imported = nativeImports_[index];
        const auto qualifier = imported.alias.empty() ? std::string_view{"native"} : imported.alias;
        if (imported.module == currentModule_ && qualifier == owner->text)
        {
            auto source = imported.source;
            source.sourceIndex = index;
            sources.push_back(source);
        }
    }
    if (sources.empty())
    {
        return std::nullopt;
    }
    std::string name;
    for (auto it = path.rbegin(); it != path.rend(); ++it)
    {
        if (!name.empty())
        {
            name += "::";
        }
        name += *it;
    }

    std::vector<TypedValue> arguments;
    std::vector<SourceRange> ranges;
    if (expr.argumentCount != 0)
    {
        arguments.reserve(expr.argumentCount);
        ranges.reserve(expr.argumentCount);
    }
    const auto release = [&]
    {
        for (const auto& argument : arguments)
        {
            releaseBorrow(argument);
        }
    };
    bool invalid = false;
    for (auto id = expr.firstArgument; id != kInvalidArgumentId; id = ast_.argument(id).next)
    {
        const auto& argument = ast_.argument(id);
        if (!argument.bindingName.empty())
        {
            error(DiagnosticCode::NamedArgumentForbidden,
                  argument.bindingNameRange,
                  "named bindings are not allowed for native function calls");
            invalid = true;
        }
        auto value = lowerExpr(argument.expression);
        captureCallArgument(expr, value, argument.next, argument.range);
        if (value.enumType != kInvalidIrEnumId || value.structType != kInvalidIrStructId ||
            value.arrayType != kInvalidIrArrayId || value.containerType != kInvalidIrContainerId ||
            (nativeScalarValueType(value.type) == static_cast<NativeValueType>(255) &&
             value.type != ValueType::String && value.type != ValueType::Reference) ||
            value.type == ValueType::Void)
        {
            invalid = true;
        }
        arguments.push_back(std::move(value));
        ranges.push_back(argument.range);
    }
    if (invalid)
    {
        error(DiagnosticCode::UnsupportedNativeBinding,
              expr.range,
              "selected native call requires a supported exact type/lifetime binding");
        release();
        return TypedValue{};
    }

    // Enumerate admitted signatures, then apply the language's usual
    // exact/same-signed-integer-widening/f32-to-f64 ranking. C++ conversions,
    // narrowing and signedness changes are never silently introduced.
    std::set<std::vector<NativeValueType>> signatures;
    for (const auto& source : sources)
    {
        for (const auto& declaration : source.declarations->declarations)
        {
            if (declaration.qualifiedName != name)
            {
                continue;
            }
            const auto contracts = nativeParameterConnections(source, declaration);
            const auto lengths =
                std::ranges::count(contracts, NativeConnectionKind::Length, &NativeConnectionParameter::kind);
            if (declaration.parameters.size() - lengths != arguments.size())
            {
                continue;
            }
            std::vector<NativeValueType> signature;
            if (!declaration.parameters.empty())
            {
                signature.reserve(declaration.parameters.size());
            }
            bool valid = true;
            for (std::size_t index = 0; index < declaration.parameters.size(); ++index)
            {
                if (!contracts.empty() && contracts[index].kind == NativeConnectionKind::Length)
                {
                    continue;
                }
                const auto type = nativeParameterType(source, declaration, index);
                if (!type)
                {
                    interop::detail::propagateNativeBindingFailure(type.error().kind);
                    valid = false;
                    break;
                }
                signature.push_back(*type);
            }
            if (valid)
            {
                signatures.insert(std::move(signature));
            }
        }
    }
    std::optional<NativeBinding> selected;
    std::optional<NativeBindingSourceMask> selectedSources;
    std::uint32_t best = std::numeric_limits<std::uint32_t>::max();
    bool ambiguous = false;
    for (const auto& signature : signatures)
    {
        std::uint32_t cost = 0;
        bool compatible = true;
        for (std::size_t i = 0; i < signature.size(); ++i)
        {
            const auto from = arguments[i].type;
            const auto to = nativeValueType(signature[i]);
            if (to == ValueType::Reference || from == ValueType::Reference)
            {
                if (arguments[i].referenceType >= program_.referenceTypeCount())
                {
                    compatible = false;
                    break;
                }
                const auto& reference = program_.referenceType(arguments[i].referenceType);
                const auto* array = reference.target.arrayType < program_.arrayTypeCount()
                                        ? &program_.arrayType(reference.target.arrayType)
                                        : nullptr;
                if (!nativeReferenceMatches(signature[i], reference, array))
                {
                    compatible = false;
                    break;
                }
                continue;
            }
            if (from == to)
            {
                continue;
            }
            if (((isSignedIntegerType(from) && isSignedIntegerType(to)) ||
                 (isUnsignedIntegerType(from) && isUnsignedIntegerType(to))) &&
                integerBitWidth(from) < integerBitWidth(to))
            {
                cost += integerBitWidth(to) - integerBitWidth(from);
            }
            else if (from == ValueType::F32 && to == ValueType::F64)
            {
                cost += 32;
            }
            else
            {
                compatible = false;
                break;
            }
        }
        if (!compatible || cost > best)
        {
            continue;
        }
        // A single imported header has a known origin after successful
        // resolution. Build masks only when declarations can span headers.
        std::optional<NativeBindingSourceMask> candidateSources;
        if (sources.size() > 1)
        {
            candidateSources.emplace();
        }
        auto candidate =
            resolveNativeBinding(sources, name, signature, candidateSources ? &*candidateSources : nullptr);
        if (!candidate)
        {
            interop::detail::propagateNativeBindingFailure(candidate.error().kind);
            switch (candidate.error().kind)
            {
            case NativeBindingErrorKind::Ambiguous:
                if (cost < best)
                {
                    selected.reset();
                    best = cost;
                }
                ambiguous = true;
                continue;
            case NativeBindingErrorKind::Unsupported:
                continue;
            default:
                error(DiagnosticCode::NativeBindingMetadataConflict,
                      expr.range,
                      "native declaration/provider metadata conflicts for '" + name + "'");
                release();
                return TypedValue{};
            }
        }
        if (cost < best)
        {
            selected = std::move(*candidate);
            if (candidateSources)
            {
                selectedSources = std::move(candidateSources);
            }
            best = cost;
            ambiguous = false;
        }
        else if (!selected || *selected != *candidate)
        {
            ambiguous = true;
        }
    }
    if (ambiguous || !selected)
    {
        error(ambiguous ? DiagnosticCode::AmbiguousOverload : DiagnosticCode::NoMatchingOverload,
              expr.range,
              ambiguous ? "ambiguous native overload for '" + name + "'"
                        : "no supported native overload/type/lifetime binding for '" + name + "'");
        release();
        return TypedValue{};
    }
    // Only heterogeneous read-only referents can require incompatible objects.
    // Ordinary scalar/text and same-C++-type calls need no origin scratch.
    std::array<NativeScalarKind, 12> firstReferenceKind{};
    bool heterogeneousReferences = false;
    for (std::size_t index = 0; index < selected->parameters.size(); ++index)
    {
        const auto type = selected->parameters[index];
        if (!nativeBorrowedType(type) || !nativeBorrowedReadOnly(type))
        {
            continue;
        }
        const auto kind = nativeScalarKind(nativeReferenceElementSpelling(selected->nativeParameters[index]));
        auto& first = firstReferenceKind[static_cast<std::size_t>(nativeReferenceValueType(type))];
        if (first == NativeScalarKind::Invalid)
        {
            first = kind;
        }
        else if (first != kind)
        {
            heterogeneousReferences = true;
        }
    }
    if (heterogeneousReferences)
    {
        struct ReferenceOrigin
        {
            std::uint32_t category;
            std::size_t root;
            std::span<const runtime::StorageProjection> path;
            NativeScalarKind kind;
            std::size_t argument;
            bool buffer;
        };

        std::vector<ReferenceOrigin> origins;
        origins.reserve(arguments.size());
        for (std::size_t index = 0; index < arguments.size(); ++index)
        {
            const auto type = selected->parameters[index];
            if (!nativeBorrowedType(type) || !nativeBorrowedReadOnly(type))
            {
                continue;
            }
            const auto& argument = arguments[index];
            ReferenceOrigin origin{2,
                                   argument.reg,
                                   {},
                                   nativeScalarKind(nativeReferenceElementSpelling(selected->nativeParameters[index])),
                                   index,
                                   nativeBufferType(type)};
            if (argument.borrowedSymbol < symbols_.size())
            {
                origin.category = 0;
                origin.root = argument.borrowedSymbol;
            }
            else if (argument.borrowedGlobal < globals_.size())
            {
                origin.category = 1;
                origin.root = argument.borrowedGlobal;
            }
            if (argument.borrowedPath < pathBorrows_.size())
            {
                origin.path = pathBorrows_[argument.borrowedPath].path;
                if (std::ranges::any_of(origin.path,
                                        [](const auto& projection)
                                        {
                                            return projection.index == std::numeric_limits<std::uint64_t>::max();
                                        }))
                {
                    continue;
                }
            }
            origins.push_back(origin);
        }
        const auto less = [](const ReferenceOrigin& left, const ReferenceOrigin& right)
        {
            if (left.category != right.category)
            {
                return left.category < right.category;
            }
            if (left.root != right.root)
            {
                return left.root < right.root;
            }
            return std::lexicographical_compare(left.path.begin(),
                                                left.path.end(),
                                                right.path.begin(),
                                                right.path.end(),
                                                [](const auto& first, const auto& second)
                                                {
                                                    return first.kind == second.kind ? first.index < second.index
                                                                                     : first.kind < second.kind;
                                                });
        };
        std::ranges::sort(origins, less);
        const ReferenceOrigin* previous = nullptr;
        const ReferenceOrigin* buffer = nullptr;
        for (const auto& current : origins)
        {
            const ReferenceOrigin* overlap = previous && !less(*previous, current) ? previous : nullptr;
            // Primitive buffers cannot contain another buffer. In sorted path order
            // the latest buffer is the only possible array ancestor of a scalar.
            if (!overlap && buffer && buffer->category == current.category && buffer->root == current.root &&
                current.path.size() == buffer->path.size() + 1 &&
                current.path.back().kind == runtime::StorageProjectionKind::Element &&
                std::equal(buffer->path.begin(),
                           buffer->path.end(),
                           current.path.begin(),
                           [](const auto& left, const auto& right)
                           {
                               return left.kind == right.kind && left.index == right.index;
                           }))
            {
                overlap = buffer;
            }
            if (overlap && overlap->kind != current.kind)
            {
                error(DiagnosticCode::UnsupportedNativeBinding,
                      ranges[current.argument],
                      "one language location cannot supply different C++ scalar object types in the same native call");
                release();
                return TypedValue{};
            }
            if (current.buffer)
            {
                buffer = &current;
            }
            previous = &current;
        }
    }

    std::vector<IrRegister> registers;
    if (!arguments.empty())
    {
        registers.reserve(arguments.size());
    }
    for (std::size_t i = 0; i < arguments.size(); ++i)
    {
        if (nativeTextType(selected->parameters[i]) && !nativeTextCounted(selected->parameters[i]) &&
            arguments[i].constantString && arguments[i].constantString->find('\0') != std::string::npos)
        {
            error(DiagnosticCode::RuntimeInvalidArgument, ranges[i], "native text input contains NUL");
            release();
            return TypedValue{};
        }
        if (!nativeBorrowedType(selected->parameters[i]))
        {
            arguments[i] = convertImplicit(arguments[i], nativeValueType(selected->parameters[i]), ranges[i]);
        }
        if (arguments[i].type == ValueType::Invalid)
        {
            release();
            return TypedValue{};
        }
        registers.push_back(arguments[i].reg);
    }
    for (const auto& length : selected->lengths)
    {
        if (nativeBufferType(selected->parameters[length.source]))
        {
            const auto& reference = program_.referenceType(arguments[length.source].referenceType);
            const auto& array = program_.arrayType(reference.target.arrayType);
            if (!array.dynamic && array.length > nativeLengthMaximum(length.type))
            {
                error(DiagnosticCode::RuntimeInvalidArgument,
                      ranges[length.source],
                      "native buffer length exceeds the foreign integer range");
                release();
                return TypedValue{};
            }
            continue;
        }
        const auto& text = arguments[length.source].constantString;
        std::uint64_t units = text ? text->size() : 0;
        if (text && nativeTextConverted(selected->parameters[length.source]))
        {
            units = 0;
            for (std::size_t offset = 0; offset < text->size();)
            {
                const auto decoded = unicode::decodeUtf8(*text, offset);
                if (!decoded)
                {
                    error(DiagnosticCode::InternalFailure, ranges[length.source], "invalid native text constant");
                    release();
                    return TypedValue{};
                }
                units += decoded->scalar > 0xFFFF ? 2 : 1;
                offset += decoded->width;
            }
        }
        if (text && units > nativeLengthMaximum(length.type))
        {
            error(DiagnosticCode::RuntimeInvalidArgument,
                  ranges[length.source],
                  "native text length exceeds the foreign integer range");
            release();
            return TypedValue{};
        }
    }
    const auto resultType = nativeValueType(selected->result);
    std::size_t firstSource = 0;
    if (sources.size() > 1)
    {
        while (firstSource < sources.size() && (!selectedSources || !selectedSources->test(firstSource)))
        {
            ++firstSource;
        }
        if (firstSource == sources.size())
        {
            error(DiagnosticCode::InternalFailure, expr.range, "resolved Native binding has no declaration origin");
            release();
            return TypedValue{};
        }
    }
    // Establish the first origin before introducing/deduplicating this binding.
    // A later second header can then materialize earlier implicit IDs correctly.
    const auto firstHeader = recordNativeHeader(sources[firstSource].sourceIndex);
    const auto binding = program_.addNativeBinding(std::move(*selected));
    program_.addNativeBindingHeader(binding, firstHeader);
    for (auto index = firstSource + 1; index < sources.size(); ++index)
    {
        if (selectedSources->test(index))
        {
            program_.addNativeBindingHeader(binding, recordNativeHeader(sources[index].sourceIndex));
        }
    }
    const auto result = resultType == ValueType::Void ? kInvalidIrRegister : program_.addRegister(resultType);
    if (editorIndex_)
    {
        if (const auto* imported = findNativeAlias(owner->text))
        {
            editorIndex_->use(owner->range, imported->aliasRange);
        }
    }
    program_.append(currentBlock_,
                    {.opcode = IrOpcode::NativeCall,
                     .range = expr.range,
                     .result = result,
                     .callee = binding,
                     .argumentOffset = program_.appendCallArguments(registers),
                     .argumentCount = static_cast<std::uint32_t>(registers.size())});
    release();
    return TypedValue{.reg = result, .type = resultType};
}
}
