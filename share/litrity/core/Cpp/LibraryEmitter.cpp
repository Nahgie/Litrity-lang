#include "Runtime/PhysicalSize.h"
#include "Cpp/LibraryEmitter.h"
#include "Cpp/CppExports.h"
#include "Cpp/ContainerExport.h"
#include "Cpp/LibraryAggregates.h"
#include "Cpp/LibraryCAbi.h"
#include "Compiler/ProjectName.h"

#include <algorithm>
#include <charconv>
#include <new>
#include <optional>
#include <stdexcept>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <tuple>

namespace litrity::cpp_detail
{
namespace
{
using Kind = CppEmissionErrorKind;

CppEmissionError translated(const PublicInterfaceError& error) noexcept
{
    switch (error.kind)
    {
    case PublicInterfaceErrorKind::OutOfMemory:
        return {Kind::OutOfMemory, {}, error.message};
    case PublicInterfaceErrorKind::ResourceLimit:
        return {Kind::ResourceLimit, {}, error.message};
    case PublicInterfaceErrorKind::InternalFailure:
        return {Kind::InternalFailure, {}, error.message};
    default:
        return {Kind::Unsupported, {}, error.message};
    }
}

constexpr std::string_view kHeader = R"CPP(
enum class StatusKind : std::uint8_t
{
    Success,
    BoundaryFailure,
    Fatal,
    Disabled,
    Busy,
    InvalidLifecycle,
};

struct Diagnostic
{
    std::uint32_t code = 0;
    std::uint32_t source = std::numeric_limits<std::uint32_t>::max();
    std::size_t begin = 0;
    std::size_t end = 0;
    std::uint32_t function = 0;
    std::int32_t foreignStatus = 0;
};

struct Status
{
    StatusKind kind = StatusKind::Success;
    Diagnostic diagnostic;

    [[nodiscard]] bool succeeded() const noexcept
    {
        return kind == StatusKind::Success;
    }
};

namespace detail
{
class Access;
}

// One object owns one initialized library state. Construction itself allocates
// nothing; create publishes a new object only after successful initialization.
// Failed creation leaves its output unchanged. A fatal call permanently disables
// that state. Moving transfers it; there is no reset or implicit restart.
class Object
{
public:
    Object() noexcept = default;
    Object(const Object&) = delete;
    Object& operator=(const Object&) = delete;
    Object(Object&& other) noexcept;
    Object& operator=(Object&& other) noexcept;
    ~Object();

    [[nodiscard]] static Status create(Object& output) noexcept;
    [[nodiscard]] Status diagnostic() const noexcept;

private:
    friend class detail::Access;
    void* control_ = nullptr;
};

// Keep the object alive through call admission. Its admitted invocation retains
// state through execution and cleanup. Concurrent calls/reentry return Busy.
// Output references change only on complete success; ordinary bool false is a
// successful value. Diagnostics retain stable LTR numeric codes and byte offsets.
)CPP";

constexpr std::string_view kAccess = R"CPP(
namespace detail
{
class Access
{
public:
    // The private factory and scalar invocation policy share one work limit.
    // Finite-budget generated engines retain their dynamic metered path.
    static constexpr std::uint64_t kMaximumWork = 0;

    [[nodiscard]] static auto view(const Object& object) noexcept
    {
        return Engine::borrow(object.control_);
    }

)CPP";

constexpr std::string_view kValueAccess = R"CPP(    template <typename Public, typename Storage>
    [[nodiscard]] static Public take(Storage& input) noexcept
    {
        Public result;
        if constexpr (requires { result.view_; })
        {
            result.storage_ = input.releaseOwnership(result.view_);
        }
        else if constexpr (requires { result.storage_; })
        {
            result.storage_ = input.releaseOwnership(result.data_, result.size_);
        }
        else
        {
            result.data_ = input.releaseOwnership(result.size_);
        }
        return result;
    }

)CPP";

constexpr std::string_view kGraphAccess = R"CPP(
    template <typename Public, typename View>
    [[nodiscard]] static Public takeGraph(::litrity::cpp_runtime::LibraryAggregateBuffer<View>& input) noexcept
    {
        Public result;
        const View* view = nullptr;
        auto* storage = input.releaseOwnership(view);
        if constexpr (requires { result.view_; })
        {
            result.storage_ = storage;
            result.view_ = view;
        }
        else
        {
            result.arena_ = storage;
            result.data_ = const_cast<std::remove_const_t<std::remove_pointer_t<decltype(view->data)>>*>(view->data);
            result.size_ = view->size;
        }
        if constexpr (requires { result.capacity_; view->size; })
        {
            result.capacity_ = view->size;
        }
        return result;
    }

)CPP";

constexpr std::string_view kPublicationAccess = R"CPP(
    template <typename Public>
    [[nodiscard]] static void*& mutations(Public& value) noexcept
    {
        return value.mutations_;
    }

    template <typename Public>
    [[nodiscard]] static std::size_t& capacity(Public& value) noexcept
    {
        return value.capacity_;
    }

    template <typename Public>
    [[nodiscard]] static auto root(Public& value) noexcept
    {
        using View = std::remove_const_t<std::remove_pointer_t<decltype(value.view_)>>;
        return const_cast<View*>(value.view_);
    }

    template <typename Public, typename View>
    static void install(void* pointer, void*& root, std::byte* storage, const void* input) noexcept
    {
        auto& owner = *static_cast<Public*>(pointer);
        const auto& view = *static_cast<const View*>(input);
        if constexpr (requires { owner.view_; })
        {
            if (storage)
            {
                delete[] owner.storage_;
                owner.storage_ = storage;
                owner.view_ = &view;
                root = const_cast<View*>(&view);
            }
        }
        else
        {
            if (storage)
            {
                if (owner.arena_)
                {
                    delete[] owner.arena_;
                }
                else if constexpr (requires { owner.storage_; })
                {
                    delete[] static_cast<std::byte*>(owner.storage_);
                    owner.storage_ = nullptr;
                }
                else
                {
                    delete[] owner.data_;
                }
                owner.arena_ = storage;
            }
            owner.data_ = const_cast<std::remove_const_t<std::remove_pointer_t<decltype(view.data)>>*>(view.data);
            owner.size_ = view.size;
            *static_cast<View*>(root) = view;
        }
    }

)CPP";

constexpr std::string_view kDefinitions =
    R"CPP(    [[nodiscard]] static Status translate(const litrity::cpp_runtime::LibraryFailure& failure) noexcept
    {
        using Kind = litrity::cpp_runtime::LibraryFailureKind;
        Status result;
        switch (failure.kind)
        {
        case Kind::Boundary:
            result.kind = StatusKind::BoundaryFailure;
            break;
        case Kind::Fatal:
            result.kind = StatusKind::Fatal;
            break;
        case Kind::Disabled:
            result.kind = StatusKind::Disabled;
            break;
        case Kind::Busy:
            result.kind = StatusKind::Busy;
            break;
        case Kind::InvalidLifecycle:
            result.kind = StatusKind::InvalidLifecycle;
            break;
        }
        const auto& diagnostic = failure.diagnostic;
        result.diagnostic = {static_cast<std::uint32_t>(diagnostic.code),
                             diagnostic.location.source,
                             diagnostic.location.begin,
                             diagnostic.location.end,
                             diagnostic.function,
                             failure.foreignStatus};
        return result;
    }
};
}

Object::Object(Object&& other) noexcept
    : control_(std::exchange(other.control_, nullptr))
{
}

Object& Object::operator=(Object&& other) noexcept
{
    if (this != &other)
    {
        // Publish replacement before cleanup can reenter this still-live object.
        // Do not overwrite a newer replacement installed by a cleanup callback.
        auto* previous = std::exchange(control_, std::exchange(other.control_, nullptr));
        Engine::retire(previous);
    }
    return *this;
}

Object::~Object()
{
    Engine::retire(std::exchange(control_, nullptr));
}

Status Object::diagnostic() const noexcept
{
    if (!control_)
    {
        return detail::Access::translate({litrity::cpp_runtime::LibraryFailureKind::InvalidLifecycle,
                                          {litrity::DiagnosticCode::ApiInvalidLifecycle, {}, 0}});
    }
    const auto diagnostic = detail::Access::view(*this).diagnostic();
    return diagnostic ? detail::Access::translate(*diagnostic) : Status{};
}
)CPP";

class LibraryEmitter
{
public:
    LibraryEmitter(const TypedProgram& program,
                   const ProjectManifest& project,
                   std::pmr::memory_resource* resource,
                   const PublicInterface* compiledInterface,
                   std::span<const CppNativeIntegerLeaf> nativeIntegerLeaves)
        : program_(program)
        , project_(project)
        , compiledInterface_(compiledInterface)
        , nativeIntegerLeaves_(nativeIntegerLeaves)
        , result_{std::pmr::string(resource),
                  std::pmr::string(resource),
                  std::pmr::string(resource),
                  std::pmr::string(resource),
                  std::pmr::string(resource),
                  std::pmr::string(resource),
                  std::pmr::string(resource),
                  CppNativeSources(resource),
                  CppProgramSources(resource),
                  std::pmr::vector<LibraryPublicHeader>(resource)}
        , engineNamespace_(resource)
        , nominals_(resource)
        , aggregates_(resource)
    {
    }

