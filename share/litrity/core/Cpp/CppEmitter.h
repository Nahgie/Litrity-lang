#pragma once

#include "Runtime/PhysicalSize.h"
#include "Compiler/TypedIR.h"
#include "Interop/NativeConfiguration.h"
#include "Runtime/CallLimits.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory_resource>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>
#include <limits>

namespace litrity
{
namespace build
{
class NativeIntegerLeafProof;
}

// Build-owned evidence, never taken from a native header, manifest or bytecode.
class CppNativeIntegerLeaf
{
public:
    [[nodiscard]] std::string_view name() const noexcept
    {
        return name_;
    }

    [[nodiscard]] std::string_view entry() const noexcept
    {
        return entry_;
    }

private:
    friend class build::NativeIntegerLeafProof;

    CppNativeIntegerLeaf(std::string name, std::string entry)
        : name_(std::move(name))
        , entry_(std::move(entry))
    {
    }

    std::string name_;
    std::string entry_;
};

enum class CppEmissionErrorKind : std::uint8_t
{
    InvalidIr,
    Unsupported,
    ResourceLimit,
    OutOfMemory,
    Cancelled,
    InternalFailure,
    Environment,
};

struct CppEmissionError
{
    CppEmissionErrorKind kind;
    SourceRange range{};
    // Static diagnostic detail remains available even when allocation failed.
    const char* message;
    std::optional<std::pmr::string> detail = std::nullopt;

    [[nodiscard]] std::string_view description() const noexcept
    {
        return detail ? std::string_view(*detail) : std::string_view(message);
    }
};

struct CppNativeUnit
{
    explicit CppNativeUnit(std::pmr::memory_resource* resource)
        : source(resource)
    {
    }

    std::pmr::string source;
    std::size_t header = std::numeric_limits<std::size_t>::max();
    bool operator==(const CppNativeUnit&) const = default;
};

// Private source-bundle storage. Keep the common one-adapter case inline;
// additional translation units allocate only for distinct macro environments.
struct CppNativeSources
{
    explicit CppNativeSources(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
        : primary(resource)
        , additional(resource)
    {
    }

    void swap(CppNativeSources& other) noexcept
    {
        primary.swap(other.primary);
        additional.swap(other.additional);
        std::swap(primaryHeader, other.primaryHeader);
    }

    std::pmr::string primary;
    std::size_t primaryHeader = std::numeric_limits<std::size_t>::max();
    std::pmr::vector<CppNativeUnit> additional;
};

// Private implementation units for large source bundles. All types retain one
// identity in the shared header; complete outputs publish together on success.
struct CppProgramSources
{
    enum class ProjectionKind : std::int32_t
    {
        Expression,
        FixedCycle,
        DecimalSplit,
        DecimalInterval,
        Constant,
        TotalRecurrence,
        SignedTableRecurrence,
        ClosedRemainderSum,
    };

    struct ProjectedRoot
    {
        IrFunctionId function;
        ProjectionKind kind;
    };
    struct SmallArrayResult
    {
        IrFunctionId function;
        std::size_t zeroParameter;
        std::optional<std::size_t> singletonValueParameter = std::nullopt;
        ValueType element = ValueType::Invalid;
        std::uint64_t localCapacity = 0;
        bool compactLocal = false;
        bool fixedEmptyReduction = false;
    };

    static constexpr std::size_t kDefinitionsPerUnit = 128;

    [[nodiscard]] static bool required(const TypedProgram& program) noexcept
    {
        return program.structTypeCount() > kDefinitionsPerUnit;
    }

