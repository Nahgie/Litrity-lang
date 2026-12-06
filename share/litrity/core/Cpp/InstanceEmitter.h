#pragma once

#include <string_view>

namespace litrity::cpp_detail
{

// Private module storage. Generated adapters call through invoke/runEntry;
// selected generated C++ interfaces must keep this storage and admission private.
template <typename Writer> class InstanceEmitter
{
public:
    explicit InstanceEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emitStateConstructor()
    {
        append("    explicit State(");
        if (writer_.hasMonotonicClock_)
        {
            append("runtime::stdlib::MonotonicClock& instanceClock,\n                   ");
        }
        if (writer_.hasManaged_)
        {
            append("cpp_runtime::MemoryDomain& domain,\n                   ");
        }
        if (writer_.hasFixedGlobals_)
        {
            append("GlobalValues& globals, ");
        }
        if (writer_.hasForeign_)
        {
            append("cpp_runtime::HostExecution& execution, ");
        }
        if (writer_.hasHosts_)
        {
            append("const HostBindings& connections,\n                   ");
        }
        if (writer_.hasHostObjects_)
        {
            append("cpp_runtime::HostObjectDomain& objectDomain,\n                   ");
        }
        if (writer_.hasScheduled_)
        {
            append("cpp_runtime::TaskRuntime& scheduling,\n                   ");
        }
        append("runtime::CallLimits limits, std::uint64_t maximumWork) noexcept\n");
        if (writer_.hasManaged_)
        {
            append("        : memory(domain)\n");
            if (writer_.hasFixedGlobals_)
            {
                append("        , fixedGlobals(globals)\n");
            }
            append("        , invocation(limits, maximumWork)\n");
        }
        else
        {
            append("        : invocation(limits, maximumWork)\n");
        }
        if (writer_.hasMonotonicClock_)
        {
            append("        , clock(instanceClock)\n");
        }
        if (writer_.hasScheduled_)
        {
            append("        , tasks(scheduling)\n");
        }
        if (writer_.hasForeign_)
        {
            append("        , host(execution)\n");
        }
        if (writer_.hasHosts_)
        {
            append("        , bindings(connections)\n");
        }
        if (writer_.hasHostObjects_)
        {
            append("        , objects(objectDomain)\n");
        }
        append("    {\n    }\n\n");
        if (writer_.hasScheduled_)
        {
            append("    explicit State(State& parent) noexcept\n        : State(parent, parent.memory");
            if (writer_.hasForeign_)
            {
                append(", parent.host");
            }
            if (writer_.hasHostObjects_)
            {
                append(", parent.objects");
            }
            append(")\n    {\n    }\n\n");
            append("    State(State& parent, cpp_runtime::MemoryDomain& domain");
            if (writer_.hasForeign_)
            {
                append(", cpp_runtime::HostExecution& execution");
            }
            if (writer_.hasHostObjects_)
            {
                append(",\n          cpp_runtime::HostObjectDomain& objectDomain");
            }
            append(") noexcept\n        : memory(domain)\n");
            if (writer_.hasFixedGlobals_)
            {
                append("        , fixedGlobals(parent.fixedGlobals)\n");
            }
            append("        , invocation(parent.invocation)\n");
            if (writer_.hasMonotonicClock_)
            {
                append("        , clock(parent.clock)\n");
            }
            append("        , tasks(parent.tasks)\n");
            if (writer_.hasForeign_)
            {
                append("        , host(execution)\n");
            }
            if (writer_.hasHosts_)
            {
                append("        , bindings(parent.bindings)\n");
            }
            if (writer_.hasHostObjects_)
            {
                append("        , objects(objectDomain)\n");
            }
            append("    {\n    }\n\n");
        }
    }

    void emitTaskState()
    {
        if (!writer_.hasScheduled_ || !writer_.executionPlan_.hasIndependentTasks())
        {
            return;
        }
        const bool splitBorrowedObjects = writer_.hasHostObjects_ && writer_.hasBlockingReferences_;
        append(splitBorrowedObjects
                   ? "class TaskMemoryDomain\n{\nprotected:\n    explicit TaskMemoryDomain(State& parent) noexcept\n"
                   : "class TaskDomains\n{\nprotected:\n    explicit TaskDomains(State& parent) noexcept\n");
        append("        : backing_(parent.tasks.taskMemory())\n");
        append("        , memory_(cpp_runtime::MemoryDomain::DeferredEnvironment{}, backing_.reusableResource(),\n");
        append("                  std::numeric_limits<std::size_t>::max(),\n");
        append("                  backing_.bounded() ? cpp_runtime::MemoryDomain::StorageRetention::Disabled\n");
        append("                                     : cpp_runtime::MemoryDomain::StorageRetention::Enabled)\n");
        if (writer_.hasHostObjects_ && !splitBorrowedObjects)
        {
            append("        , objects_(memory_, host_, parent.objects)\n");
        }
        append(splitBorrowedObjects ? "    {\n    }\n\n    ~TaskMemoryDomain()\n    {\n"
                                    : "    {\n    }\n\n    ~TaskDomains()\n    {\n");
        // Foreign poison is already published by resume/cleanup with its source
        // diagnostic. It must not fabricate physical allocator corruption.
        append("        if (!memory_.finish())\n        {\n            backing_.invalidate();\n        }\n    }\n\n");
        append("    cpp_runtime::TaskMemory& backing_;\n");
        append("    cpp_runtime::MemoryDomain memory_;\n");
        if (splitBorrowedObjects)
        {
            append("};\n\nclass TaskDomains : protected TaskMemoryDomain\n{\nprotected:\n");
            append("    explicit TaskDomains(State& parent) noexcept\n        : TaskMemoryDomain(parent)\n");
            append("        , objects_(memory_, host_, parent.objects)\n    {\n    }\n\n");
        }
        if (writer_.hasForeign_)
        {
            append("    cpp_runtime::HostExecution host_;\n");
        }
        if (writer_.hasHostObjects_)
        {
            append("    cpp_runtime::HostObjectDomain objects_;\n");
        }
        append("};\n\nclass WorkerState final : private TaskDomains, public State\n{\npublic:\n");
        append("    explicit WorkerState(State& parent) noexcept\n        : TaskDomains(parent)\n");
        append("        , State(parent, memory_");
        if (writer_.hasForeign_)
        {
            append(", host_");
        }
        if (writer_.hasHostObjects_)
        {
            append(", objects_");
        }
        append(")\n    {\n    }\n};\n\n");
        if (writer_.hasBlockingReferences_)
        {
            append("class BlockingReferenceState final : private ");
            append(splitBorrowedObjects ? "TaskMemoryDomain" : "TaskDomains");
            append(", public State\n{\npublic:\n");
            append("    static constexpr bool kBorrowsMemory = true;\n\n");
            append("    explicit BlockingReferenceState(State& parent) noexcept\n        : ");
            append(splitBorrowedObjects ? "TaskMemoryDomain(parent)\n" : "TaskDomains(parent)\n");
            append("        , State(parent, memory_, ");
            if (writer_.hasHostObjects_)
            {
                // Opaque refs retain the exact object-domain identity. Its
                // helper admission must use the same foreign execution state.
                append("parent.host, parent.objects");
            }
            else
            {
                append("host_");
            }
            append(")\n        , sharedAccess_(parent.memory)\n    {\n    }\n\n");
            append("    [[nodiscard]] bool prepareTaskState() const noexcept\n    {\n");
            append("        return sharedAccess_.valid();\n    }\n\nprivate:\n");
            append("    cpp_runtime::MemoryDomain::SharedAccess sharedAccess_;\n};\n\n");
        }
    }

    void emit(bool hasExactLeaves = false)
    {
        append("\ntemplate <bool Metered>\n");
        append("[[nodiscard]] std::expected<void, Failure> initializeState(State& state) noexcept\n{\n");
        append("    static_cast<void>(state);\n");
        writer_.emitInitializers();
        append("    return {};\n}\n\n");
        writer_.emitEntry();
        append("class Instance\n{\npublic:\n");
        append("    explicit Instance(");
        if (writer_.hasHosts_)
        {
            append("HostBindings bindings, ");
        }
        append("runtime::CallLimits limits = {}, std::uint64_t maximumWork = 0");
        if (writer_.hasManaged_)
        {
            append(",\n        std::pmr::memory_resource& resource = *std::pmr::get_default_resource(),\n");
            append("        std::size_t maximumBytes = std::numeric_limits<std::size_t>::max()");
        }
        append(") noexcept\n        : limits_(limits)\n        , maximumWork_(maximumWork)\n");
        if (writer_.hasHosts_)
        {
            append("        , bindings_(std::move(bindings))\n");
        }
        if (writer_.hasManaged_)
        {
            if (writer_.hasScheduled_)
            {
                append("        , taskMemory_(resource, maximumBytes)\n");
            }
            append("        , memory_(cpp_runtime::MemoryDomain::DeferredEnvironment{}, ");
            append(writer_.hasScheduled_ ? "taskMemory_" : "resource");
            append(", maximumBytes)\n");
        }
        append("    {\n    }\n\n    Instance(const Instance&) = delete;\n");
        if (writer_.hasManaged_ && !writer_.hasForeign_ && !writer_.hasScheduled_)
        {
            append("    [[nodiscard]] bool hasStandardUnboundedUpstream() const noexcept\n    {\n"
                   "        return memory_.hasStandardUnboundedUpstream();\n    }\n");
        }
        else if (hasExactLeaves)
        {
            // This scalar-only engine has no memory domain or upstream.
            append("    [[nodiscard]] static constexpr bool hasStandardUnboundedUpstream() noexcept\n"
                   "    {\n        return true;\n    }\n");
        }
        append("    Instance& operator=(const Instance&) = delete;\n\n    ~Instance()\n    {\n");
        append("        static_cast<void>(close());\n    }\n\n");
        // Declare boundary before deduced-return callers so all supported C++23
        // compilers can determine the result without a later member definition.
        emitBoundary();
        append("public:\n    [[nodiscard]] std::expected<void, ");
        append(writer_.hasForeign_ ? "HostExecutionFailure" : "Failure");
        append("> initialize() noexcept\n    {\n");
        append("        const auto admitted = admission_.beginInitialization();\n");
        emitAdmissionFailure();
        // With no globals, initializer body or external runtime hook, setup only
        // constructs integer counters and metadata. Leave the caller's FP state
        // untouched; unrelated exported floating functions keep their boundary.
        const bool emptyInitialization = !writer_.hasGlobalInitialization_ && !writer_.hasForeign_ &&
                                         !writer_.hasHosts_ && !writer_.hasScheduled_ && !writer_.hasHostObjects_ &&
                                         !writer_.hasFixedGlobals_ && !writer_.hasMonotonicClock_;
        const auto& matrixRoots = writer_.programSources_.localMatrixRoots;
        const bool isolatedRoots = emptyInitialization && !matrixRoots.empty();
        append(
            emptyInitialization
                ? "        const auto result = boundary<false>([&]() noexcept -> std::expected<void, Failure>\n        {\n"
                : "        const auto result = boundary([&]() noexcept -> std::expected<void, Failure>\n        {\n");
        append("            if (!limits_.valid())\n            {\n");
        append("                return std::unexpected(Failure{DiagnosticCode::ApiInvalidArgument, {}, 0});\n");
        append("            }\n");
        if (writer_.hasHosts_)
        {
            append("            if (!bindings_.valid())\n            {\n");
            append(
                "                return std::unexpected(Failure{DiagnosticCode::InvalidRuntimeInvocationArgument,\n");
            append("                    {}, 0});\n            }\n");
        }
        if (writer_.hasHostObjects_)
        {
            append("            objects_.emplace(memory_, host_, *bindings_.objects, bindings_.mainThread);\n");
            append("            const auto started = objects_->begin();\n            if (!started)\n            {\n");
            append("                return std::unexpected(Failure{started.error(), {}, 0});\n            }\n");
        }
        if (writer_.hasFixedGlobals_)
        {
            append("            auto globals = cpp_runtime::FrameStorage<GlobalValues>::create(memory_);\n");
            append("            if (!globals)\n            {\n");
            append("                return std::unexpected(Failure{globals.error(), {}, 0});\n            }\n");
            append("            globals_.emplace(std::move(*globals));\n");
        }
        append("            state_.emplace(");
        if (writer_.hasMonotonicClock_)
        {
            append("clock_, ");
        }
        if (writer_.hasManaged_)
        {
            append("memory_, ");
        }
        if (writer_.hasFixedGlobals_)
        {
            append("globals_->value(), ");
        }
        if (writer_.hasForeign_)
        {
            append("host_, ");
        }
        if (writer_.hasHosts_)
        {
            append("bindings_, ");
        }
        if (writer_.hasHostObjects_)
        {
            append("*objects_, ");
        }
        if (writer_.hasScheduled_)
        {
            append("tasks_, ");
        }
        append("limits_, maximumWork_);\n");
        append("            return cpp_runtime::invokeInstance(*state_,\n");
        append("                []<bool Metered>(State& state) noexcept\n                {\n");
        append("                    return initializeState<Metered>(state);\n                });\n        });\n");
        if (isolatedRoots)
        {
            // Nothing in this initializer can publish State or attach the memory domain to another engine.
            append("        if (result && state_->invocation.hasNoFrames() && memory_.permitsBoundedLocalReserve())\n"
                   "        {\n            isolatedRootBytes_ = localRootBytes_;\n        }\n");
        }
        append("        admission_.endInitialization(result.has_value());\n        if (!result)\n        {\n");
        append("            static_cast<void>(close());\n        }\n        return result;\n    }\n\n");
        if (!writer_.programSources_.localMatrixRoots.empty())
        {
            append("    template <typename Callable>\n");
            if (isolatedRoots)
            {
                // Only these generated, state-free projections can preserve the certificate.
                append("    static constexpr bool kIsolatedMatrixCall =\n        ");
                for (const auto id : matrixRoots)
                {
                    if (id != matrixRoots.front())
                    {
                        append(" ||\n        ");
                    }
                    append("std::same_as<Callable, MatrixCall");
                    writer_.number(id);
                    append(">");
                }
                append(";\n\n    template <typename Callable>\n        requires kIsolatedMatrixCall<Callable>\n");
            }
            append("    cpp_runtime::BoundedI32 tryBounded(const Callable& call) noexcept\n    {\n");
            if (isolatedRoots)
            {
                append("        if (isolatedRootBytes_ != 0) [[likely]]\n        {\n"
                       "            return call.boundedLocal(isolatedRootBytes_);\n        }\n");
            }
            append("        if (admission_.beginInvocation() != DiagnosticCode::None)\n        {\n"
                   "            return {};\n        }\n"
                   "        const auto value = boundedValue(call);\n"
                   "        admission_.endInvocation();\n        return value;\n    }\n\n");
            if (isolatedRoots)
            {
                // Share the certified callable allowlist with tryBounded. Zero budget
                // rejects every frame, including after a callback invalidates isolation.
                append("    template <typename Callable>\n"
                       "        requires kIsolatedMatrixCall<Callable> &&\n"
                       "                 requires(const Callable& call) { call.shortProjection(0); }\n"
                       "    cpp_runtime::BoundedI32 tryShortProjection(const Callable& call) const noexcept\n"
                       "    {\n        return call.shortProjection(isolatedRootBytes_);\n    }\n\n");
            }
        }
        append("    template <bool CanonicalEnvironment = true, bool KnownUnmetered = false, typename Callable>\n"
               "    [[nodiscard]] auto invoke(Callable&& callable) noexcept\n    {\n");
        if (writer_.hasForeign_)
        {
            append("        using BodyResult = "
                   "decltype(cpp_runtime::invokeInstance<KnownUnmetered>(*state_, callable));\n");
            append("        using Result = std::expected<typename BodyResult::value_type, HostExecutionFailure>;\n");
        }
        else
        {
            append("        using Result = "
                   "decltype(cpp_runtime::invokeInstance<KnownUnmetered>(*state_, callable));\n");
        }
        append("        const auto admitted = admission_.beginInvocation();\n");
        append("        if (admitted != DiagnosticCode::None)\n        {\n");
        append("            return Result(std::unexpected(Failure{admitted, {}, 0}));\n        }\n");
        if (isolatedRoots)
        {
            // An ordinary callback may retain State or change frame/domain state. Never rearm on return.
            append("        isolatedRootBytes_ = 0;\n");
        }
        if (!writer_.programSources_.localMatrixRoots.empty())
        {
            // Public admission already holds the live control lease. Only the fully checked,
            // integer-only branch may run outside the canonical floating environment.
            append("        constexpr auto ordinary = +[](Instance& self, Callable& call) noexcept\n        {\n"
                   "            return self.template boundary<CanonicalEnvironment>([&]() noexcept\n            {\n");
            append(writer_.hasScheduled_
                       ? "                return cpp_runtime::invokeScheduledInstance<KnownUnmetered>(*self.state_, call);\n"
                       : "                return cpp_runtime::invokeInstance<KnownUnmetered>(*self.state_, call);\n");
            append("            });\n        };\n"
                   "        if constexpr (KnownUnmetered && requires { callable.boundedLocal(localRootBytes_); })\n"
                   "        {\n            if (const auto value = boundedValue(callable))\n            {\n"
                   "                admission_.endInvocation();\n                return Result(*value);\n"
                   "            }\n"
                   "            static constinit auto* const volatile fallback = ordinary;\n"
                   "            const auto result = fallback(*this, callable);\n"
                   "            admission_.endInvocation();\n            return result;\n        }\n"
                   "        const auto result = ordinary(*this, callable);\n");
        }
        else
        {
            append("        const auto result = boundary<CanonicalEnvironment>([&]() noexcept\n        {\n");
            append(writer_.hasScheduled_
                       ? "            return cpp_runtime::invokeScheduledInstance<KnownUnmetered>(*state_, callable);\n"
                         "        });\n"
                       : "            return cpp_runtime::invokeInstance<KnownUnmetered>(*state_, callable);\n"
                         "        });\n");
        }
        append("        admission_.endInvocation();\n        return result;\n    }\n\n");
        if (writer_.entry_ != kInvalidIrFunctionId)
        {
            append("    [[nodiscard]] std::expected<std::int32_t, ");
            append(writer_.hasForeign_ ? "HostExecutionFailure" : "Failure");
            append("> runEntry(\n");
            append("        std::span<const std::string_view> arguments = {}) noexcept\n    {\n");
            append("        return invoke([arguments]<bool Metered>(State& state) noexcept\n        {\n");
            append("            return executeEntry<Metered>(state, arguments);\n        });\n    }\n\n");
        }
        append("    [[nodiscard]] std::expected<void, Failure> close() noexcept\n    {\n");
        if (writer_.hasHostObjects_)
        {
            append("        return admission_.closeIf([&]() noexcept\n        {\n");
            append("            return !objects_ || objects_->canReleaseOnCurrentThread();\n");
            append("        }, [&]() noexcept -> std::expected<void, Failure>\n        {\n");
        }
        else
        {
            append("        return admission_.close([&]() noexcept -> std::expected<void, Failure>\n        {\n");
        }
        if (isolatedRoots)
        {
            append("            isolatedRootBytes_ = 0;\n");
        }
        append("            state_.reset();\n");
        if (writer_.hasScheduled_)
        {
            append("            if (!tasks_.close())\n            {\n");
            append(
                "                return std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0});\n            }\n");
        }
        if (writer_.hasFixedGlobals_)
        {
            append("            globals_.reset();\n");
        }
        if (writer_.hasHostObjects_)
        {
            append("            objects_.reset();\n");
        }
        if (writer_.hasManaged_)
        {
            append("            if (!memory_.finish())\n            {\n");
            append("                return std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0});\n");
            append("            }\n");
        }
        if (writer_.hasHostObjects_)
        {
            append("            if (host_.poisoned())\n            {\n");
            append("                return std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0});\n");
            append("            }\n");
        }
        append("            return {};\n        });\n    }\n\nprivate:\n    runtime::CallLimits limits_;\n");
        append("    std::uint64_t maximumWork_;\n");
        if (!writer_.programSources_.localMatrixRoots.empty())
        {
            if (isolatedRoots)
            {
                append("    std::uint64_t isolatedRootBytes_ = 0;\n");
            }
            append(
                "    const std::uint64_t localRootBytes_ =\n"
                "        cpp_runtime::unmeteredRootStackBytes(limits_, maximumWork_);\n"
                "    template <typename Callable>\n"
                "    auto boundedValue(const Callable& call) const noexcept -> decltype(call.boundedLocal(localRootBytes_))\n    {\n"
                "        if (state_->invocation.hasNoFrames() && memory_.permitsBoundedLocalReserve())\n        {\n"
                "            return call.boundedLocal(localRootBytes_);\n        }\n        return {};\n    }\n");
        }
        append("    cpp_runtime::InstanceAdmission admission_;\n");
        if (writer_.hasMonotonicClock_)
        {
            append("    runtime::stdlib::MonotonicClock clock_;\n");
        }
        if (writer_.hasHosts_)
        {
            append("    const HostBindings bindings_;\n");
        }
        if (writer_.hasForeign_)
        {
            append("    cpp_runtime::HostExecution host_;\n");
        }
        if (writer_.hasManaged_)
        {
            if (writer_.hasScheduled_)
            {
                append("    cpp_runtime::TaskMemory taskMemory_;\n");
            }
            append("    cpp_runtime::MemoryDomain memory_;\n");
        }
        if (writer_.hasScheduled_)
        {
            writer_.taskRuntime("tasks_", "memory_", "taskMemory_");
        }
        if (writer_.hasHostObjects_)
        {
            append("    std::optional<cpp_runtime::HostObjectDomain> objects_;\n");
        }
        if (writer_.hasFixedGlobals_)
        {
            append("    std::optional<cpp_runtime::FrameStorage<GlobalValues>> globals_;\n");
        }
        append("    std::optional<State> state_;\n};\n");
        if (!writer_.options_.staticHostFactory.empty())
        {
            append("\nusing StaticInstance = cpp_runtime::StaticHostInstance<Instance, &::");
            append(writer_.options_.staticHostFactory);
            append(">;\n");
        }
        if (writer_.entry_ == kInvalidIrFunctionId &&
            (!writer_.hasHosts_ || !writer_.options_.staticHostFactory.empty()))
        {
            append("\nusing LibraryInstance = cpp_runtime::LibraryInstance<");
            append(writer_.hasHosts_ ? "StaticInstance" : "Instance");
            append(">;\n");
        }
    }

private:
    Writer& writer_;

    void append(std::string_view value)
    {
        writer_.append(value);
    }

    void emitAdmissionFailure()
    {
        append("        if (admitted != DiagnosticCode::None)\n        {\n");
        append("            return std::unexpected(Failure{admitted, {}, 0});\n        }\n");
    }

    void emitBoundary()
    {
        append("private:\n    template <bool CanonicalEnvironment = true, typename Callable>\n");
        append("    [[nodiscard]] auto boundary(Callable&& callable) noexcept\n    {\n");
        append("        static_assert(noexcept(callable()));\n");
        if (writer_.hasManaged_ && !writer_.managedEnvironment_)
        {
            // Proven integer/scalar-only code does not require a canonical FP
            // environment. MemoryDomain still brackets each foreign allocation
            // callback with the caller's environment and contains cleanup failures.
            append("        using Result = decltype(callable());\n");
            append("        if (!memory_.valid())\n        {\n");
            append("            return Result(std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0}));\n");
            append("        }\n        const auto result = callable();\n");
            append("        if (!memory_.valid() && result)\n        {\n");
            append("            return Result(std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0}));\n");
            append("        }\n        return result;\n");
        }
        else if (writer_.hasManaged_ && !writer_.hasForeign_ && !writer_.hasScheduled_ && !writer_.hasHostObjects_)
        {
            append("        using Result = decltype(callable());\n");
            append("        if constexpr (!CanonicalEnvironment)\n        {\n");
            append("            if (!memory_.valid())\n            {\n");
            append(
                "                return Result(std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0}));\n");
            append("            }\n            const auto result = callable();\n");
            append("            if (!memory_.valid() && result)\n            {\n");
            append(
                "                return Result(std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0}));\n");
            append("            }\n            return result;\n        }\n        else\n        {\n");
            append("            if (!memory_.resume())\n            {\n");
            append(
                "                return Result(std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0}));\n");
            append("            }\n            const auto result = callable();\n");
            append("            if (!memory_.suspend() && result)\n            {\n");
            append(
                "                return Result(std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0}));\n");
            append("            }\n            return result;\n        }\n");
        }
        else if (writer_.hasManaged_)
        {
            if (writer_.hasForeign_)
            {
                append("        using BodyResult = decltype(callable());\n");
                append(
                    "        using Result = std::expected<typename BodyResult::value_type, HostExecutionFailure>;\n");
            }
            else
            {
                append("        using Result = decltype(callable());\n");
            }
            append("        if (!memory_.resume())\n        {\n");
            append("            return Result(std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0}));\n");
            append("        }\n        const auto result = ");
            if (writer_.hasHostObjects_)
            {
                append("cpp_runtime::withHostExecution(host_, memory_.activeHost(),\n");
                append("            [&]() noexcept -> BodyResult\n            {\n");
                append("                if (objects_)\n                {\n");
                append("                    const auto started = objects_->begin();\n");
                append("                    if (!started)\n                    {\n");
                append("                        return std::unexpected(Failure{started.error(), {}, 0});\n");
                append("                    }\n                }\n                const auto value = callable();\n");
                append("                if (objects_ && !objects_->finish() && value)\n                {\n");
                append("                    return host_.failure({9, DiagnosticCode::InternalFailure}, {}, 0);\n");
                append("                }\n                return value;\n            });\n");
            }
            else
            {
                append(writer_.hasForeign_ ? "cpp_runtime::withHostExecution(host_, memory_.activeHost(), callable);\n"
                                           : "callable();\n");
            }
            append("        if (!memory_.suspend() && result)\n        {\n");
            append("            return Result(std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0}));\n");
            append("        }\n        return result;\n");
        }
        else if (writer_.hasForeign_)
        {
            if (writer_.integerNativeRoots_)
            {
                append("        if constexpr (!CanonicalEnvironment)\n        {\n");
                append(
                    "            return cpp_runtime::withIntegerNativeExecution<kAllNativeLeavesProven>(host_, callable);\n        }\n");
            }
            append("        return cpp_runtime::withFloatingEnvironment(\n");
            append("            [&](const runtime::FloatingEnvironment& host) noexcept\n            {\n");
            append("                return cpp_runtime::withHostExecution(host_, &host, callable);\n");
            append("            });\n");
        }
        else if (writer_.hasFloating_)
        {
            append("        if constexpr (CanonicalEnvironment)\n        {\n");
            append("            return cpp_runtime::withFloatingEnvironment(std::forward<Callable>(callable));\n");
            append(
                "        }\n        else\n        {\n            return std::forward<Callable>(callable)();\n        }\n");
        }
        else
        {
            append("        return std::forward<Callable>(callable)();\n");
        }
        append("    }\n\n");
    }
};

}