    std::expected<LibrarySources, CppEmissionError> generate()
    {
        if (project_.kind != ProjectKind::Library || project_.output == ProjectOutputKind::Executable ||
            !program_.hostBindings().empty())
        {
            return std::unexpected(
                CppEmissionError{Kind::Unsupported,
                                 {},
                                 "C++ library emission requires an entry-free library without internal Host bindings"});
        }
        // The interface builder validates its bounded metadata tables before
        // indexing them. emitCpp then independently verifies the complete IR;
        // selection does not replace or bypass body/ownership verification.
        std::optional<PublicInterface> ownedInterface;
        if (!compiledInterface_)
        {
            auto interface = buildPublicInterface(program_, 0, result_.source.get_allocator().resource());
            if (!interface)
            {
                return std::unexpected(translated(interface.error()));
            }
            ownedInterface.emplace(std::move(*interface));
            compiledInterface_ = &*ownedInterface;
        }
        // Selection is rechecked against this emission request's project; the
        // owned source identities/types need no second construction or parsing.
        auto selection =
            project_.cppExports.empty()
                ? selectGlobalCppExports(*compiledInterface_, result_.source.get_allocator().resource())
                : selectCppExports(*compiledInterface_, project_.cppExports, result_.source.get_allocator().resource());
        if (!selection)
        {
            auto failure = translated(selection.error());
            if (selection.error().function < program_.functionCount())
            {
                failure.range = program_.function(selection.error().function).range;
            }
            return std::unexpected(std::move(failure));
        }
        bool boundaryInputs = false;
        bool referenceInputs = false;
        bool managedResult = false;
        std::uint32_t managedTypes = 0;
        std::uint32_t mutableTypes = 0;
        bool publishedReferences = false;
        bool cArrayFactories = false;
        const auto prepareArrayFactory = [&](IrTypeMetadata metadata, const LibraryType& type)
        {
            if (!type.array || (type.element != ValueType::String && type.enumeration == kInvalidIrEnumId))
            {
                return true;
            }
            cArrayFactories = true;
            mutableTypes |= type.bit;
            if (type.enumeration != kInvalidIrEnumId)
            {
                nominals_.requireMutableArray(type.enumeration);
            }
            return aggregates_.requireGraph(program_, nominals_, metadata);
        };
        std::pmr::vector<IrFunctionId> asyncFunctions(result_.source.get_allocator().resource());
        std::pmr::vector<IrFunctionId> externalFunctions(result_.source.get_allocator().resource());
        const bool partitioned = CppProgramSources::required(program_);
        externalFunctions.reserve(selection->size());
        for (const auto& item : *selection)
        {
            const auto& function = *item.function;
            exportRange_ = program_.function(function.function).range;
            externalFunctions.push_back(function.function);
            auto unsupportedResult = unsupportedContainerSurface(program_,
                                                                 function.returnType,
                                                                 function.canonicalSignature,
                                                                 std::nullopt,
                                                                 result_.source.get_allocator().resource());
            if (unsupportedResult)
            {
                unsupportedResult->range = exportRange_;
                return std::unexpected(std::move(*unsupportedResult));
            }
            for (std::size_t index = 0; index < function.arguments.size(); ++index)
            {
                auto unsupportedArgument = unsupportedContainerSurface(program_,
                                                                       function.arguments[index].type,
                                                                       function.canonicalSignature,
                                                                       index,
                                                                       result_.source.get_allocator().resource());
                if (unsupportedArgument)
                {
                    unsupportedArgument->range = exportRange_;
                    return std::unexpected(std::move(*unsupportedArgument));
                }
            }
            const auto resultType = aggregates_.select(program_, nominals_, function.returnType);
            if (!prepareArrayFactory(function.returnType, resultType))
            {
                return unsupported();
            }
            managedTypes |= resultType.bit;
            managedResult |= resultType.managed();
            boundaryInputs |= resultType.enumeration != kInvalidIrEnumId;
            switch (function.kind)
            {
            case PublicFunctionKind::Free:
            case PublicFunctionKind::StaticMethod:
                break;
            default:
                return unsupported();
            }
            if ((function.executionKind != FunctionKind::Ordinary && function.executionKind != FunctionKind::Async) ||
                resultType.name.empty())
            {
                return unsupported();
            }
            if (function.executionKind == FunctionKind::Async)
            {
                asyncFunctions.push_back(function.function);
            }
            std::size_t borrowedArguments = 0;
            bool writable = false;
            for (const auto& argument : function.arguments)
            {
                const auto type = aggregates_.select(program_, nominals_, argument.type);
                if (!prepareArrayFactory(argument.type, type))
                {
                    return unsupported();
                }
                managedTypes |= type.bit;
                boundaryInputs |= argument.type.type == ValueType::Char || type.enumeration != kInvalidIrEnumId;
                const bool reference = argument.mode == PublicArgumentMode::MutableReference ||
                                       argument.mode == PublicArgumentMode::ConstReference;
                referenceInputs |= reference;
                borrowedArguments += reference;
                writable |= argument.mode == PublicArgumentMode::MutableReference;
                if ((argument.mode != PublicArgumentMode::Value && !reference) ||
                    argument.type.type == ValueType::Void || type.name.empty())
                {
                    return unsupported();
                }
                if (argument.mode == PublicArgumentMode::MutableReference &&
                    (type.managed() || type.enumeration != kInvalidIrEnumId))
                {
                    if (!aggregates_.requireGraph(program_, nominals_, argument.type))
                    {
                        return unsupported();
                    }
                    publishedReferences = true;
                    mutableTypes |= type.bit;
                    if (type.array && type.enumeration != kInvalidIrEnumId)
                    {
                        nominals_.requireMutableArray(type.enumeration);
                    }
                }
            }
            if (writable && borrowedArguments + (function.returnType.type != ValueType::Void) > 1)
            {
                for (const auto& argument : function.arguments)
                {
                    if (argument.mode != PublicArgumentMode::Value &&
                        aggregates_.select(program_, nominals_, argument.type).managed() &&
                        !aggregates_.requireGraph(program_, nominals_, argument.type, false))
                    {
                        return unsupported();
                    }
                }
            }
            boundaryInputs |= writable && borrowedArguments + (function.returnType.type != ValueType::Void) > 1;
        }
        nominals_.finalize(program_, *compiledInterface_);
        aggregates_.finalize(program_, *compiledInterface_, nominals_);
        hasNominals_ = !nominals_.empty();
        // Distinct language types can collapse at the C++ boundary (char/u32,
        // or aggregate value/const-ref views). Reject duplicate C++ signatures
        // before publishing a header. Reuse the selection storage for sorting.
        if (project_.cppExports.empty())
        {
            for (std::size_t first = 0; first < selection->size();)
            {
                std::size_t last = first + 1;
                while (last < selection->size() &&
                       compareCppExportPaths((*selection)[first].path, (*selection)[last].path) == 0)
                {
                    ++last;
                }
                auto group = std::span(*selection).subspan(first, last - first);
                std::ranges::sort(group,
                                  [&](const auto& a, const auto& b)
                                  {
                                      const auto order = compareSignatures(*a.function, *b.function);
                                      return order != 0
                                                 ? order < 0
                                                 : a.function->canonicalSignature < b.function->canonicalSignature;
                                  });
                for (std::size_t index = 1; index < group.size(); ++index)
                {
                    if (compareSignatures(*group[index - 1].function, *group[index].function) == 0)
                    {
                        return std::unexpected(
                            CppEmissionError{Kind::Unsupported,
                                             program_.function(group[index].function->function).range,
                                             "global overloads have the same generated C++ parameter types"});
                    }
                }
                first = last;
            }
        }
        std::ranges::sort(asyncFunctions);
        asyncFunctions.erase(std::unique(asyncFunctions.begin(), asyncFunctions.end()), asyncFunctions.end());
        auto& name = result_.namespaceName;
        name = "litrity_library_";
        constexpr char kHex[] = "0123456789abcdef";
        for (const std::uint8_t byte : project_.name)
        {
            name += kHex[byte >> 4];
            name += kHex[byte & 15];
        }
        std::pmr::string privateUnit(result_.source.get_allocator().resource());
        if (partitioned)
        {
            privateUnit = "unit0_";
            privateUnit += name;
        }
        auto source = emitCpp(program_,
                              {.internalLinkage = true,
                               .callLimits = project_.callLimits,
                               .nativeHeaders = project_.native.headers,
                               .nativeProject = project_.name,
                               .nativeIntegerLeaves = nativeIntegerLeaves_,
                               .nativeAdapterOutput = &result_.nativeAdapter,
                               .synchronousAsyncFunctions = asyncFunctions,
                               .publishManagedReferences = publishedReferences,
                               .programOutput = &result_.program,
                               .externalFunctions = externalFunctions,
                               .sharedNamespace = privateUnit},
                              result_.source.get_allocator().resource());
        if (!source)
        {
            return std::unexpected(std::move(source.error()));
        }
        result_.source = std::move(*source);
        if (partitioned)
        {
            engineNamespace_ = "litrity::generated::";
            engineNamespace_ += privateUnit;
        }
        aggregates_.setPrivateNamespace(engineNamespace());
        implementationBytes_ = result_.program.shared.size() + result_.nativeAdapter.primary.size();
        for (const auto& unit : result_.program.units)
        {
            implementationBytes_ += unit.size();
        }
        for (const auto& unit : result_.nativeAdapter.additional)
        {
            implementationBytes_ += unit.source.size();
        }
        append(result_.header, "#pragma once\n\n#include <cstddef>\n#include <cstdint>\n#include <limits>\n\n");
        nominals_.emitHeader(program_, result_.header, result_.source, result_.publicHeaders, implementationBytes_);
        aggregates_.emitHeader(program_, result_.header, result_.source, result_.publicHeaders, implementationBytes_);
        append(result_.header, "namespace ");
        append(result_.header, name);
        append(result_.header, "\n{\n");
        append(result_.header, kHeader);
        // This exact public include is separate from the selected runtime assets.
        append(result_.source, "\n#include \"");
        append(result_.source, name);
        append(result_.source, ".h\"\n");
        if (!aggregates_.empty())
        {
            append(result_.source, "#include \"Cpp/LibraryAggregate.h\"\n");
        }
        else if (managedTypes != 0 || nominals_.hasArrays())
        {
            append(result_.source, "#include \"Cpp/LibraryValue.h\"\n");
        }
        else if (boundaryInputs)
        {
            append(result_.source, "#include \"Cpp/LibraryOutput.h\"\n");
        }
        if (publishedReferences || cArrayFactories)
        {
            append(result_.source, "#include \"Cpp/LibraryPublication.h\"\n");
        }
        if (referenceInputs)
        {
            append(result_.source, "#include \"Cpp/LibraryReference.h\"\n");
        }
        append(result_.source, "\nnamespace ");
        append(result_.source, name);
        append(result_.source, "\n{\nnamespace\n{\nusing Engine = ");
        append(result_.source, engineNamespace());
        append(result_.source, "::LibraryInstance;\n}\n");
        append(result_.source, kAccess);
        if (managedResult)
        {
            append(result_.source, kValueAccess);
        }
        if (!aggregates_.empty())
        {
            append(result_.source, kGraphAccess);
        }
        if (publishedReferences || cArrayFactories)
        {
            append(result_.source, kPublicationAccess);
        }
        append(result_.source, kDefinitions);
        emitLibraryValueTypes(result_.header, result_.source, managedTypes, mutableTypes, !aggregates_.empty());
        nominals_.emitDefinitions(program_, result_.header, result_.source);
        aggregates_.emitDefinitions(program_, result_.header, result_.source);
        emitBoundedCalls(*selection);
        append(result_.header, "namespace exports\n{\n");
        append(result_.source, "\nStatus Object::create(Object& output) noexcept\n{\n");
        append(result_.source, "    auto owner = Engine::createInitialized(litrity::runtime::CallLimits{");
        number(result_.source, project_.callLimits.maximumCallDepth);
        append(result_.source, "U, ");
        number(result_.source, project_.callLimits.maximumStackBytes);
        append(result_.source, "ULL}, detail::Access::kMaximumWork);\n    if (!owner)\n    {\n");
        append(result_.source, "        return detail::Access::translate(owner.error());\n    }\n");
        append(result_.source,
               "    // Publish before retirement; cleanup may replace output again.\n"
               "    auto* previous = std::exchange(output.control_, owner->releaseOwnership());\n"
               "    Engine::retire(previous);\n    return {};\n}\n\n");
        // Keep proven C entries next to creation for the first public call.
        emitLibraryCAbi(result_,
                        program_,
                        project_,
                        *compiledInterface_,
                        *selection,
                        nominals_,
                        aggregates_,
                        implementationBytes_,
                        engineNamespace());
        implementationBytes_ += result_.cHeader.size() + result_.cSource.size() + result_.cObjectHeader.size();
        if (!result_.program.smallArrayResults.empty())
        {
            append(result_.source, "namespace detail\n{\n");
            for (const auto& proof : result_.program.smallArrayResults)
            {
                if (!proof.fixedEmptyReduction)
                {
                    emitSmallArrayFallback(proof);
                }
            }
            append(result_.source, "}\n\n");
        }
        // Place compact entry points next to creation. Keep their full lifecycle
        // fallback out of the first-call instruction working set.
        const bool hasCompactExports =
            !result_.program.totalExactLeaves.empty() || !result_.program.affineLocalRoots.empty() ||
            !result_.program.projectedLocalRoots.empty();
        if (hasCompactExports)
        {
            append(result_.source, "namespace detail\n{\n");
            for (const auto& item : *selection)
            {
                if (exactLeaf(item))
                {
                    signature(result_.source, item, SignatureKind::ExactFallback);
                    append(result_.source, ";\n");
                    emitFallbackPointer(item.function->function, false);
                }
            }
            append(result_.source, "}\n\n");
        }
        append(result_.source, "namespace exports\n{\n");
        if (hasCompactExports)
        {
            emitExactExports(*selection);
        }
        for (const auto& item : *selection)
        {
            openExportScope(result_.header, item.scope);
            if (boundedExport(item))
            {
                emitBoundedAdapter(item, static_cast<std::size_t>(&item - selection->data()));
            }
            else if (exactLeaf(item))
            {
                signature(result_.header, item);
                append(result_.header, ";\n");
            }
            else
            {
                openExportScope(result_.source, item.scope);
                emitFunction(item);
                if (!item.scope.empty())
                {
                    append(result_.source, "}\n");
                }
            }
            if (!item.scope.empty())
            {
                append(result_.header, "}\n");
            }
        }
        append(result_.header, "}\n}\n");
        append(result_.source, "}\n");
        if (hasCompactExports)
        {
            append(result_.source, "namespace detail\n{\n");
            for (const auto& item : *selection)
            {
                if (exactLeaf(item))
                {
                    emitFunction(item, true);
                    emitFallbackPointer(item.function->function, true);
                }
            }
            append(result_.source, "}\n");
        }
        append(result_.source, "}\n");
        emitBoundViews(*selection);
        return std::move(result_);
    }

private:
    [[nodiscard]] auto parameterKey(const PublicFunction& function, std::size_t index) const noexcept
    {
        const bool result = index == function.arguments.size();
        const auto mode = result ? PublicArgumentMode::MutableReference : function.arguments[index].mode;
        const auto type = publicMapping(result ? function.returnType : function.arguments[index].type);
        const bool input = !result && mode != PublicArgumentMode::MutableReference;
        const bool aggregate = type.aggregate != std::numeric_limits<std::size_t>::max();
        const auto name = aggregate && input ? type.viewName : type.name;
        const bool viewSuffix = !aggregate && type.managed() && input;
        const bool reference = result || mode != PublicArgumentMode::Value || aggregate;
        const bool constant =
            !result && (mode == PublicArgumentMode::ConstReference || (aggregate && mode == PublicArgumentMode::Value));
        return std::tuple{name, viewSuffix, reference, constant};
    }