    explicit CppProgramSources(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
        : shared(0, '\0', resource)
        , units(0, resource)
        , smallArrayResults(resource)
        , totalExactLeaves(resource)
        , affineLocalRoots(resource)
        , projectedLocalRoots(resource)
        , localScalarRoots(resource)
        , localMatrixRoots(resource)
    {
    }

    // Same-resource moves retain the buffers. Allocator-extended constructors
    // also let a checked library report its bookkeeping allocation failures.
    CppProgramSources(CppProgramSources&& other)
        : shared(std::move(other.shared), other.shared.get_allocator())
        , units(std::move(other.units), other.units.get_allocator())
        , smallArrayResults(std::move(other.smallArrayResults), other.smallArrayResults.get_allocator())
        , totalExactLeaves(std::move(other.totalExactLeaves), other.totalExactLeaves.get_allocator())
        , affineLocalRoots(std::move(other.affineLocalRoots), other.affineLocalRoots.get_allocator())
        , projectedLocalRoots(std::move(other.projectedLocalRoots), other.projectedLocalRoots.get_allocator())
        , localScalarRoots(std::move(other.localScalarRoots), other.localScalarRoots.get_allocator())
        , localMatrixRoots(std::move(other.localMatrixRoots), other.localMatrixRoots.get_allocator())
    {
    }

    CppProgramSources& operator=(CppProgramSources&&) = default;
    CppProgramSources(const CppProgramSources&) = delete;
    CppProgramSources& operator=(const CppProgramSources&) = delete;

    void swap(CppProgramSources& other) noexcept
    {
        shared.swap(other.shared);
        units.swap(other.units);
        smallArrayResults.swap(other.smallArrayResults);
        totalExactLeaves.swap(other.totalExactLeaves);
        affineLocalRoots.swap(other.affineLocalRoots);
        projectedLocalRoots.swap(other.projectedLocalRoots);
        localScalarRoots.swap(other.localScalarRoots);
        localMatrixRoots.swap(other.localMatrixRoots);
    }

    [[nodiscard]] const ProjectedRoot* projection(IrFunctionId id) const noexcept
    {
        const auto it = std::ranges::lower_bound(projectedLocalRoots, id, {}, &ProjectedRoot::function);
        return it != projectedLocalRoots.end() && it->function == id ? &*it : nullptr;
    }

    std::pmr::string shared;
    std::pmr::vector<std::pmr::string> units;
    // Private adapter facts for these exact bodies, in ascending function order.
    std::pmr::vector<SmallArrayResult> smallArrayResults;
    std::pmr::vector<IrFunctionId> totalExactLeaves;
    std::pmr::vector<IrFunctionId> affineLocalRoots;
    std::pmr::vector<ProjectedRoot> projectedLocalRoots;
    std::pmr::vector<IrFunctionId> localScalarRoots;
    std::pmr::vector<IrFunctionId> localMatrixRoots;
};

struct CppEmissionOptions
{
    std::size_t maximumOutputBytes =
        ::litrity::runtime::physicalSizeLimit(std::uint64_t{64} * std::uint64_t{1024} * 1024U);
    std::uint32_t unitId = 0;
    bool executable = false;
    bool internalLinkage = false;
    runtime::CallLimits callLimits;
    // Borrowed original-header configuration for direct, typed source connections.
    std::span<const interop::NativeHeaderConfiguration> nativeHeaders;
    std::string_view nativeProject;
    std::span<const CppNativeIntegerLeaf> nativeIntegerLeaves;
    // Optional private bundle output, using the exact output resource. Both
    // outputs publish only on success; standalone emission rejects macro headers.
    CppNativeSources* nativeAdapterOutput = nullptr;
    // Explicit root-selected static adapter, included after exact private types.
    std::string_view staticHostHeader;
    std::string_view staticHostFactory;
    // Private scheduling calibration only: zero selects automatic physical
    // workers; UINT32_MAX keeps deterministic caller-pumped fault replay.
    // No project/CLI setting or additional product execution mode is exposed.
    std::uint32_t taskWorkerCount = 0;
    // Sorted, unique selected library functions. Only these async bodies receive
    // a private synchronous root adapter; ordinary source call rules are unchanged.
    std::span<const IrFunctionId> synchronousAsyncFunctions;
    // Selected managed mutable inputs publish each completed write through an
    // opt-in path carrier. Other programs retain their existing representation.
    bool publishManagedReferences = false;
    // The bundle owns these implementation files alongside the returned root.
    // Small outputs remain a single translation unit with existing inlining.
    CppProgramSources* programOutput = nullptr;
    // Selected library roots whose function templates are used by the public
    // adapter. The complete verified bodies remain private implementation code.
    std::span<const IrFunctionId> externalFunctions;
    // Compiler-produced identifier for a library's shared private namespace.
    // Empty retains the ordinary unit<id> namespace for executable output.
    std::string_view sharedNamespace;
};

// Private compiler service used by the DEC-018 source bundle. The caller owns
// the output resource through destruction of the returned string. Unsupported
// operations reject the whole emission; no output executes through a VM fallback.
[[nodiscard]] std::expected<std::pmr::string, CppEmissionError>
emitCpp(const TypedProgram& program,
        CppEmissionOptions options = {},
        std::pmr::memory_resource* resource = std::pmr::get_default_resource(),
        std::stop_token stop = {}) noexcept;

} // namespace litrity