    [[nodiscard]] std::int32_t compareSignatures(const PublicFunction& left, const PublicFunction& right) const noexcept
    {
        const auto leftCount = left.arguments.size() + (left.returnType.type != ValueType::Void);
        const auto rightCount = right.arguments.size() + (right.returnType.type != ValueType::Void);
        if (leftCount != rightCount)
        {
            return leftCount < rightCount ? -1 : 1;
        }
        for (std::size_t index = 0; index < leftCount; ++index)
        {
            const auto a = parameterKey(left, index);
            const auto b = parameterKey(right, index);
            if (a != b)
            {
                return a < b ? -1 : 1;
            }
        }
        return 0;
    }

    void openExportScope(std::pmr::string& output, std::string_view scope)
    {
        if (scope.empty())
        {
            return;
        }
        append(output, "namespace ");
        for (const auto byte : scope)
        {
            const auto text = byte == '.' ? std::string_view("::") : std::string_view(&byte, 1);
            append(output, text);
        }
        append(output, "\n{\n");
    }

    // User module components can themselves be named "bind". Keep the factory name
    // available in every view namespace by encoding that component and the escape prefix.
    void appendViewName(std::pmr::string& output, std::string_view name, bool escape)
    {
        if (!escape && !name.starts_with("encoded_"))
        {
            append(output, name);
            return;
        }
        constexpr std::string_view hex = "0123456789abcdef";
        append(output, "encoded_");
        for (const unsigned char byte : name)
        {
            const char digits[] = {hex[byte >> 4], hex[byte & 15]};
            append(output, std::string_view(digits, 2));
        }
    }

    void appendScopePath(std::pmr::string& output, std::string_view scope, bool view)
    {
        while (!scope.empty())
        {
            const auto separator = scope.find_first_of(".:");
            const auto component = scope.substr(0, separator);
            append(output, "::");
            if (view)
            {
                appendViewName(output, component, component == "bind");
            }
            else
            {
                append(output, component);
            }
            if (separator == scope.npos)
            {
                break;
            }
            scope.remove_prefix(separator + (scope[separator] == ':' ? 2 : 1));
        }
    }

    void emitBoundViews(std::span<const SelectedCppExport> exports)
    {
        auto* resource = result_.source.get_allocator().resource();
        result_.publicHeaders.emplace_back(resource);
        auto& file = result_.publicHeaders.back();
        file.path = validProjectName(project_.name) ? "litrity_" + project_.name : std::string(result_.namespaceName);
        file.path += ".hpp";
        auto& header = file.content;
        append(header, "#pragma once\n\n#include \"");
        append(header, result_.namespaceName);
        append(header, ".h\"\n");

        std::pmr::vector<const SelectedCppExport*> byScope(resource);
        byScope.reserve(exports.size());
        for (const auto& entry : exports)
        {
            byScope.push_back(&entry);
        }
        std::ranges::sort(byScope,
                          [](const auto* left, const auto* right)
                          {
                              if (const auto scope = compareCppExportPaths(left->scope, right->scope); scope != 0)
                              {
                                  return scope < 0;
                              }
                              const auto path = compareCppExportPaths(left->path, right->path);
                              return path == 0
                                         ? left->function->canonicalSignature < right->function->canonicalSignature
                                         : path < 0;
                          });
        for (std::size_t i = 0; i < byScope.size();)
        {
            const auto scope = byScope[i]->scope;
            append(header, "\nnamespace ");
            append(header, result_.namespaceName);
            append(header, "::modules");
            appendScopePath(header, scope, true);
            append(header, "\n{\nclass _module_view\n{\n    ::");
            append(header, result_.namespaceName);
            append(header, "::Object& _object;\n\npublic:\n    explicit _module_view(::");
            append(header, result_.namespaceName);
            append(header, "::Object& object) noexcept : _object(object) {}\n");
            do
            {
                const auto& item = *byScope[i++];
                append(header, "\n    ");
                signature(header, item, SignatureKind::Bound);
                append(header, "\n    {\n        ");
                const bool overloaded = (i > 1 && compareCppExportPaths(byScope[i - 2]->path, item.path) == 0) ||
                                        (i < byScope.size() && compareCppExportPaths(byScope[i]->path, item.path) == 0);
                if (overloaded)
                {
                    append(header, "using Call = ::");
                    append(header, result_.namespaceName);
                    append(header, "::Status (*)(decltype(_object)");
                    for (std::size_t argument = 0; argument < item.function->arguments.size(); ++argument)
                    {
                        append(header, ", decltype(a");
                        number(header, argument);
                        append(header, ")");
                    }
                    if (item.function->returnType.type != ValueType::Void)
                    {
                        append(header, ", decltype(output)");
                    }
                    append(header, ") noexcept;\n        return static_cast<Call>(&::");
                }
                else
                {
                    append(header, "return ::");
                }
                append(header, result_.namespaceName);
                append(header, "::exports");
                appendScopePath(header, item.scope, false);
                append(header, "::");
                append(header, item.name);
                if (overloaded)
                {
                    append(header, ")");
                }
                append(header, "(_object");
                for (std::size_t argument = 0; argument < item.function->arguments.size(); ++argument)
                {
                    append(header, ", a");
                    number(header, argument);
                }
                if (item.function->returnType.type != ValueType::Void)
                {
                    append(header, ", output");
                }
                append(header, ");\n    }\n");
            } while (i < byScope.size() && compareCppExportPaths(scope, byScope[i]->scope) == 0);
            append(header, "};\n[[nodiscard]] inline _module_view bind(::");
            append(header, result_.namespaceName);
            append(header, "::Object& object) noexcept { return _module_view(object); }\n}\n");
        }
        append(header, "\nnamespace Litrity\n{\nnamespace ");
        appendViewName(header, project_.name, !isCppExportName(project_.name));
        append(header, " = ::");
        append(header, result_.namespaceName);
        append(header, ";\n}\n");
        implementationBytes_ += header.size();
    }

    struct FunctionBoundary
    {
        std::size_t borrows = 0;
        bool inputs = false;
    };

    [[nodiscard]] std::string_view engineNamespace() const noexcept
    {
        return engineNamespace_.empty() ? std::string_view{"litrity::generated::unit0"}
                                        : std::string_view(engineNamespace_);
    }

    std::unexpected<CppEmissionError> unsupported() const noexcept
    {
        return std::unexpected(
            CppEmissionError{Kind::Unsupported,
                             exportRange_,
                             "selected C++ export requires a public type or reference mapping not yet implemented"});
    }

    void append(std::pmr::string& output, std::string_view text)
    {
        constexpr std::size_t kMaximumBytes =
            ::litrity::runtime::physicalSizeLimit(std::uint64_t{64} * std::uint64_t{1024} * 1024U);
        const auto extra = &output == &result_.source || &output == &result_.header ? 0 : output.size();
        const auto size = result_.source.size() + result_.header.size() + extra;
        if (implementationBytes_ > kMaximumBytes || size > kMaximumBytes - implementationBytes_ ||
            text.size() > kMaximumBytes - implementationBytes_ - size)
        {
            throw std::length_error("C++ public output exceeds its byte limit");
        }
        output.append(text);
    }

    void number(std::pmr::string& output, std::uint64_t value)
    {
        char buffer[32];
        const auto converted = std::to_chars(std::begin(buffer), std::end(buffer), value);
        append(output, std::string_view(buffer, converted.ptr));
    }

    [[nodiscard]] LibraryType publicMapping(IrTypeMetadata metadata) const noexcept
    {
        // Selection freezes this decision once. Builtin-only projects retain the
        // original direct lookup without entering nominal dispatch per use.
        if (!aggregates_.empty())
        {
            return aggregates_.type(program_, nominals_, metadata);
        }
        return hasNominals_ ? nominals_.type(program_, metadata) : libraryType(program_, metadata);
    }

    void publicType(std::pmr::string& output, const LibraryType& type, bool input)
    {
        if (input && type.aggregate != std::numeric_limits<std::size_t>::max())
        {
            append(output, type.viewName);
            return;
        }
        if (type.managed())
        {
            append(output, "::");
            append(output, result_.namespaceName);
            append(output, "::");
        }
        append(output, type.name);
        if (type.managed() && input)
        {
            append(output, "View");
        }
    }

    void storageType(std::pmr::string& output, const LibraryType& type)
    {
        if (type.aggregate != std::numeric_limits<std::size_t>::max())
        {
            append(output, "::litrity::cpp_runtime::LibraryAggregateBuffer<\n                ");
            append(output, type.viewName);
            append(output, ">");
            return;
        }
        if (!type.managed())
        {
            append(output, type.enumeration != kInvalidIrEnumId ? type.elementName : type.name);
            return;
        }
        if (type.array && type.element == ValueType::String)
        {
            append(output, "::litrity::cpp_runtime::LibraryStrings<::");
            append(output, result_.namespaceName);
            append(output, "::StringView>");
        }
        else
        {
            append(output, "::litrity::cpp_runtime::LibraryBuffer<");
            if (type.enumeration != kInvalidIrEnumId)
            {
                append(output, "\n            ");
            }
            append(output, type.elementName);
            append(output, ">");
        }
    }

    void checkImported(std::string_view prefix, std::size_t index)
    {
        append(result_.source, "            if (!");
        append(result_.source, prefix);
        number(result_.source, index);
        append(result_.source, ")\n            {\n                staged.stage(::std::unexpected(");
        append(result_.source, prefix);
        number(result_.source, index);
        append(result_.source, ".error()));\n                return {};\n            }\n");
    }

    static bool inlineValue(IrTypeMetadata type) noexcept
    {
        return type.type == ValueType::Struct || type.type == ValueType::FixedArray;
    }

    void privateType(IrTypeMetadata type)
    {
        LibraryText text(result_.source, result_.header);
        aggregates_.privateType(text, program_, type);
    }

    void importedValue(IrTypeMetadata metadata, const LibraryType& type, std::size_t index, bool graph = false)
    {
        if (type.aggregate != std::numeric_limits<std::size_t>::max() || graph)
        {
            append(result_.source, "i");
            number(result_.source, index);
            if (inlineValue(metadata))
            {
                append(result_.source, "->value()");
            }
        }
        else
        {
            append(result_.source, "*i");
            number(result_.source, index);
        }
    }

    void importAggregate(IrTypeMetadata metadata,
                         const LibraryType& type,
                         std::size_t index,
                         bool published = false,
                         bool graphBorrow = false,
                         bool writable = false)
    {
        if (inlineValue(metadata))
        {
            append(result_.source, "            auto i");
            number(result_.source, index);
            append(result_.source, " = ::litrity::cpp_runtime::FrameStorage<");
            privateType(metadata);
            append(result_.source, ">::create(state.memory);\n");
            checkImported("i", index);
        }
        else
        {
            append(result_.source, "            ");
            privateType(metadata);
            append(result_.source, " i");
            number(result_.source, index);
            append(result_.source, ";\n");
        }
        append(result_.source, "            const auto v");
        number(result_.source, index);
        append(result_.source, " = ::litrity::cpp_runtime::walkLibraryGraph(\n                state.memory, {");
        append(result_.source, published ? "b" : "r");
        number(result_.source, index);
        append(result_.source, ", &");
        importedValue(metadata, type, index, true);
        append(result_.source, ", ");
        number(result_.source, aggregates_.graphType(metadata));
        append(result_.source,
               "U}, PublicAggregateGraph::kMaximumDepth,\n"
               "                [&](auto& node) noexcept\n                {\n");
        if (graphBorrow)
        {
            append(result_.source,
                   "                    const auto borrowed = PublicAggregateGraph::borrowNode(node, *borrowSet, ");
            number(result_.source, index);
            append(result_.source, writable ? "U, true);\n" : "U, false);\n");
            append(
                result_.source,
                "                    if (!borrowed)\n                    {\n                        return PublicAggregateGraph::Result(::std::unexpected(borrowed.error()));\n                    }\n");
        }
        append(result_.source,
               "                    return PublicAggregateGraph::importNext(node, state.memory);\n"
               "                });\n");
        checkImported("v", index);
    }

    void
    importArgument(const PublicArgument& argument, const LibraryType& type, std::size_t index, bool graphBorrow = false)
    {
        const bool published = argument.mode == PublicArgumentMode::MutableReference;
        if (published || graphBorrow)
        {
            if (type.aggregate != std::numeric_limits<std::size_t>::max())
            {
                append(result_.source, "            const auto* b");
                number(result_.source, index);
                append(result_.source, published ? " = &r" : " = r");
                number(result_.source, index);
                append(result_.source, published ? "->view();\n" : ";\n");
            }
            else
            {
                append(result_.source, "            ");
                append(result_.source, aggregates_.viewType(argument.type));
                append(result_.source, "\n                publicView");
                number(result_.source, index);
                append(result_.source, "{r");
                number(result_.source, index);
                append(result_.source, published ? "->view().data, r" : "->data, r");
                number(result_.source, index);
                append(result_.source,
                       published ? "->view().size};\n            const auto* b"
                                 : "->size};\n            const auto* b");
                number(result_.source, index);
                append(result_.source, " = &publicView");
                number(result_.source, index);
                append(result_.source, ";\n");
            }
        }
        if (graphBorrow && published && type.aggregate != std::numeric_limits<std::size_t>::max())
        {
            // A default owner has no writable view storage. Its shared empty
            // sentinel is readonly; the owner itself is already registered.
            append(result_.source, "            if (Access::root(*r");
            number(result_.source, index);
            append(result_.source, "))\n            {\n                const auto borrow");
            number(result_.source, index);
            append(result_.source, " = borrowSet->add(::litrity::cpp_runtime::LibraryBorrow::from(*b");
            number(result_.source, index);
            append(result_.source, ", true), ");
            number(result_.source, index);
            append(result_.source, "U);\n                if (!borrow");
            number(result_.source, index);
            append(result_.source, ")\n                {\n                    staged.stage(::std::unexpected(borrow");
            number(result_.source, index);
            append(result_.source, ".error()));\n                    return {};\n                }\n            }\n");
        }
        if (type.aggregate != std::numeric_limits<std::size_t>::max() || published || graphBorrow)
        {
            importAggregate(argument.type, type, index, published || graphBorrow, graphBorrow, published);
            return;
        }
        append(result_.source, "            const auto v");
        number(result_.source, index);
        append(result_.source,
               type.array ? " = ::litrity::cpp_runtime::checkedLibrarySpan("
                          : " = ::litrity::cpp_runtime::checkedLibraryText(");
        append(result_.source, argument.mode == PublicArgumentMode::Value ? "a" : "r");
        number(result_.source, index);
        append(result_.source, argument.mode == PublicArgumentMode::Value ? ".data, a" : "->data, r");
        number(result_.source, index);
        append(result_.source, argument.mode == PublicArgumentMode::Value ? ".size);\n" : "->size);\n");
        checkImported("v", index);
        if (type.array && type.element == ValueType::Char)
        {
            append(result_.source, "            for (const auto character : *v");
            number(result_.source, index);
            append(result_.source, ")\n            {\n");
            append(result_.source,
                   "                if (character > 0x10ffffU || (character >= 0xd800U && character <= 0xdfffU))\n");
            append(
                result_.source,
                "                {\n                    staged.stage(::std::unexpected(::litrity::DiagnosticCode::ApiInvalidArgument));\n                    return {};\n                }\n            }\n");
        }
        append(result_.source, "            auto i");
        number(result_.source, index);
        if (type.enumeration != kInvalidIrEnumId)
        {
            append(result_.source, " = ::litrity::cpp_runtime::importLibraryEnumArray<");
            append(result_.source, libraryType(program_, {.type = type.element}).name);
            append(result_.source, ">(state.memory, *v");
            number(result_.source, index);
            append(result_.source, ", ::");
            append(result_.source, result_.namespaceName);
            append(result_.source, "::validEnum");
            number(result_.source, type.enumeration);
            append(result_.source, ");\n");
        }
        else if (type.array && type.element == ValueType::String)
        {
            append(result_.source, " = ::litrity::cpp_runtime::importLibraryStrings(state.memory, *v");
            number(result_.source, index);
            append(result_.source, ",\n                [](const auto& text) noexcept\n                {\n");
            append(
                result_.source,
                "                    return ::litrity::cpp_runtime::checkedLibraryText(text.data, text.size);\n                });\n");
        }
        else
        {
            append(result_.source,
                   type.array ? " = ::litrity::cpp_runtime::importLibraryArray(state.memory, *v"
                              : " = ::litrity::cpp_runtime::importLibraryString(state.memory, *v");
            number(result_.source, index);
            append(result_.source, ");\n");
        }
        checkImported("i", index);
    }

    enum class SignatureKind : std::int32_t
    {
        Public,
        Bound,
        ExactFallback,
        Inline,
        ScalarImplementation,
    };

    FunctionBoundary signature(std::pmr::string& output,
                               const SelectedCppExport& item,
                               SignatureKind mode = SignatureKind::Public,
                               std::size_t slot = 0)
    {
        const bool fallback = mode == SignatureKind::ExactFallback;
        const bool bound = mode == SignatureKind::Bound;
        FunctionBoundary boundary;
        bool writable = false;
        append(output, "[[nodiscard]] ");
        const auto* projection = fallback ? result_.program.projection(item.function->function) : nullptr;
        if (fallback && (!projection || projection->kind != CppProgramSources::ProjectionKind::Constant))
        {
            append(output, "static ");
        }
        if (mode == SignatureKind::Inline)
        {
            append(output, "inline ");
        }
        append(output, "::");
        append(output, result_.namespaceName);
        if (mode == SignatureKind::ScalarImplementation)
        {
            append(output, "::detail::ScalarResult\ninvokeBounded");
            number(output, slot);
        }
        else if (fallback)
        {
            append(output, "::Status\ninvokeExactFallback");
            number(output, item.function->function);
        }
        else
        {
            append(output, "::Status\n");
            append(output, item.name);
        }
        append(output, "(");
        if (!bound)
        {
            append(output, "\n    ::");
            append(output, result_.namespaceName);
            append(output, "::Object& object");
        }
        std::size_t index = 0;
        for (const auto& argument : item.function->arguments)
        {
            const auto type = publicMapping(argument.type);
            boundary.inputs |=
                argument.type.type == ValueType::Char || type.managed() || type.enumeration != kInvalidIrEnumId;
            boundary.borrows += argument.mode != PublicArgumentMode::Value;
            writable |= argument.mode == PublicArgumentMode::MutableReference;
            append(output, bound && index == 0 ? "\n    " : ",\n    ");
            if (argument.mode == PublicArgumentMode::ConstReference ||
                (type.aggregate != std::numeric_limits<std::size_t>::max() &&
                 argument.mode == PublicArgumentMode::Value))
            {
                append(output, "const ");
            }
            publicType(output, type, argument.mode != PublicArgumentMode::MutableReference);
            if (argument.mode != PublicArgumentMode::Value || type.aggregate != std::numeric_limits<std::size_t>::max())
            {
                append(output, "&");
            }
            append(output, " a");
            number(output, index++);
        }
        if (mode != SignatureKind::ScalarImplementation && item.function->returnType.type != ValueType::Void)
        {
            append(output, bound && index == 0 ? "\n    " : ",\n    ");
            publicType(output, publicMapping(item.function->returnType), false);
            append(output, "& output");
        }
        if (mode == SignatureKind::ScalarImplementation)
        {
            append(output, ",\n    FailureDiagnostic& failure");
        }
        append(output, bound ? ") const noexcept" : ") noexcept");
        // Result publication happens after read-only borrows end. Mutable
        // inputs must not modify that destination while the body executes.
        boundary.borrows = writable ? boundary.borrows + (item.function->returnType.type != ValueType::Void) : 0;
        return boundary;
    }

    [[nodiscard]] bool exactLeaf(const SelectedCppExport& item) const noexcept
    {
        return (std::ranges::binary_search(result_.program.totalExactLeaves, item.function->function) ||
                std::ranges::binary_search(result_.program.affineLocalRoots, item.function->function) ||
                result_.program.projection(item.function->function)) &&
               std::ranges::all_of(item.function->arguments,
                                   [](const auto& argument)
                                   {
                                       return argument.mode == PublicArgumentMode::Value;
                                   });
    }

    [[nodiscard]] bool boundedExport(const SelectedCppExport& item) const noexcept
    {
        return std::ranges::binary_search(result_.program.localMatrixRoots, item.function->function) &&
               std::ranges::all_of(item.function->arguments,
                                   [](const auto& arg)
                                   {
                                       return arg.mode == PublicArgumentMode::Value;
                                   });
    }

    void emitBoundedCalls(std::span<const SelectedCppExport> exports)
    {
        if (result_.program.localMatrixRoots.empty())
        {
            return;
        }
        bool opened = false;
        for (const auto& item : exports)
        {
            if (!boundedExport(item))
            {
                continue;
            }
            if (!opened)
            {
                append(result_.header,
                       "namespace detail\n{\n"
                       "struct ScalarResult\n{\n    std::int32_t value;\n    StatusKind kind;\n};\n"
                       "// A successful scalar call needs no diagnostic storage initialization.\n"
                       "union FailureDiagnostic\n{\n    constexpr FailureDiagnostic() noexcept {}\n"
                       "    Diagnostic value;\n};\n");
                append(result_.source, "namespace detail\n{\n");
                opened = true;
            }
            const auto slot = static_cast<std::size_t>(&item - exports.data());
            signature(result_.header, item, SignatureKind::ScalarImplementation, slot);
            append(result_.header, ";\n");
            signature(result_.source, item, SignatureKind::ScalarImplementation, slot);
            append(result_.source,
                   "\n{\n    auto instance = Access::view(object);\n"
                   "    return instance.dispatchBounded<\n        ::");
            append(result_.source, engineNamespace());
            append(result_.source, "::kRequiresFloatingEnvironment<");
            number(result_.source, item.function->function);
            append(result_.source, "U>, Access::kMaximumWork == 0>(\n        ::");
            append(result_.source, engineNamespace());
            append(result_.source, "::MatrixCall");
            number(result_.source, item.function->function);
            append(result_.source, "{");
            for (std::size_t i = 0; i < item.function->arguments.size(); ++i)
            {
                append(result_.source, i == 0 ? "a" : ", a");
                number(result_.source, i);
            }
            append(result_.source,
                   "},\n        [](std::int32_t value) noexcept { return ScalarResult{value, StatusKind::Success}; },\n"
                   "        [&failure](const auto& error) noexcept\n        {\n"
                   "            const auto status = Access::translate(error);\n"
                   "            std::construct_at(&failure.value, status.diagnostic);\n"
                   "            return ScalarResult{0, status.kind};\n        });\n}\n");
        }
        if (opened)
        {
            append(result_.source, "}\n\n");
            append(result_.header, "}\n\n");
        }
    }

    void emitBoundedAdapter(const SelectedCppExport& item, std::size_t slot)
    {
        signature(result_.header, item, SignatureKind::Inline);
        append(result_.header, "\n{\n    ::");
        append(result_.header, result_.namespaceName);
        append(result_.header, "::detail::FailureDiagnostic failure;\n    const auto result = ::");
        append(result_.header, result_.namespaceName);
        append(result_.header, "::detail::invokeBounded");
        number(result_.header, slot);
        append(result_.header, "(\n        object");
        for (std::size_t i = 0; i < item.function->arguments.size(); ++i)
        {
            append(result_.header, ", a");
            number(result_.header, i);
        }
        append(result_.header, ", failure);\n    if (result.kind == ::");
        append(result_.header, result_.namespaceName);
        append(result_.header,
               "::StatusKind::Success)\n    {\n        output = result.value;\n        return {};\n    }\n"
               "    return {result.kind, failure.value};\n}\n");
    }

    void emitExactExports(std::span<const SelectedCppExport> exports)
    {
        // Keep the shortest entries together near creation, ahead of the
        // signed recurrences and the range-guarded cyclic array projections.
        const auto hasTable = [&](const SelectedCppExport& item)
        {
            const auto* projection = result_.program.projection(item.function->function);
            return projection && (projection->kind == CppProgramSources::ProjectionKind::SignedTableRecurrence ||
                                  projection->kind == CppProgramSources::ProjectionKind::FixedCycle);
        };
        auto firstTable = exports.end();
        for (auto it = exports.begin(); it != exports.end(); ++it)
        {
            if (!exactLeaf(*it))
            {
                continue;
            }
            if (!hasTable(*it))
            {
                emitExactAdapter(*it);
            }
            else if (firstTable == exports.end())
            {
                firstTable = it;
            }
        }
        for (auto it = firstTable; it != exports.end(); ++it)
        {
            if (hasTable(*it) && exactLeaf(*it))
            {
                emitExactAdapter(*it);
            }
        }
    }

    // Defer the address-taking initializer until after the compact exports. An initializer
    // inside each wrapper can place its entire diagnostic path between adjacent public calls.
    void emitFallbackPointer(IrFunctionId id, bool definition)
    {
        auto& source = result_.source;
        append(source, definition ? "namespace\n{\nconstinit decltype(&invokeExactFallback"
                                  : "namespace\n{\nextern decltype(&invokeExactFallback");
        number(source, id);
        append(source, ") const volatile localFallback");
        number(source, id);
        if (definition)
        {
            append(source, " = &invokeExactFallback");
            number(source, id);
        }
        append(source, ";\n}\n");
    }

    void emitExactAdapter(const SelectedCppExport& item)
    {
        const auto id = item.function->function;
        auto& source = result_.source;
        openExportScope(source, item.scope);
        signature(source, item);
        append(source, "\n{\n    using Access = ::");
        append(source, result_.namespaceName);
        append(source, "::detail::Access;\n    auto instance = Access::view(object);\n");
        append(source, "    constexpr bool canInvokeLocal = Access::kMaximumWork == 0 && !::");
        append(source, engineNamespace());
        append(source, "::kRequiresFloatingEnvironment<");
        number(source, id);
        const auto* projection = result_.program.projection(id);
        append(source, projection && projection->kind == CppProgramSources::ProjectionKind::DecimalSplit
                           ? "U> && '0' == 48"
                           : "U>");
        if (projection && projection->kind == CppProgramSources::ProjectionKind::DecimalInterval)
        {
            append(source, " &&\n        ::");
            append(source, engineNamespace());
            append(source, "::kDecimalIntervalFits");
            number(source, id);
        }
        append(source, ";\n    if constexpr (canInvokeLocal)\n    {\n");
        const auto appendExactCall = [&]
        {
            append(source, "*::");
            append(source, engineNamespace());
            append(source, "::exactLeaf");
            number(source, id);
            append(source, "<false>(\n                    nullptr");
            for (std::size_t i = 0; i < item.function->arguments.size(); ++i)
            {
                append(source, ",\n                    a");
                number(source, i);
            }
            append(source, ");\n");
        };
        if (projection && projection->kind == CppProgramSources::ProjectionKind::ClosedRemainderSum)
        {
            append(source, "        if (instance.tryCompleteLocalInvocation()) [[likely]]\n        {\n"
                           "            output = ");
            appendExactCall();
        }
        else if (projection)
        {
            const bool total = projection->kind != CppProgramSources::ProjectionKind::Expression;
            if (total)
            {
                append(source, "        if (");
                if (projection->kind == CppProgramSources::ProjectionKind::FixedCycle)
                {
                    append(source, "::");
                    append(source, engineNamespace());
                    append(source, "::canProjectFixedCycle");
                    number(source, id);
                    append(source, "(a0) &&\n            ");
                }
                append(source, "instance.tryCompleteLocalInvocation()) [[likely]]\n        {\n            output = ::");
            }
            else
            {
                append(source, "        const auto value = ::");
            }
            append(source, engineNamespace());
            append(source, "::projectedLocalResult");
            number(source, id);
            append(source, item.function->arguments.empty() ? "();\n" : "(a0);\n");
            if (!total)
            {
                append(source,
                       "        if (value && instance.tryCompleteLocalInvocation()) [[likely]]\n        {\n"
                       "            output = *value;\n");
            }
        }
        else if (std::ranges::binary_search(result_.program.affineLocalRoots, id))
        {
            // The result is already a total two-operation expression of a value
            // argument. No body, owner or access to the engine spans admission.
            append(source, "        const auto value = ::");
            append(source, engineNamespace());
            append(source, "::affineLocalResult");
            number(source, id);
            append(source, "(a0);\n        if (instance.tryCompleteLocalInvocation())\n        {\n"
                           "            output = value;\n");
        }
        else
        {
            append(source, "        if (instance.tryInvokeLocal([=]() noexcept\n            {\n"
                           "                return ");
            appendExactCall();
            append(source, "            }, output))\n        {\n");
        }
        const auto fallbackCall = [&](std::string_view target)
        {
            append(source, "        return ::");
            append(source, result_.namespaceName);
            append(source, "::detail::");
            append(source, target);
            number(source, id);
            append(source, "(\n            object");
            for (std::size_t i = 0; i < item.function->arguments.size(); ++i)
            {
                append(source, ",\n            a");
                number(source, i);
            }
            append(source, ", output);\n");
        };
        append(source, "            return {};\n        }\n");
        fallbackCall("localFallback");
        append(source, "    }\n    else\n    {\n");
        fallbackCall("invokeExactFallback");
        append(source, "    }\n}\n\n");
        if (!item.scope.empty())
        {
            append(source, "}\n");
        }
    }

    void emitFunction(const SelectedCppExport& item, bool fallback = false)
    {
        const auto resultType = publicMapping(item.function->returnType);
        FunctionBoundary boundary;
        if (fallback)
        {
            boundary = signature(result_.source, item, SignatureKind::ExactFallback);
        }
        else
        {
            const auto begin = result_.header.size();
            boundary = signature(result_.header, item);
            // Declaration and definition have the same public signature.
            append(result_.source, std::string_view(result_.header).substr(begin));
            append(result_.header, ";\n");
        }
        const auto borrows = boundary.borrows;
        const bool graphBorrows =
            borrows > 1 && std::ranges::any_of(item.function->arguments,
                                               [&](const auto& argument)
                                               {
                                                   return argument.mode != PublicArgumentMode::Value &&
                                                          publicMapping(argument.type).managed();
                                               });
        const bool staging =
            boundary.inputs || resultType.managed() || borrows > 1 || resultType.enumeration != kInvalidIrEnumId;
        append(result_.source, "\n{\n    using Access = ::");
        append(result_.source, result_.namespaceName);
        append(result_.source, "::detail::Access;\n    auto instance = Access::view(object);\n");
        if (!aggregates_.empty())
        {
            append(result_.source, "    using PublicAggregateGraph [[maybe_unused]] = ::");
            append(result_.source, result_.namespaceName);
            append(result_.source, "::PublicAggregateGraph;\n");
        }
        for (std::size_t index = 0; index < item.function->arguments.size(); ++index)
        {
            if (item.function->arguments[index].mode != PublicArgumentMode::Value ||
                publicMapping(item.function->arguments[index].type).aggregate !=
                    std::numeric_limits<std::size_t>::max())
            {
                // A by-value lambda capture of a C++ reference would copy its
                // target. Capture the stable address, retaining the actual borrow.
                append(result_.source, "    auto* const r");
                number(result_.source, index);
                append(result_.source, " = &a");
                number(result_.source, index);
                append(result_.source, ";\n");
            }
        }
        if (borrows > 1 && item.function->returnType.type != ValueType::Void)
        {
            append(result_.source, "    const auto* const resultAddress = &output;\n");
        }
        if (staging)
        {
            append(result_.source, "    auto result = ::litrity::cpp_runtime::LibraryOutput<");
            if (resultType.aggregate != std::numeric_limits<std::size_t>::max() ||
                (resultType.array && resultType.enumeration != kInvalidIrEnumId))
            {
                append(result_.source, "\n        ");
            }
            storageType(result_.source, resultType);
            append(result_.source,
                   ">::invoke(\n        instance,\n"
                   "        [=]<bool Metered>(auto& state, auto& staged) noexcept\n"
                   "            -> ::std::expected<void, ::litrity::cpp_runtime::Failure>\n        {\n");
        }
        else
        {
            // Scalars need no independent allocation/staging owner. The engine
            // already retains their checked result through cleanup. Keep its
            // direct typed return and publish the caller's output only afterward.
            const auto plainInteger = [](ValueType type) noexcept
            {
                return isIntegerType(type) || type == ValueType::Bool;
            };
            const bool integerAdapter =
                (plainInteger(item.function->returnType.type) || item.function->returnType.type == ValueType::Void) &&
                std::ranges::all_of(item.function->arguments,
                                    [&](const auto& argument)
                                    {
                                        return argument.mode == PublicArgumentMode::Value &&
                                               plainInteger(argument.type.type);
                                    });
            if (integerAdapter && isIntegerType(item.function->returnType.type))
            {
                const auto& proofs = result_.program.smallArrayResults;
                const auto proof = std::ranges::lower_bound(
                    proofs, item.function->function, {}, &CppProgramSources::SmallArrayResult::function);
                if (proof != proofs.end() && proof->function == item.function->function)
                {
                    emitSmallArrayAdapter(*item.function, *proof);
                    return;
                }
            }
            append(result_.source, "    auto result = instance.invoke<");
            if (integerAdapter)
            {
                // Only this unstaged value adapter may use the private body's
                // transitive certificate. Other adapters keep the default scope.
                append(result_.source, "::");
                append(result_.source, engineNamespace());
                append(result_.source, "::kRequiresFloatingEnvironment<");
                number(result_.source, item.function->function);
                append(result_.source, "U>");
            }
            else
            {
                append(result_.source, "true");
            }
            append(result_.source, ", Access::kMaximumWork == 0>");
            append(result_.source,
                   "(\n"
                   "        [=]<bool Metered>(auto& state) noexcept\n        {\n");
        }
        if (graphBorrows)
        {
            emitGraphBorrowStart(*item.function);
        }
        else if (borrows > 1)
        {
            emitBorrowChecks(*item.function, borrows);
        }
        for (std::size_t index = 0; index < item.function->arguments.size(); ++index)
        {
            const auto type = publicMapping(item.function->arguments[index].type);
            if (type.managed())
            {
                importArgument(item.function->arguments[index],
                               type,
                               index,
                               graphBorrows && item.function->arguments[index].mode != PublicArgumentMode::Value);
            }
            else if (type.enumeration != kInvalidIrEnumId)
            {
                append(result_.source, "            if (!::");
                append(result_.source, result_.namespaceName);
                append(result_.source, "::validEnum");
                number(result_.source, type.enumeration);
                append(result_.source, "(static_cast<");
                append(result_.source, type.elementName);
                append(result_.source, ">(");
                argumentValue(*item.function, index);
                append(result_.source, ")))\n            {\n");
                append(
                    result_.source,
                    "                staged.stage(::std::unexpected(::litrity::DiagnosticCode::ApiInvalidArgument));\n"
                    "                return {};\n            }\n");
            }
            if (item.function->arguments[index].type.type == ValueType::Char)
            {
                append(result_.source, "            if (");
                argumentValue(*item.function, index);
                append(result_.source, " > 0x10ffffU || (");
                argumentValue(*item.function, index);
                append(result_.source, " >= 0xd800U && ");
                argumentValue(*item.function, index);
                append(
                    result_.source,
                    " <= 0xdfffU))\n            {\n                staged.stage(::std::unexpected(::litrity::DiagnosticCode::ApiInvalidArgument));\n                return {};\n            }\n");
            }
        }
        if (graphBorrows)
        {
            append(result_.source,
                   "            const auto borrowed = borrowSet->validate();\n            borrowSet.reset();\n");
            append(
                result_.source,
                "            if (!state.memory.valid())\n            {\n                return ::std::unexpected(\n                    ::litrity::cpp_runtime::Failure{::litrity::DiagnosticCode::InternalFailure, {}, 0});\n            }\n");
            append(
                result_.source,
                "            if (!borrowed)\n            {\n                staged.stage(::std::unexpected(borrowed.error()));\n                return {};\n            }\n");
        }
        for (std::size_t index = 0; index < item.function->arguments.size(); ++index)
        {
            const auto& argument = item.function->arguments[index];
            const auto type = publicMapping(argument.type);
            if (argument.mode != PublicArgumentMode::Value && !type.managed() && type.enumeration != kInvalidIrEnumId)
            {
                append(result_.source, "            auto i");
                number(result_.source, index);
                append(result_.source, " = static_cast<");
                append(result_.source, type.elementName);
                append(result_.source, ">(*r");
                number(result_.source, index);
                append(result_.source, ");\n");
            }
            if (argument.mode == PublicArgumentMode::MutableReference &&
                (type.managed() || type.enumeration != kInvalidIrEnumId))
            {
                emitPublicationContext(argument, type, index);
            }
        }
        if (inlineValue(item.function->returnType))
        {
            append(result_.source, "            auto returned = ::litrity::cpp_runtime::FrameStorage<");
            privateType(item.function->returnType);
            append(result_.source,
                   ">::create(state.memory);\n"
                   "            if (!returned)\n            {\n"
                   "                staged.stage(::std::unexpected(returned.error()));\n"
                   "                return {};\n            }\n");
        }
        append(result_.source, staging ? "            const auto value = ::" : "            return ::");
        append(result_.source, engineNamespace());
        const bool localScalar =
            !staging && std::ranges::binary_search(result_.program.localScalarRoots, item.function->function);
        append(result_.source, localScalar ? "::localRoot" : "::f");
        number(result_.source, item.function->function);
        append(result_.source,
               localScalar ? "<Access::kMaximumWork == 0, Metered>(\n                state, {}, "
                           : "<Metered>(\n                state, {}, ");
        number(result_.source, item.function->function);
        append(result_.source, "U");
        if (inlineValue(item.function->returnType))
        {
            append(result_.source, ", returned->value()");
        }
        for (std::size_t index = 0; index < item.function->arguments.size(); ++index)
        {
            append(result_.source, ",\n                ");
            if (item.function->arguments[index].mode != PublicArgumentMode::Value)
            {
                append(result_.source, "::litrity::cpp_runtime::LibraryReference(");
                const auto type = publicMapping(item.function->arguments[index].type);
                const auto& argument = item.function->arguments[index];
                const bool immutable = argument.mode == PublicArgumentMode::ConstReference;
                if (type.managed() || type.enumeration != kInvalidIrEnumId)
                {
                    if (immutable)
                    {
                        append(result_.source, "::std::as_const(");
                    }
                    if (type.managed())
                    {
                        importedValue(argument.type, type, index, !immutable || graphBorrows);
                    }
                    else
                    {
                        append(result_.source, "i");
                        number(result_.source, index);
                    }
                    if (immutable)
                    {
                        append(result_.source, ")");
                    }
                    else
                    {
                        append(result_.source, ", publication");
                        number(result_.source, index);
                        append(result_.source, ".publication()");
                    }
                }
                else
                {
                    argumentValue(*item.function, index);
                }
                append(result_.source, ")");
            }
            else
            {
                const auto type = publicMapping(item.function->arguments[index].type);
                const bool enumeration = !type.managed() && type.enumeration != kInvalidIrEnumId;
                if (enumeration)
                {
                    append(result_.source, "static_cast<");
                    append(result_.source, type.elementName);
                    append(result_.source, ">(");
                }
                if (type.managed())
                {
                    importedValue(item.function->arguments[index].type, type, index);
                }
                else
                {
                    append(result_.source, "a");
                    number(result_.source, index);
                }
                if (enumeration)
                {
                    append(result_.source, ")");
                }
            }
        }
        append(result_.source, ");\n");
        if (staging)
        {
            append(result_.source,
                   "            if (!value)\n            {\n                return ::std::unexpected(value.error());\n"
                   "            }\n");
            if (!resultType.managed() && resultType.enumeration != kInvalidIrEnumId)
            {
                append(result_.source, "            if (!::");
                append(result_.source, result_.namespaceName);
                append(result_.source, "::validEnum");
                number(result_.source, resultType.enumeration);
                append(result_.source, "(*value))\n            {\n");
                append(
                    result_.source,
                    "                return ::std::unexpected(::litrity::cpp_runtime::Failure{\n                    ");
                enumDiagnostic(resultType);
                append(result_.source, ", {}, ");
                number(result_.source, item.function->function);
                append(result_.source, "U});\n            }\n");
            }
            append(result_.source, "            staged.stage(");
            if (resultType.managed())
            {
                if (resultType.aggregate != std::numeric_limits<std::size_t>::max())
                {
                    append(result_.source, "\n                ");
                    storageType(result_.source, resultType);
                    append(result_.source, "::\n                copy<PublicAggregateGraph, ");
                    number(result_.source, resultType.aggregate);
                    append(result_.source, ">(state.memory, ");
                    append(result_.source, inlineValue(item.function->returnType) ? "returned->value()" : "*value");
                    append(result_.source, ")");
                }
                else if (!resultType.array)
                {
                    append(result_.source, "::litrity::cpp_runtime::exportLibraryString(*value)");
                }
                else if (resultType.enumeration != kInvalidIrEnumId)
                {
                    append(result_.source, "\n                ::litrity::cpp_runtime::exportLibraryEnumArray<\n");
                    append(result_.source, "                    ");
                    append(result_.source, resultType.elementName);
                    append(result_.source, ">(\n                    *value, ::");
                    append(result_.source, result_.namespaceName);
                    append(result_.source, "::validEnum");
                    number(result_.source, resultType.enumeration);
                    append(result_.source, ",\n                    ");
                    enumDiagnostic(resultType);
                    append(result_.source, ")");
                }
                else if (resultType.element == ValueType::String)
                {
                    storageType(result_.source, resultType);
                    append(result_.source, "::copy(*value)");
                }
                else
                {
                    append(result_.source, "::litrity::cpp_runtime::exportLibraryArray(*value)");
                }
            }
            else
            {
                append(result_.source, item.function->returnType.type == ValueType::Void ? "{}" : "*value");
            }
            append(result_.source, ");\n            return {};\n");
        }
        append(result_.source,
               "        });\n    if (!result)\n    {\n        return Access::translate(result.error());\n    }\n");
        if (item.function->returnType.type != ValueType::Void)
        {
            append(result_.source, "    output = ");
            if (resultType.managed())
            {
                append(result_.source, "Access::take<\n        ");
                publicType(result_.source, resultType, false);
                append(result_.source, ">(*result);\n");
            }
            else if (resultType.enumeration != kInvalidIrEnumId)
            {
                append(result_.source, "static_cast<");
                publicType(result_.source, resultType, false);
                append(result_.source, ">(*result);\n");
            }
            else
            {
                append(result_.source, "*result;\n");
            }
        }
        append(result_.source, "    return {};\n}\n\n");
    }

    void emitSmallArrayAdapter(const PublicFunction& function, const CppProgramSources::SmallArrayResult& proof)
    {
        if (proof.fixedEmptyReduction)
        {
            append(result_.source, "    if (Access::kMaximumWork == 0 && ::");
            append(result_.source, engineNamespace());
            append(result_.source, "::kLocalFixedReduction");
            number(result_.source, proof.function);
            append(result_.source, " &&\n        a");
            number(result_.source, proof.zeroParameter);
            append(result_.source, " <= 0 && instance.tryCompleteConstantInvocation())\n    {\n        output = ::");
            append(result_.source, engineNamespace());
            append(result_.source, "::kFixedReductionIdentity");
            number(result_.source, proof.function);
            append(result_.source, ";\n        return {};\n    }\n");
            emitScalarArrayInvocation(proof.function);
            return;
        }
        append(result_.source, "    if (Access::kMaximumWork == 0 && a");
        number(result_.source, proof.zeroParameter);
        append(result_.source,
               " == 0 && instance.tryCompleteConstantInvocation())\n"
               "    {\n        output = 0;\n        return {};\n    }\n");
        if (proof.singletonValueParameter)
        {
            append(result_.source, "    if constexpr (::litrity::cpp_runtime::LocalAppendArray<");
            publicType(result_.source, publicMapping({.type = proof.element}), false);
            append(result_.source, ", ");
            number(result_.source, proof.localCapacity);
            append(result_.source,
                   "U>::kEligible &&\n                  Access::kMaximumWork == 0)\n    {\n        if (a");
            number(result_.source, proof.zeroParameter);
            append(result_.source,
                   " == 1 && instance.tryCompleteLocalInvocation())\n        {\n            output = a");
            number(result_.source, *proof.singletonValueParameter);
            append(result_.source, ";\n            return {};\n        }\n    }\n");
        }
        append(result_.source, "    return ::");
        append(result_.source, result_.namespaceName);
        append(result_.source, "::detail::invokeArray");
        number(result_.source, function.function);
        append(result_.source, "(\n        instance");
        for (std::size_t index = 0; index < function.arguments.size(); ++index)
        {
            append(result_.source, ",\n        a");
            number(result_.source, index);
        }
        append(result_.source, ", output);\n}\n\n");
    }

    void emitSmallArrayFallback(const CppProgramSources::SmallArrayResult& proof)
    {
        // A named private function keeps full checked invocation and its spill
        // frame off the fast return. Public aliases use the same function.
        const auto id = proof.function;
        const auto& function = program_.function(id);
        append(result_.source, "[[nodiscard]] static Status invokeArray");
        number(result_.source, id);
        append(result_.source, "(\n    Engine::View instance");
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            const auto value = program_.parameterRegister(function.parameterOffset + index);
            append(result_.source, ",\n    ");
            publicType(result_.source, publicMapping({.type = program_.registerType(value)}), true);
            append(result_.source, " a");
            number(result_.source, index);
        }
        append(result_.source, ",\n    ");
        publicType(result_.source, publicMapping({.type = function.returnType}), false);
        append(result_.source, "& output) noexcept\n{\n");
        if (proof.compactLocal)
        {
            // Construction certifies the direct frame fits, maximum work is
            // checked below, and the module has no shared, foreign or scheduled
            // work. Only the accepted local layout can execute without a callback.
            append(result_.source,
                   "    if constexpr (Access::kMaximumWork == 0 &&\n"
                   "                  ::litrity::cpp_runtime::LocalAppendArray<");
            publicType(result_.source, publicMapping({.type = proof.element}), false);
            append(result_.source, ", ");
            number(result_.source, proof.localCapacity);
            append(result_.source, "U>::kEligible)\n    {\n        if (static_cast<::std::uint64_t>(a");
            number(result_.source, proof.zeroParameter);
            append(result_.source, ") <= ");
            number(result_.source, proof.localCapacity);
            append(result_.source,
                   "U &&\n            instance.tryInvokeLocal([=]() noexcept\n"
                   "            {\n                return ::");
            append(result_.source, engineNamespace());
            append(result_.source, "::compactLocalF");
            number(result_.source, id);
            append(result_.source, "(");
            for (std::uint32_t index = 0; index < function.parameterCount; ++index)
            {
                append(result_.source, index == 0 ? "\n                    a" : ",\n                    a");
                number(result_.source, index);
            }
            append(result_.source,
                   ");\n            }, output))\n"
                   "        {\n            return {};\n        }\n    }\n");
        }
        emitScalarArrayInvocation(id);
    }

    void emitScalarArrayInvocation(IrFunctionId id)
    {
        const auto& function = program_.function(id);
        append(result_.source,
               "    const auto result = instance.invoke<false, Access::kMaximumWork == 0>(\n"
               "        [=]<bool Metered>(auto& state) noexcept\n        {\n            return ::");
        append(result_.source, engineNamespace());
        append(result_.source, "::f");
        number(result_.source, id);
        append(result_.source, "<Metered>(state, {}, ");
        number(result_.source, id);
        append(result_.source, "U");
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            append(result_.source, ",\n                a");
            number(result_.source, index);
        }
        append(result_.source,
               ");\n        });\n    if (!result)\n    {\n"
               "        return Access::translate(result.error());\n    }\n"
               "    output = *result;\n    return {};\n}\n\n");
    }

    void emitPublicationContext(const PublicArgument& argument, const LibraryType& type, std::size_t index)
    {
        const bool managed = type.managed();
        if (type.aggregate != std::numeric_limits<std::size_t>::max())
        {
            // A valid default empty struct/dynamic owner may not yet have a root
            // cell. Materialize it before body entry; ordinary owners are direct.
            append(result_.source, "            if (!Access::root(*r");
            number(result_.source, index);
            append(result_.source, "))\n            {\n                const auto initialized =\n                    ");
            publicType(result_.source, type, false);
            append(result_.source, "::\n                    copyFrom(r");
            number(result_.source, index);
            append(result_.source, "->view(), *r");
            number(result_.source, index);
            append(result_.source, ");\n                if (!initialized.succeeded())\n                {\n");
            append(
                result_.source,
                "                    staged.stage(::std::unexpected(static_cast<::litrity::DiagnosticCode>(initialized.diagnostic.code)));\n                    return {};\n                }\n            }\n");
        }
        if (!managed)
        {
            append(result_.source, "            void* mutations");
            number(result_.source, index);
            append(result_.source, " = nullptr;\n            ::std::size_t capacity");
            number(result_.source, index);
            append(result_.source, " = 0;\n");
        }
        append(result_.source,
               "            ::litrity::cpp_runtime::LibraryPublishedRoot<PublicAggregateGraph> publication");
        number(result_.source, index);
        append(result_.source, "(\n                state.memory, r");
        number(result_.source, index);
        append(result_.source, ", ");
        if (type.aggregate != std::numeric_limits<std::size_t>::max())
        {
            append(result_.source, "Access::root(*r");
            number(result_.source, index);
            append(result_.source, ")");
        }
        else
        {
            append(result_.source, managed ? "&publicView" : "r");
            number(result_.source, index);
        }
        append(result_.source, ", ");
        number(result_.source, aggregates_.graphType(argument.type));
        append(result_.source, "U,\n                ");
        if (managed)
        {
            append(result_.source, "Access::mutations(*r");
            number(result_.source, index);
            append(result_.source, "), Access::capacity(*r");
            number(result_.source, index);
            append(result_.source, "),\n                &Access::install<\n                    ");
            publicType(result_.source, type, false);
            append(result_.source, ",\n                    ");
            append(result_.source, aggregates_.viewType(argument.type));
            append(result_.source, ">);\n");
        }
        else
        {
            append(result_.source, "mutations");
            number(result_.source, index);
            append(result_.source, ", capacity");
            number(result_.source, index);
            append(result_.source, ", nullptr);\n");
        }
    }

    void enumDiagnostic(const LibraryType& type)
    {
        append(result_.source, "::litrity::DiagnosticCode::");
        append(result_.source, program_.enumType(type.enumeration).isFlags ? "InvalidFlagsValue" : "InvalidEnumValue");
    }

    void argumentValue(const PublicFunction& function, std::size_t index)
    {
        append(result_.source, function.arguments[index].mode == PublicArgumentMode::Value ? "a" : "*r");
        number(result_.source, index);
    }

    void emitGraphBorrowStart(const PublicFunction& function)
    {
        append(
            result_.source,
            "            ::std::optional<::litrity::cpp_runtime::LibraryBorrowSet> borrowSet;\n            borrowSet.emplace(state.memory);\n");
        for (std::size_t index = 0; index < function.arguments.size(); ++index)
        {
            const auto& argument = function.arguments[index];
            if (argument.mode == PublicArgumentMode::Value)
            {
                continue;
            }
            append(result_.source, "            const auto rootBorrow");
            number(result_.source, index);
            append(result_.source, " = borrowSet->add(::litrity::cpp_runtime::LibraryBorrow::from(*r");
            number(result_.source, index);
            append(result_.source, argument.mode == PublicArgumentMode::MutableReference ? ", true), " : ", false), ");
            number(result_.source, index);
            append(result_.source, "U);\n");
            checkImported("rootBorrow", index);
        }
        if (function.returnType.type != ValueType::Void)
        {
            append(
                result_.source,
                "            const auto resultBorrow =\n                borrowSet->add(::litrity::cpp_runtime::LibraryBorrow::from(*resultAddress, false), ");
            number(result_.source, function.arguments.size());
            append(
                result_.source,
                "U);\n            if (!resultBorrow)\n            {\n                staged.stage(::std::unexpected(resultBorrow.error()));\n                return {};\n            }\n");
        }
    }

    void emitBorrowChecks(const PublicFunction& function, std::size_t count)
    {
        append(result_.source,
               "            {\n                using Borrows = ::std::array<::litrity::cpp_runtime::LibraryBorrow, ");
        number(result_.source, count);
        append(result_.source, ">;\n");
        if (count > 8)
        {
            append(
                result_.source,
                "                auto borrowStorage = ::litrity::cpp_runtime::FrameStorage<Borrows>::create(state.memory);\n"
                "                if (!borrowStorage)\n                {\n"
                "                    staged.stage(::std::unexpected(borrowStorage.error()));\n"
                "                    return {};\n                }\n"
                "                auto& borrows = borrowStorage->value();\n");
        }
        else
        {
            append(result_.source, "                Borrows borrows;\n");
        }
        std::size_t position = 0;
        for (std::size_t index = 0; index < function.arguments.size(); ++index)
        {
            if (function.arguments[index].mode == PublicArgumentMode::Value)
            {
                continue;
            }
            append(result_.source, "                borrows[");
            number(result_.source, position++);
            append(result_.source, "] = ::litrity::cpp_runtime::LibraryBorrow::from(*r");
            number(result_.source, index);
            append(result_.source,
                   function.arguments[index].mode == PublicArgumentMode::MutableReference ? ", true);\n"
                                                                                          : ", false);\n");
        }
        if (function.returnType.type != ValueType::Void)
        {
            append(result_.source, "                borrows[");
            number(result_.source, position);
            append(result_.source, "] = ::litrity::cpp_runtime::LibraryBorrow::from(*resultAddress, false);\n");
        }
        append(result_.source,
               "                if (!::litrity::cpp_runtime::libraryBorrowsValid(borrows))\n                {\n"
               "                    staged.stage(::std::unexpected(::litrity::DiagnosticCode::ApiInvalidArgument));\n"
               "                    return {};\n                }\n            }\n");
        if (count > 8)
        {
            // Release validation scratch before any language work; an upstream
            // cleanup failure must stop admission, not execute with poisoned state.
            append(result_.source,
                   "            if (!state.memory.valid())\n            {\n"
                   "                staged.stage(::std::unexpected(::litrity::DiagnosticCode::InternalFailure));\n"
                   "                return {};\n            }\n");
        }
    }

    const TypedProgram& program_;
    const ProjectManifest& project_;
    const PublicInterface* compiledInterface_;
    std::span<const CppNativeIntegerLeaf> nativeIntegerLeaves_;
    LibrarySources result_;
    std::pmr::string engineNamespace_;
    std::size_t implementationBytes_ = 0;
    LibraryNominals nominals_;
    LibraryAggregates aggregates_;
    bool hasNominals_ = false;
    SourceRange exportRange_{};
};
}

std::expected<LibrarySources, CppEmissionError>
emitCppLibrary(const TypedProgram& program,
               const ProjectManifest& project,
               std::pmr::memory_resource* resource,
               const PublicInterface* compiledInterface,
               std::span<const CppNativeIntegerLeaf> nativeIntegerLeaves) noexcept
{
    if (!resource)
    {
        return std::unexpected(CppEmissionError{Kind::InvalidIr, {}, "missing C++ library output resource"});
    }
    try
    {
        return LibraryEmitter(program, project, resource, compiledInterface, nativeIntegerLeaves).generate();
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(CppEmissionError{Kind::OutOfMemory, {}, "C++ public output allocation failed"});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(CppEmissionError{Kind::ResourceLimit, {}, "C++ public output exceeds its byte limit"});
    }
    catch (const runtime::OperationFailure& failure)
    {
        return std::unexpected(translated(publicInterfaceFailure(failure)));
    }
    catch (...)
    {
        return std::unexpected(CppEmissionError{Kind::InternalFailure, {}, "C++ public output failed"});
    }
}

}
