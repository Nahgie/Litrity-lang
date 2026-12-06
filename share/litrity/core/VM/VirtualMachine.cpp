#include "VM/VirtualMachine.h"
#include "VM/FloatingBoundary.h"
#include "Runtime/ExecutionWorkBudget.h"
#include "Runtime/HostOwnership.h"
#include "Compiler/HostExecution.h"
#include "Compiler/ScalarLibraryEvaluation.h"
#include "Runtime/FloatingEnvironment.h"
#include "Runtime/FloatingArithmetic.h"
#include "VM/ScalarPayload.h"
#include "VM/Value.h"
#include "VM/SystemLibraryExecution.h"
#include "VM/ArrayAlgorithmExecution.h"
#include "VM/TryMathExecution.h"
#include "VM/ContainerStorage.h"
#include "VM/ContainerCursor.h"
#include "Compiler/ContainerVerification.h"
#include "VM/HostValueStorage.h"
#include "VM/FrameRegisters.h"
#include "VM/ExecutionState.h"
#include "Runtime/StandardLibrary/Time.h"
#include "VM/ClosedNumericExecution.h"
#include "VM/ComplexExecution.h"
#include "VM/ClosedTextExecution.h"
#include "VM/C99NumericExecution.h"
#include "VM/FileStreamExecution.h"
#include "VM/TextUtilityExecution.h"
#include "VM/TextSetExecution.h"
#include "VM/ArrayTransferExecution.h"
#include "VM/TimeUtilityExecution.h"
#include "VM/NumericTextExecution.h"
#include "VM/IntegerConversionExecution.h"
#include "VM/BinaryExecution.h"
#include "VM/CharacterExecution.h"
#include "VM/ExtendedLibraryExecution.h"
#include "VM/TaskState.h"
#include "VM/WorkerSnapshot.h"
#include "VM/ExecutionRequirements.h"
#include "Concurrency/StructuredScheduler.h"
#include "VM/IntegerArithmetic.h"
#include "VM/Quickening.h"
#include "Compiler/NativeTypes.h"
#include "Interop/NativePointer.h"

#include "Bytecode/BytecodeVerifier.h"
#include "Bytecode/BytecodeFile.h"
#include "Runtime/MapIndexTypes.h"
#include "Runtime/NumericCore.h"
#include "Runtime/NumericApprox.h"
#include "Runtime/ScalarText.h"
#include "Runtime/StringFormat.h"
#include "Runtime/StringReplace.h"
#include "Runtime/StringCursor.h"
#include "Runtime/StringRange.h"
#include "Runtime/StringFind.h"
#include "Runtime/StringSplit.h"
#include "Runtime/UnicodeCore.h"
#include "Interop/ReturnedText.h"
#include "Runtime/UnicodeComponents.h"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <cmath>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include <cstddef>
#include <cstdint>

namespace litrity
{

std::string_view runtimeTrapCategoryName(RuntimeTrapKind kind) noexcept
{
    switch (kind)
    {
    case RuntimeTrapKind::IntegerOverflow:
        return "IntegerOverflow";
    case RuntimeTrapKind::IntegerUnderflow:
        return "IntegerUnderflow";
    case RuntimeTrapKind::FloatingOverflow:
        return "FloatingOverflow";
    case RuntimeTrapKind::DivisionByZero:
        return "DivisionByZero";
    case RuntimeTrapKind::InvalidShiftCount:
        return "InvalidShiftCount";
    case RuntimeTrapKind::AssertionFailed:
        return "AssertionFailed";
    case RuntimeTrapKind::InvalidConversion:
        return "InvalidConversion";
    case RuntimeTrapKind::InvalidUnicodeScalar:
        return "InvalidUnicodeScalar";
    case RuntimeTrapKind::InvalidEnumValue:
        return "InvalidEnumValue";
    case RuntimeTrapKind::InvalidFlagsValue:
        return "InvalidFlagsValue";
    case RuntimeTrapKind::ArrayBounds:
    case RuntimeTrapKind::StringBounds:
        return "BoundsViolation";
    case RuntimeTrapKind::EmptyArrayPop:
        return "EmptyArrayPop";
    case RuntimeTrapKind::InvalidArrayIndex:
        return "InvalidArrayIndex";
    case RuntimeTrapKind::ArrayLengthMismatch:
        return "ArrayLengthMismatch";
    case RuntimeTrapKind::MapMissingKey:
        return "MissingMapKey";
    case RuntimeTrapKind::MissingMapRemoveKey:
        return "MissingMapRemoveKey";
    case RuntimeTrapKind::InvalidReferenceAccess:
        return "InvalidReferenceAccess";
    case RuntimeTrapKind::CallStackOverflow:
        return "CallStackOverflow";
    case RuntimeTrapKind::InvalidBytecode:
        return "InvalidBytecode";
    case RuntimeTrapKind::FormatError:
        return "FormatError";
    case RuntimeTrapKind::InvalidArgument:
        return "InvalidArgument";
    }
    return "InvalidBytecode";
}

namespace
{

constexpr std::size_t kDefaultMaximumCallFrames = runtime::kDefaultMaximumCallDepth;
constexpr std::size_t kMaximumConfigurableCallFrames = runtime::kMaximumCallDepth;
constexpr std::size_t kInlineNativeArgumentWords = 8;

using detail::VmValue;
using detail::VmArrayStorage;
using detail::VmContainerStorage;
using detail::checkedSignedInteger;
using detail::checkedUnsignedInteger;
using runtime::ResourceVector;

template <class Text>
std::shared_ptr<const std::pmr::string> makeString(std::pmr::memory_resource* resource, Text&& text)
{
    // allocate_shared propagates the same explicit allocator to both the
    // control block and the string's byte storage (including moved strings).
    return std::allocate_shared<const std::pmr::string>(std::pmr::polymorphic_allocator<std::pmr::string>(resource),
                                                        std::forward<Text>(text));
}

bool appendSplitString(VmArrayStorage& storage,
                       const detail::VmManagedPayload::String& input,
                       std::string_view separator,
                       std::pmr::memory_resource* resource)
{
    const auto appendOwner = [&](detail::VmManagedPayload::String piece)
    {
        storage.values.push_back(VmValue{.type = ValueType::String,
                                         .initialized = true,
                                         .managed = detail::VmManagedPayload::forString(resource, std::move(piece))});
    };
    detail::VmManagedPayload::String empty;
    const auto appendPiece = [&](std::string_view piece)
    {
        if (piece.empty())
        {
            // Adjacent or edge delimiters can share one immutable, domain-local value.
            if (!empty)
            {
                empty = makeString(resource, piece);
            }
            appendOwner(empty);
        }
        else
        {
            appendOwner(makeString(resource, piece));
        }
    };
    const std::string_view text = *input;
    if (separator.size() != 1)
    {
        return runtime::splitString(text, separator, appendPiece, resource);
    }
    const auto byte = separator.front();
    const auto first = text.find(byte);
    if (first == std::string_view::npos)
    {
        // An unchanged split can retain this immutable owner in its own allocation domain.
        appendOwner(input->get_allocator().resource() == resource ? input : makeString(resource, text));
        return true;
    }
    // Cache the first few boundaries so common short lists need only one search pass.
    // Searching for matches also skips long runs of ordinary bytes in sparse input.
    std::array<std::size_t, 8> ends;
    std::size_t count = 0;
    for (auto end = first; end != std::string_view::npos; end = text.find(byte, end + 1))
    {
        if (count < ends.size())
        {
            ends[count] = end;
        }
        ++count;
    }
    storage.values.reserve(count + 1);
    std::size_t cursor = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto end = i < ends.size() ? ends[i] : text.find(byte, cursor);
        appendPiece(text.substr(cursor, end - cursor));
        cursor = end + 1;
    }
    appendPiece(text.substr(cursor));
    return true;
}

class NativeReturnedString
{
public:
    std::pmr::memory_resource* resource;
    std::shared_ptr<const std::pmr::string> value;

    static std::int32_t copy(void* state, const char* text, std::uint64_t size) noexcept
    {
        return copyText<false>(state, text, size);
    }

    static std::int32_t copyUtf16(void* state, const char* text, std::uint64_t size) noexcept
    {
        return copyText<true>(state, text, size);
    }

private:
    template <bool utf16> static std::int32_t copyText(void* state, const char* text, std::uint64_t size) noexcept
    {
        if (!state || !text || size > interop::kMaximumNativeReturnCodeUnits ||
            size > std::numeric_limits<std::size_t>::max())
        {
            return 1;
        }
        try
        {
            auto& output = *static_cast<NativeReturnedString*>(state);
            if (output.value)
            {
                return 1;
            }
            if constexpr (utf16)
            {
                auto value = std::allocate_shared<std::pmr::string>(
                    std::pmr::polymorphic_allocator<std::pmr::string>(output.resource));
                if (!interop::copyReturnedUtf16(*value, text, size))
                {
                    return 1;
                }
                output.value = std::move(value);
            }
            else
            {
                const std::string_view view(text, static_cast<std::size_t>(size));
                if (!unicode::isValidUtf8(view))
                {
                    return 1;
                }
                output.value = makeString(output.resource, view);
            }
            return 0;
        }
        catch (const runtime::OperationFailure& failure)
        {
            switch (failure.kind)
            {
            case runtime::OperationFailureKind::OutOfMemory:
                return 2;
            case runtime::OperationFailureKind::ResourceLimit:
                return 3;
            default:
                return 8;
            }
        }
        catch (const std::bad_alloc&)
        {
            return 2;
        }
        catch (const std::length_error&)
        {
            return 3;
        }
        catch (...)
        {
            return 8;
        }
    }
};

static_assert(std::is_nothrow_move_constructible_v<VmValue>);
static_assert(std::is_nothrow_move_assignable_v<VmValue>);
static_assert(std::is_nothrow_move_constructible_v<VmExecutionError>);
static_assert(std::is_nothrow_move_assignable_v<VmExecutionError>);

const ResourceVector<VmValue>* aggregateValues(const VmValue& value) noexcept
{
    if (value.type == ValueType::DynamicArray)
    {
        return value.dynamicArray() != nullptr ? &value.dynamicArray()->values : nullptr;
    }
    if (value.type == ValueType::FixedArray || value.type == ValueType::Struct)
    {
        return value.managed.findFields();
    }
    return nullptr;
}

ResourceVector<VmValue>* aggregateValues(VmValue& value) noexcept
{
    if (value.type == ValueType::DynamicArray)
    {
        auto* array = value.managed.findArray();
        return array && *array ? &(*array)->values : nullptr;
    }
    if (value.type == ValueType::FixedArray || value.type == ValueType::Struct)
    {
        return value.managed.findFields();
    }
    return nullptr;
}

ResourceVector<VmValue>* mutableAggregateValues(VmValue& value)
{
    if (value.type == ValueType::DynamicArray)
    {
        if (value.dynamicArray() == nullptr)
        {
            return nullptr;
        }
        if (value.dynamicArray().use_count() != 1)
        {
            value.dynamicArray() =
                std::allocate_shared<VmArrayStorage>(std::pmr::polymorphic_allocator<VmArrayStorage>(
                                                         value.dynamicArray()->values.get_allocator().resource()),
                                                     *value.dynamicArray());
        }
        return &value.dynamicArray()->values;
    }
    if (value.type == ValueType::FixedArray || value.type == ValueType::Struct)
    {
        return value.managed.findFields();
    }
    return nullptr;
}

const VmContainerStorage* mapValues(const VmValue& value) noexcept
{
    return value.type == ValueType::Container ? value.containerStorage().get() : nullptr;
}

using CallFrame = detail::VmCallFrame;

template <class Value, std::size_t Capacity> class InitialStorageResource final : public std::pmr::memory_resource
{
public:
    explicit InitialStorageResource(std::pmr::memory_resource* upstream) noexcept
        : upstream_(upstream)
    {
    }

    InitialStorageResource(const InitialStorageResource&) = delete;
    InitialStorageResource& operator=(const InitialStorageResource&) = delete;

private:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        if (!inUse_ && bytes <= sizeof(storage_) && alignment <= alignof(Value))
        {
            inUse_ = true;
            return storage_;
        }
        return upstream_->allocate(bytes, alignment);
    }

    void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) noexcept override
    {
        if (pointer == storage_)
        {
            inUse_ = false;
            return;
        }
        upstream_->deallocate(pointer, bytes, alignment);
    }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
    {
        return this == &other;
    }

    std::pmr::memory_resource* upstream_;
    alignas(Value) std::byte storage_[sizeof(Value) * Capacity];
    bool inUse_ = false;
};

void captureExecutionStack(const BytecodeProgram& program,
                           const detail::VmExecutionState& execution,
                           runtime::ResourceVector<RuntimeStackFrame>& output,
                           bool includeAncestors = true)
{
    output.clear();
    output.reserve((includeAncestors ? execution.parentDepth : 0) + execution.domain.frames.size());
    for (auto* current = &execution; current; current = current->pullParent)
    {
        const auto& frames = current->domain.frames;
        for (std::size_t offset = 0; offset < frames.size(); ++offset)
        {
            const auto index = frames.size() - 1U - offset;
            const auto& frame = frames[index];
            SourceRange range;
            if (index + 1U < frames.size())
            {
                range = frames[index + 1U].callSite;
            }
            else if (frame.function < program.functions.size())
            {
                const auto& function = program.functions[frame.function];
                range = frame.instructionPointer < function.instructions.size()
                            ? function.instructions[frame.instructionPointer].range
                            : function.range;
            }
            output.push_back({.function = frame.function, .range = range});
        }
        if (includeAncestors)
        {
            for (const auto* owner = current->task.get(); owner; owner = owner->ancestorOwner)
            {
                output.insert(output.end(), owner->ancestors.begin(), owner->ancestors.end());
            }
        }
    }
}

class TrapStackCapture
{
public:
    TrapStackCapture(const BytecodeProgram& program,
                     const detail::VmExecutionState& execution,
                     runtime::ResourceVector<RuntimeStackFrame>& output,
                     const bool& enabled,
                     bool& incomplete) noexcept
        : program_(program)
        , execution_(execution)
        , output_(output)
        , enabled_(enabled)
        , incomplete_(incomplete)
    {
    }

    ~TrapStackCapture() noexcept
    {
        if (!enabled_ || execution_.domain.frames.empty())
        {
            return;
        }
        try
        {
            captureExecutionStack(program_, execution_, output_);
        }
        catch (...)
        {
            output_.clear();
            incomplete_ = true;
        }
    }

private:
    const BytecodeProgram& program_;
    const detail::VmExecutionState& execution_;
    runtime::ResourceVector<RuntimeStackFrame>& output_;
    const bool& enabled_;
    bool& incomplete_;
};

bool convertIntegerToFloatExact(const VmValue& source, ValueType destinationType, double& result) noexcept
{
    std::uint64_t magnitude = 0;
    if (isSignedIntegerType(source.type))
    {
        magnitude = source.scalar.signedInteger() < 0
                        ? static_cast<std::uint64_t>(-(source.scalar.signedInteger() + 1)) + 1U
                        : static_cast<std::uint64_t>(source.scalar.signedInteger());
    }
    else if (isUnsignedIntegerType(source.type))
    {
        magnitude = source.scalar.unsignedInteger();
    }
    else
    {
        return false;
    }

    const std::uint32_t precision = destinationType == ValueType::F32 ? 24U : 53U;
    const std::uint32_t significantBits = std::bit_width(magnitude);
    bool exact = significantBits <= precision;
    if (!exact)
    {
        const std::uint32_t discardedBits = significantBits - precision;
        const std::uint64_t discardedMask = (std::uint64_t{1} << discardedBits) - 1U;
        exact = (magnitude & discardedMask) == 0;
    }
    if (!exact)
    {
        return false;
    }

    if (isSignedIntegerType(source.type))
    {
        result = destinationType == ValueType::F32
                     ? static_cast<double>(static_cast<float>(source.scalar.signedInteger()))
                     : static_cast<double>(source.scalar.signedInteger());
    }
    else
    {
        result = destinationType == ValueType::F32
                     ? static_cast<double>(static_cast<float>(source.scalar.unsignedInteger()))
                     : static_cast<double>(source.scalar.unsignedInteger());
    }
    return true;
}

RuntimeTrap trap(RuntimeTrapKind kind, const SourceRange& range, const char* message)
{
    return RuntimeTrap{
        .kind = kind,
        .range = range,
        .message = message,
        .function = kInvalidIrFunctionId,
        .callStack = {},
    };
}

RuntimeTrap trap(RuntimeTrapKind kind, SourceRange range, std::string message)
{
    return RuntimeTrap{
        .kind = kind,
        .range = range,
        .message = std::move(message),
        .function = kInvalidIrFunctionId,
        .callStack = {},
    };
}

bool usesScalarBits(ValueType type) noexcept
{
    switch (type)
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
        return true;
    default:
        return false;
    }
}

bool canCopyScalarBits(const VmValue& source, const VmValue& destination) noexcept
{
    // The existing i32 path retains the destination allocator. Other kinds
    // normally propagate the source allocator on whole-value assignment.
    return usesScalarBits(source.type) && source.managed.empty() && destination.managed.empty() &&
           (source.type == ValueType::I32 || source.managed.resource() == destination.managed.resource());
}

std::optional<std::size_t> containerIndex(const VmValue& value) noexcept
{
    if (!value.initialized || value.enumType != kInvalidIrEnumId)
    {
        return std::nullopt;
    }
    const auto physical = [](auto number) -> std::optional<std::size_t>
    {
        if (!std::in_range<std::size_t>(number))
        {
            return std::nullopt;
        }
        return static_cast<std::size_t>(number);
    };
    switch (value.type)
    {
    case ValueType::I8:
    case ValueType::I16:
    case ValueType::I32:
    case ValueType::I64:
        return physical(value.scalar.signedInteger());
    case ValueType::U8:
    case ValueType::U16:
    case ValueType::U32:
    case ValueType::U64:
        return physical(value.scalar.unsignedInteger());
    default:
        return std::nullopt;
    }
}

bool matchesMetadata(const VmValue& value, const IrTypeMetadata& metadata) noexcept
{
    return value.type == metadata.type && value.enumType == metadata.enumType &&
           value.structType == metadata.structType && value.arrayType == metadata.arrayType &&
           value.containerType == metadata.containerType && value.referenceType == metadata.referenceType;
}

std::uint64_t integerValueBits(const VmValue& value) noexcept
{
    return isSignedIntegerType(value.type) ? static_cast<std::uint64_t>(value.scalar.signedInteger())
                                           : value.scalar.unsignedInteger();
}

bool mapKeysEqual(const VmValue& left, const VmValue& right) noexcept
{
    if (left.type != right.type || left.enumType != right.enumType)
    {
        return false;
    }
    if (isSignedIntegerType(left.type))
    {
        return left.scalar.signedInteger() == right.scalar.signedInteger();
    }
    if (isUnsignedIntegerType(left.type))
    {
        return left.scalar.unsignedInteger() == right.scalar.unsignedInteger();
    }
    if (left.type == ValueType::Char)
    {
        return left.scalar.character() == right.scalar.character();
    }
    if (left.type == ValueType::String)
    {
        return left.stringValue() != nullptr && right.stringValue() != nullptr &&
               *left.stringValue() == *right.stringValue();
    }
    return false;
}

using runtime::detail::MapIndexError;
using runtime::detail::MapIndexErrorKind;
using runtime::detail::MapIndexFindResult;
using runtime::detail::MapIndexResult;

using detail::isCanonicalMapKey;

constexpr MapIndexError mapResourceError() noexcept
{
    return MapIndexError{MapIndexErrorKind::ResourceLimitExceeded};
}

constexpr MapIndexError mapOutOfMemoryError() noexcept
{
    return MapIndexError{MapIndexErrorKind::OutOfMemory};
}

constexpr MapIndexError mapInternalError() noexcept
{
    return MapIndexError{MapIndexErrorKind::InternalFailure};
}

MapIndexError mapOperationError(runtime::OperationFailureKind kind) noexcept
{
    switch (kind)
    {
    case runtime::OperationFailureKind::OutOfMemory:
        return mapOutOfMemoryError();
    case runtime::OperationFailureKind::ResourceLimit:
        return mapResourceError();
    default:
        return mapInternalError();
    }
}

VmExecutionError mapExecutionError(MapIndexError error, SourceRange range) noexcept
{
    VmInvocationErrorKind kind = VmInvocationErrorKind::InternalFailure;
    if (error.kind == MapIndexErrorKind::ResourceLimitExceeded)
    {
        kind = VmInvocationErrorKind::ResourceLimitExceeded;
    }
    else if (error.kind == MapIndexErrorKind::OutOfMemory)
    {
        kind = VmInvocationErrorKind::OutOfMemory;
    }
    return VmInvocationError{
        .kind = kind,
        .range = range,
    };
}

bool mapStorageInvariant(const VmContainerStorage& storage) noexcept
{
    return storage.kind() == ContainerKind::FlatMap;
}

template <class Action> auto mapAttempt(Action&& action) noexcept -> MapIndexResult<std::invoke_result_t<Action>>
{
    try
    {
        if constexpr (std::is_void_v<std::invoke_result_t<Action>>)
        {
            action();
            return {};
        }
        else
        {
            return action();
        }
    }
    catch (const runtime::OperationFailure& cause)
    {
        return std::unexpected(mapOperationError(cause.kind));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(mapResourceError());
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(mapOutOfMemoryError());
    }
    catch (...)
    {
        return std::unexpected(mapInternalError());
    }
}

MapIndexResult<std::shared_ptr<VmContainerStorage>> allocateMapStorage(std::pmr::memory_resource* resource) noexcept
{
    return mapAttempt(
        [&]()
        {
            return std::allocate_shared<VmContainerStorage>(
                std::pmr::polymorphic_allocator<VmContainerStorage>(resource), ContainerKind::FlatMap, resource);
        });
}

MapIndexResult<void> reserveMapEntries(VmContainerStorage& storage, std::size_t count) noexcept
{
    return mapAttempt(
        [&]()
        {
            storage.reserveFlat(count);
        });
}

MapIndexResult<VmContainerStorage*> mutableMapValues(VmValue& value) noexcept
{
    return mapAttempt(
        [&]() -> VmContainerStorage*
        {
            auto* handle = value.managed.findContainer();
            if (value.type != ValueType::Container || !handle || !*handle)
            {
                throw std::logic_error("invalid VM container owner");
            }
            if (static_cast<std::size_t>(handle->use_count()) > 1 + (*handle)->pins())
            {
                *handle = std::allocate_shared<VmContainerStorage>(
                    std::pmr::polymorphic_allocator<VmContainerStorage>((*handle)->resource()), **handle);
            }
            return handle->get();
        });
}

MapIndexResult<void>
resizeMatrixValues(VmValue& value, std::size_t rows, std::size_t columns, const VmValue& fill) noexcept
{
    return mapAttempt(
        [&]()
        {
            auto* handle = value.managed.findContainer();
            if (value.type != ValueType::Container || !handle || !*handle)
            {
                throw std::logic_error("invalid VM matrix owner");
            }
            if (static_cast<std::size_t>(handle->use_count()) > 1 + (*handle)->pins())
            {
                *handle = (*handle)->resizedCopy(rows, columns, fill);
            }
            else
            {
                (*handle)->resize(rows, columns, fill);
            }
        });
}

MapIndexResult<VmValue> takeFirstHashMapped(VmValue& value, const VmValue& key) noexcept
{
    return mapAttempt(
        [&]() -> VmValue
        {
            auto* handle = value.managed.findContainer();
            if (value.type != ValueType::Container || !handle || !*handle ||
                (*handle)->kind() != ContainerKind::HashMultimap)
            {
                throw std::logic_error("invalid VM hash-multi owner");
            }
            if (static_cast<std::size_t>(handle->use_count()) > 1 + (*handle)->pins())
            {
                const auto* selected = (*handle)->findFirst(key);
                if (!selected)
                {
                    throw std::logic_error("hash-multi extraction lost its selected element");
                }
                // Copy the returned value once for independent ownership. Build
                // the replacement without that exact cell, so STL copy ordering
                // cannot change which association this operation removes.
                VmValue removed(*selected);
                auto replacement = std::allocate_shared<VmContainerStorage>(
                    std::pmr::polymorphic_allocator<VmContainerStorage>((*handle)->resource()), **handle, *selected);
                *handle = std::move(replacement);
                return removed;
            }
            auto removed = (*handle)->takeMapped(key);
            if (!removed)
            {
                throw std::logic_error("hash-multi extraction lost its selected element");
            }
            return std::move(*removed);
        });
}

MapIndexResult<MapIndexFindResult> findMapEntry(const VmContainerStorage& storage, const VmValue& key) noexcept
{
    return mapAttempt(
        [&]() -> MapIndexFindResult
        {
            const auto position = storage.flatIndex(key);
            return {.entryIndex = position.value_or(0), .found = position.has_value()};
        });
}

MapIndexResult<VmValue> copyMapValue(const VmValue& value) noexcept
{
    return mapAttempt(
        [&]()
        {
            return value;
        });
}

MapIndexResult<void> upsertMapEntry(VmContainerStorage& storage, const VmValue& key, const VmValue& value) noexcept
{
    return mapAttempt(
        [&]()
        {
            static_cast<void>(storage.insert(key, &value, true));
        });
}

std::expected<std::uint32_t, RuntimeTrap>
checkedShiftCount(const VmValue& count, std::uint32_t valueWidth, SourceRange range)
{
    std::uint64_t value = 0;
    if (isSignedIntegerType(count.type))
    {
        if (count.scalar.signedInteger() < 0)
        {
            return std::unexpected(trap(RuntimeTrapKind::InvalidShiftCount,
                                        range,
                                        "shift count must be non-negative and smaller than the left operand width"));
        }
        value = static_cast<std::uint64_t>(count.scalar.signedInteger());
    }
    else
    {
        value = count.scalar.unsignedInteger();
    }
    if (value >= valueWidth)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidShiftCount,
                                    range,
                                    "shift count must be non-negative and smaller than the left operand width"));
    }
    return static_cast<std::uint32_t>(value);
}

std::expected<std::int64_t, RuntimeTrap>
checkedSignedShift(BytecodeOpcode opcode, std::int64_t lhs, std::uint32_t count, ValueType type, SourceRange range)
{
    if (count == 0)
    {
        return lhs;
    }
    if (opcode == BytecodeOpcode::ShiftRightChecked)
    {
        // The caller has validated count against the language operand width.
        // C++23 signed right shift rounds down, including negative operands.
        return lhs >> count;
    }
    if (opcode != BytecodeOpcode::ShiftLeftChecked)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, range, "invalid signed shift operation"));
    }

    const bool negative = lhs < 0;
    const std::uint64_t magnitude =
        negative ? static_cast<std::uint64_t>(-(lhs + 1)) + 1U : static_cast<std::uint64_t>(lhs);
    const std::uint64_t limit = negative ? static_cast<std::uint64_t>(-(signedIntegerMinimum(type) + 1)) + 1U
                                         : static_cast<std::uint64_t>(signedIntegerMaximum(type));
    if (magnitude > (limit >> count))
    {
        return std::unexpected(trap(negative ? RuntimeTrapKind::IntegerUnderflow : RuntimeTrapKind::IntegerOverflow,
                                    range,
                                    negative ? "integer underflow during checked left shift"
                                             : "integer overflow during checked left shift"));
    }

    const std::uint64_t shifted = magnitude << count;
    if (!negative)
    {
        return static_cast<std::int64_t>(shifted);
    }
    if (shifted == (std::uint64_t{1} << 63U))
    {
        return std::numeric_limits<std::int64_t>::min();
    }
    return -static_cast<std::int64_t>(shifted);
}

std::expected<std::uint64_t, RuntimeTrap>
checkedUnsignedShift(BytecodeOpcode opcode, std::uint64_t lhs, std::uint32_t count, ValueType type, SourceRange range)
{
    if (opcode == BytecodeOpcode::ShiftRightChecked)
    {
        return lhs >> count;
    }
    if (opcode != BytecodeOpcode::ShiftLeftChecked)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, range, "invalid unsigned shift operation"));
    }
    const std::uint64_t maximum = unsignedIntegerMaximum(type);
    if (lhs > (maximum >> count))
    {
        return std::unexpected(
            trap(RuntimeTrapKind::IntegerOverflow, range, "integer overflow during checked left shift"));
    }
    return lhs << count;
}

using detail::containVmBoundary;

[[nodiscard]] RuntimeTrap legacyVmBoundaryTrap() noexcept
{
    // The legacy facade predates typed invocation failures. Preserve its
    // controlled RuntimeTrap shape without allocating while the richer
    // session API retains the exact resource/OOM/internal category.
    return RuntimeTrap{
        .kind = RuntimeTrapKind::InvalidBytecode,
    };
}

template <typename Operation>
[[nodiscard]] std::expected<std::int32_t, RuntimeTrap> containLegacyVmBoundary(Operation&& operation) noexcept
{
    try
    {
        return std::forward<Operation>(operation)();
    }
    catch (...)
    {
        return std::unexpected(legacyVmBoundaryTrap());
    }
}

} // namespace

VmHostValue::VmHostValue() noexcept = default;
VmHostValue::~VmHostValue() = default;
VmHostValue::VmHostValue(VmHostValue&&) noexcept = default;
VmHostValue& VmHostValue::operator=(VmHostValue&&) noexcept = default;

bool VmHostValue::isManaged() const noexcept
{
    if (!storage_)
    {
        return false;
    }
    const auto& value = storage_->value;
    return value.type == ValueType::String || value.enumType != kInvalidIrEnumId ||
           value.structType != kInvalidIrStructId || value.arrayType != kInvalidIrArrayId ||
           value.containerType != kInvalidIrContainerId;
}

ValueType VmHostValue::type() const noexcept
{
    return storage_ ? storage_->value.type : ValueType::Void;
}

IrTypeMetadata VmHostValue::metadata() const noexcept
{
    return storage_ ? detail::valueMetadata(storage_->value) : IrTypeMetadata{.type = ValueType::Void};
}

std::string_view VmHostValue::stringBytes() const noexcept
{
    if (!storage_)
    {
        return {};
    }
    const auto& value = storage_->value;
    return value.type == ValueType::String && value.stringValue() ? std::string_view(*value.stringValue())
                                                                  : std::string_view{};
}

std::uint64_t VmHostValue::scalarBits() const noexcept
{
    if (!storage_)
    {
        return 0;
    }
    const auto& value = storage_->value;
    if (value.type == ValueType::F32)
    {
        return std::bit_cast<std::uint32_t>(static_cast<float>(value.scalar.floating()));
    }
    return value.scalar.unsignedInteger();
}

struct VmExecutionSession::Impl
{
    struct GeneratorConsumer
    {
        void* state = nullptr;
        std::expected<bool, VmExecutionError> (*consume)(void*,
                                                         VmValue&&,
                                                         const runtime::HostObjectExecution*) noexcept = nullptr;
    };
    struct TaskRuntime;

    explicit Impl(const BytecodeProgram& program,
                  std::pmr::memory_resource* resource,
                  detail::QuickeningOptions quickeningOptions,
                  std::uint64_t maximumWork)
        : globals(resource)
        , stringConstants(resource)
        , memoryResource(resource)
        , frameRegisters(program, resource)
        , hostCache(resource)
        , hostOwnership(resource)
        , local(resource, quickeningOptions)
        , quickeningOptions(quickeningOptions)
        , scheduling(runtime::ResourceAllocator<std::uint8_t>(resource))
        , transferredYields(resource)
        , workBudget(maximumWork)
    {
    }

    ~Impl()
    {
        // Serialized sessions may be released on a different idle caller.
        if (scheduler)
        {
            static_cast<void>(scheduler->bindIdleCaller());
        }
        // Join/discard idle scheduler state before globals release their final
        // owners. Their callbacks observe reverse declaration order, independent
        // of the standard library's vector destruction direction.
        scheduler.reset();
        frameRegisters.clear();
        while (!globals.empty())
        {
            globals.pop_back();
        }
    }

    const BytecodeProgram* executable = nullptr;
    std::shared_ptr<const BytecodeArtifact> verifiedArtifact;
    std::pmr::vector<VmValue> globals;
    std::pmr::vector<std::shared_ptr<const std::pmr::string>> stringConstants;
    std::pmr::memory_resource* memoryResource;
    detail::FrameRegisterPool frameRegisters;
    const std::atomic<bool>* allocationPoison = nullptr;
    std::size_t maximumCallDepth = kDefaultMaximumCallFrames;
    std::uint64_t maximumStackBytes = 0;
    std::uint32_t maximumConcurrentJobs = concurrency::kDefaultConcurrentJobs;
    std::span<interop::NativeCall> nativeCalls;
    std::span<VmHostConnection> hostCalls;
    runtime::HostObjectTable* hostObjects = nullptr;
    const runtime::HostObjectExecution* activeHostObjects = nullptr;
    std::pmr::vector<VmHostCallCache> hostCache;
    runtime::HostOwnershipTypes hostOwnership;
    bool parallelAllowed = false;
    bool parallelResourceAllowed = false;
    std::uint32_t workerCount = 0;
    std::shared_ptr<const runtime::TypeSchema> hostTypes;
    detail::VmLocalState local;
    detail::QuickeningOptions quickeningOptions;
    detail::QuickeningStatistics retiredWorkers;
    runtime::ResourceVector<std::uint8_t> scheduling;
    // Derived once from verified liveness, immutable before any worker starts.
    std::pmr::vector<std::pair<IrFunctionId, BytecodeOffset>> transferredYields;
    runtime::ExecutionWorkBudget workBudget;
    runtime::stdlib::MonotonicClock monotonicClock;
    runtime::ResourceObject<concurrency::StructuredScheduler> scheduler;

    void prepareGeneratorTransfers(const BytecodeProgram& program)
    {
        for (IrFunctionId owner = 0; owner < program.functions.size(); ++owner)
        {
            const auto& function = program.functions[owner];
            if (!function.concurrency || function.concurrency->kind != FunctionKind::Generator)
            {
                continue;
            }
            switch (function.returnType)
            {
            case ValueType::String:
            case ValueType::Struct:
            case ValueType::FixedArray:
            case ValueType::DynamicArray:
            case ValueType::Container:
                break;
            default:
                if (!isStringViewType(function.returnType))
                {
                    continue;
                }
                break;
            }
            const auto& metadata = *function.concurrency;
            for (const auto& point : metadata.suspensions)
            {
                const auto& instruction = function.instructions[point.instruction];
                if (instruction.opcode != BytecodeOpcode::GeneratorYield)
                {
                    continue;
                }
                const auto live = std::span(metadata.liveRegisters).subspan(point.liveOffset, point.liveCount);
                if (!std::binary_search(live.begin(), live.end(), instruction.first))
                {
                    transferredYields.emplace_back(owner, point.instruction);
                }
            }
        }
        std::sort(transferredYields.begin(), transferredYields.end());
    }

    [[nodiscard]] bool resourcesPoisoned() const noexcept
    {
        return (allocationPoison && allocationPoison->load()) || (hostObjects && hostObjects->poisoned());
    }

    static VmExecutionError stackExhausted(SourceRange range) noexcept
    {
        VmInvocationError failure{.kind = VmInvocationErrorKind::ResourceLimitExceeded, .range = range};
        try
        {
            failure.message = "maximum Litrity logical call-stack bytes exceeded";
        }
        catch (...)
        {
            failure.detailsIncomplete = true;
        }
        return failure;
    }

    [[nodiscard]] std::uint64_t frameBytes(IrFunctionId functionId) const noexcept
    {
        const auto& function = executable->functions[functionId];
        return runtime::logicalCallFrameBytes(
            function.registerCount,
            function.concurrency ? static_cast<std::uint32_t>(function.concurrency->callees.size()) : 0);
    }

    static VmExecutionError workExhausted(SourceRange range) noexcept
    {
        VmInvocationError failure{.kind = VmInvocationErrorKind::ResourceLimitExceeded, .range = range};
        try
        {
            failure.message = "semantic execution work limit exceeded";
        }
        catch (...)
        {
            failure.detailsIncomplete = true;
        }
        return failure;
    }

    void ensureHostTypes()
    {
        if (hostTypes)
        {
            return;
        }
        auto types = runtime::cloneTypeSchema(typeSchemaView(*executable), memoryResource);
        if (!types)
        {
            if (types.error().kind == PublicInterfaceErrorKind::OutOfMemory)
            {
                throw std::bad_alloc{};
            }
            if (types.error().kind == PublicInterfaceErrorKind::ResourceLimit)
            {
                throw std::length_error(types.error().message);
            }
            throw std::logic_error(types.error().message);
        }
        auto ownership = runtime::HostOwnershipTypes::build(types->view(), memoryResource);
        if (!ownership)
        {
            throw ownership.error();
        }
        hostOwnership = std::move(*ownership);
        hostTypes = std::allocate_shared<runtime::TypeSchema>(
            std::pmr::polymorphic_allocator<runtime::TypeSchema>(memoryResource), std::move(*types));
    }

    [[nodiscard]] std::expected<unicode::ComponentResult, VmExecutionError>
    invokeUnicode(detail::VmLocalState& state,
                  unicode::component::Operation operation,
                  std::string_view input,
                  SourceRange range,
                  std::uint64_t argument = 0,
                  std::uint64_t count = 0,
                  std::string_view pattern = {})
    {
        if (!state.unicodeComponents)
        {
            state.unicodeComponents = runtime::makeResourceObject<unicode::Components>(memoryResource, memoryResource);
        }
        auto result = state.unicodeComponents->invoke(operation, input, argument, count, pattern);
        if (result)
        {
            return std::move(*result);
        }
        if (result.error() == unicode::ComponentError::OutOfMemory)
        {
            throw std::bad_alloc{};
        }
        if (result.error() == unicode::ComponentError::InputTooLarge)
        {
            VmInvocationError error{.kind = VmInvocationErrorKind::ResourceLimitExceeded, .range = range};
            try
            {
                error.message = "Unicode output exceeds runtime size limits";
            }
            catch (...)
            {
                error.detailsIncomplete = true;
            }
            return std::unexpected(VmExecutionError{std::move(error)});
        }
        if (result.error() == unicode::ComponentError::Unavailable ||
            result.error() == unicode::ComponentError::VersionMismatch)
        {
            return std::unexpected(VmExecutionError{
                VmInvocationError{.kind = VmInvocationErrorKind::HostCallFailure,
                                  .range = range,
                                  .message = "required Unicode 17.0.0 runtime component is missing or incompatible",
                                  .hostStatus = 5}});
        }
        if (result.error() == unicode::ComponentError::Bounds || result.error() == unicode::ComponentError::Overflow)
        {
            return std::unexpected(trap(result.error() == unicode::ComponentError::Overflow
                                            ? RuntimeTrapKind::IntegerOverflow
                                            : RuntimeTrapKind::StringBounds,
                                        range,
                                        "grapheme range is outside valid boundaries"));
        }
        state.poisoned = true;
        return std::unexpected(
            VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure,
                                               .range = range,
                                               .message = "Unicode runtime component contract failed"}});
    }

    [[nodiscard]] std::expected<VmValue, VmExecutionError>
    execute(IrFunctionId function,
            std::span<const VmValue> arguments,
            runtime::ResourceVector<RuntimeStackFrame>& trapStack,
            const runtime::ScopedFloatingEnvironment& floatingEnvironment,
            std::span<VmValue*> hostReferents = {},
            const GeneratorConsumer* generator = nullptr) noexcept;
    [[nodiscard]] std::expected<VmValue, VmExecutionError>
    resume(detail::VmExecutionState& execution,
           IrFunctionId initialFunction,
           std::span<const VmValue> initialArguments,
           runtime::ResourceVector<RuntimeStackFrame>& trapStack,
           const runtime::ScopedFloatingEnvironment& floatingEnvironment,
           concurrency::JobContext* context = nullptr,
           TaskRuntime* tasks = nullptr,
           detail::VmLocalState* localState = nullptr) noexcept;
    [[nodiscard]] std::expected<VmValue, VmExecutionError>
    drive(detail::VmExecutionState& execution,
          IrFunctionId initialFunction,
          std::span<const VmValue> initialArguments,
          runtime::ResourceVector<RuntimeStackFrame>& trapStack,
          const runtime::ScopedFloatingEnvironment& floatingEnvironment,
          concurrency::JobContext* context = nullptr,
          TaskRuntime* tasks = nullptr,
          detail::VmLocalState* localState = nullptr,
          const GeneratorConsumer* generator = nullptr) noexcept;
    [[nodiscard]] std::expected<VmValue, VmExecutionError>
    executeScheduled(detail::VmExecutionState& execution,
                     IrFunctionId function,
                     std::span<const VmValue> arguments,
                     runtime::ResourceVector<RuntimeStackFrame>& trapStack,
                     const runtime::ScopedFloatingEnvironment& floatingEnvironment,
                     const GeneratorConsumer* generator);
};

struct VmExecutionSession::Impl::TaskRuntime
{
    TaskRuntime(Impl& machine,
                runtime::ResourceVector<RuntimeStackFrame>& output,
                const runtime::ScopedFloatingEnvironment& floating)
        : vm(machine)
        , trapStack(output)
        , floatingEnvironment(floating)
        , scheduler(*machine.scheduler)
    {
    }

    Impl& vm;
    runtime::ResourceVector<RuntimeStackFrame>& trapStack;
    const runtime::ScopedFloatingEnvironment& floatingEnvironment;
    concurrency::StructuredScheduler& scheduler;
    bool reusable = false;
    const GeneratorConsumer* generator = nullptr;
    detail::VmTaskState* root = nullptr;
    // Selected once by CAS, read only after every dispatch has joined.
    std::atomic<bool> failureClaimed{false};
    std::optional<VmExecutionError> failure;
    std::atomic<std::size_t> decodedFunctions{0};
    std::atomic<std::size_t> allocationFallbacks{0};
    std::atomic<std::uint64_t> executedInstructions{0};

    ~TaskRuntime()
    {
        // Member fields used by callbacks must outlive scheduler shutdown even
        // when admission or worker startup fails before the normal drain path.
        if (root && root->registered)
        {
            static_cast<void>(scheduler.cancel(root->handle));
            static_cast<void>(scheduler.waitIdle());
            static_cast<void>(joinRoot());
        }
        // A failed invocation returns cached capacity to its allocator after
        // every callback has retired. Successful calls retain only idle pools.
        if (!reusable)
        {
            vm.scheduler.reset();
        }
    }

    std::expected<concurrency::OperationOutcome, concurrency::SchedulerError> joinRoot() noexcept
    {
        for (;;)
        {
            auto joined = scheduler.join(root->handle);
            if (joined || joined.error() != concurrency::SchedulerError::InvalidState)
            {
                return joined;
            }
            // A terminal result can still be pinned by the retiring dispatch.
            std::this_thread::yield();
        }
    }

    std::expected<void, VmExecutionError> readyForParallel() noexcept
    {
        if (!vm.parallelAllowed)
        {
            return {};
        }
        if (!std::in_range<std::size_t>(vm.workerCount))
        {
            return std::unexpected(error(concurrency::SchedulerError::ResourceLimit));
        }
        const auto started = scheduler.ensureWorkers(vm.workerCount);
        if (!started)
        {
            return std::unexpected(error(started.error()));
        }
        return {};
    }

    template <class T> static void add(std::atomic<T>& target, T count) noexcept
    {
        if (count == 0)
        {
            return;
        }
        auto value = target.load(std::memory_order_relaxed);
        for (;;)
        {
            const T next =
                value > std::numeric_limits<T>::max() - count ? std::numeric_limits<T>::max() : value + count;
            if (target.compare_exchange_weak(value, next, std::memory_order_relaxed))
            {
                return;
            }
        }
    }

    static VmExecutionError error(concurrency::SchedulerError kind, SourceRange range = {})
    {
        auto translated = VmInvocationErrorKind::InternalFailure;
        switch (kind)
        {
        case concurrency::SchedulerError::OutOfMemory:
            translated = VmInvocationErrorKind::OutOfMemory;
            break;
        case concurrency::SchedulerError::ResourceLimit:
            translated = VmInvocationErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return VmExecutionError{VmInvocationError{.kind = translated, .range = range}};
    }

    static concurrency::JobStep run(void* address, concurrency::JobContext& context) noexcept
    {
        auto& task = *static_cast<detail::VmTaskState*>(address);
        auto& runtime = *static_cast<TaskRuntime*>(task.invocation);
        auto result = [&]() -> std::expected<VmValue, VmExecutionError>
        {
            if (context.executor() == concurrency::JobExecutor::Caller)
            {
                return runtime.vm.drive(*task.execution,
                                        task.function,
                                        task.arguments,
                                        task.trapStack,
                                        runtime.floatingEnvironment,
                                        &context,
                                        &runtime,
                                        task.local,
                                        &task == runtime.root ? runtime.generator : nullptr);
            }
            const runtime::ScopedFloatingEnvironment floating;
            if (!floating.valid())
            {
                return std::unexpected(error(concurrency::SchedulerError::InternalFailure));
            }
            return runtime.vm.drive(*task.execution,
                                    task.function,
                                    task.arguments,
                                    task.trapStack,
                                    floating,
                                    &context,
                                    &runtime,
                                    task.local);
        }();
        if (!result)
        {
            bool unclaimed = false;
            if (runtime.failureClaimed.compare_exchange_strong(unclaimed, true, std::memory_order_relaxed))
            {
                if (isBlockingHostFunction(*runtime.vm.executable, task.function) && !task.ancestors.empty())
                {
                    std::visit(
                        [&](auto& failure)
                        {
                            failure.range = task.ancestors.front().range;
                        },
                        result.error());
                    if (!task.trapStack.empty() && task.trapStack.front().function == task.function)
                    {
                        task.trapStack.erase(task.trapStack.begin());
                    }
                }
                runtime.failure.emplace(std::move(result.error()));
                runtime.trapStack = std::move(task.trapStack);
            }
            static_cast<void>(runtime.scheduler.cancel(runtime.root->handle));
            return concurrency::JobStep::Fatal;
        }
        switch (task.execution->step)
        {
        case detail::VmStep::Completed:
            task.result = std::move(*result);
            return concurrency::JobStep::Completed;
        case detail::VmStep::Yield:
            return concurrency::JobStep::Yield;
        case detail::VmStep::Wait:
            return concurrency::JobStep::Wait;
        default:
            return concurrency::JobStep::Fatal;
        }
    }

    static void cleanup(void* address, concurrency::OperationOutcome) noexcept
    {
        auto& task = *static_cast<detail::VmTaskState*>(address);
        auto& execution = *task.execution;
        // The scheduler has joined/destroyed every registered descendant first.
        // Only runtime-owned frames and values are released here, never user code.
        execution.clearChildren();
        execution.domain.frames.clear();
        execution.initialArguments.clear();
        execution.nativeArguments.clear();
        execution.nativeText.reset();
        execution.nativeReferences.reset();
        execution.nativeBuffers.reset();
        execution.requestedOperation = nullptr;
        if (task.ownedLocal)
        {
            auto& runtime = *static_cast<TaskRuntime*>(task.invocation);
            const auto statistics = task.ownedLocal->quickening.statistics();
            add(runtime.decodedFunctions, statistics.decodedFunctions);
            add(runtime.executedInstructions, statistics.executedInstructions);
            add(runtime.allocationFallbacks, statistics.allocationFallbacks);
        }
    }

    static void destroy(void* address) noexcept
    {
        // The parent consumes the result after successful scheduler join, then
        // destroys the retained execution state through its affine slot.
        static_cast<detail::VmTaskState*>(address)->registered = false;
    }

    static concurrency::JobBody body(detail::VmTaskState& task) noexcept
    {
        return {&task, run, cleanup, destroy};
    }

    std::expected<bool, VmExecutionError>
    start(detail::VmExecutionState& execution, concurrency::JobContext& parent, bool worker, SourceRange range)
    {
        auto& task = *execution.task;
        if (task.registered)
        {
            return true;
        }
        const bool blocking = isBlockingHostFunction(*vm.executable, task.function);
        if (blocking && !vm.parallelResourceAllowed)
        {
            return std::unexpected(VmExecutionError{
                VmInvocationError{.kind = VmInvocationErrorKind::HostCallFailure,
                                  .range = range,
                                  .message = "Blocking execution requires a concurrent-safe runtime resource",
                                  .hostStatus = 4}});
        }
        if (worker && vm.parallelAllowed && !blocking)
        {
            if (const auto ready = readyForParallel(); !ready)
            {
                return std::unexpected(ready.error());
            }
        }
        if (execution.parentDepth >= vm.maximumCallDepth)
        {
            return std::unexpected(
                trap(RuntimeTrapKind::CallStackOverflow, range, "maximum Litrity call depth exceeded"));
        }
        if (blocking || worker)
        {
            const bool isolateStorage = blocking || vm.parallelAllowed;
            detail::WorkerHostTransfers hostTransfers(
                vm.memoryResource,
                vm.activeHostObjects,
                {blocking ? interop::HostExecutor::Blocking : interop::HostExecutor::Worker, true});
            // Prepare every nested payload before the job can become visible.
            // An arbitrary source allocator never crosses into worker ownership.
            for (auto& argument : execution.initialArguments)
            {
                if (blocking && !worker && argument.type == ValueType::Reference)
                {
                    continue;
                }
                if (!isolateStorage && !vm.hostOwnership.containsHost(detail::valueMetadata(argument)))
                {
                    continue;
                }
                auto prepared = detail::snapshotForWorker(argument, vm.memoryResource, &hostTransfers);
                if (!prepared)
                {
                    if (auto* cause = std::get_if<VmInvocationError>(&prepared.error()))
                    {
                        cause->range = range;
                    }
                    return std::unexpected(std::move(prepared.error()));
                }
                argument = std::move(*prepared);
            }
            if (isolateStorage)
            {
                task.ownedLocal = runtime::makeResourceObject<detail::VmLocalState>(
                    vm.memoryResource, vm.memoryResource, vm.quickeningOptions);
                task.local = task.ownedLocal.get();
            }
            auto transferred = hostTransfers.commit();
            if (!transferred)
            {
                if (auto* cause = std::get_if<VmInvocationError>(&transferred.error()))
                {
                    cause->range = range;
                }
                return std::unexpected(std::move(transferred.error()));
            }
        }
        auto admitted = blocking ? parent.startBlocking(body(task), !worker)
                        : worker ? parent.spawn(body(task))
                                 : parent.start(body(task));
        if (!admitted)
        {
            if (admitted.error() == concurrency::SchedulerError::Cancelled)
            {
                return false;
            }
            return std::unexpected(error(admitted.error(), range));
        }
        task.handle = *admitted;
        task.registered = true;
        return true;
    }
};

std::expected<VmValue, VmExecutionError>
VmExecutionSession::Impl::executeScheduled(detail::VmExecutionState& execution,
                                           IrFunctionId function,
                                           std::span<const VmValue> arguments,
                                           runtime::ResourceVector<RuntimeStackFrame>& trapStack,
                                           const runtime::ScopedFloatingEnvironment& floatingEnvironment,
                                           const GeneratorConsumer* generator)
{
    if (!scheduler)
    {
        scheduler = runtime::makeResourceObject<concurrency::StructuredScheduler>(
            memoryResource, maximumConcurrentJobs, memoryResource);
    }
    if (!scheduler->bindIdleCaller())
    {
        return std::unexpected(VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
    }
    TaskRuntime runtime(*this, trapStack, floatingEnvironment);
    runtime.generator = generator;
    execution.task = runtime::makeResourceObject<detail::VmTaskState>(memoryResource, memoryResource);
    auto& task = *execution.task;
    task.invocation = &runtime;
    task.local = &local;
    task.execution = &execution;
    task.function = function;
    task.arguments = arguments;
    runtime.root = &task;
    const auto admitted = runtime.scheduler.submit(TaskRuntime::body(task), concurrency::JobExecutor::Caller);
    if (!admitted)
    {
        return std::unexpected(TaskRuntime::error(admitted.error()));
    }
    task.handle = *admitted;
    task.registered = true;
    const auto drained = runtime.scheduler.waitIdle();
    if (!drained)
    {
        return std::unexpected(TaskRuntime::error(drained.error()));
    }
    const auto joined = runtime.joinRoot();
    if (!joined)
    {
        return std::unexpected(TaskRuntime::error(joined.error()));
    }
    const auto accumulate = [](auto& total, auto count)
    {
        total = total > std::numeric_limits<std::remove_reference_t<decltype(total)>>::max() - count
                    ? std::numeric_limits<std::remove_reference_t<decltype(total)>>::max()
                    : total + count;
    };
    accumulate(retiredWorkers.decodedFunctions, runtime.decodedFunctions.load(std::memory_order_relaxed));
    accumulate(retiredWorkers.executedInstructions, runtime.executedInstructions.load(std::memory_order_relaxed));
    accumulate(retiredWorkers.allocationFallbacks, runtime.allocationFallbacks.load(std::memory_order_relaxed));
    if (runtime.failure)
    {
        const auto* invocation = std::get_if<VmInvocationError>(&*runtime.failure);
        if (invocation && invocation->kind == VmInvocationErrorKind::InternalFailure)
        {
            local.poisoned = true;
        }
        return std::unexpected(std::move(*runtime.failure));
    }
    if (*joined != concurrency::OperationOutcome::Completed || !task.result.initialized)
    {
        return std::unexpected(VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
    }
    runtime.reusable = true;
    return std::move(task.result);
}

std::expected<VmValue, VmExecutionError>
VmExecutionSession::Impl::execute(IrFunctionId initialFunction,
                                  std::span<const VmValue> initialArguments,
                                  runtime::ResourceVector<RuntimeStackFrame>& trapStack,
                                  const runtime::ScopedFloatingEnvironment& floatingEnvironment,
                                  std::span<VmValue*> hostReferents,
                                  const GeneratorConsumer* generator) noexcept
{
    workBudget.reset();
    runtime::HostObjectExecution objects;
    if (hostObjects)
    {
        auto started = hostObjects->beginExecution();
        if (!started)
        {
            frameRegisters.clear();
            return std::unexpected(VmExecutionError{
                VmInvocationError{.kind = hostObjects->poisoned() ? VmInvocationErrorKind::InternalFailure
                                                                  : VmInvocationErrorKind::HostCallFailure}});
        }
        objects = std::move(*started);
        activeHostObjects = &objects;
    }
    auto outcome = containVmBoundary<VmValue>(
        [&]() -> std::expected<VmValue, VmExecutionError>
        {
            // Only frame descriptors use local storage. Managed values retain
            // the primary allocator and may outlive this joined invocation.
            // A synchronous caller and its first callee fit without growing the descriptor vector.
            constexpr std::size_t inlineFrames = 2;
            InitialStorageResource<CallFrame, inlineFrames> frameResource(memoryResource);
            const bool scheduled = initialFunction < scheduling.size() && scheduling[initialFunction];
            if (scheduled)
            {
                frameRegisters.clear();
            }
            detail::VmExecutionState execution(
                *executable, memoryResource, &frameResource, scheduled ? nullptr : &frameRegisters);
            execution.domain.frames.reserve(inlineFrames);
            execution.domain.hostReferents = hostReferents;
            if (scheduled)
            {
                return executeScheduled(
                    execution, initialFunction, initialArguments, trapStack, floatingEnvironment, generator);
            }
            auto result = drive(execution,
                                initialFunction,
                                initialArguments,
                                trapStack,
                                floatingEnvironment,
                                nullptr,
                                nullptr,
                                nullptr,
                                generator);
            if (result)
            {
                // Children may still borrow a root domain. Destroy them before
                // releasing its values; only cleared register capacity survives.
                execution.clearChildren();
                for (auto& frame : execution.domain.frames)
                {
                    frameRegisters.release(std::move(frame.registers));
                }
                execution.domain.frames.clear();
            }
            return result;
        });
    if (!outcome)
    {
        frameRegisters.clear();
    }
    activeHostObjects = nullptr;
    const bool objectsFinished = [&]() noexcept
    {
        if (!hostObjects)
        {
            return true;
        }
        // Retired objects are reclaimed after joined frame teardown. Their
        // provider destructors see this invocation's saved host environment.
        runtime::ScopedHostFloatingEnvironment host(floatingEnvironment);
        const bool finished = objects.finish().has_value();
        return host.valid() && finished;
    }();
    // Joined teardown still poisons the session, but cannot replace a body fatal.
    if (!objectsFinished || resourcesPoisoned())
    {
        frameRegisters.clear();
        local.poisoned = true;
        if (outcome)
        {
            return std::unexpected(VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
        }
    }
    return outcome;
}

std::expected<VmValue, VmExecutionError>
VmExecutionSession::Impl::drive(detail::VmExecutionState& execution,
                                IrFunctionId initialFunction,
                                std::span<const VmValue> initialArguments,
                                runtime::ResourceVector<RuntimeStackFrame>& trapStack,
                                const runtime::ScopedFloatingEnvironment& floatingEnvironment,
                                concurrency::JobContext* context,
                                TaskRuntime* tasks,
                                detail::VmLocalState* localState,
                                const GeneratorConsumer* generator) noexcept
{
    return containVmBoundary<VmValue>(
        [&]() -> std::expected<VmValue, VmExecutionError>
        {
            auto* current = &execution;
            for (;;)
            {
                auto result = resume(*current,
                                     current == &execution ? initialFunction : current->initialFunction,
                                     current == &execution ? initialArguments
                                                           : std::span<const VmValue>(current->initialArguments),
                                     trapStack,
                                     floatingEnvironment,
                                     context,
                                     tasks,
                                     localState);
                if (!result)
                {
                    return std::unexpected(std::move(result.error()));
                }
                switch (current->step)
                {
                case detail::VmStep::Pull:
                {
                    auto* child = current->requestedOperation;
                    child->pullParent = current;
                    child->parentDepth = current->parentDepth + current->domain.frames.size();
                    child->parentStackBytes = current->parentStackBytes + current->stackBytes;
                    current = child;
                    continue;
                }
                case detail::VmStep::Completed:
                    if (current == &execution)
                    {
                        return result;
                    }
                    [[fallthrough]];
                case detail::VmStep::Element:
                {
                    if (current == &execution && generator)
                    {
                        auto next = generator->consume(generator->state, std::move(*result), activeHostObjects);
                        if (!next)
                        {
                            return std::unexpected(std::move(next.error()));
                        }
                        if (*next)
                        {
                            continue;
                        }
                        execution.step = detail::VmStep::Completed;
                        VmValue completed;
                        completed.type = ValueType::Void;
                        completed.initialized = true;
                        return completed;
                    }
                    auto* parent = current->pullParent;
                    if (!parent)
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode, {}, "generator element has no active consumer"));
                    }
                    auto& frame = parent->domain.frames.back();
                    const auto& instruction =
                        executable->functions[frame.function].instructions[frame.instructionPointer];
                    auto& condition = frame.registers.get(instruction.result);
                    condition.scalar.setBoolean(current->step == detail::VmStep::Element);
                    condition.initialized = true;
                    auto& element = frame.registers.get(instruction.first);
                    if (current->step == detail::VmStep::Element)
                    {
                        element = std::move(*result);
                    }
                    else
                    {
                        element.managed.clear();
                        element.initialized = false;
                        current->domain.frames.clear();
                    }
                    current->pullParent = nullptr;
                    parent->requestedOperation = nullptr;
                    ++frame.instructionPointer;
                    current = parent;
                    continue;
                }
                case detail::VmStep::Yield:
                case detail::VmStep::Wait:
                    if (context && current == &execution)
                    {
                        return result;
                    }
                    [[fallthrough]];
                default:
                    return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                {},
                                                "synchronous invocation suspended without a structured executor"));
                }
            }
        });
}

std::expected<VmValue, VmExecutionError>
VmExecutionSession::Impl::resume(detail::VmExecutionState& execution,
                                 IrFunctionId initialFunction,
                                 std::span<const VmValue> initialArguments,
                                 runtime::ResourceVector<RuntimeStackFrame>& trapStack,
                                 const runtime::ScopedFloatingEnvironment& floatingEnvironment,
                                 concurrency::JobContext* context,
                                 TaskRuntime* tasks,
                                 detail::VmLocalState* localState) noexcept
{
    auto& state = localState ? *localState : local;
    // Sources are fixed during session creation. Cache only their presence;
    // configured sources still observe live poison at every instruction.
    const bool hasPoisonSources = allocationPoison != nullptr || hostObjects != nullptr;
    bool stackIncomplete = false;
    bool entryWorkFailure = false;
    auto outcome = containVmBoundary<VmValue>(
        [&, hasPoisonSources]() -> std::expected<VmValue, VmExecutionError>
        {
            const BytecodeProgram& program = *executable;
            if (state.poisoned || resourcesPoisoned())
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
            }
            if (execution.step == detail::VmStep::Completed)
            {
                return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, {}, "completed execution cannot resume"));
            }
            execution.step = detail::VmStep::Running;
            auto& wideNativeArguments = execution.nativeArguments;
            auto& registerPool = execution.registerPool;
            const auto makeFrame = [&](IrFunctionId functionId, IrRegister returnDestination, SourceRange callSite)
            {
                CallFrame frame{
                    .function = functionId,
                    .instructionPointer = program.functions[functionId].entryOffset,
                    .returnDestination = returnDestination,
                    .callSite = callSite,
                    .registers = registerPool.acquire(functionId),
                    .quickened = state.quickening.observe(program, functionId),
                    .operations = runtime::ResourceVector<detail::VmExecutionState*>(
                        runtime::ResourceAllocator<detail::VmExecutionState*>(memoryResource)),
                };
                return frame;
            };

            auto& frames = execution.domain.frames;
            bool captureTrapStack = true;
            const TrapStackCapture stackCapture(program, execution, trapStack, captureTrapStack, stackIncomplete);
            if (execution.initialized &&
                !runtime::callFrameFits(maximumStackBytes, execution.parentStackBytes, execution.stackBytes))
            {
                return std::unexpected(stackExhausted(program.functions[frames.back().function].range));
            }
            if (!execution.initialized)
            {
                std::size_t nativeArgumentCapacity = 0;
                for (const auto& binding : program.nativeBindings)
                {
                    nativeArgumentCapacity =
                        std::max(nativeArgumentCapacity, binding.parameters.size() + binding.lengths.size());
                }
                if (nativeArgumentCapacity > kInlineNativeArgumentWords)
                {
                    wideNativeArguments.resize(nativeArgumentCapacity);
                }

                if (initialFunction >= program.functions.size())
                {
                    return std::unexpected(
                        trap(RuntimeTrapKind::InvalidBytecode, {}, "invocation function is invalid"));
                }
                const BytecodeFunction& initial = program.functions[initialFunction];
                if (initial.entryOffset >= initial.instructions.size())
                {
                    return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                initial.range,
                                                "invocation entry instruction is outside the bytecode function"));
                }
                if (initial.parameterRegisters.size() != initialArguments.size())
                {
                    return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                initial.range,
                                                "invocation argument count does not match function metadata"));
                }

                if (execution.parentDepth >= maximumCallDepth)
                {
                    return std::unexpected(
                        trap(RuntimeTrapKind::CallStackOverflow, initial.range, "maximum Litrity call depth exceeded"));
                }
                const std::uint64_t initialBytes = maximumStackBytes == 0 ? 0 : frameBytes(initialFunction);
                if (!runtime::callFrameFits(maximumStackBytes, execution.parentStackBytes, initialBytes))
                {
                    return std::unexpected(stackExhausted(initial.range));
                }
                CallFrame initialFrame = makeFrame(initialFunction, kInvalidIrRegister, {});
                for (std::size_t index = 0; index < initialArguments.size(); ++index)
                {
                    const IrRegister destination = initial.parameterRegisters[index];
                    if (!initialFrame.registers.contains(destination) ||
                        !matchesMetadata(initialArguments[index],
                                         IrTypeMetadata{
                                             .type = initialFrame.registers.get(destination).type,
                                             .enumType = initialFrame.registers.get(destination).enumType,
                                             .structType = initialFrame.registers.get(destination).structType,
                                             .arrayType = initialFrame.registers.get(destination).arrayType,
                                             .containerType = initialFrame.registers.get(destination).containerType,
                                             .referenceType = initialFrame.registers.get(destination).referenceType,
                                         }) ||
                        !initialArguments[index].initialized)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    initial.range,
                                                    "invocation argument does not match function metadata"));
                    }
                    if (execution.ownsArguments())
                    {
                        initialFrame.registers.get(destination) = std::move(execution.initialArguments[index]);
                    }
                    else
                    {
                        initialFrame.registers.get(destination) = initialArguments[index];
                    }
                    auto& parameter = initialFrame.registers.get(destination);
                    if (parameter.type == ValueType::Reference && !parameter.referenceGlobal &&
                        parameter.referenceFrame == static_cast<std::size_t>(-2) &&
                        parameter.scalar.referenceOwner() == nullptr)
                    {
                        parameter.scalar.setReferenceOwner(&execution.domain);
                    }
                }
                frames.push_back(std::move(initialFrame));
                execution.stackBytes = initialBytes;
                execution.initialArguments.clear();
                execution.initialized = true;
                if (!initial.isInitializerDispatcher && !workBudget.consumeShared())
                {
                    entryWorkFailure = true;
                    return std::unexpected(workExhausted(initial.range));
                }
            }
            // Only concatenations created here can become writable. A weak handle
            // preserves string lifetimes, including final release on a loop exit.
            std::weak_ptr<std::pmr::string> lastAppend;
            // A dispatch slice stays in its frame until Call or Return changes the stack.
            CallFrame* activeFrame = frames.empty() ? nullptr : &frames.back();
            const BytecodeFunction* activeFunction = activeFrame ? &program.functions[activeFrame->function] : nullptr;
            while (activeFrame)
            {
                CallFrame& frame = *activeFrame;
                const BytecodeFunction& function = *activeFunction;
                if (frame.instructionPointer >= function.instructions.size())
                {
                    return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                function.range,
                                                "execution reached the end of the function without returning"));
                }
                const BytecodeInstruction& instruction = function.instructions[frame.instructionPointer];

                if (hasPoisonSources &&
                    ((allocationPoison && allocationPoison->load()) || (hostObjects && hostObjects->poisoned())))
                {
                    return std::unexpected(
                        VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
                }
                if (frame.instructionPointer < frame.quickened.size())
                {
                    const auto& decoded = frame.quickened[frame.instructionPointer];
                    if (decoded.handler)
                    {
                        state.quickening.recordExecution();
                        const auto result = decoded.handler(decoded, frame.registers, instruction.range);
                        if (!result)
                        {
                            return std::unexpected(result.error());
                        }
                        ++frame.instructionPointer;
                        continue;
                    }
                }

                const auto read = [&](IrRegister reg,
                                      ValueType expectedType) -> std::expected<const VmValue*, RuntimeTrap>
                {
                    if (!frame.registers.contains(reg) || frame.registers.get(reg).type != expectedType ||
                        !frame.registers.get(reg).initialized)
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode,
                                 instruction.range,
                                 "instruction reads an invalid, mistyped, or uninitialized register"));
                    }
                    return &frame.registers.get(reg);
                };

                const auto write = [&](IrRegister reg, ValueType expectedType) -> std::expected<VmValue*, RuntimeTrap>
                {
                    if (!frame.registers.contains(reg) || frame.registers.get(reg).type != expectedType)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "instruction writes an invalid or mistyped register"));
                    }
                    frame.registers.get(reg).initialized = true;
                    return &frame.registers.get(reg);
                };

                struct PackedReferenceCell
                {
                    VmValue value;
                    VmContainerStorage* storage = nullptr;
                    std::size_t index = 0;
                };
                const auto resolveReference = [&](const VmValue& reference,
                                                  bool writing,
                                                  PackedReferenceCell* packed = nullptr) -> std::expected<VmValue*, RuntimeTrap>
                {
                    if (!reference.initialized || reference.type != ValueType::Reference ||
                        reference.referenceType >= program.referenceTypes.size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                    instruction.range,
                                                    "reference value is invalid or uninitialized"));
                    }
                    const BytecodeReferenceType& type = program.referenceTypes[reference.referenceType];
                    if (writing && type.readOnly)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                    instruction.range,
                                                    "cannot write through a read-only reference"));
                    }
                    const auto& mappedPath = reference.managed.mapOwnerPath();
                    const VmValue& base = mappedPath ? mappedPath->root : reference;
                    VmValue* target = nullptr;
                    if (base.referenceGlobal)
                    {
                        if (base.referenceStorage >= globals.size())
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                        instruction.range,
                                                        "reference points outside global storage"));
                        }
                        target = &globals[base.referenceStorage];
                    }
                    else
                    {
                        auto* owner = static_cast<detail::VmFrameDomain*>(base.scalar.referenceOwner());
                        target = owner ? owner->findRoot(base.referenceFrame, base.referenceStorage) : nullptr;
                        if (!target)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                        instruction.range,
                                                        base.referenceFrame == static_cast<std::size_t>(-2)
                                                            ? "reference points outside the active host call"
                                                            : "reference points outside a live call frame"));
                        }
                    }
                    const auto applyPath =
                        [&](std::span<const std::size_t> path) -> std::expected<void, RuntimeTrap>
                    {
                        std::size_t position = 0;
                        if (target->type == ValueType::ContainerCursor)
                        {
                            if (path.empty() || path[position++] != detail::kCursorReferenceMarker ||
                                !std::as_const(*target).containerCursor())
                            {
                                return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                            instruction.range,
                                                            "invalid cursor reference root"));
                            }
                            const auto identity = detail::readReferenceIdentity(path, position);
                            const auto generation = detail::readReferenceIdentity(path, position);
                            auto& cursor = *target->containerCursor();
                            if (!identity || !generation || *identity != cursor.identity() ||
                                *generation != cursor.generation() || !(target = cursor.reference(writing)))
                            {
                                return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                            instruction.range,
                                                            "expired container iteration reference"));
                            }
                        }
                        while (position < path.size())
                        {
                            const std::size_t index = path[position++];
                            if (!target->initialized)
                            {
                                target = nullptr;
                            }
                            else if (target->type == ValueType::Container)
                            {
                                auto& owner = target->containerStorage();
                                if (owner && writing && static_cast<std::size_t>(owner.use_count()) > 1 + owner->pins())
                                {
                                    owner = std::allocate_shared<VmContainerStorage>(
                                        std::pmr::polymorphic_allocator<VmContainerStorage>(owner->resource()), *owner);
                                }
                                if (!owner)
                                {
                                    target = nullptr;
                                }
                                else if (owner->kind() == ContainerKind::Matrix)
                                {
                                    if (packed && !mappedPath && owner->packedMatrix() &&
                                        position + 1 == path.size() && index < owner->rows() &&
                                        path[position] < owner->columns())
                                    {
                                        packed->storage = owner.get();
                                        packed->index = index * owner->columns() + path[position++];
                                        static_cast<void>(owner->readMatrix(packed->index, packed->value));
                                        target = &packed->value;
                                    }
                                    else
                                    {
                                        target = position < path.size() ? owner->coordinate(index, path[position++]) : nullptr;
                                    }
                                }
                                else
                                {
                                    target = owner->indexed(index);
                                }
                            }
                            else
                            {
                                ResourceVector<VmValue>* values =
                                    writing ? mutableAggregateValues(*target) : aggregateValues(*target);
                                target = values && index < values->size() ? &(*values)[index] : nullptr;
                            }
                            if (!target)
                            {
                                return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                            instruction.range,
                                                            "reference path no longer identifies a live value"));
                            }
                        }
                        return {};
                    };
                    auto applied = applyPath(base.referencePath());
                    if (!applied)
                    {
                        return std::unexpected(applied.error());
                    }
                    if (mappedPath)
                    {
                        for (const auto& step : mappedPath->steps)
                        {
                            applied = applyPath(step.prefix);
                            if (!applied)
                            {
                                return std::unexpected(applied.error());
                            }
                            if (target->type != ValueType::Container || !target->containerStorage() ||
                                !target->containerStorage()->matchesMappedOwner(step.owner, step.generation))
                            {
                                return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                            instruction.range,
                                                            "mapped owner was replaced or invalidated"));
                            }
                            auto& mappedOwner = target->containerStorage();
                            if (writing && static_cast<std::size_t>(mappedOwner.use_count()) > 1 + mappedOwner->pins())
                            {
                                // A later RHS may copy the receiver. COW preserves
                                // its lazy logical identity and structural epoch,
                                // so sibling projections still resolve this owner.
                                mappedOwner = std::allocate_shared<VmContainerStorage>(
                                    std::pmr::polymorphic_allocator<VmContainerStorage>(mappedOwner->resource()),
                                    *mappedOwner);
                            }
                            target = mappedOwner->findMapped(step.key);
                            if (!target)
                            {
                                return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                            instruction.range,
                                                            "mapped owner key no longer exists"));
                            }
                        }
                        applied = applyPath(mappedPath->tail);
                        if (!applied)
                        {
                            return std::unexpected(applied.error());
                        }
                    }
                    if (!target->initialized || !matchesMetadata(*target, type.target))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                    instruction.range,
                                                    "reference target is uninitialized or has changed type"));
                    }
                    return target;
                };

                switch (instruction.opcode)
                {
                case BytecodeOpcode::EndValueLifetime:
                {
                    if (!frame.registers.contains(instruction.first))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "lifetime end uses an invalid register"));
                    }
                    auto& value = frame.registers.get(instruction.first);
                    if (value.type == ValueType::Invalid || value.type == ValueType::Void ||
                        value.type == ValueType::ContainerCursor)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "lifetime end uses an invalid value type"));
                    }
                    value.endLifetime();
                    if (resourcesPoisoned())
                    {
                        return std::unexpected(VmExecutionError{VmInvocationError{
                            .kind = VmInvocationErrorKind::InternalFailure, .range = instruction.range}});
                    }
                    break;
                }
                [[likely]] case BytecodeOpcode::LoadI32:
                {
                    if (!frame.registers.contains(instruction.result) ||
                        !isIntegerType(frame.registers.get(instruction.result).type))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "integer load writes an invalid or non-integer register"));
                    }
                    VmValue& destination = frame.registers.get(instruction.result);
                    destination.initialized = true;
                    if (isSignedIntegerType(destination.type))
                    {
                        if (instruction.immediate < signedIntegerMinimum(destination.type) ||
                            instruction.immediate > signedIntegerMaximum(destination.type))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "signed integer immediate is outside its register type"));
                        }
                        destination.scalar.setSignedInteger(instruction.immediate);
                    }
                    else
                    {
                        if (instruction.unsignedImmediate > unsignedIntegerMaximum(destination.type))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "unsigned integer immediate is outside its register type"));
                        }
                        destination.scalar.setUnsignedInteger(instruction.unsignedImmediate);
                    }
                    break;
                }
                case BytecodeOpcode::LoadBool:
                {
                    auto destination = write(instruction.result, ValueType::Bool);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    (*destination)->scalar.setBoolean(instruction.immediate != 0);
                    break;
                }
                case BytecodeOpcode::LoadFloat:
                {
                    if (!frame.registers.contains(instruction.result) ||
                        !isFloatingType(frame.registers.get(instruction.result).type))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "floating load uses an invalid register"));
                    }
                    VmValue& destination = frame.registers.get(instruction.result);
                    destination.initialized = true;
                    destination.scalar.setFloating(
                        destination.type == ValueType::F32
                            ? static_cast<double>(runtime::narrowFloating(instruction.floatImmediate))
                            : instruction.floatImmediate);
                    break;
                }
                case BytecodeOpcode::LoadChar:
                {
                    if (!frame.registers.contains(instruction.result) ||
                        frame.registers.get(instruction.result).type != ValueType::Char ||
                        !unicode::isScalar(instruction.unsignedImmediate))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "character load uses an invalid scalar or register"));
                    }
                    VmValue& destination = frame.registers.get(instruction.result);
                    destination.scalar.setCharacter(static_cast<std::uint32_t>(instruction.unsignedImmediate));
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::LoadString:
                {
                    if (!frame.registers.contains(instruction.result) ||
                        frame.registers.get(instruction.result).type != ValueType::String ||
                        instruction.stringConstant >= stringConstants.size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "string load uses an invalid constant or register"));
                    }
                    VmValue& destination = frame.registers.get(instruction.result);
                    destination.stringValue() = stringConstants[instruction.stringConstant];
                    destination.initialized = true;
                    break;
                }
                [[likely]] case BytecodeOpcode::Move:
                {
                    auto* output = frame.registers.find(instruction.result);
                    auto* input = frame.registers.find(instruction.first);
                    if (!output || !input)
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode, instruction.range, "move uses an invalid register"));
                    }
                    const VmValue& source = *input;
                    VmValue& destination = *output;
                    const bool exactEnumType = source.enumType == destination.enumType;
                    const bool enumErasure = source.enumType != kInvalidIrEnumId && destination.enumType == kInvalidIrEnumId &&
                                             isIntegerType(source.type);
                    if (!source.initialized || source.type != destination.type ||
                        (!exactEnumType && !enumErasure) ||
                        source.structType != destination.structType ||
                        source.arrayType != destination.arrayType ||
                        source.containerType != destination.containerType ||
                        source.referenceType != destination.referenceType)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "move uses an uninitialized or mismatched register"));
                    }
                    if (canCopyScalarBits(source, destination))
                    {
                        destination.scalar = source.scalar;
                        destination.initialized = true;
                        break;
                    }
                    if (source.type == ValueType::String && input != output && !hasPoisonSources &&
                        source.managed.resource() == destination.managed.resource())
                    {
                        const auto next = frame.instructionPointer + 1;
                        if (next < function.instructions.size() &&
                            function.instructions[next].opcode == BytecodeOpcode::EndValueLifetime &&
                            function.instructions[next].first == instruction.first)
                        {
                            // No checkpoint or observer separates these two instructions. Transfer the handle
                            // to the distinct destination before retiring the source register.
                            destination.stringValue() = std::move(input->stringValue());
                            destination.initialized = true;
                            input->endLifetime();
                            ++frame.instructionPointer;
                            break;
                        }
                    }
                    const IrEnumId destinationEnumType = destination.enumType;
                    destination = source;
                    destination.enumType = destinationEnumType;
                    break;
                }
                case BytecodeOpcode::LoadGlobal:
                {
                    if (instruction.global >= globals.size() || !globals[instruction.global].initialized)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "global load uses an invalid or uninitialized global"));
                    }
                    VmValue& global = globals[instruction.global];
                    auto destination = write(instruction.result, global.type);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    if ((*destination)->enumType != global.enumType ||
                        (*destination)->structType != global.structType ||
                        (*destination)->arrayType != global.arrayType ||
                        (*destination)->containerType != global.containerType ||
                        (*destination)->referenceType != global.referenceType)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "global load uses mismatched struct types"));
                    }
                    **destination = global;
                    break;
                }
                case BytecodeOpcode::StoreGlobal:
                {
                    if (instruction.global >= globals.size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "global store uses an invalid global"));
                    }
                    VmValue& global = globals[instruction.global];
                    auto source = read(instruction.first, global.type);
                    if (!source)
                    {
                        return std::unexpected(source.error());
                    }
                    if ((*source)->enumType != global.enumType || (*source)->structType != global.structType ||
                        (*source)->arrayType != global.arrayType || (*source)->containerType != global.containerType ||
                        (*source)->referenceType != global.referenceType)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "global store uses mismatched struct types"));
                    }
                    global = **source;
                    break;
                }
                [[likely]] case BytecodeOpcode::AddI32Checked:
                [[likely]] case BytecodeOpcode::SubtractI32Checked:
                [[likely]] case BytecodeOpcode::MultiplyI32Checked:
                [[likely]] case BytecodeOpcode::DivideI32Checked:
                [[likely]] case BytecodeOpcode::RemainderI32Checked:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second) ||
                        !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "integer operation uses an invalid register"));
                    }
                    const VmValue& left = frame.registers.get(instruction.first);
                    const VmValue& right = frame.registers.get(instruction.second);
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (!left.initialized || !right.initialized || !isIntegerType(left.type) ||
                        left.type != right.type || left.type != destination.type || left.enumType != kInvalidIrEnumId ||
                        right.enumType != kInvalidIrEnumId || destination.enumType != kInvalidIrEnumId)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "integer operation uses uninitialized or mismatched registers"));
                    }
                    destination.initialized = true;
                    if (isSignedIntegerType(left.type))
                    {
                        auto value = checkedSignedInteger(instruction.opcode,
                                                          left.scalar.signedInteger(),
                                                          right.scalar.signedInteger(),
                                                          left.type,
                                                          instruction.range);
                        if (!value)
                        {
                            return std::unexpected(value.error());
                        }
                        destination.scalar.setSignedInteger(*value);
                    }
                    else
                    {
                        auto value = checkedUnsignedInteger(instruction.opcode,
                                                            left.scalar.unsignedInteger(),
                                                            right.scalar.unsignedInteger(),
                                                            left.type,
                                                            instruction.range);
                        if (!value)
                        {
                            return std::unexpected(value.error());
                        }
                        destination.scalar.setUnsignedInteger(*value);
                    }
                    break;
                }
                case BytecodeOpcode::ShiftLeftChecked:
                case BytecodeOpcode::ShiftRightChecked:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second) ||
                        !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "shift operation uses an invalid register"));
                    }
                    const VmValue& left = frame.registers.get(instruction.first);
                    const VmValue& right = frame.registers.get(instruction.second);
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (!left.initialized || !right.initialized || !isIntegerType(left.type) ||
                        !isIntegerType(right.type) || left.type != destination.type ||
                        left.enumType != kInvalidIrEnumId || right.enumType != kInvalidIrEnumId ||
                        destination.enumType != kInvalidIrEnumId)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "shift operation uses uninitialized or mismatched registers"));
                    }
                    auto count = checkedShiftCount(right, integerBitWidth(left.type), instruction.range);
                    if (!count)
                    {
                        return std::unexpected(count.error());
                    }

                    if (isSignedIntegerType(left.type))
                    {
                        auto value = checkedSignedShift(
                            instruction.opcode, left.scalar.signedInteger(), *count, left.type, instruction.range);
                        if (!value)
                        {
                            return std::unexpected(value.error());
                        }
                        destination.scalar.setSignedInteger(*value);
                    }
                    else
                    {
                        auto value = checkedUnsignedShift(
                            instruction.opcode, left.scalar.unsignedInteger(), *count, left.type, instruction.range);
                        if (!value)
                        {
                            return std::unexpected(value.error());
                        }
                        destination.scalar.setUnsignedInteger(*value);
                    }
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::NegateI32Checked:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "integer negation uses an invalid register"));
                    }
                    const VmValue& operand = frame.registers.get(instruction.first);
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (!operand.initialized || !isSignedIntegerType(operand.type) ||
                        operand.type != destination.type || operand.enumType != kInvalidIrEnumId ||
                        destination.enumType != kInvalidIrEnumId)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "integer negation uses an uninitialized or mismatched register"));
                    }
                    if (operand.scalar.signedInteger() == signedIntegerMinimum(operand.type))
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::IntegerOverflow, instruction.range, "integer overflow during negation"));
                    }
                    destination.initialized = true;
                    destination.scalar.setSignedInteger(-operand.scalar.signedInteger());
                    break;
                }
                case BytecodeOpcode::BitwiseAndI32:
                case BytecodeOpcode::BitwiseOrI32:
                case BytecodeOpcode::BitwiseXorI32:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second) ||
                        !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "bitwise operation uses an invalid register"));
                    }
                    const VmValue& left = frame.registers.get(instruction.first);
                    const VmValue& right = frame.registers.get(instruction.second);
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (!left.initialized || !right.initialized || !isIntegerType(left.type) ||
                        left.type != right.type || left.type != destination.type || left.enumType != right.enumType ||
                        left.enumType != destination.enumType ||
                        (destination.enumType != kInvalidIrEnumId &&
                         (destination.enumType >= program.enumTypes.size() ||
                          !program.enumTypes[destination.enumType].isFlags)))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "bitwise operation uses uninitialized or mismatched registers"));
                    }
                    destination.initialized = true;
                    switch (instruction.opcode)
                    {
                    case BytecodeOpcode::BitwiseAndI32:
                        if (isSignedIntegerType(left.type))
                        {
                            destination.scalar.setSignedInteger(left.scalar.signedInteger() &
                                                                right.scalar.signedInteger());
                        }
                        else
                        {
                            destination.scalar.setUnsignedInteger(left.scalar.unsignedInteger() &
                                                                  right.scalar.unsignedInteger());
                        }
                        break;
                    case BytecodeOpcode::BitwiseOrI32:
                        if (isSignedIntegerType(left.type))
                        {
                            destination.scalar.setSignedInteger(left.scalar.signedInteger() |
                                                                right.scalar.signedInteger());
                        }
                        else
                        {
                            destination.scalar.setUnsignedInteger(left.scalar.unsignedInteger() |
                                                                  right.scalar.unsignedInteger());
                        }
                        break;
                    case BytecodeOpcode::BitwiseXorI32:
                        if (isSignedIntegerType(left.type))
                        {
                            destination.scalar.setSignedInteger(left.scalar.signedInteger() ^
                                                                right.scalar.signedInteger());
                        }
                        else
                        {
                            destination.scalar.setUnsignedInteger(left.scalar.unsignedInteger() ^
                                                                  right.scalar.unsignedInteger());
                        }
                        break;
                    default:
                        break;
                    }
                    break;
                }
                case BytecodeOpcode::BitwiseNotI32:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "bitwise complement uses an invalid register"));
                    }
                    const VmValue& operand = frame.registers.get(instruction.first);
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (!operand.initialized || !isIntegerType(operand.type) || operand.type != destination.type ||
                        operand.enumType != kInvalidIrEnumId || destination.enumType != kInvalidIrEnumId)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "bitwise complement uses an uninitialized or mismatched register"));
                    }
                    destination.initialized = true;
                    if (isSignedIntegerType(operand.type))
                    {
                        destination.scalar.setSignedInteger(~operand.scalar.signedInteger());
                    }
                    else
                    {
                        destination.scalar.setUnsignedInteger((~operand.scalar.unsignedInteger()) &
                                                              unsignedIntegerMaximum(operand.type));
                    }
                    break;
                }
                case BytecodeOpcode::ConvertIntegerChecked:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "integer conversion uses an invalid register"));
                    }
                    const VmValue& source = frame.registers.get(instruction.first);
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (!source.initialized || !isIntegerType(source.type) || !isIntegerType(destination.type) ||
                        source.enumType != kInvalidIrEnumId || destination.enumType != kInvalidIrEnumId)
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode,
                                 instruction.range,
                                 "integer conversion uses an uninitialized or non-integer register"));
                    }

                    bool valid = true;
                    if (isSignedIntegerType(source.type) && isSignedIntegerType(destination.type))
                    {
                        valid = source.scalar.signedInteger() >= signedIntegerMinimum(destination.type) &&
                                source.scalar.signedInteger() <= signedIntegerMaximum(destination.type);
                        if (valid)
                        {
                            destination.scalar.setSignedInteger(source.scalar.signedInteger());
                        }
                    }
                    else if (isSignedIntegerType(source.type))
                    {
                        valid = source.scalar.signedInteger() >= 0 &&
                                static_cast<std::uint64_t>(source.scalar.signedInteger()) <=
                                    unsignedIntegerMaximum(destination.type);
                        if (valid)
                        {
                            destination.scalar.setUnsignedInteger(
                                static_cast<std::uint64_t>(source.scalar.signedInteger()));
                        }
                    }
                    else if (isSignedIntegerType(destination.type))
                    {
                        valid = source.scalar.unsignedInteger() <=
                                static_cast<std::uint64_t>(signedIntegerMaximum(destination.type));
                        if (valid)
                        {
                            destination.scalar.setSignedInteger(
                                static_cast<std::int64_t>(source.scalar.unsignedInteger()));
                        }
                    }
                    else
                    {
                        valid = source.scalar.unsignedInteger() <= unsignedIntegerMaximum(destination.type);
                        if (valid)
                        {
                            destination.scalar.setUnsignedInteger(source.scalar.unsignedInteger());
                        }
                    }

                    if (!valid)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidConversion,
                                                    instruction.range,
                                                    "integer conversion value is outside the destination range"));
                    }
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::ConvertNumericChecked:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "numeric conversion uses an invalid register"));
                    }
                    const VmValue& source = frame.registers.get(instruction.first);
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (!source.initialized || source.enumType != kInvalidIrEnumId ||
                        destination.enumType != kInvalidIrEnumId)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "numeric conversion uses an uninitialized register"));
                    }

                    bool valid = true;
                    if (isIntegerType(source.type) && isFloatingType(destination.type))
                    {
                        const auto convert = [&]<typename Integer>(Integer value) -> double
                        {
                            return destination.type == ValueType::F32 ? runtime::integerToFloating<float>(value)
                                                                      : runtime::integerToFloating<double>(value);
                        };
                        destination.scalar.setFloating(isSignedIntegerType(source.type)
                                                           ? convert(source.scalar.signedInteger())
                                                           : convert(source.scalar.unsignedInteger()));
                    }
                    else if (isFloatingType(source.type) && isFloatingType(destination.type))
                    {
                        const double converted =
                            destination.type == ValueType::F32
                                ? static_cast<double>(runtime::narrowFloating(source.scalar.floating()))
                                : source.scalar.floating();
                        destination.scalar.setFloating(converted);
                    }
                    else if (isFloatingType(source.type) && isIntegerType(destination.type))
                    {
                        const double value = source.scalar.floating();
                        const bool signedDestination = isSignedIntegerType(destination.type);
                        const double upper = runtime::integerUpperExclusive(
                            integerBitWidth(destination.type) - static_cast<std::uint32_t>(signedDestination));
                        valid =
                            value >= (signedDestination ? -upper : 0.0) && value < upper && std::trunc(value) == value;
                        if (valid && signedDestination)
                        {
                            destination.scalar.setSignedInteger(static_cast<std::int64_t>(value));
                        }
                        else if (valid)
                        {
                            destination.scalar.setUnsignedInteger(runtime::finiteIntegralToUnsigned(value));
                        }
                    }
                    else
                    {
                        valid = false;
                    }

                    if (!valid)
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidConversion,
                                 instruction.range,
                                 "numeric conversion cannot represent the value in the destination type"));
                    }
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::ConvertCharChecked:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "character conversion uses an invalid register"));
                    }
                    const VmValue& source = frame.registers.get(instruction.first);
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (!source.initialized || source.enumType != kInvalidIrEnumId ||
                        destination.enumType != kInvalidIrEnumId)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "character conversion uses an uninitialized register"));
                    }

                    if (source.type == ValueType::Char && isIntegerType(destination.type))
                    {
                        const std::uint64_t value = source.scalar.character();
                        const bool valid =
                            isSignedIntegerType(destination.type)
                                ? value <= static_cast<std::uint64_t>(signedIntegerMaximum(destination.type))
                                : value <= unsignedIntegerMaximum(destination.type);
                        if (!valid)
                        {
                            return std::unexpected(
                                trap(RuntimeTrapKind::InvalidConversion,
                                     instruction.range,
                                     "character code point is outside the destination integer range"));
                        }
                        if (isSignedIntegerType(destination.type))
                        {
                            destination.scalar.setSignedInteger(static_cast<std::int64_t>(value));
                        }
                        else
                        {
                            destination.scalar.setUnsignedInteger(value);
                        }
                    }
                    else if (isIntegerType(source.type) && destination.type == ValueType::Char)
                    {
                        const bool negative = isSignedIntegerType(source.type) && source.scalar.signedInteger() < 0;
                        const std::uint64_t value =
                            isSignedIntegerType(source.type)
                                ? (negative ? 0U : static_cast<std::uint64_t>(source.scalar.signedInteger()))
                                : source.scalar.unsignedInteger();
                        if (negative || !unicode::isScalar(value))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidUnicodeScalar,
                                                        instruction.range,
                                                        "integer value is not a valid Unicode scalar"));
                        }
                        destination.scalar.setCharacter(static_cast<std::uint32_t>(value));
                    }
                    else
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "character conversion requires one char and one integer type"));
                    }
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::ValidateEnum:
                {
                    if (instruction.enumType >= program.enumTypes.size() ||
                        !frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "enum validation uses invalid metadata or registers"));
                    }
                    const BytecodeEnumType& enumType = program.enumTypes[instruction.enumType];
                    const VmValue& source = frame.registers.get(instruction.first);
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (!source.initialized || !isIntegerType(source.type) || source.type != enumType.underlyingType ||
                        destination.type != source.type)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "enum validation requires matching integer registers"));
                    }
                    if (source.enumType != kInvalidIrEnumId || destination.enumType != instruction.enumType)
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode,
                                 instruction.range,
                                 "enum validation requires a raw integer source and exact enum destination"));
                    }
                    const std::uint64_t value = integerValueBits(source);
                    const bool valid = enumType.containsValue(value);
                    if (!valid)
                    {
                        return std::unexpected(trap(
                            enumType.isFlags ? RuntimeTrapKind::InvalidFlagsValue : RuntimeTrapKind::InvalidEnumValue,
                            instruction.range,
                            enumType.isFlags ? "integer value contains bits not declared by the flags enum"
                                             : "integer value does not match a declared enum member"));
                    }
                    destination = source;
                    destination.enumType = instruction.enumType;
                    break;
                }
                case BytecodeOpcode::MakeStruct:
                {
                    if (instruction.structType >= program.structTypes.size() ||
                        !frame.registers.contains(instruction.result) ||
                        static_cast<std::size_t>(instruction.argumentOffset) + instruction.argumentCount >
                            program.callArguments.size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "struct construction uses invalid metadata"));
                    }
                    const BytecodeStructType& type = program.structTypes[instruction.structType];
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (destination.type != ValueType::Struct || destination.structType != instruction.structType ||
                        instruction.argumentCount != type.fields.size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "struct construction result or field count is invalid"));
                    }
                    destination.fields().clear();
                    destination.fields().reserve(type.fields.size());
                    for (std::size_t index = 0; index < type.fields.size(); ++index)
                    {
                        const IrRegister fieldRegister = program.callArguments[instruction.argumentOffset + index];
                        if (!frame.registers.contains(fieldRegister))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "struct construction field register is invalid"));
                        }
                        const VmValue& field = frame.registers.get(fieldRegister);
                        const IrTypeMetadata& expected = type.fields[index];
                        if (!field.initialized || !matchesMetadata(field, expected))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "struct construction field has the wrong type"));
                        }
                        destination.fields().push_back(field);
                    }
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::LoadStructField:
                {
                    if (instruction.structType >= program.structTypes.size() ||
                        !frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "struct field load uses invalid metadata or registers"));
                    }
                    const VmValue& structure = frame.registers.get(instruction.first);
                    VmValue& destination = frame.registers.get(instruction.result);
                    const BytecodeStructType& type = program.structTypes[instruction.structType];
                    if (!structure.initialized || structure.type != ValueType::Struct ||
                        structure.structType != instruction.structType ||
                        instruction.fieldIndex >= structure.fields().size() ||
                        instruction.fieldIndex >= type.fields.size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "struct field load uses an invalid struct value or field"));
                    }
                    const IrTypeMetadata& expected = type.fields[instruction.fieldIndex];
                    if (!matchesMetadata(destination, expected))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "struct field load destination has the wrong type"));
                    }
                    destination = structure.fields()[instruction.fieldIndex];
                    break;
                }
                case BytecodeOpcode::StoreStructField:
                {
                    if (instruction.structType >= program.structTypes.size() ||
                        !frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "struct field store uses invalid metadata or registers"));
                    }
                    VmValue& structure = frame.registers.get(instruction.first);
                    const VmValue& value = frame.registers.get(instruction.second);
                    const BytecodeStructType& type = program.structTypes[instruction.structType];
                    if (!structure.initialized || structure.type != ValueType::Struct ||
                        structure.structType != instruction.structType ||
                        instruction.fieldIndex >= structure.fields().size() ||
                        instruction.fieldIndex >= type.fields.size() || !value.initialized)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "struct field store uses an invalid struct value or field"));
                    }
                    const IrTypeMetadata& expected = type.fields[instruction.fieldIndex];
                    if (!matchesMetadata(value, expected))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "struct field store value has the wrong type"));
                    }
                    structure.fields()[instruction.fieldIndex] = value;
                    break;
                }
                case BytecodeOpcode::MakeArray:
                {
                    if (instruction.arrayType >= program.arrayTypes.size() ||
                        !frame.registers.contains(instruction.result) ||
                        static_cast<std::size_t>(instruction.argumentOffset) + instruction.argumentCount >
                            program.callArguments.size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "array construction uses invalid metadata"));
                    }
                    const BytecodeArrayType& type = program.arrayTypes[instruction.arrayType];
                    VmValue& destination = frame.registers.get(instruction.result);
                    const ValueType expectedArrayType = type.dynamic ? ValueType::DynamicArray : ValueType::FixedArray;
                    if (destination.type != expectedArrayType || destination.arrayType != instruction.arrayType ||
                        (!type.dynamic && instruction.argumentCount != type.length))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "array construction metadata does not match its destination"));
                    }
                    ResourceVector<VmValue>* destinationValues = nullptr;
                    if (type.dynamic)
                    {
                        destination.dynamicArray() = std::allocate_shared<VmArrayStorage>(
                            std::pmr::polymorphic_allocator<VmArrayStorage>(memoryResource), memoryResource);
                        destinationValues = &destination.dynamicArray()->values;
                    }
                    else
                    {
                        destination.fields().clear();
                        destinationValues = &destination.fields();
                    }
                    destinationValues->reserve(instruction.argumentCount);
                    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                    {
                        const IrRegister elementRegister = program.callArguments[instruction.argumentOffset + index];
                        if (!frame.registers.contains(elementRegister))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "array element register is invalid"));
                        }
                        const VmValue& element = frame.registers.get(elementRegister);
                        if (!element.initialized || !matchesMetadata(element, type.element))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "array element has the wrong type"));
                        }
                        destinationValues->push_back(element);
                    }
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::LoadArrayElement:
                case BytecodeOpcode::StoreArrayElement:
                {
                    if (instruction.arrayType >= program.arrayTypes.size() ||
                        !frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second))
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "array access uses invalid metadata"));
                    }
                    VmValue& array = frame.registers.get(instruction.first);
                    const VmValue& indexValue = frame.registers.get(instruction.second);
                    const BytecodeArrayType& type = program.arrayTypes[instruction.arrayType];
                    if (!array.initialized || array.arrayType != instruction.arrayType || !indexValue.initialized ||
                        !isIntegerType(indexValue.type) || indexValue.enumType != kInvalidIrEnumId)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "array access requires an initialized array and integer index"));
                    }
                    std::uint64_t index = 0;
                    if (isSignedIntegerType(indexValue.type))
                    {
                        if (indexValue.scalar.signedInteger() < 0)
                        {
                            return std::unexpected(
                                trap(RuntimeTrapKind::ArrayBounds, instruction.range, "array index is negative"));
                        }
                        index = static_cast<std::uint64_t>(indexValue.scalar.signedInteger());
                    }
                    else
                    {
                        index = indexValue.scalar.unsignedInteger();
                    }
                    const ResourceVector<VmValue>* arrayValues = aggregateValues(array);
                    if (arrayValues == nullptr || index >= arrayValues->size())
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::ArrayBounds, instruction.range, "array index is outside the valid range"));
                    }
                    if (instruction.opcode == BytecodeOpcode::LoadArrayElement)
                    {
                        if (!frame.registers.contains(instruction.result))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "array element destination is invalid"));
                        }
                        VmValue& destination = frame.registers.get(instruction.result);
                        if (!matchesMetadata(destination, type.element))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "array element destination has the wrong type"));
                        }
                        destination = (*arrayValues)[static_cast<std::size_t>(index)];
                    }
                    else
                    {
                        if (!frame.registers.contains(instruction.result))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "array element source is invalid"));
                        }
                        const VmValue& source = frame.registers.get(instruction.result);
                        if (!source.initialized || !matchesMetadata(source, type.element))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "array element source has the wrong type"));
                        }
                        ResourceVector<VmValue>* writableValues = mutableAggregateValues(array);
                        if (writableValues == nullptr)
                        {
                            return std::unexpected(trap(
                                RuntimeTrapKind::InvalidBytecode, instruction.range, "array value has no storage"));
                        }
                        (*writableValues)[static_cast<std::size_t>(index)] = source;
                    }
                    break;
                }
                case BytecodeOpcode::ConvertArray:
                {
                    if (instruction.arrayType >= program.arrayTypes.size() ||
                        !frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "array conversion uses invalid metadata"));
                    }
                    const VmValue& source = frame.registers.get(instruction.first);
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (!source.initialized || source.arrayType >= program.arrayTypes.size())
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "array conversion source is invalid"));
                    }
                    const BytecodeArrayType& sourceType = program.arrayTypes[source.arrayType];
                    const BytecodeArrayType& destinationType = program.arrayTypes[instruction.arrayType];
                    if (destination.arrayType != instruction.arrayType ||
                        sourceType.element.type != destinationType.element.type ||
                        sourceType.element.enumType != destinationType.element.enumType ||
                        sourceType.element.structType != destinationType.element.structType ||
                        sourceType.element.arrayType != destinationType.element.arrayType ||
                        sourceType.element.containerType != destinationType.element.containerType ||
                        sourceType.dynamic == destinationType.dynamic)
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode,
                                 instruction.range,
                                 "array conversion requires compatible fixed and dynamic array types"));
                    }
                    const ResourceVector<VmValue>* sourceValues = aggregateValues(source);
                    if (sourceValues == nullptr)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "array conversion source has no storage"));
                    }
                    if (!destinationType.dynamic && sourceValues->size() != destinationType.length)
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::ArrayLengthMismatch,
                                 instruction.range,
                                 "dynamic array length does not match the fixed destination length"));
                    }
                    if (destinationType.dynamic)
                    {
                        destination.dynamicArray() = std::allocate_shared<VmArrayStorage>(
                            std::pmr::polymorphic_allocator<VmArrayStorage>(memoryResource), memoryResource);
                        destination.dynamicArray()->values = *sourceValues;
                    }
                    else
                    {
                        destination.fields() = *sourceValues;
                    }
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::ArrayLength:
                case BytecodeOpcode::ArrayCapacity:
                {
                    if (instruction.arrayType >= program.arrayTypes.size() ||
                        !frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "array size query uses invalid metadata"));
                    }
                    const VmValue* receiver = &frame.registers.get(instruction.first);
                    if (receiver->type == ValueType::Reference)
                    {
                        auto target = resolveReference(*receiver, false);
                        if (!target)
                        {
                            return std::unexpected(target.error());
                        }
                        receiver = *target;
                    }
                    const VmValue& source = *receiver;
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (!source.initialized || source.arrayType != instruction.arrayType ||
                        destination.type != ValueType::U64)
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode,
                                 instruction.range,
                                 "array size query requires an initialized array and u64 destination"));
                    }
                    if (instruction.opcode == BytecodeOpcode::ArrayCapacity &&
                        !program.arrayTypes[instruction.arrayType].dynamic)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "array capacity is defined only for dynamic arrays"));
                    }
                    const ResourceVector<VmValue>* sourceValues = aggregateValues(source);
                    if (sourceValues == nullptr)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "array size query source has no storage"));
                    }
                    destination.scalar.setUnsignedInteger(static_cast<std::uint64_t>(
                        instruction.opcode == BytecodeOpcode::ArrayLength ? sourceValues->size()
                                                                          : sourceValues->capacity()));
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::ArrayPush:
                case BytecodeOpcode::ArrayPop:
                case BytecodeOpcode::ArrayRemove:
                case BytecodeOpcode::ArrayResize:
                case BytecodeOpcode::ArrayReserve:
                case BytecodeOpcode::ArrayClear:
                {
                    if (instruction.arrayType >= program.arrayTypes.size() ||
                        !frame.registers.contains(instruction.first))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "dynamic array operation uses invalid metadata"));
                    }
                    const BytecodeArrayType& type = program.arrayTypes[instruction.arrayType];
                    VmValue* receiver = &frame.registers.get(instruction.first);
                    if (receiver->type == ValueType::Reference)
                    {
                        auto target = resolveReference(*receiver, true);
                        if (!target)
                        {
                            return std::unexpected(target.error());
                        }
                        receiver = *target;
                    }
                    VmValue& array = *receiver;
                    if (!type.dynamic || !array.initialized || array.arrayType != instruction.arrayType)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "dynamic array operation requires an initialized dynamic array"));
                    }
                    ResourceVector<VmValue>* writableValues = mutableAggregateValues(array);
                    if (writableValues == nullptr)
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode, instruction.range, "dynamic array has no storage"));
                    }
                    ResourceVector<VmValue>& values = *writableValues;

                    const auto readSize =
                        [&](IrRegister sourceRegister,
                            RuntimeTrapKind rangeFailure,
                            std::string_view negativeMessage,
                            std::string_view platformLimitMessage) -> std::expected<std::size_t, RuntimeTrap>
                    {
                        if (!frame.registers.contains(sourceRegister))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "dynamic array size register is invalid"));
                        }
                        const VmValue& value = frame.registers.get(sourceRegister);
                        if (!value.initialized || !isIntegerType(value.type) || value.enumType != kInvalidIrEnumId)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "dynamic array size must be an initialized integer"));
                        }
                        std::uint64_t size = 0;
                        if (isSignedIntegerType(value.type))
                        {
                            if (value.scalar.signedInteger() < 0)
                            {
                                return std::unexpected(
                                    trap(rangeFailure, instruction.range, std::string(negativeMessage)));
                            }
                            size = static_cast<std::uint64_t>(value.scalar.signedInteger());
                        }
                        else
                        {
                            size = value.scalar.unsignedInteger();
                        }
                        if (size > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
                        {
                            return std::unexpected(
                                trap(rangeFailure, instruction.range, std::string(platformLimitMessage)));
                        }
                        return static_cast<std::size_t>(size);
                    };
                    const auto requireElement =
                        [&](IrRegister sourceRegister) -> std::expected<const VmValue*, RuntimeTrap>
                    {
                        if (!frame.registers.contains(sourceRegister))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "dynamic array element register is invalid"));
                        }
                        const VmValue& value = frame.registers.get(sourceRegister);
                        if (!value.initialized || !matchesMetadata(value, type.element))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "dynamic array operation uses an element of the wrong type"));
                        }
                        return &value;
                    };
                    const auto writeElementResult = [&](VmValue&& value) -> std::expected<void, RuntimeTrap>
                    {
                        if (!frame.registers.contains(instruction.result) ||
                            !matchesMetadata(frame.registers.get(instruction.result), type.element))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "dynamic array result register has the wrong type"));
                        }
                        frame.registers.get(instruction.result) = std::move(value);
                        return {};
                    };

                    if (instruction.opcode == BytecodeOpcode::ArrayPush)
                    {
                        auto element = requireElement(instruction.second);
                        if (!element)
                        {
                            return std::unexpected(element.error());
                        }
                        values.push_back(**element);
                    }
                    else if (instruction.opcode == BytecodeOpcode::ArrayPop)
                    {
                        if (values.empty())
                        {
                            return std::unexpected(trap(RuntimeTrapKind::EmptyArrayPop,
                                                        instruction.range,
                                                        "cannot pop an empty dynamic array"));
                        }
                        VmValue removed = std::move(values.back());
                        values.pop_back();
                        auto written = writeElementResult(std::move(removed));
                        if (!written)
                        {
                            return std::unexpected(written.error());
                        }
                    }
                    else if (instruction.opcode == BytecodeOpcode::ArrayRemove)
                    {
                        auto index = readSize(instruction.second,
                                              RuntimeTrapKind::InvalidArrayIndex,
                                              "dynamic array remove index is outside the valid range",
                                              "dynamic array remove index exceeds the platform limit");
                        if (!index)
                        {
                            return std::unexpected(index.error());
                        }
                        if (*index >= values.size())
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidArrayIndex,
                                                        instruction.range,
                                                        "dynamic array remove index is outside the valid range"));
                        }
                        VmValue removed = std::move(values[*index]);
                        values.erase(values.begin() + static_cast<std::ptrdiff_t>(*index));
                        auto written = writeElementResult(std::move(removed));
                        if (!written)
                        {
                            return std::unexpected(written.error());
                        }
                    }
                    else if (instruction.opcode == BytecodeOpcode::ArrayResize)
                    {
                        auto size = readSize(instruction.second,
                                             RuntimeTrapKind::ArrayBounds,
                                             "dynamic array size cannot be negative",
                                             "dynamic array size exceeds the platform limit");
                        if (!size)
                        {
                            return std::unexpected(size.error());
                        }
                        auto fill = requireElement(instruction.third);
                        if (!fill)
                        {
                            return std::unexpected(fill.error());
                        }
                        if (*size < values.size())
                        {
                            while (values.size() > *size)
                            {
                                values.pop_back();
                            }
                        }
                        else
                        {
                            values.resize(*size, **fill);
                        }
                    }
                    else if (instruction.opcode == BytecodeOpcode::ArrayReserve)
                    {
                        auto capacity = readSize(instruction.second,
                                                 RuntimeTrapKind::ArrayBounds,
                                                 "dynamic array capacity cannot be negative",
                                                 "dynamic array capacity exceeds the platform limit");
                        if (!capacity)
                        {
                            return std::unexpected(capacity.error());
                        }
                        values.reserve(*capacity);
                    }
                    else
                    {
                        while (!values.empty())
                        {
                            values.pop_back();
                        }
                    }
                    break;
                }
                case BytecodeOpcode::ReferenceContainerElement:
                {
                    if (instruction.containerType >= program.containerTypes.size() ||
                        instruction.referenceType >= program.referenceTypes.size() ||
                        !frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result) ||
                        instruction.immediate < 0 ||
                        instruction.immediate > static_cast<std::int64_t>(ContainerProjection::MappedOwner))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "invalid container projection metadata"));
                    }
                    const auto& source = frame.registers.get(instruction.first);
                    const auto& resultType = program.referenceTypes[instruction.referenceType];
                    const auto projection = static_cast<ContainerProjection>(instruction.immediate);
                    if (resultType.target != program.containerTypes[instruction.containerType].value)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "container projection has mismatched element metadata"));
                    }
                    const auto owner = resolveReference(source, false);
                    if (!owner)
                    {
                        return std::unexpected(owner.error());
                    }
                    const auto kind = program.containerTypes[instruction.containerType].kind;
                    std::size_t sequenceSize = 0;
                    const auto matchesKind = [&](const auto& alternative)
                    {
                        constexpr auto family = std::remove_cvref_t<decltype(alternative)>::kind;
                        if constexpr (family == ContainerKind::List || family == ContainerKind::Deque)
                        {
                            sequenceSize = alternative.cells.size();
                        }
                        return family == kind;
                    };
                    if ((*owner)->type != ValueType::Container || !(*owner)->containerStorage() ||
                        (*owner)->containerType != instruction.containerType ||
                        !(*owner)->containerStorage()->visit(matchesKind))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "container projection has a mismatched owner"));
                    }
                    auto* storage = (*owner)->containerStorage().get();
                    const auto index = [&](IrRegister reg) -> std::optional<std::size_t>
                    {
                        const auto* value = frame.registers.find(reg);
                        return value ? containerIndex(*value) : std::nullopt;
                    };
                    auto& destination = frame.registers.get(instruction.result);
                    destination.referenceGlobal = source.referenceGlobal;
                    destination.scalar.setReferenceOwner(source.scalar.referenceOwner());
                    destination.referenceFrame = source.referenceFrame;
                    destination.referenceStorage = source.referenceStorage;
                    if (projection == ContainerProjection::MappedOwner)
                    {
                        if (!isMapContainerKind(kind) || isMultiContainerKind(kind) ||
                            !frame.registers.contains(instruction.second))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "mapped-owner projection requires a unique map"));
                        }
                        const auto& key = frame.registers.get(instruction.second);
                        if (!storage->find(key))
                        {
                            return std::unexpected(trap(
                                RuntimeTrapKind::MapMissingKey, instruction.range, "mapped owner key was not found"));
                        }
                        const auto& previous = source.managed.mapOwnerPath();
                        auto locator =
                            previous
                                ? std::allocate_shared<detail::VmMapOwnerPath>(
                                      std::pmr::polymorphic_allocator<detail::VmMapOwnerPath>(memoryResource),
                                      *previous)
                                : std::allocate_shared<detail::VmMapOwnerPath>(
                                      std::pmr::polymorphic_allocator<detail::VmMapOwnerPath>(memoryResource), source);
                        locator->steps.emplace_back(
                            std::move(locator->tail), key, storage->mappedIdentity(), storage->generation());
                        locator->tail =
                            detail::VmManagedPayload::Path(runtime::ResourceAllocator<std::size_t>(memoryResource));
                        destination.managed.clear();
                        destination.managed.mapOwnerPath() = std::move(locator);
                    }
                    else
                    {
                        std::optional<std::size_t> row;
                        std::optional<std::size_t> column;
                        if (projection == ContainerProjection::Front)
                        {
                            row = 0;
                        }
                        else if (projection == ContainerProjection::Back)
                        {
                            if (sequenceSize != 0)
                            {
                                row = sequenceSize - 1;
                            }
                        }
                        else
                        {
                            row = index(instruction.second);
                        }
                        if (projection == ContainerProjection::Matrix)
                        {
                            column = index(instruction.third);
                        }
                        const bool selected =
                            row && (projection == ContainerProjection::Matrix
                                        ? column && *row < storage->rows() && *column < storage->columns()
                                        : *row < sequenceSize);
                        if (!selected)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::ArrayBounds,
                                                        instruction.range,
                                                        "container reference is outside the current shape"));
                        }
                        // Mapped owners keep their lookup identities even when their trailing path is empty.
                        // A copied one-index path retains the root allocator when it later grows.
                        if (source.managed.isRootReferencePath(column ? nullptr : destination.managed.resource()))
                        {
                            destination.managed.setRootCoordinates(*row, column);
                        }
                        else
                        {
                            detail::copyVmReferencePath(destination, source);
                            auto& path = destination.referencePath();
                            if (column)
                            {
                                path.reserve(path.size() + 2);
                            }
                            path.push_back(*row);
                            if (column)
                            {
                                path.push_back(*column);
                            }
                        }
                    }
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::ContainerCursorBegin:
                {
                    if (instruction.containerType >= program.containerTypes.size() ||
                        !frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result) ||
                        instruction.immediate < 0 ||
                        instruction.immediate > static_cast<std::int64_t>(ContainerIterationMode::MutableBorrow))
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "invalid container cursor creation"));
                    }
                    const auto mode = static_cast<ContainerIterationMode>(instruction.immediate);
                    VmValue* owner = &frame.registers.get(instruction.first);
                    if (owner->type == ValueType::Reference)
                    {
                        const auto resolved = resolveReference(*owner, mode == ContainerIterationMode::MutableBorrow);
                        if (!resolved)
                        {
                            return std::unexpected(resolved.error());
                        }
                        owner = *resolved;
                    }
                    if (!owner->initialized || owner->type != ValueType::Container ||
                        owner->containerType != instruction.containerType || !owner->containerStorage())
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "invalid container cursor owner"));
                    }
                    if (mode == ContainerIterationMode::MutableBorrow)
                    {
                        const auto detached = mutableMapValues(*owner);
                        if (!detached)
                        {
                            return std::unexpected(mapExecutionError(detached.error(), instruction.range));
                        }
                    }
                    auto& identity = execution.domain.nextContainerCursorIdentity;
                    if (identity == std::numeric_limits<std::uint64_t>::max())
                    {
                        return std::unexpected(VmInvocationError{.kind = VmInvocationErrorKind::ResourceLimitExceeded,
                                                                 .range = instruction.range});
                    }
                    const auto& storage = owner->containerStorage();
                    const bool directSnapshot = mode == ContainerIterationMode::Snapshot &&
                                                program.containerTypes[instruction.containerType].kind ==
                                                    ContainerKind::Matrix &&
                                                (storage->packedMatrix() || storage->rows() == 0 ||
                                                 storage->columns() == 0);
                    const auto cursorIdentity = identity++;
                    std::shared_ptr<detail::VmContainerCursor> prepared;
                    if (!directSnapshot)
                    {
                        prepared = std::allocate_shared<detail::VmContainerCursor>(
                            std::pmr::polymorphic_allocator<detail::VmContainerCursor>(memoryResource),
                            storage,
                            mode,
                            cursorIdentity);
                    }
                    auto& destination = frame.registers.get(instruction.result);
                    if (const auto& previous = std::as_const(destination).containerCursor())
                    {
                        previous->close();
                    }
                    if (directSnapshot)
                    {
                        // The owner enforces COW. The private register holds the row-major position;
                        // no iterator object or stable cell address is needed for a value binding.
                        destination.managed.setMatrixSnapshot(storage, storage->generation());
                        destination.scalar.setUnsignedInteger(0);
                    }
                    else
                    {
                        destination.managed.clear();
                        destination.containerCursor() = std::move(prepared);
                    }
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::ContainerCursorNext:
                case BytecodeOpcode::ContainerCursorRead:
                case BytecodeOpcode::ContainerCursorReference:
                case BytecodeOpcode::ContainerCursorEnd:
                {
                    if (!frame.registers.contains(instruction.first))
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "invalid container cursor register"));
                    }
                    auto& owner = frame.registers.get(instruction.first);
                    if (!owner.initialized || owner.type != ValueType::ContainerCursor ||
                        owner.containerType != instruction.containerType)
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode, instruction.range, "container cursor is not live"));
                    }
                    const auto* snapshot = owner.managed.findMatrixSnapshot();
                    const auto& cursor = std::as_const(owner).containerCursor();
                    if (!cursor && !snapshot)
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode, instruction.range, "container cursor is not live"));
                    }
                    if (instruction.opcode == BytecodeOpcode::ContainerCursorEnd)
                    {
                        if (cursor)
                        {
                            cursor->close();
                        }
                        owner.managed.clear();
                        owner.initialized = false;
                        break;
                    }
                    if (!frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "invalid cursor result register"));
                    }
                    auto& destination = frame.registers.get(instruction.result);
                    if (instruction.opcode == BytecodeOpcode::ContainerCursorNext)
                    {
                        if (snapshot)
                        {
                            const auto steps = owner.scalar.unsignedInteger();
                            if (steps == std::numeric_limits<std::uint64_t>::max() ||
                                snapshot->owner->generation() != snapshot->generation)
                            {
                                throw std::logic_error("invalid or exhausted container cursor");
                            }
                            owner.scalar.setUnsignedInteger(steps + 1);
                            const auto& matrix = snapshot->owner->as<detail::VmMatrixStorage>();
                            destination.scalar.setBoolean(steps < matrix.integers.size() + matrix.cells.size());
                        }
                        else
                        {
                            destination.scalar.setBoolean(cursor->next());
                        }
                    }
                    else if (instruction.opcode == BytecodeOpcode::ContainerCursorRead)
                    {
                        const VmValue* value = nullptr;
                        if (snapshot)
                        {
                            const auto steps = owner.scalar.unsignedInteger();
                            if (steps != 0 && steps - 1 <= std::numeric_limits<std::size_t>::max() &&
                                snapshot->owner->generation() == snapshot->generation)
                            {
                                value = snapshot->owner->readMatrix(static_cast<std::size_t>(steps - 1), destination);
                            }
                        }
                        else
                        {
                            value = cursor->read(instruction.immediate == 1);
                        }
                        if (!value)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                        instruction.range,
                                                        "container cursor has no current element"));
                        }
                        if (value != &destination)
                        {
                            destination = *value;
                        }
                    }
                    else
                    {
                        if (instruction.referenceType >= program.referenceTypes.size() || !cursor ||
                            !cursor->reference(!program.referenceTypes[instruction.referenceType].readOnly))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                        instruction.range,
                                                        "container cursor cannot yield this reference"));
                        }
                        destination.referenceGlobal = false;
                        destination.scalar.setReferenceOwner(&execution.domain);
                        destination.referenceFrame = frames.size() - 1;
                        destination.referenceStorage = instruction.first;
                        destination.managed.clear();
                        auto& path = destination.referencePath();
                        path.push_back(detail::kCursorReferenceMarker);
                        detail::appendReferenceIdentity(path, cursor->identity());
                        detail::appendReferenceIdentity(path, cursor->generation());
                    }
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::ContainerCall:
                {
                    if (instruction.containerType >= program.containerTypes.size() ||
                        !frame.registers.contains(instruction.first) ||
                        !isValidContainerOperation(instruction.unsignedImmediate) ||
                        instruction.argumentOffset > program.callArguments.size() ||
                        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset)
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "invalid container call metadata"));
                    }
                    const auto& type = program.containerTypes[instruction.containerType];
                    const auto operation = static_cast<ContainerOperation>(instruction.unsignedImmediate);
                    const auto shape = detail::containerCallShape(type.kind, operation);
                    if (!shape.valid || instruction.argumentCount != shape.count)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "container call does not match its family"));
                    }
                    VmValue* receiver = &frame.registers.get(instruction.first);
                    const VmValue* ownerReference = nullptr;
                    if (receiver->type == ValueType::Reference)
                    {
                        ownerReference = receiver;
                        auto target = resolveReference(*receiver, false);
                        if (!target)
                        {
                            return std::unexpected(target.error());
                        }
                        receiver = *target;
                    }
                    if (!receiver->initialized || receiver->type != ValueType::Container ||
                        receiver->containerType != instruction.containerType || !receiver->containerStorage() ||
                        receiver->containerStorage()->kind() != type.kind)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "container call receiver is uninitialized or mismatched"));
                    }
                    VmContainerStorage* storage = receiver->containerStorage().get();
                    const auto writable = [&]() -> std::expected<void, VmExecutionError>
                    {
                        if (ownerReference)
                        {
                            const auto target = resolveReference(*ownerReference, true);
                            if (!target)
                            {
                                return std::unexpected(target.error());
                            }
                            receiver = *target;
                        }
                        const auto detached = mutableMapValues(*receiver);
                        if (!detached)
                        {
                            return std::unexpected(mapExecutionError(detached.error(), instruction.range));
                        }
                        storage = *detached;
                        return {};
                    };
                    std::array<const VmValue*, 3> arguments{};
                    VmValue* result = nullptr;
                    if (shape.result != detail::ContainerResult::Void)
                    {
                        if (!frame.registers.contains(instruction.result))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "invalid container result register"));
                        }
                        result = &frame.registers.get(instruction.result);
                    }
                    for (std::uint32_t index = 0; index < shape.count; ++index)
                    {
                        const auto reg = program.callArguments[instruction.argumentOffset + index];
                        if (!frame.registers.contains(reg) || !frame.registers.get(reg).initialized)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "invalid container argument register"));
                        }
                        arguments[index] = &frame.registers.get(reg);
                    }
                    const auto indexValue = [&](std::size_t argument)
                    {
                        return containerIndex(*arguments[argument]);
                    };
                    const auto output = [&]() -> std::expected<VmValue*, RuntimeTrap>
                    {
                        for (std::size_t index = 0; index < shape.count; ++index)
                        {
                            if (shape.arguments[index] == detail::ContainerArgument::Output)
                            {
                                return resolveReference(*arguments[index], true);
                            }
                        }
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "container call has no output reference"));
                    };
                    const auto setBool = [&](bool value)
                    {
                        result->scalar.setBoolean(value);
                        result->initialized = true;
                    };
                    const auto setLength = [&](std::size_t value)
                    {
                        result->scalar.setUnsignedInteger(static_cast<std::uint64_t>(value));
                        result->initialized = true;
                    };
                    const bool map = isMapContainerKind(type.kind);
                    const bool matrix = type.kind == ContainerKind::Matrix;
                    switch (operation)
                    {
                    case ContainerOperation::Length:
                        setLength(storage->size());
                        break;
                    case ContainerOperation::Rows:
                        setLength(storage->rows());
                        break;
                    case ContainerOperation::Columns:
                        setLength(storage->columns());
                        break;
                    case ContainerOperation::Read:
                    case ContainerOperation::TryGet:
                    case ContainerOperation::GetFirst:
                    case ContainerOperation::TryGetFirst:
                    {
                        VmValue scratch{.managed = detail::VmManagedPayload(memoryResource)};
                        const VmValue* value = nullptr;
                        if (map)
                        {
                            value = storage->findFirst(*arguments[0]);
                        }
                        else
                        {
                            const auto row = indexValue(0);
                            const auto column = matrix ? indexValue(1) : std::optional<std::size_t>{0};
                            if (row && column)
                            {
                                if (matrix)
                                {
                                    if (*row < storage->rows() && *column < storage->columns())
                                    {
                                        value = storage->readMatrix(*row * storage->columns() + *column, scratch);
                                    }
                                }
                                else
                                {
                                    value = storage->indexed(*row);
                                }
                            }
                        }
                        if (operation == ContainerOperation::TryGet || operation == ContainerOperation::TryGetFirst)
                        {
                            if (value)
                            {
                                VmValue prepared(*value);
                                const auto target = output();
                                if (!target)
                                {
                                    return std::unexpected(target.error());
                                }
                                **target = std::move(prepared);
                            }
                            setBool(value != nullptr);
                        }
                        else
                        {
                            if (!value)
                            {
                                return std::unexpected(
                                    trap(map ? RuntimeTrapKind::MapMissingKey : RuntimeTrapKind::ArrayBounds,
                                         instruction.range,
                                         "container element was not found"));
                            }
                            *result = *value;
                        }
                        break;
                    }
                    case ContainerOperation::Write:
                    {
                        const auto row = map ? std::optional<std::size_t>{0} : indexValue(0);
                        const auto column = matrix ? indexValue(1) : std::optional<std::size_t>{0};
                        if (!row || !column ||
                            (!map && (matrix ? *row >= storage->rows() || *column >= storage->columns()
                                             : *row >= storage->size())))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::ArrayBounds,
                                                        instruction.range,
                                                        "container assignment index is outside the shape"));
                        }
                        const auto ready = writable();
                        if (!ready)
                        {
                            return std::unexpected(ready.error());
                        }
                        if (map)
                        {
                            static_cast<void>(storage->insert(*arguments[0], arguments[1], true));
                        }
                        else
                        {
                            if (matrix)
                            {
                                storage->writeMatrix(*row * storage->columns() + *column, *arguments[2]);
                            }
                            else
                            {
                                *storage->indexed(*row) = *arguments[1];
                            }
                        }
                        break;
                    }
                    case ContainerOperation::Clear:
                    {
                        if (ownerReference)
                        {
                            auto target = resolveReference(*ownerReference, true);
                            if (!target)
                            {
                                return std::unexpected(target.error());
                            }
                            receiver = *target;
                        }
                        auto& handle = receiver->containerStorage();
                        if (static_cast<std::size_t>(handle.use_count()) > 1 + handle->pins())
                        {
                            handle = std::allocate_shared<VmContainerStorage>(
                                std::pmr::polymorphic_allocator<VmContainerStorage>(memoryResource),
                                type.kind,
                                memoryResource);
                        }
                        else
                        {
                            handle->clear();
                        }
                        break;
                    }
                    case ContainerOperation::PushFront:
                    case ContainerOperation::PushBack:
                    {
                        const auto ready = writable();
                        if (!ready)
                        {
                            return std::unexpected(ready.error());
                        }
                        storage->push(*arguments[0], operation == ContainerOperation::PushFront);
                        break;
                    }
                    case ContainerOperation::PopFront:
                    case ContainerOperation::PopBack:
                    case ContainerOperation::TryFront:
                    case ContainerOperation::TryBack:
                    case ContainerOperation::TryPopFront:
                    case ContainerOperation::TryPopBack:
                    case ContainerOperation::Peek:
                    case ContainerOperation::TryPeek:
                    {
                        const bool front = operation != ContainerOperation::PopBack &&
                                           operation != ContainerOperation::TryPopBack &&
                                           operation != ContainerOperation::TryBack;
                        const bool pop =
                            operation == ContainerOperation::PopFront || operation == ContainerOperation::PopBack ||
                            operation == ContainerOperation::TryPopFront || operation == ContainerOperation::TryPopBack;
                        const bool optional = shape.result == detail::ContainerResult::Bool;
                        if (storage->size() == 0)
                        {
                            if (!optional)
                            {
                                return std::unexpected(trap(RuntimeTrapKind::EmptyArrayPop,
                                                            instruction.range,
                                                            "cannot access an empty sequence end"));
                            }
                            setBool(false);
                            break;
                        }
                        VmValue* destination = result;
                        if (optional)
                        {
                            const auto target = output();
                            if (!target)
                            {
                                return std::unexpected(target.error());
                            }
                            destination = *target;
                        }
                        if (pop)
                        {
                            const auto ready = writable();
                            if (!ready)
                            {
                                return std::unexpected(ready.error());
                            }
                            VmValue removed = std::move(*(front ? storage->front() : storage->back()));
                            storage->pop(front);
                            *destination = std::move(removed);
                        }
                        else
                        {
                            *destination = *(front ? storage->front() : storage->back());
                        }
                        if (optional)
                        {
                            setBool(true);
                        }
                        break;
                    }
                    case ContainerOperation::Contains:
                        setBool(storage->find(*arguments[0]) != nullptr);
                        break;
                    case ContainerOperation::Count:
                        setLength(storage->count(*arguments[0]));
                        break;
                    case ContainerOperation::TryAdd:
                    case ContainerOperation::Add:
                    {
                        if (!isMultiContainerKind(type.kind) && storage->find(*arguments[0]))
                        {
                            setBool(false);
                            break;
                        }
                        const auto ready = writable();
                        if (!ready)
                        {
                            return std::unexpected(ready.error());
                        }
                        const bool inserted = storage->insert(*arguments[0], map ? arguments[1] : nullptr, false);
                        if (shape.result == detail::ContainerResult::Bool)
                        {
                            setBool(inserted);
                        }
                        break;
                    }
                    case ContainerOperation::Remove:
                    case ContainerOperation::TryRemove:
                    case ContainerOperation::RemoveFirst:
                    case ContainerOperation::TryRemoveFirst:
                    case ContainerOperation::RemoveAll:
                    {
                        const bool optional = shape.result == detail::ContainerResult::Bool;
                        const auto found = storage->find(*arguments[0]);
                        if (!found)
                        {
                            if (optional)
                            {
                                setBool(false);
                                break;
                            }
                            if (operation == ContainerOperation::RemoveAll)
                            {
                                setLength(0);
                                break;
                            }
                            return std::unexpected(trap(RuntimeTrapKind::MissingMapRemoveKey,
                                                        instruction.range,
                                                        "cannot remove an absent container key"));
                        }
                        VmValue* destination = nullptr;
                        if (map && optional)
                        {
                            const auto target = output();
                            if (!target)
                            {
                                return std::unexpected(target.error());
                            }
                            destination = *target;
                        }
                        else if (map && operation == ContainerOperation::RemoveFirst)
                        {
                            destination = result;
                        }
                        if (type.kind == ContainerKind::HashMultimap && destination)
                        {
                            if (ownerReference)
                            {
                                const auto target = resolveReference(*ownerReference, true);
                                if (!target)
                                {
                                    return std::unexpected(target.error());
                                }
                                receiver = *target;
                            }
                            auto removed = takeFirstHashMapped(*receiver, *arguments[0]);
                            if (!removed)
                            {
                                return std::unexpected(mapExecutionError(removed.error(), instruction.range));
                            }
                            *destination = std::move(*removed);
                            if (optional)
                            {
                                setBool(true);
                            }
                            break;
                        }
                        const auto ready = writable();
                        if (!ready)
                        {
                            return std::unexpected(ready.error());
                        }
                        // A returning removal transfers the actual cell. It does
                        // not copy an opaque unique owner or a large struct.
                        std::size_t count = 0;
                        if (destination)
                        {
                            auto removed = storage->takeMapped(*arguments[0]);
                            if (!removed)
                            {
                                return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                            instruction.range,
                                                            "mapped extraction lost its selected element"));
                            }
                            *destination = std::move(*removed);
                            count = 1;
                        }
                        else
                        {
                            count = storage->remove(*arguments[0], operation == ContainerOperation::RemoveAll);
                        }
                        if (optional)
                        {
                            setBool(true);
                        }
                        else if (operation == ContainerOperation::RemoveAll)
                        {
                            setLength(count);
                        }
                        break;
                    }
                    case ContainerOperation::GetAll:
                    {
                        auto values = std::allocate_shared<VmArrayStorage>(
                            std::pmr::polymorphic_allocator<VmArrayStorage>(memoryResource), memoryResource);
                        storage->appendMatches(*arguments[0], values->values);
                        result->dynamicArray() = std::move(values);
                        result->initialized = true;
                        break;
                    }
                    case ContainerOperation::Resize:
                    {
                        const auto rows = indexValue(0);
                        const auto columns = indexValue(1);
                        const auto maximum = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
                        const auto maximumCells = maximum / sizeof(VmValue);
                        if (!rows || !columns || *rows > maximum || *columns > maximum ||
                            (*columns != 0 && *rows > maximumCells / *columns))
                        {
                            return std::unexpected(trap(
                                RuntimeTrapKind::ArrayBounds, instruction.range, "matrix shape is not representable"));
                        }
                        if (*rows != storage->rows() || *columns != storage->columns())
                        {
                            // Resolve writable ancestors without detaching the matrix
                            // into an old-shape copy. Other mutations retain writable().
                            if (ownerReference)
                            {
                                const auto target = resolveReference(*ownerReference, true);
                                if (!target)
                                {
                                    return std::unexpected(target.error());
                                }
                                receiver = *target;
                            }
                            const auto resized = resizeMatrixValues(*receiver, *rows, *columns, *arguments[2]);
                            if (!resized)
                            {
                                return std::unexpected(mapExecutionError(resized.error(), instruction.range));
                            }
                        }
                        break;
                    }
                    default:
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode, instruction.range, "unknown container operation"));
                    }
                    break;
                }
                case BytecodeOpcode::MakeMap:
                case BytecodeOpcode::MakeContainer:
                {
                    if (instruction.containerType >= program.containerTypes.size() ||
                        !frame.registers.contains(instruction.result) || instruction.argumentCount % 2U != 0 ||
                        instruction.argumentOffset > program.callArguments.size() ||
                        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "map construction uses invalid metadata"));
                    }
                    const BytecodeContainerType& type = program.containerTypes[instruction.containerType];
                    if ((instruction.opcode == BytecodeOpcode::MakeMap && type.kind != ContainerKind::FlatMap) ||
                        !isValidContainerKind(type.kind) ||
                        (!isMapContainerKind(type.kind) && instruction.argumentCount != 0))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "map construction uses an unsupported container family"));
                    }
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (destination.type != ValueType::Container ||
                        destination.containerType != instruction.containerType)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "map construction destination has the wrong type"));
                    }
                    auto createdStorage = mapAttempt(
                        [&]()
                        {
                            return std::allocate_shared<VmContainerStorage>(
                                std::pmr::polymorphic_allocator<VmContainerStorage>(memoryResource),
                                type.kind,
                                memoryResource);
                        });
                    if (!createdStorage)
                    {
                        return std::unexpected(mapExecutionError(createdStorage.error(), instruction.range));
                    }
                    VmContainerStorage& storage = **createdStorage;
                    if (type.kind == ContainerKind::FlatMap)
                    {
                        const auto reserved = reserveMapEntries(storage, instruction.argumentCount / 2U);
                        if (!reserved)
                        {
                            return std::unexpected(mapExecutionError(reserved.error(), instruction.range));
                        }
                    }
                    for (std::uint32_t offset = 0; offset < instruction.argumentCount; offset += 2U)
                    {
                        const IrRegister keyRegister = program.callArguments[instruction.argumentOffset + offset];
                        const IrRegister valueRegister =
                            program.callArguments[instruction.argumentOffset + offset + 1U];
                        if (!frame.registers.contains(keyRegister) || !frame.registers.contains(valueRegister))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "map construction entry uses an invalid register"));
                        }
                        const VmValue& key = frame.registers.get(keyRegister);
                        const VmValue& value = frame.registers.get(valueRegister);
                        if (!key.initialized || !value.initialized || !matchesMetadata(key, type.key) ||
                            !matchesMetadata(value, type.value))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "map construction entry has the wrong type"));
                        }
                        if (!isCanonicalMapKey(key))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "map construction key cannot be hashed"));
                        }
                        const auto inserted = upsertMapEntry(storage, key, value);
                        if (!inserted)
                        {
                            return std::unexpected(mapExecutionError(inserted.error(), instruction.range));
                        }
                    }
                    destination.containerStorage() = std::move(*createdStorage);
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::LoadMapValue:
                case BytecodeOpcode::StoreMapValue:
                {
                    if (instruction.containerType >= program.containerTypes.size() ||
                        !frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second) ||
                        !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "map access uses invalid metadata"));
                    }
                    const BytecodeContainerType& type = program.containerTypes[instruction.containerType];
                    VmValue* receiver = &frame.registers.get(instruction.first);
                    if (receiver->type == ValueType::Reference)
                    {
                        if (instruction.opcode != BytecodeOpcode::StoreMapValue)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "map loads require a value receiver"));
                        }
                        auto target = resolveReference(*receiver, true);
                        if (!target)
                        {
                            return std::unexpected(target.error());
                        }
                        receiver = *target;
                    }
                    VmValue& map = *receiver;
                    const VmValue& key = frame.registers.get(instruction.second);
                    const VmContainerStorage* storage = mapValues(map);
                    if (!map.initialized || map.type != ValueType::Container ||
                        map.containerType != instruction.containerType || !key.initialized ||
                        !matchesMetadata(key, type.key) || storage == nullptr || !mapStorageInvariant(*storage))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "map access requires an initialized map and matching key"));
                    }
                    if (!isCanonicalMapKey(key))
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "map access key cannot be hashed"));
                    }
                    if (instruction.opcode == BytecodeOpcode::LoadMapValue)
                    {
                        const auto existing = findMapEntry(*storage, key);
                        if (!existing)
                        {
                            return std::unexpected(mapExecutionError(existing.error(), instruction.range));
                        }
                        if (!existing->found)
                        {
                            return std::unexpected(
                                trap(RuntimeTrapKind::MapMissingKey, instruction.range, "map key was not found"));
                        }
                        VmValue& destination = frame.registers.get(instruction.result);
                        if (!matchesMetadata(destination, type.value))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "map read destination has the wrong type"));
                        }
                        auto copied = copyMapValue(storage->flatMapped()[existing->entryIndex]);
                        if (!copied)
                        {
                            return std::unexpected(mapExecutionError(copied.error(), instruction.range));
                        }
                        destination = std::move(*copied);
                    }
                    else
                    {
                        const VmValue& value = frame.registers.get(instruction.result);
                        if (!value.initialized || !matchesMetadata(value, type.value))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "map write value has the wrong type"));
                        }
                        auto writableStorage = mutableMapValues(map);
                        if (!writableStorage)
                        {
                            return std::unexpected(mapExecutionError(writableStorage.error(), instruction.range));
                        }
                        const auto written = upsertMapEntry(**writableStorage, key, value);
                        if (!written)
                        {
                            return std::unexpected(mapExecutionError(written.error(), instruction.range));
                        }
                    }
                    break;
                }
                case BytecodeOpcode::MapLength:
                {
                    if (instruction.containerType >= program.containerTypes.size() ||
                        !frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "map length uses invalid metadata"));
                    }
                    const VmValue& map = frame.registers.get(instruction.first);
                    VmValue& destination = frame.registers.get(instruction.result);
                    const VmContainerStorage* storage = mapValues(map);
                    if (!map.initialized || map.type != ValueType::Container ||
                        map.containerType != instruction.containerType || storage == nullptr ||
                        !mapStorageInvariant(*storage) || destination.type != ValueType::U64)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "map length requires an initialized map and u64 destination"));
                    }
                    destination.scalar.setUnsignedInteger(static_cast<std::uint64_t>(storage->size()));
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::MapContains:
                case BytecodeOpcode::MapTryGet:
                case BytecodeOpcode::MapRemove:
                case BytecodeOpcode::MapClear:
                {
                    if (instruction.containerType >= program.containerTypes.size() ||
                        !frame.registers.contains(instruction.first))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "map operation uses invalid metadata"));
                    }
                    const BytecodeContainerType& type = program.containerTypes[instruction.containerType];
                    VmValue* receiver = &frame.registers.get(instruction.first);
                    if (receiver->type == ValueType::Reference)
                    {
                        auto target = resolveReference(*receiver, true);
                        if (!target)
                        {
                            return std::unexpected(target.error());
                        }
                        receiver = *target;
                    }
                    VmValue& map = *receiver;
                    const VmContainerStorage* storage = mapValues(map);
                    if (!map.initialized || map.type != ValueType::Container ||
                        map.containerType != instruction.containerType || storage == nullptr ||
                        !mapStorageInvariant(*storage))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "map operation requires an initialized map"));
                    }
                    if (instruction.opcode == BytecodeOpcode::MapClear)
                    {
                        if (map.containerStorage().use_count() == 1)
                        {
                            map.containerStorage()->clear();
                        }
                        else
                        {
                            auto emptyStorage = allocateMapStorage(memoryResource);
                            if (!emptyStorage)
                            {
                                return std::unexpected(mapExecutionError(emptyStorage.error(), instruction.range));
                            }
                            map.containerStorage() = std::move(*emptyStorage);
                        }
                        break;
                    }
                    if (!frame.registers.contains(instruction.second))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "map operation key register is invalid"));
                    }
                    const VmValue& key = frame.registers.get(instruction.second);
                    if (!key.initialized || !matchesMetadata(key, type.key))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "map operation key has the wrong type"));
                    }
                    if (!isCanonicalMapKey(key))
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "map operation key cannot be hashed"));
                    }
                    const auto existing = findMapEntry(*storage, key);
                    if (!existing)
                    {
                        return std::unexpected(mapExecutionError(existing.error(), instruction.range));
                    }
                    if (instruction.opcode == BytecodeOpcode::MapRemove)
                    {
                        if (!existing->found)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::MissingMapRemoveKey,
                                                        instruction.range,
                                                        "cannot remove a missing map key"));
                        }
                        auto writableStorage = mutableMapValues(map);
                        if (!writableStorage)
                        {
                            return std::unexpected(mapExecutionError(writableStorage.error(), instruction.range));
                        }
                        VmContainerStorage& writable = **writableStorage;
                        if (writable.remove(key, false) != 1)
                        {
                            return std::unexpected(mapExecutionError(mapInternalError(), instruction.range));
                        }
                        break;
                    }
                    if (!frame.registers.contains(instruction.result) ||
                        frame.registers.get(instruction.result).type != ValueType::Bool)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "map query result register must be bool"));
                    }
                    VmValue& destination = frame.registers.get(instruction.result);
                    const bool found = existing->found;
                    destination.scalar.setBoolean(found);
                    destination.initialized = true;
                    if (instruction.opcode == BytecodeOpcode::MapTryGet && found)
                    {
                        if (!frame.registers.contains(instruction.third))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "map tryGet output reference is invalid"));
                        }
                        const VmValue& outputReference = frame.registers.get(instruction.third);
                        auto output = resolveReference(outputReference, true);
                        if (!output)
                        {
                            return std::unexpected(output.error());
                        }
                        if (outputReference.referenceType >= program.referenceTypes.size() ||
                            !matchesMetadata(storage->flatMapped()[existing->entryIndex],
                                             program.referenceTypes[outputReference.referenceType].target) ||
                            !matchesMetadata(**output, type.value))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "map tryGet output reference has the wrong type"));
                        }
                        auto copied = copyMapValue(storage->flatMapped()[existing->entryIndex]);
                        if (!copied)
                        {
                            return std::unexpected(mapExecutionError(copied.error(), instruction.range));
                        }
                        **output = std::move(*copied);
                    }
                    break;
                }
                case BytecodeOpcode::LoadMapKeyAt:
                case BytecodeOpcode::LoadMapValueAt:
                {
                    if (instruction.containerType >= program.containerTypes.size() ||
                        !frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second) ||
                        !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "map iteration access uses invalid metadata"));
                    }
                    const VmValue& map = frame.registers.get(instruction.first);
                    const VmValue& index = frame.registers.get(instruction.second);
                    VmValue& destination = frame.registers.get(instruction.result);
                    const BytecodeContainerType& type = program.containerTypes[instruction.containerType];
                    const IrTypeMetadata& expected =
                        instruction.opcode == BytecodeOpcode::LoadMapKeyAt ? type.key : type.value;
                    const VmContainerStorage* storage = mapValues(map);
                    if (!map.initialized || map.type != ValueType::Container ||
                        map.containerType != instruction.containerType || storage == nullptr ||
                        !mapStorageInvariant(*storage) || !index.initialized || index.type != ValueType::U64 ||
                        !matchesMetadata(destination, expected))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "map iteration access has mismatched operands"));
                    }
                    if (index.scalar.unsignedInteger() >= storage->size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::ArrayBounds,
                                                    instruction.range,
                                                    "map iteration index is outside the snapshot"));
                    }
                    const std::size_t position = static_cast<std::size_t>(index.scalar.unsignedInteger());
                    const VmValue& source = instruction.opcode == BytecodeOpcode::LoadMapKeyAt
                                                ? storage->flatKeys()[position]
                                                : storage->flatMapped()[position];
                    auto copied = copyMapValue(source);
                    if (!copied)
                    {
                        return std::unexpected(mapExecutionError(copied.error(), instruction.range));
                    }
                    destination = std::move(*copied);
                    break;
                }
                case BytecodeOpcode::MakeReference:
                {
                    if (instruction.referenceType >= program.referenceTypes.size() ||
                        !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "reference creation uses invalid metadata"));
                    }
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (destination.type != ValueType::Reference ||
                        destination.referenceType != instruction.referenceType)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "reference creation destination has the wrong type"));
                    }
                    VmValue* source = nullptr;
                    const bool globalReference = instruction.global != kInvalidIrGlobalId;
                    if (globalReference)
                    {
                        if (instruction.global >= globals.size())
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "reference creation uses an invalid global"));
                        }
                        source = &globals[instruction.global];
                    }
                    else
                    {
                        if (!frame.registers.contains(instruction.first))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "reference creation uses an invalid local register"));
                        }
                        source = &frame.registers.get(instruction.first);
                    }
                    if (!source->initialized ||
                        !matchesMetadata(*source, program.referenceTypes[instruction.referenceType].target))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                    instruction.range,
                                                    "reference creation requires an initialized matching lvalue"));
                    }
                    destination.referenceGlobal = globalReference;
                    destination.scalar.setReferenceOwner(globalReference ? nullptr : &execution.domain);
                    destination.referenceFrame = globalReference ? static_cast<std::size_t>(-1) : frames.size() - 1U;
                    destination.referenceStorage = globalReference ? instruction.global : instruction.first;
                    destination.managed.resetReferencePath();
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::LoadReference:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "reference read uses an invalid register"));
                    }
                    const VmValue& reference = frame.registers.get(instruction.first);
                    PackedReferenceCell packed;
                    auto target = resolveReference(reference, false, &packed);
                    if (!target)
                    {
                        return std::unexpected(target.error());
                    }
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (reference.referenceType != instruction.referenceType ||
                        !matchesMetadata(destination, program.referenceTypes[reference.referenceType].target))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "reference read destination has the wrong type"));
                    }
                    destination = **target;
                    break;
                }
                case BytecodeOpcode::LoadReferenceFieldPath:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result) ||
                        instruction.argumentCount == 0 || instruction.argumentOffset > program.fieldPathSteps.size() ||
                        instruction.argumentCount > program.fieldPathSteps.size() - instruction.argumentOffset)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "scalar field path uses invalid registers or metadata"));
                    }
                    const auto path = std::span(program.fieldPathSteps)
                                          .subspan(instruction.argumentOffset, instruction.argumentCount);
                    const VmValue& reference = frame.registers.get(instruction.first);
                    // Resolve the existing locator with all frame, Host, cursor
                    // and mapped-owner checks before walking its pure field suffix.
                    auto target = resolveReference(reference, false);
                    if (!target)
                    {
                        target.error().range = path.front().range();
                        return std::unexpected(std::move(target.error()));
                    }
                    const auto& type = program.referenceTypes[reference.referenceType];
                    if (type.target.type != ValueType::Struct)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "scalar field path requires a struct reference"));
                    }
                    const VmValue* selected = *target;
                    auto expected = type.target;
                    for (std::size_t index = 0; index < path.size(); ++index)
                    {
                        if (resourcesPoisoned())
                        {
                            return std::unexpected(
                                VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
                        }
                        const auto& step = path[index];
                        if (!selected->initialized || !matchesMetadata(*selected, expected))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                        step.range(),
                                                        "reference target is uninitialized or has changed type"));
                        }
                        if (expected.type != ValueType::Struct || expected.structType >= program.structTypes.size() ||
                            step.fieldIndex >= program.structTypes[expected.structType].fields.size())
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        step.range(),
                                                        "scalar field path does not match its struct target"));
                        }
                        const auto* fields = selected->managed.findFields();
                        if (!fields || step.fieldIndex >= fields->size())
                        {
                            // The old locator was resolved by the following
                            // projection, or by the final scalar read.
                            const auto range = index + 1 < path.size() ? path[index + 1].range() : instruction.range;
                            return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                        range,
                                                        "reference path no longer identifies a live value"));
                        }
                        selected = &(*fields)[step.fieldIndex];
                        expected = program.structTypes[expected.structType].fields[step.fieldIndex];
                    }
                    if (resourcesPoisoned())
                    {
                        return std::unexpected(
                            VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
                    }
                    if (!selected->initialized || !matchesMetadata(*selected, expected))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                    instruction.range,
                                                    "reference target is uninitialized or has changed type"));
                    }
                    VmValue& destination = frame.registers.get(instruction.result);
                    if ((expected.type != ValueType::Bool && expected.type != ValueType::Char &&
                         !isIntegerType(expected.type) && !isFloatingType(expected.type)) ||
                        !matchesMetadata(destination, expected))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "scalar field path destination has the wrong type"));
                    }
                    destination.scalar = selected->scalar;
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::StoreReference:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "reference write uses an invalid register"));
                    }
                    const VmValue& reference = frame.registers.get(instruction.first);
                    const VmValue& source = frame.registers.get(instruction.second);
                    PackedReferenceCell packed;
                    auto target = resolveReference(reference, true, &packed);
                    if (!target)
                    {
                        return std::unexpected(target.error());
                    }
                    if (reference.referenceType != instruction.referenceType || !source.initialized ||
                        !matchesMetadata(source, program.referenceTypes[reference.referenceType].target))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "reference write source has the wrong type"));
                    }
                    if (packed.storage)
                    {
                        packed.storage->writeMatrix(packed.index, source);
                    }
                    else
                    {
                        **target = source;
                    }
                    break;
                }
                case BytecodeOpcode::ReferenceStructField:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.result) ||
                        instruction.structType >= program.structTypes.size() ||
                        instruction.referenceType >= program.referenceTypes.size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "struct field reference uses invalid metadata"));
                    }
                    const VmValue& source = frame.registers.get(instruction.first);
                    auto parent = resolveReference(source, false);
                    if (!parent)
                    {
                        return std::unexpected(parent.error());
                    }
                    const auto& structure = program.structTypes[instruction.structType];
                    const auto& target = program.referenceTypes[instruction.referenceType];
                    if ((*parent)->type != ValueType::Struct || (*parent)->structType != instruction.structType ||
                        instruction.fieldIndex >= structure.fields.size() ||
                        target.target != structure.fields[instruction.fieldIndex] ||
                        (program.referenceTypes[source.referenceType].readOnly && !target.readOnly))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "struct field reference does not match its target"));
                    }
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (destination.type != ValueType::Reference ||
                        destination.referenceType != instruction.referenceType)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "struct field reference destination has the wrong type"));
                    }
                    destination.referenceGlobal = source.referenceGlobal;
                    destination.scalar.setReferenceOwner(source.scalar.referenceOwner());
                    destination.referenceFrame = source.referenceFrame;
                    destination.referenceStorage = source.referenceStorage;
                    detail::extendVmReferencePath(destination, source, instruction.fieldIndex);
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::ReferenceArrayElement:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second) ||
                        !frame.registers.contains(instruction.result) ||
                        instruction.referenceType >= program.referenceTypes.size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "array element reference uses invalid metadata"));
                    }
                    const VmValue& collectionReference = frame.registers.get(instruction.first);
                    const VmValue& index = frame.registers.get(instruction.second);
                    auto collection = resolveReference(collectionReference, false);
                    if (!collection)
                    {
                        return std::unexpected(collection.error());
                    }
                    if (index.enumType != kInvalidIrEnumId)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "array reference index must be a raw integer"));
                    }
                    std::uint64_t position = 0;
                    if (isSignedIntegerType(index.type))
                    {
                        if (!index.initialized || index.scalar.signedInteger() < 0)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::ArrayBounds,
                                                        instruction.range,
                                                        "array reference index is outside the array"));
                        }
                        position = static_cast<std::uint64_t>(index.scalar.signedInteger());
                    }
                    else if (isUnsignedIntegerType(index.type) && index.initialized)
                    {
                        position = index.scalar.unsignedInteger();
                    }
                    else
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "array reference index must be an initialized integer"));
                    }
                    const ResourceVector<VmValue>* collectionValues = aggregateValues(**collection);
                    if ((*collection)->arrayType >= program.arrayTypes.size() || collectionValues == nullptr ||
                        position >= collectionValues->size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::ArrayBounds,
                                                    instruction.range,
                                                    "array reference index is outside the array"));
                    }
                    const BytecodeReferenceType& resultType = program.referenceTypes[instruction.referenceType];
                    const BytecodeArrayType& arrayType = program.arrayTypes[(*collection)->arrayType];
                    const BytecodeReferenceType& collectionType =
                        program.referenceTypes[collectionReference.referenceType];
                    if (resultType.target.type != arrayType.element.type ||
                        resultType.target.enumType != arrayType.element.enumType ||
                        resultType.target.structType != arrayType.element.structType ||
                        resultType.target.arrayType != arrayType.element.arrayType ||
                        resultType.target.containerType != arrayType.element.containerType ||
                        resultType.target.referenceType != arrayType.element.referenceType ||
                        (collectionType.readOnly && !resultType.readOnly))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "array element reference type does not match the array element"));
                    }
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (destination.type != ValueType::Reference ||
                        destination.referenceType != instruction.referenceType)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "array element reference destination has the wrong type"));
                    }
                    destination.referenceGlobal = collectionReference.referenceGlobal;
                    destination.scalar.setReferenceOwner(collectionReference.scalar.referenceOwner());
                    destination.referenceFrame = collectionReference.referenceFrame;
                    destination.referenceStorage = collectionReference.referenceStorage;
                    detail::extendVmReferencePath(destination, collectionReference, static_cast<std::size_t>(position));
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::AddFloat:
                case BytecodeOpcode::SubtractFloat:
                case BytecodeOpcode::MultiplyFloat:
                case BytecodeOpcode::DivideFloat:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second) ||
                        !frame.registers.contains(instruction.result))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "floating operation uses an invalid register"));
                    }
                    const VmValue& left = frame.registers.get(instruction.first);
                    const VmValue& right = frame.registers.get(instruction.second);
                    VmValue& destination = frame.registers.get(instruction.result);
                    if (!left.initialized || !right.initialized || !isFloatingType(left.type) ||
                        left.type != right.type || left.type != destination.type)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "floating operation uses uninitialized or mismatched registers"));
                    }
                    const auto calculate = [&](auto lhs, auto rhs, auto& result)
                    {
                        switch (instruction.opcode)
                        {
                        case BytecodeOpcode::AddFloat:
                            runtime::calculateFloating<runtime::FloatingOperation::Add>(lhs, rhs, result);
                            break;
                        case BytecodeOpcode::SubtractFloat:
                            runtime::calculateFloating<runtime::FloatingOperation::Subtract>(lhs, rhs, result);
                            break;
                        case BytecodeOpcode::MultiplyFloat:
                            runtime::calculateFloating<runtime::FloatingOperation::Multiply>(lhs, rhs, result);
                            break;
                        case BytecodeOpcode::DivideFloat:
                            runtime::calculateFloating<runtime::FloatingOperation::Divide>(lhs, rhs, result);
                            break;
                        default:
                            result = lhs;
                            break;
                        }
                    };
                    double value = 0.0;
                    if (left.type == ValueType::F32)
                    {
                        // Store at the declared width before widening the scalar carrier.
                        volatile float rounded = 0.0F;
                        calculate(static_cast<float>(left.scalar.floating()),
                                  static_cast<float>(right.scalar.floating()),
                                  rounded);
                        value = static_cast<double>(rounded);
                    }
                    else
                    {
                        // A typed output also avoids an extended floating return ABI,
                        // which can round twice when a binary64 quotient is subnormal.
                        calculate(left.scalar.floating(), right.scalar.floating(), value);
                    }
                    destination.scalar.setFloating(value);
                    destination.initialized = true;
                    break;
                }
                case BytecodeOpcode::NegateFloat:
                {
                    if (!frame.registers.contains(instruction.first))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "floating negation uses an invalid register"));
                    }
                    auto operand = read(instruction.first, frame.registers.get(instruction.first).type);
                    if (!operand || !isFloatingType((*operand)->type))
                    {
                        if (!operand)
                        {
                            return std::unexpected(operand.error());
                        }
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "floating negation requires a floating register"));
                    }
                    auto destination = write(instruction.result, (*operand)->type);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    (*destination)->scalar.setFloating(-(*operand)->scalar.floating());
                    break;
                }
                case BytecodeOpcode::FloatFloor:
                case BytecodeOpcode::FloatCeil:
                case BytecodeOpcode::FloatTruncate:
                case BytecodeOpcode::FloatRoundTiesToEven:
                case BytecodeOpcode::FloatRoundTiesAwayFromZero:
                {
                    if (!frame.registers.contains(instruction.first))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "floating rounding operation uses an invalid register"));
                    }
                    auto operand = read(instruction.first, frame.registers.get(instruction.first).type);
                    if (!operand || !isFloatingType((*operand)->type))
                    {
                        if (!operand)
                        {
                            return std::unexpected(operand.error());
                        }
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "floating rounding operation requires a floating register"));
                    }
                    auto destination = write(instruction.result, (*operand)->type);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    const double value = (*operand)->scalar.floating();
                    switch (instruction.opcode)
                    {
                    case BytecodeOpcode::FloatFloor:
                        (*destination)->scalar.setFloating(std::floor(value));
                        break;
                    case BytecodeOpcode::FloatCeil:
                        (*destination)->scalar.setFloating(std::ceil(value));
                        break;
                    case BytecodeOpcode::FloatTruncate:
                        (*destination)->scalar.setFloating(std::trunc(value));
                        break;
                    case BytecodeOpcode::FloatRoundTiesToEven:
                        (*destination)->scalar.setFloating(runtime::roundTiesToEven(value));
                        break;
                    case BytecodeOpcode::FloatRoundTiesAwayFromZero:
                        (*destination)->scalar.setFloating(std::round(value));
                        break;
                    default:
                        break;
                    }
                    if ((*operand)->type == ValueType::F32)
                    {
                        (*destination)
                            ->scalar.setFloating(
                                static_cast<double>(static_cast<float>((*destination)->scalar.floating())));
                    }
                    break;
                }
                case BytecodeOpcode::EqualFloat:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "floating equality uses an invalid register"));
                    }
                    auto left = read(instruction.first, frame.registers.get(instruction.first).type);
                    if (!left || !isFloatingType((*left)->type))
                    {
                        if (!left)
                        {
                            return std::unexpected(left.error());
                        }
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "floating equality requires floating registers"));
                    }
                    auto right = read(instruction.second, (*left)->type);
                    if (!right)
                    {
                        return std::unexpected(right.error());
                    }
                    auto destination = write(instruction.result, ValueType::Bool);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    (*destination)->scalar.setBoolean((*left)->scalar.floating() == (*right)->scalar.floating());
                    break;
                }
                case BytecodeOpcode::FloatIsNaN:
                case BytecodeOpcode::FloatIsFinite:
                case BytecodeOpcode::FloatIsInfinity:
                {
                    if (!frame.registers.contains(instruction.first))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "floating classification uses an invalid register"));
                    }
                    auto operand = read(instruction.first, frame.registers.get(instruction.first).type);
                    if (!operand || !isFloatingType((*operand)->type))
                    {
                        if (!operand)
                        {
                            return std::unexpected(operand.error());
                        }
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "floating classification requires a floating register"));
                    }
                    auto destination = write(instruction.result, ValueType::Bool);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    if (instruction.opcode == BytecodeOpcode::FloatIsNaN)
                    {
                        (*destination)->scalar.setBoolean(std::isnan((*operand)->scalar.floating()));
                    }
                    else if (instruction.opcode == BytecodeOpcode::FloatIsFinite)
                    {
                        (*destination)->scalar.setBoolean(std::isfinite((*operand)->scalar.floating()));
                    }
                    else
                    {
                        (*destination)->scalar.setBoolean(std::isinf((*operand)->scalar.floating()));
                    }
                    break;
                }
                case BytecodeOpcode::FloatTryFromIntegerExact:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second) ||
                        instruction.referenceType >= program.referenceTypes.size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "exact integer-to-floating conversion uses invalid metadata"));
                    }
                    const VmValue& input = frame.registers.get(instruction.first);
                    const VmValue& outputReference = frame.registers.get(instruction.second);
                    const BytecodeReferenceType& referenceType = program.referenceTypes[instruction.referenceType];
                    if (!input.initialized || !isIntegerType(input.type) || input.enumType != kInvalidIrEnumId ||
                        outputReference.type != ValueType::Reference ||
                        outputReference.referenceType != instruction.referenceType || referenceType.readOnly ||
                        !isFloatingType(referenceType.target.type))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "exact integer-to-floating conversion has mismatched operands"));
                    }
                    auto result = write(instruction.result, ValueType::Bool);
                    if (!result)
                    {
                        return std::unexpected(result.error());
                    }
                    double converted = 0.0;
                    (*result)->scalar.setBoolean(
                        convertIntegerToFloatExact(input, referenceType.target.type, converted));
                    if ((*result)->scalar.boolean())
                    {
                        auto output = resolveReference(outputReference, true);
                        if (!output)
                        {
                            return std::unexpected(output.error());
                        }
                        (*output)->scalar.setFloating(converted);
                    }
                    break;
                }
                case BytecodeOpcode::StringFormat:
                {
                    const auto text = read(instruction.first, ValueType::String);
                    const auto bindings = read(instruction.second, ValueType::Container);
                    if (!text)
                    {
                        return std::unexpected(text.error());
                    }
                    if (!bindings)
                    {
                        return std::unexpected(bindings.error());
                    }
                    const auto* map = mapValues(**bindings);
                    if (!(*text)->stringValue() || map == nullptr || !mapStorageInvariant(*map))
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode, instruction.range, "invalid string.format storage"));
                    }
                    auto formatted = runtime::formatString(
                        *(*text)->stringValue(),
                        map->size(),
                        [&](std::string_view name) -> std::optional<runtime::FormatBinding>
                        {
                            const auto found = map->flatStringIndex(name);
                            if (!found)
                            {
                                return {};
                            }
                            const auto& value = map->flatMapped()[*found];
                            if (!value.stringValue())
                            {
                                throw std::logic_error("invalid string.format binding storage");
                            }
                            return runtime::FormatBinding{*found, *value.stringValue()};
                        },
                        std::pmr::polymorphic_allocator<char>(memoryResource));
                    if (!formatted)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::FormatError,
                                                    instruction.range,
                                                    "invalid format template or missing/extra binding"));
                    }
                    auto storage = makeString(memoryResource, std::move(*formatted));
                    const auto result = write(instruction.result, ValueType::String);
                    if (!result)
                    {
                        return std::unexpected(result.error());
                    }
                    (*result)->stringValue() = std::move(storage);
                    break;
                }
                case BytecodeOpcode::StringToUpper:
                case BytecodeOpcode::StringToLower:
                case BytecodeOpcode::UnicodeNormalizeNfc:
                case BytecodeOpcode::UnicodeNormalizeNfd:
                case BytecodeOpcode::UnicodeIsNormalizedNfc:
                case BytecodeOpcode::UnicodeIsNormalizedNfd:
                {
                    const auto source = read(instruction.first, ValueType::String);
                    if (!source)
                    {
                        return std::unexpected(source.error());
                    }
                    if (!(*source)->stringValue())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "Unicode operation uses missing string storage"));
                    }
                    const auto operation =
                        instruction.opcode == BytecodeOpcode::StringToUpper   ? unicode::component::Operation::Upper
                        : instruction.opcode == BytecodeOpcode::StringToLower ? unicode::component::Operation::Lower
                        : instruction.opcode == BytecodeOpcode::UnicodeNormalizeNfc
                            ? unicode::component::Operation::NormalizeNfc
                        : instruction.opcode == BytecodeOpcode::UnicodeNormalizeNfd
                            ? unicode::component::Operation::NormalizeNfd
                        : instruction.opcode == BytecodeOpcode::UnicodeIsNormalizedNfc
                            ? unicode::component::Operation::IsNormalizedNfc
                            : unicode::component::Operation::IsNormalizedNfd;
                    auto mapped = invokeUnicode(state, operation, *(*source)->stringValue(), instruction.range);
                    if (!mapped)
                    {
                        return std::unexpected(mapped.error());
                    }
                    if (instruction.opcode == BytecodeOpcode::UnicodeIsNormalizedNfc ||
                        instruction.opcode == BytecodeOpcode::UnicodeIsNormalizedNfd)
                    {
                        const auto result = write(instruction.result, ValueType::Bool);
                        if (!result)
                        {
                            return std::unexpected(result.error());
                        }
                        (*result)->scalar.setBoolean(mapped->scalar != 0);
                        break;
                    }
                    auto storage = makeString(memoryResource, std::move(mapped->text));
                    const auto result = write(instruction.result, ValueType::String);
                    if (!result)
                    {
                        return std::unexpected(result.error());
                    }
                    (*result)->stringValue() = std::move(storage);
                    break;
                }
                case BytecodeOpcode::StringReplace:
                case BytecodeOpcode::StringReplaceFirst:
                {
                    const auto source = read(instruction.first, ValueType::String);
                    const auto pattern = read(instruction.second, ValueType::String);
                    const auto replacement = read(instruction.third, ValueType::String);
                    if (!source)
                    {
                        return std::unexpected(source.error());
                    }
                    if (!pattern)
                    {
                        return std::unexpected(pattern.error());
                    }
                    if (!replacement)
                    {
                        return std::unexpected(replacement.error());
                    }
                    if (!(*source)->stringValue() || !(*pattern)->stringValue() || !(*replacement)->stringValue())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "replacement uses missing string storage"));
                    }
                    const auto& input = (*source)->stringValue();
                    auto replaced = runtime::replaceIfChanged(*input,
                                                              *(*pattern)->stringValue(),
                                                              *(*replacement)->stringValue(),
                                                              instruction.opcode == BytecodeOpcode::StringReplaceFirst,
                                                              std::pmr::polymorphic_allocator<char>(memoryResource),
                                                              memoryResource);
                    if (!replaced)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidArgument,
                                                    instruction.range,
                                                    "string replacement pattern must not be empty"));
                    }
                    auto storage = *replaced ? makeString(memoryResource, std::move(**replaced))
                                   : input->get_allocator().resource() == memoryResource
                                       ? input
                                       : makeString(memoryResource, *input);
                    const auto result = write(instruction.result, ValueType::String);
                    if (!result)
                    {
                        return std::unexpected(result.error());
                    }
                    (*result)->stringValue() = std::move(storage);
                    break;
                }
                case BytecodeOpcode::ScalarToString:
                {
                    const ValueType type = program.registerTypes[instruction.first];
                    auto source = read(instruction.first, type);
                    if (!source)
                    {
                        return std::unexpected(source.error());
                    }
                    using runtime::ScalarTextKind;
                    const auto kind = type == ValueType::Bool       ? ScalarTextKind::Boolean
                                      : isSignedIntegerType(type)   ? ScalarTextKind::Signed
                                      : isUnsignedIntegerType(type) ? ScalarTextKind::Unsigned
                                      : type == ValueType::F32      ? ScalarTextKind::F32
                                      : type == ValueType::F64      ? ScalarTextKind::F64
                                                                    : ScalarTextKind::Character;
                    const auto bits = type == ValueType::F32 ? std::uint64_t{std::bit_cast<std::uint32_t>(
                                                                   static_cast<float>((*source)->scalar.floating()))}
                                                             : (*source)->scalar.unsignedInteger();
                    const auto text = runtime::scalarText(bits, kind);
                    if (!text)
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "invalid scalar string conversion"));
                    }
                    auto storage = makeString(memoryResource, text->view());
                    auto destination = write(instruction.result, ValueType::String);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    (*destination)->stringValue() = std::move(storage);
                    break;
                }
                case BytecodeOpcode::LibraryCall:
                {
                    try
                    {
                        if (runtime::extendedLibraryArguments(
                                runtime::librarySignature(instruction.fieldIndex)->arguments))
                        {
                            const auto status = detail::executeExtendedLibrary(
                                program,
                                instruction,
                                memoryResource,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                },
                                [&](std::uint64_t amount)
                                {
                                    if (context != nullptr && context->cancellationPoint())
                                    {
                                        throw runtime::CooperativeCancellation{};
                                    }
                                    if (!workBudget.consumeShared(amount))
                                    {
                                        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                                        "library operation work budget exhausted"};
                                    }
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::IntegerConversion)
                        {
                            const auto status = detail::executeIntegerConversion(
                                program,
                                instruction,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::C99Numeric)
                        {
                            const auto status = detail::executeC99Numeric(
                                program,
                                instruction,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::FileStream)
                        {
                            const auto status = detail::executeFileStream(
                                program,
                                instruction,
                                memoryResource,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                },
                                [&](std::uint64_t amount)
                                {
                                    if (context != nullptr && context->cancellationPoint())
                                    {
                                        throw runtime::CooperativeCancellation{};
                                    }
                                    if (!workBudget.consumeShared(amount))
                                    {
                                        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                                        "library operation work budget exhausted"};
                                    }
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::TextUtility)
                        {
                            const auto status = detail::executeTextUtility(
                                program,
                                instruction,
                                memoryResource,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                },
                                [&](std::uint64_t amount)
                                {
                                    if (context != nullptr && context->cancellationPoint())
                                    {
                                        throw runtime::CooperativeCancellation{};
                                    }
                                    if (!workBudget.consumeShared(amount))
                                    {
                                        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                                        "library operation work budget exhausted"};
                                    }
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::TextSet)
                        {
                            const auto status = detail::executeTextSet(
                                program,
                                instruction,
                                memoryResource,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                },
                                [&](std::uint64_t amount)
                                {
                                    if (context != nullptr && context->cancellationPoint())
                                    {
                                        throw runtime::CooperativeCancellation{};
                                    }
                                    if (!workBudget.consumeShared(amount))
                                    {
                                        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                                        "library operation work budget exhausted"};
                                    }
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::ArrayTransfer)
                        {
                            const auto status = detail::executeArrayTransfer(
                                program,
                                instruction,
                                memoryResource,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                },
                                [&](std::uint64_t amount)
                                {
                                    if (context != nullptr && context->cancellationPoint())
                                    {
                                        throw runtime::CooperativeCancellation{};
                                    }
                                    if (!workBudget.consumeShared(amount))
                                    {
                                        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                                        "library operation work budget exhausted"};
                                    }
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::TimeUtility)
                        {
                            const auto status = detail::executeTimeUtility(
                                program,
                                instruction,
                                memoryResource,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                },
                                [&](std::uint64_t amount)
                                {
                                    if (context != nullptr && context->cancellationPoint())
                                    {
                                        throw runtime::CooperativeCancellation{};
                                    }
                                    if (!workBudget.consumeShared(amount))
                                    {
                                        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                                        "library operation work budget exhausted"};
                                    }
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::NumericText)
                        {
                            const auto status = detail::executeNumericText(
                                program,
                                instruction,
                                memoryResource,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                },
                                [&](std::uint64_t amount)
                                {
                                    if (context != nullptr && context->cancellationPoint())
                                    {
                                        throw runtime::CooperativeCancellation{};
                                    }
                                    if (!workBudget.consumeShared(amount))
                                    {
                                        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                                        "library operation work budget exhausted"};
                                    }
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::Binary)
                        {
                            const auto status = detail::executeBinary(
                                program,
                                instruction,
                                memoryResource,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                },
                                [&](std::uint64_t amount)
                                {
                                    if (context != nullptr && context->cancellationPoint())
                                    {
                                        throw runtime::CooperativeCancellation{};
                                    }
                                    if (!workBudget.consumeShared(amount))
                                    {
                                        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                                        "library operation work budget exhausted"};
                                    }
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::Character)
                        {
                            const auto status = detail::executeCharacter(
                                program,
                                instruction,
                                read,
                                write,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::ClosedText)
                        {
                            const auto status = detail::executeClosedText(
                                program,
                                instruction,
                                memoryResource,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                },
                                [&](std::uint64_t amount)
                                {
                                    if (context != nullptr && context->cancellationPoint())
                                    {
                                        throw runtime::CooperativeCancellation{};
                                    }
                                    if (!workBudget.consumeShared(amount))
                                    {
                                        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                                        "library operation work budget exhausted"};
                                    }
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::ClosedNumeric)
                        {
                            const auto status = detail::executeClosedNumeric(
                                program,
                                instruction,
                                memoryResource,
                                monotonicClock,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                },
                                [&](std::uint64_t amount)
                                {
                                    if (context != nullptr && context->cancellationPoint())
                                    {
                                        throw runtime::CooperativeCancellation{};
                                    }
                                    if (!workBudget.consumeShared(amount))
                                    {
                                        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                                        "library operation work budget exhausted"};
                                    }
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::Complex)
                        {
                            const auto status = detail::executeComplex(
                                program,
                                instruction,
                                memoryResource,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        struct MathState
                        {
                            std::pmr::memory_resource* memory;
                            runtime::ExecutionWorkBudget* work;
                            concurrency::JobContext* job;
                        } mathState{memoryResource, &workBudget, context};
                        const runtime::MathEvaluationContext mathEvaluation{
                            &mathState,
                            [](void* address)
                            {
                                return static_cast<MathState*>(address)->memory;
                            },
                            [](void* address, std::uint64_t amount)
                            {
                                auto& state = *static_cast<MathState*>(address);
                                if (state.job != nullptr && state.job->cancellationPoint())
                                {
                                    throw runtime::CooperativeCancellation{};
                                }
                                if (!state.work->consumeShared(amount))
                                {
                                    throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                                    "math operation work budget exhausted"};
                                }
                            }};
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::TryMath)
                        {
                            const auto value = detail::executeTryMath(
                                program,
                                instruction,
                                read,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                },
                                mathEvaluation);
                            if (!value)
                            {
                                return std::unexpected(value.error());
                            }
                            const auto destination = write(instruction.result, ValueType::Bool);
                            if (!destination)
                            {
                                return std::unexpected(destination.error());
                            }
                            (*destination)->scalar.setBoolean(*value);
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::Array)
                        {
                            const auto status = detail::executeArrayAlgorithm(
                                program,
                                instruction,
                                memoryResource,
                                read,
                                write,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                },
                                [&](std::uint64_t amount)
                                {
                                    if (context != nullptr && context->cancellationPoint())
                                    {
                                        throw runtime::CooperativeCancellation{};
                                    }
                                    if (!workBudget.consumeShared(amount))
                                    {
                                        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                                        "array operation work budget exhausted"};
                                    }
                                });
                            if (!status)
                            {
                                return std::unexpected(status.error());
                            }
                            break;
                        }
                        if (runtime::librarySignature(instruction.fieldIndex)->arguments ==
                            runtime::LibraryArguments::System)
                        {
                            const auto value = detail::executeSystemLibrary(
                                program,
                                instruction,
                                memoryResource,
                                read,
                                resolveReference,
                                [](RuntimeTrapKind kind, SourceRange range, std::string_view message)
                                {
                                    return trap(kind, range, std::string(message));
                                },
                                [&](std::uint64_t amount)
                                {
                                    if (context != nullptr && context->cancellationPoint())
                                    {
                                        throw runtime::CooperativeCancellation{};
                                    }
                                    if (!workBudget.consumeShared(amount))
                                    {
                                        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                                                        "library operation work budget exhausted"};
                                    }
                                });
                            if (!value)
                            {
                                return std::unexpected(value.error());
                            }
                            const auto destination = write(instruction.result, ValueType::Bool);
                            if (!destination)
                            {
                                return std::unexpected(destination.error());
                            }
                            (*destination)->scalar.setBoolean(*value);
                            break;
                        }
                        std::array<std::uint64_t, 3> operands{};
                        const ValueType type = program.registerTypes[program.callArguments[instruction.argumentOffset]];
                        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                        {
                            const auto argument = program.callArguments[instruction.argumentOffset + index];
                            const auto source = read(argument, program.registerTypes[argument]);
                            if (!source)
                            {
                                return std::unexpected(source.error());
                            }
                            operands[index] = (*source)->scalar.unsignedInteger();
                        }
                        const auto value =
                            evaluateScalarLibrary(static_cast<runtime::LibraryOperation>(instruction.fieldIndex),
                                                  type,
                                                  operands,
                                                  false,
                                                  mathEvaluation);
                        if (!value)
                        {
                            return std::unexpected(trap(value.error() == runtime::MathError::IntegerOverflow
                                                            ? RuntimeTrapKind::IntegerOverflow
                                                            : RuntimeTrapKind::InvalidArgument,
                                                        instruction.range,
                                                        "library argument is outside the operation's domain or range"));
                        }
                        const auto destination = write(instruction.result, program.registerTypes[instruction.result]);
                        if (!destination)
                        {
                            return std::unexpected(destination.error());
                        }
                        (*destination)->scalar.setUnsignedInteger(*value);
                        break;
                    }
                    catch (const runtime::CooperativeCancellation&)
                    {
                        execution.step = detail::VmStep::Wait;
                        captureTrapStack = false;
                        VmValue cancelled;
                        return cancelled;
                    }
                    catch (const runtime::OperationFailure& failure)
                    {
                        return std::unexpected(VmInvocationError{.kind = vmOperationFailureKind(failure.kind),
                                                                 .range = instruction.range});
                    }
                    catch (const std::bad_alloc&)
                    {
                        return std::unexpected(
                            VmInvocationError{.kind = VmInvocationErrorKind::OutOfMemory, .range = instruction.range});
                    }
                    catch (const std::length_error&)
                    {
                        return std::unexpected(VmInvocationError{.kind = VmInvocationErrorKind::ResourceLimitExceeded,
                                                                 .range = instruction.range});
                    }
                }
                case BytecodeOpcode::FloatApproxEqual:
                {
                    std::array<double, 4> operands;
                    const ValueType type = program.registerTypes[program.callArguments[instruction.argumentOffset]];
                    for (std::uint32_t index = 0; index < 4; ++index)
                    {
                        const auto source = read(program.callArguments[instruction.argumentOffset + index], type);
                        if (!source)
                        {
                            return std::unexpected(source.error());
                        }
                        operands[index] = (*source)->scalar.floating();
                    }
                    const auto compared =
                        type == ValueType::F32
                            ? runtime::approximateEquality(static_cast<float>(operands[0]),
                                                           static_cast<float>(operands[1]),
                                                           static_cast<float>(operands[2]),
                                                           static_cast<float>(operands[3]))
                            : runtime::approximateEquality(operands[0], operands[1], operands[2], operands[3]);
                    if (compared < 0)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidArgument,
                                                    instruction.range,
                                                    "approxEqual tolerance must be finite and nonnegative"));
                    }
                    auto destination = write(instruction.result, ValueType::Bool);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    (*destination)->scalar.setBoolean(compared != 0);
                    break;
                }
                case BytecodeOpcode::ConcatStrings:
                {
                    std::array<const std::pmr::string*, 64> parts;
                    const bool cacheParts = instruction.argumentCount <= parts.size();
                    std::size_t length = 0;
                    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                    {
                        auto source =
                            read(program.callArguments[instruction.argumentOffset + index], ValueType::String);
                        if (!source)
                        {
                            return std::unexpected(source.error());
                        }
                        const auto* part = (*source)->stringValue().get();
                        if (!part)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "string concatenation uses missing string storage"));
                        }
                        if (part->size() > std::numeric_limits<std::size_t>::max() - length)
                        {
                            throw std::length_error("concatenated string exceeds storage limit");
                        }
                        if (cacheParts)
                        {
                            parts[index] = part;
                        }
                        length += part->size();
                    }
                    // Hold the input registers until the complete result is ready, including an aliased destination.
                    auto storage = std::allocate_shared<std::pmr::string>(
                        std::pmr::polymorphic_allocator<std::pmr::string>(memoryResource));
                    storage->resize_and_overwrite(
                        length,
                        [&](char* output, std::size_t) noexcept
                        {
                            for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                            {
                                const auto& part =
                                    cacheParts ? *parts[index]
                                               : *frame.registers
                                                      .get(program.callArguments[instruction.argumentOffset + index])
                                                      .stringValue();
                                std::char_traits<char>::copy(output, part.data(), part.size());
                                output += part.size();
                            }
                            return length;
                        });
                    auto destination = write(instruction.result, ValueType::String);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    (*destination)->stringValue() = std::move(storage);
                    break;
                }
                case BytecodeOpcode::ConcatString:
                {
                    auto left = read(instruction.first, ValueType::String);
                    if (!left)
                    {
                        return std::unexpected(left.error());
                    }
                    auto right = read(instruction.second, ValueType::String);
                    if (!right)
                    {
                        return std::unexpected(right.error());
                    }
                    auto destination = write(instruction.result, ValueType::String);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    const auto& prefix = (*left)->stringValue();
                    const auto& suffix = (*right)->stringValue();
                    if (!prefix || !suffix)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "string concatenation uses missing string storage"));
                    }
                    if (prefix->empty() || suffix->empty())
                    {
                        // Either immutable operand already represents the complete result.
                        (*destination)->stringValue() = prefix->empty() ? suffix : prefix;
                        break;
                    }
                    const auto next = frame.instructionPointer + 1;
                    const bool replacesPrefix = instruction.result == instruction.first ||
                                                (next < function.instructions.size() &&
                                                 function.instructions[next].opcode == BytecodeOpcode::Move &&
                                                 function.instructions[next].first == instruction.result &&
                                                 function.instructions[next].result == instruction.first);
                    if (!hasPoisonSources && prefix.use_count() == 1)
                    {
                        // A dying prefix can also supply the result. A preceding release of the suffix is
                        // transparent only when another owner keeps it alive through that instruction.
                        const auto ends = [&](std::size_t position, IrRegister reg)
                        {
                            return position < function.instructions.size() &&
                                   function.instructions[position].opcode == BytecodeOpcode::EndValueLifetime &&
                                   function.instructions[position].first == reg;
                        };
                        if (replacesPrefix || ends(next, instruction.first) ||
                            (ends(next, instruction.second) && suffix.use_count() > 1 &&
                             ends(next + 1, instruction.first)))
                        {
                            if (auto writable = lastAppend.lock(); writable && writable.get() == prefix.get())
                            {
                                writable->append(*suffix);
                                (*destination)->stringValue() = std::move(writable);
                                break;
                            }
                        }
                    }
                    if (replacesPrefix && !hasPoisonSources)
                    {
                        auto writable = std::allocate_shared<std::pmr::string>(
                            std::pmr::polymorphic_allocator<std::pmr::string>(memoryResource), *prefix);
                        writable->append(*suffix);
                        lastAppend = writable;
                        (*destination)->stringValue() = std::move(writable);
                    }
                    else
                    {
                        std::pmr::string joined(*prefix, memoryResource);
                        joined.append(*suffix);
                        (*destination)->stringValue() = makeString(memoryResource, std::move(joined));
                    }
                    break;
                }
                case BytecodeOpcode::StringContains:
                case BytecodeOpcode::StringStartsWith:
                case BytecodeOpcode::StringEndsWith:
                {
                    auto source = read(instruction.first, ValueType::String);
                    if (!source)
                    {
                        return std::unexpected(source.error());
                    }
                    auto pattern = read(instruction.second, ValueType::String);
                    if (!pattern)
                    {
                        return std::unexpected(pattern.error());
                    }
                    auto destination = write(instruction.result, ValueType::Bool);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    if (!(*source)->stringValue() || !(*pattern)->stringValue())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "string query uses missing string storage"));
                    }
                    if (instruction.opcode == BytecodeOpcode::StringContains)
                    {
                        (*destination)
                            ->scalar.setBoolean(runtime::containsExact(
                                *(*source)->stringValue(), *(*pattern)->stringValue(), memoryResource));
                    }
                    else if (instruction.opcode == BytecodeOpcode::StringStartsWith)
                    {
                        (*destination)
                            ->scalar.setBoolean((*source)->stringValue()->starts_with(*(*pattern)->stringValue()));
                    }
                    else
                    {
                        (*destination)
                            ->scalar.setBoolean((*source)->stringValue()->ends_with(*(*pattern)->stringValue()));
                    }
                    break;
                }
                case BytecodeOpcode::StringTrim:
                case BytecodeOpcode::StringTrimStart:
                case BytecodeOpcode::StringTrimEnd:
                {
                    auto source = read(instruction.first, ValueType::String);
                    if (!source)
                    {
                        return std::unexpected(source.error());
                    }
                    auto destination = write(instruction.result, ValueType::String);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    if (!(*source)->stringValue())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "string trim uses missing string storage"));
                    }
                    const std::string_view text = *(*source)->stringValue();
                    std::size_t firstNonWhitespace = text.size();
                    std::size_t lastNonWhitespaceEnd = 0;
                    std::size_t offset = 0;
                    while (offset < text.size())
                    {
                        const auto decoded = unicode::decodeUtf8(text, offset);
                        if (!decoded)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "string storage contains invalid UTF-8"));
                        }
                        if (!unicode::isWhiteSpace(decoded->scalar))
                        {
                            if (firstNonWhitespace == text.size())
                            {
                                firstNonWhitespace = offset;
                            }
                            lastNonWhitespaceEnd = offset + decoded->width;
                        }
                        offset += decoded->width;
                    }
                    std::size_t begin = 0;
                    std::size_t end = text.size();
                    if (instruction.opcode != BytecodeOpcode::StringTrimEnd)
                    {
                        begin = firstNonWhitespace;
                    }
                    if (instruction.opcode != BytecodeOpcode::StringTrimStart)
                    {
                        end = lastNonWhitespaceEnd;
                    }
                    if (firstNonWhitespace == text.size())
                    {
                        begin = 0;
                        end = 0;
                    }
                    (*destination)->stringValue() = makeString(memoryResource, text.substr(begin, end - begin));
                    break;
                }
                case BytecodeOpcode::MakeStringBytesView:
                case BytecodeOpcode::MakeStringCodepointsView:
                case BytecodeOpcode::MakeStringGraphemesView:
                {
                    auto source = read(instruction.first, ValueType::String);
                    if (!source)
                    {
                        return std::unexpected(source.error());
                    }
                    const ValueType viewType = instruction.opcode == BytecodeOpcode::MakeStringBytesView
                                                   ? ValueType::StringBytesView
                                               : instruction.opcode == BytecodeOpcode::MakeStringGraphemesView
                                                   ? ValueType::StringGraphemesView
                                                   : ValueType::StringCodepointsView;
                    auto destination = write(instruction.result, viewType);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    if (!(*source)->stringValue())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "string view source has missing string storage"));
                    }
                    (*destination)->stringValue() = (*source)->stringValue();
                    break;
                }
                case BytecodeOpcode::StringViewLength:
                {
                    if (!frame.registers.contains(instruction.first))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "string view length source is invalid"));
                    }
                    const VmValue& view = frame.registers.get(instruction.first);
                    if (!view.initialized || !view.stringValue() || (!isStringViewType(view.type)))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "string view length requires an initialized string unit view"));
                    }
                    auto destination = write(instruction.result, ValueType::U64);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    std::uint64_t length = static_cast<std::uint64_t>(view.stringValue()->size());
                    if (view.type == ValueType::StringCodepointsView)
                    {
                        length = 0;
                        std::size_t offset = 0;
                        while (offset < view.stringValue()->size())
                        {
                            const auto decoded = unicode::decodeUtf8(*view.stringValue(), offset);
                            if (!decoded)
                            {
                                return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                            instruction.range,
                                                            "string storage contains invalid UTF-8"));
                            }
                            offset += decoded->width;
                            ++length;
                        }
                    }
                    if (view.type == ValueType::StringGraphemesView)
                    {
                        const auto result = invokeUnicode(state,
                                                          unicode::component::Operation::GraphemeLength,
                                                          *view.stringValue(),
                                                          instruction.range);
                        if (!result)
                        {
                            return std::unexpected(result.error());
                        }
                        length = result->scalar;
                    }
                    (*destination)->scalar.setUnsignedInteger(length);
                    break;
                }
                case BytecodeOpcode::StringSplit:
                {
                    const auto text = read(instruction.first, ValueType::String);
                    if (!text)
                    {
                        return std::unexpected(text.error());
                    }
                    const auto separator = read(instruction.second, ValueType::String);
                    if (!separator)
                    {
                        return std::unexpected(separator.error());
                    }
                    if (!(*text)->stringValue() || !(*separator)->stringValue())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "split requires valid string storage"));
                    }
                    if ((*separator)->stringValue()->empty())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidArgument,
                                                    instruction.range,
                                                    "string split separator must not be empty"));
                    }
                    auto storage = std::allocate_shared<VmArrayStorage>(
                        std::pmr::polymorphic_allocator<VmArrayStorage>(memoryResource), memoryResource);
                    const bool valid = appendSplitString(
                        *storage, (*text)->stringValue(), *(*separator)->stringValue(), memoryResource);
                    if (!valid)
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "validated split separator changed"));
                    }
                    const auto destination = write(instruction.result, ValueType::DynamicArray);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    (*destination)->dynamicArray() = std::move(storage);
                    break;
                }
                case BytecodeOpcode::StringViewFind:
                case BytecodeOpcode::StringViewFindLast:
                {
                    if (!frame.registers.contains(instruction.first))
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode, instruction.range, "invalid search view"));
                    }
                    const auto& view = frame.registers.get(instruction.first);
                    if (!view.initialized || !view.stringValue() || (!isStringViewType(view.type)))
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::InvalidBytecode, instruction.range, "invalid search view"));
                    }
                    const auto pattern = read(instruction.second, ValueType::String);
                    if (!pattern)
                    {
                        return std::unexpected(pattern.error());
                    }
                    const auto reference = read(instruction.third, ValueType::Reference);
                    if (!reference)
                    {
                        return std::unexpected(reference.error());
                    }
                    if (!(*pattern)->stringValue())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "search requires valid pattern storage"));
                    }
                    std::optional<std::uint64_t> found;
                    if (view.type == ValueType::StringGraphemesView)
                    {
                        const auto result = invokeUnicode(state,
                                                          instruction.opcode == BytecodeOpcode::StringViewFindLast
                                                              ? unicode::component::Operation::GraphemeFindLast
                                                              : unicode::component::Operation::GraphemeFindFirst,
                                                          *view.stringValue(),
                                                          instruction.range,
                                                          0,
                                                          0,
                                                          *(*pattern)->stringValue());
                        if (!result)
                        {
                            return std::unexpected(result.error());
                        }
                        if (result->secondary != 0)
                        {
                            found = result->scalar;
                        }
                    }
                    else
                    {
                        found = runtime::findString(*view.stringValue(),
                                                    *(*pattern)->stringValue(),
                                                    view.type == ValueType::StringCodepointsView,
                                                    instruction.opcode == BytecodeOpcode::StringViewFindLast,
                                                    memoryResource);
                    }
                    if (found)
                    {
                        const auto target = resolveReference(**reference, true);
                        if (!target)
                        {
                            return std::unexpected(target.error());
                        }
                        (*target)->scalar.setUnsignedInteger(*found);
                    }
                    const auto destination = write(instruction.result, ValueType::Bool);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    (*destination)->scalar.setBoolean(found.has_value());
                    break;
                }
                case BytecodeOpcode::StringViewSubstring:
                {
                    if (!frame.registers.contains(instruction.first))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "substring has an invalid view register"));
                    }
                    const auto& view = frame.registers.get(instruction.first);
                    if (!view.initialized || !view.stringValue() || (!isStringViewType(view.type)))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "substring requires an initialized string unit view"));
                    }
                    const auto start = read(instruction.second, ValueType::U64);
                    if (!start)
                    {
                        return std::unexpected(start.error());
                    }
                    const auto count = read(instruction.third, ValueType::U64);
                    if (!count)
                    {
                        return std::unexpected(count.error());
                    }
                    std::expected<std::string_view, runtime::StringRangeError> range;
                    if (view.type == ValueType::StringGraphemesView)
                    {
                        const auto selected = invokeUnicode(state,
                                                            unicode::component::Operation::GraphemeRange,
                                                            *view.stringValue(),
                                                            instruction.range,
                                                            (*start)->scalar.unsignedInteger(),
                                                            (*count)->scalar.unsignedInteger());
                        if (!selected)
                        {
                            return std::unexpected(selected.error());
                        }
                        range = std::string_view(*view.stringValue())
                                    .substr(static_cast<std::size_t>(selected->scalar),
                                            static_cast<std::size_t>(selected->secondary));
                    }
                    else
                    {
                        range = runtime::stringRange(*view.stringValue(),
                                                     (*start)->scalar.unsignedInteger(),
                                                     (*count)->scalar.unsignedInteger(),
                                                     view.type == ValueType::StringCodepointsView);
                    }
                    if (!range)
                    {
                        return std::unexpected(trap(range.error() == runtime::StringRangeError::Overflow
                                                        ? RuntimeTrapKind::IntegerOverflow
                                                        : RuntimeTrapKind::StringBounds,
                                                    instruction.range,
                                                    range.error() == runtime::StringRangeError::Overflow
                                                        ? "string substring start + count overflows u64"
                                                        : "string substring range is outside valid scalar boundaries"));
                    }
                    auto result = makeString(memoryResource, *range);
                    const auto destination = write(instruction.result, ValueType::String);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    (*destination)->stringValue() = std::move(result);
                    break;
                }
                case BytecodeOpcode::StringGraphemeNext:
                {
                    const auto view = read(instruction.first, ValueType::StringGraphemesView);
                    const auto cursor = read(instruction.second, ValueType::U64);
                    if (!view)
                    {
                        return std::unexpected(view.error());
                    }
                    if (!cursor)
                    {
                        return std::unexpected(cursor.error());
                    }
                    if (!(*view)->stringValue())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "grapheme cursor uses missing string storage"));
                    }
                    const auto offset = (*cursor)->scalar.unsignedInteger();
                    const std::string_view text = *(*view)->stringValue();
                    if (offset > text.size())
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::StringBounds, instruction.range, "grapheme cursor is out of bounds"));
                    }
                    const auto step = invokeUnicode(
                        state, unicode::component::Operation::NextGraphemeBoundary, text, instruction.range, offset);
                    if (!step)
                    {
                        return std::unexpected(step.error());
                    }
                    auto piece = makeString(
                        memoryResource,
                        text.substr(static_cast<std::size_t>(offset), static_cast<std::size_t>(step->scalar - offset)));
                    const auto next = write(instruction.second, ValueType::U64);
                    const auto output = write(instruction.third, ValueType::String);
                    const auto available = write(instruction.result, ValueType::Bool);
                    if (!next)
                    {
                        return std::unexpected(next.error());
                    }
                    if (!output)
                    {
                        return std::unexpected(output.error());
                    }
                    if (!available)
                    {
                        return std::unexpected(available.error());
                    }
                    (*next)->scalar.setUnsignedInteger(step->scalar);
                    (*output)->stringValue() = std::move(piece);
                    (*available)->scalar.setBoolean(offset != text.size());
                    break;
                }
                case BytecodeOpcode::StringCodepointNext:
                {
                    const auto view = read(instruction.first, ValueType::StringCodepointsView);
                    const auto cursor = read(instruction.second, ValueType::U64);
                    if (!view)
                    {
                        return std::unexpected(view.error());
                    }
                    if (!cursor)
                    {
                        return std::unexpected(cursor.error());
                    }
                    if (!(*view)->stringValue())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "codepoint cursor uses missing string storage"));
                    }
                    const auto step =
                        runtime::advanceCodepoint(*(*view)->stringValue(), (*cursor)->scalar.unsignedInteger());
                    if (step.status < 0)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::StringBounds,
                                                    instruction.range,
                                                    "codepoint cursor is outside a valid scalar boundary"));
                    }
                    const auto next = write(instruction.second, ValueType::U64);
                    const auto scalar = write(instruction.third, ValueType::Char);
                    const auto available = write(instruction.result, ValueType::Bool);
                    if (!next)
                    {
                        return std::unexpected(next.error());
                    }
                    if (!scalar)
                    {
                        return std::unexpected(scalar.error());
                    }
                    if (!available)
                    {
                        return std::unexpected(available.error());
                    }
                    (*next)->scalar.setUnsignedInteger(step.next);
                    (*scalar)->scalar.setCharacter(step.scalar);
                    (*available)->scalar.setBoolean(step.status == 1);
                    break;
                }
                case BytecodeOpcode::StringViewIndex:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "string view indexing uses an invalid register"));
                    }
                    const VmValue& view = frame.registers.get(instruction.first);
                    const VmValue& indexValue = frame.registers.get(instruction.second);
                    if (!view.initialized || !view.stringValue() || (!isStringViewType(view.type)) ||
                        !indexValue.initialized || !isIntegerType(indexValue.type) ||
                        indexValue.enumType != kInvalidIrEnumId)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "string view indexing requires a unit view and integer index"));
                    }
                    std::uint64_t index = 0;
                    if (isSignedIntegerType(indexValue.type))
                    {
                        if (indexValue.scalar.signedInteger() < 0)
                        {
                            return std::unexpected(trap(
                                RuntimeTrapKind::StringBounds, instruction.range, "string view index is negative"));
                        }
                        index = static_cast<std::uint64_t>(indexValue.scalar.signedInteger());
                    }
                    else
                    {
                        index = indexValue.scalar.unsignedInteger();
                    }
                    if (view.type == ValueType::StringBytesView)
                    {
                        if (index >= view.stringValue()->size())
                        {
                            return std::unexpected(trap(RuntimeTrapKind::StringBounds,
                                                        instruction.range,
                                                        "string byte index is outside the valid range"));
                        }
                        auto destination = write(instruction.result, ValueType::U8);
                        if (!destination)
                        {
                            return std::unexpected(destination.error());
                        }
                        (*destination)
                            ->scalar.setUnsignedInteger(
                                static_cast<std::uint8_t>((*view.stringValue())[static_cast<std::size_t>(index)]));
                        break;
                    }

                    if (view.type == ValueType::StringGraphemesView)
                    {
                        // Index failure is bounds, even for UINT64_MAX; substring has
                        // a distinct checked-add contract.
                        if (index >= view.stringValue()->size())
                        {
                            return std::unexpected(trap(
                                RuntimeTrapKind::StringBounds, instruction.range, "grapheme index is out of bounds"));
                        }
                        const auto selected = invokeUnicode(state,
                                                            unicode::component::Operation::GraphemeRange,
                                                            *view.stringValue(),
                                                            instruction.range,
                                                            index,
                                                            1);
                        if (!selected)
                        {
                            return std::unexpected(selected.error());
                        }
                        auto piece = makeString(memoryResource,
                                                std::string_view(*view.stringValue())
                                                    .substr(static_cast<std::size_t>(selected->scalar),
                                                            static_cast<std::size_t>(selected->secondary)));
                        const auto destination = write(instruction.result, ValueType::String);
                        if (!destination)
                        {
                            return std::unexpected(destination.error());
                        }
                        (*destination)->stringValue() = std::move(piece);
                        break;
                    }
                    std::uint64_t position = 0;
                    std::size_t offset = 0;
                    while (offset < view.stringValue()->size())
                    {
                        const auto decoded = unicode::decodeUtf8(*view.stringValue(), offset);
                        if (!decoded)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "string storage contains invalid UTF-8"));
                        }
                        if (position == index)
                        {
                            auto destination = write(instruction.result, ValueType::Char);
                            if (!destination)
                            {
                                return std::unexpected(destination.error());
                            }
                            (*destination)->scalar.setCharacter(decoded->scalar);
                            break;
                        }
                        offset += decoded->width;
                        ++position;
                    }
                    if (position != index || offset >= view.stringValue()->size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::StringBounds,
                                                    instruction.range,
                                                    "string code-point index is outside the valid range"));
                    }
                    break;
                }
                case BytecodeOpcode::EqualI32:
                case BytecodeOpcode::NotEqualI32:
                [[likely]] case BytecodeOpcode::LessI32:
                case BytecodeOpcode::LessEqualI32:
                case BytecodeOpcode::GreaterI32:
                case BytecodeOpcode::GreaterEqualI32:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "integer comparison uses an invalid register"));
                    }
                    const VmValue& left = frame.registers.get(instruction.first);
                    const VmValue& right = frame.registers.get(instruction.second);
                    if (!left.initialized || !right.initialized || !isIntegerType(left.type) ||
                        left.type != right.type || left.enumType != right.enumType)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "integer comparison uses uninitialized or mismatched registers"));
                    }
                    auto destination = write(instruction.result, ValueType::Bool);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    const bool isSigned = isSignedIntegerType(left.type);
                    const auto compare = [&](auto predicate)
                    {
                        return isSigned ? predicate(left.scalar.signedInteger(), right.scalar.signedInteger())
                                        : predicate(left.scalar.unsignedInteger(), right.scalar.unsignedInteger());
                    };
                    switch (instruction.opcode)
                    {
                    case BytecodeOpcode::EqualI32:
                        (*destination)
                            ->scalar.setBoolean(compare(
                                [](auto lhs, auto rhs)
                                {
                                    return lhs == rhs;
                                }));
                        break;
                    case BytecodeOpcode::NotEqualI32:
                        (*destination)
                            ->scalar.setBoolean(compare(
                                [](auto lhs, auto rhs)
                                {
                                    return lhs != rhs;
                                }));
                        break;
                    case BytecodeOpcode::LessI32:
                        (*destination)
                            ->scalar.setBoolean(compare(
                                [](auto lhs, auto rhs)
                                {
                                    return lhs < rhs;
                                }));
                        break;
                    case BytecodeOpcode::LessEqualI32:
                        (*destination)
                            ->scalar.setBoolean(compare(
                                [](auto lhs, auto rhs)
                                {
                                    return lhs <= rhs;
                                }));
                        break;
                    case BytecodeOpcode::GreaterI32:
                        (*destination)
                            ->scalar.setBoolean(compare(
                                [](auto lhs, auto rhs)
                                {
                                    return lhs > rhs;
                                }));
                        break;
                    case BytecodeOpcode::GreaterEqualI32:
                        (*destination)
                            ->scalar.setBoolean(compare(
                                [](auto lhs, auto rhs)
                                {
                                    return lhs >= rhs;
                                }));
                        break;
                    default:
                        break;
                    }
                    break;
                }
                case BytecodeOpcode::EqualBool:
                case BytecodeOpcode::NotEqualBool:
                {
                    auto left = read(instruction.first, ValueType::Bool);
                    if (!left)
                    {
                        return std::unexpected(left.error());
                    }
                    auto right = read(instruction.second, ValueType::Bool);
                    if (!right)
                    {
                        return std::unexpected(right.error());
                    }
                    auto destination = write(instruction.result, ValueType::Bool);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    (*destination)
                        ->scalar.setBoolean(instruction.opcode == BytecodeOpcode::EqualBool
                                                ? (*left)->scalar.boolean() == (*right)->scalar.boolean()
                                                : (*left)->scalar.boolean() != (*right)->scalar.boolean());
                    break;
                }
                case BytecodeOpcode::LessFloat:
                case BytecodeOpcode::LessEqualFloat:
                case BytecodeOpcode::GreaterFloat:
                case BytecodeOpcode::GreaterEqualFloat:
                {
                    if (!frame.registers.contains(instruction.first) || !frame.registers.contains(instruction.second))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "floating comparison uses an invalid register"));
                    }
                    const VmValue& left = frame.registers.get(instruction.first);
                    const VmValue& right = frame.registers.get(instruction.second);
                    if (!left.initialized || !right.initialized || !isFloatingType(left.type) ||
                        left.type != right.type)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "floating comparison uses uninitialized or mismatched registers"));
                    }
                    auto destination = write(instruction.result, ValueType::Bool);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    switch (instruction.opcode)
                    {
                    case BytecodeOpcode::LessFloat:
                        (*destination)->scalar.setBoolean(left.scalar.floating() < right.scalar.floating());
                        break;
                    case BytecodeOpcode::LessEqualFloat:
                        (*destination)->scalar.setBoolean(left.scalar.floating() <= right.scalar.floating());
                        break;
                    case BytecodeOpcode::GreaterFloat:
                        (*destination)->scalar.setBoolean(left.scalar.floating() > right.scalar.floating());
                        break;
                    case BytecodeOpcode::GreaterEqualFloat:
                        (*destination)->scalar.setBoolean(left.scalar.floating() >= right.scalar.floating());
                        break;
                    default:
                        break;
                    }
                    break;
                }
                case BytecodeOpcode::EqualChar:
                case BytecodeOpcode::NotEqualChar:
                case BytecodeOpcode::LessChar:
                case BytecodeOpcode::LessEqualChar:
                case BytecodeOpcode::GreaterChar:
                case BytecodeOpcode::GreaterEqualChar:
                {
                    auto left = read(instruction.first, ValueType::Char);
                    if (!left)
                    {
                        return std::unexpected(left.error());
                    }
                    auto right = read(instruction.second, ValueType::Char);
                    if (!right)
                    {
                        return std::unexpected(right.error());
                    }
                    auto destination = write(instruction.result, ValueType::Bool);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    switch (instruction.opcode)
                    {
                    case BytecodeOpcode::EqualChar:
                        (*destination)->scalar.setBoolean((*left)->scalar.character() == (*right)->scalar.character());
                        break;
                    case BytecodeOpcode::NotEqualChar:
                        (*destination)->scalar.setBoolean((*left)->scalar.character() != (*right)->scalar.character());
                        break;
                    case BytecodeOpcode::LessChar:
                        (*destination)->scalar.setBoolean((*left)->scalar.character() < (*right)->scalar.character());
                        break;
                    case BytecodeOpcode::LessEqualChar:
                        (*destination)->scalar.setBoolean((*left)->scalar.character() <= (*right)->scalar.character());
                        break;
                    case BytecodeOpcode::GreaterChar:
                        (*destination)->scalar.setBoolean((*left)->scalar.character() > (*right)->scalar.character());
                        break;
                    case BytecodeOpcode::GreaterEqualChar:
                        (*destination)->scalar.setBoolean((*left)->scalar.character() >= (*right)->scalar.character());
                        break;
                    default:
                        break;
                    }
                    break;
                }
                case BytecodeOpcode::EqualString:
                case BytecodeOpcode::NotEqualString:
                case BytecodeOpcode::LessString:
                case BytecodeOpcode::LessEqualString:
                case BytecodeOpcode::GreaterString:
                case BytecodeOpcode::GreaterEqualString:
                {
                    auto left = read(instruction.first, ValueType::String);
                    if (!left)
                    {
                        return std::unexpected(left.error());
                    }
                    auto right = read(instruction.second, ValueType::String);
                    if (!right)
                    {
                        return std::unexpected(right.error());
                    }
                    auto destination = write(instruction.result, ValueType::Bool);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    if (!(*left)->stringValue() || !(*right)->stringValue())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "string comparison uses missing string storage"));
                    }
                    const std::string_view lhs = *(*left)->stringValue();
                    const std::string_view rhs = *(*right)->stringValue();
                    switch (instruction.opcode)
                    {
                    case BytecodeOpcode::EqualString:
                        (*destination)->scalar.setBoolean(lhs == rhs);
                        break;
                    case BytecodeOpcode::NotEqualString:
                        (*destination)->scalar.setBoolean(lhs != rhs);
                        break;
                    case BytecodeOpcode::LessString:
                        (*destination)->scalar.setBoolean(lhs < rhs);
                        break;
                    case BytecodeOpcode::LessEqualString:
                        (*destination)->scalar.setBoolean(lhs <= rhs);
                        break;
                    case BytecodeOpcode::GreaterString:
                        (*destination)->scalar.setBoolean(lhs > rhs);
                        break;
                    case BytecodeOpcode::GreaterEqualString:
                        (*destination)->scalar.setBoolean(lhs >= rhs);
                        break;
                    default:
                        break;
                    }
                    break;
                }
                case BytecodeOpcode::NotBool:
                {
                    auto operand = read(instruction.first, ValueType::Bool);
                    if (!operand)
                    {
                        return std::unexpected(operand.error());
                    }
                    auto destination = write(instruction.result, ValueType::Bool);
                    if (!destination)
                    {
                        return std::unexpected(destination.error());
                    }
                    (*destination)->scalar.setBoolean(!(*operand)->scalar.boolean());
                    break;
                }
                [[likely]] case BytecodeOpcode::Jump:
                    if (!workBudget.consumeShared())
                    {
                        return std::unexpected(workExhausted(instruction.range));
                    }
                    if (instruction.target >= function.instructions.size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "jump target is outside the bytecode function"));
                    }
                    if (frame.quickened.empty() && instruction.target <= frame.instructionPointer)
                    {
                        frame.quickened = state.quickening.observe(program, frame.function);
                    }
                    frame.instructionPointer = instruction.target;
                    continue;
                [[likely]] case BytecodeOpcode::JumpIfFalse:
                {
                    if (!workBudget.consumeShared())
                    {
                        return std::unexpected(workExhausted(instruction.range));
                    }
                    auto condition = read(instruction.first, ValueType::Bool);
                    if (!condition)
                    {
                        return std::unexpected(condition.error());
                    }
                    if (!(*condition)->scalar.boolean())
                    {
                        if (instruction.target >= function.instructions.size())
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "conditional jump target is outside the bytecode function"));
                        }
                        if (frame.quickened.empty() && instruction.target <= frame.instructionPointer)
                        {
                            frame.quickened = state.quickening.observe(program, frame.function);
                        }
                        frame.instructionPointer = instruction.target;
                        continue;
                    }
                    // Take the forward true edge without a second interpreter dispatch.
                    // Its original work debit and failure location remain observable.
                    const auto edge = frame.instructionPointer + 1;
                    if (!hasPoisonSources && edge < function.instructions.size())
                    {
                        const auto& jump = function.instructions[edge];
                        if (jump.opcode == BytecodeOpcode::Jump && jump.target > edge &&
                            jump.target < function.instructions.size())
                        {
                            if (!workBudget.consumeShared())
                            {
                                frame.instructionPointer = edge;
                                return std::unexpected(workExhausted(jump.range));
                            }
                            frame.instructionPointer = jump.target;
                            continue;
                        }
                    }
                    break;
                }
                case BytecodeOpcode::HostCall:
                {
                    if (!workBudget.consumeShared())
                    {
                        return std::unexpected(workExhausted(instruction.range));
                    }
                    if (instruction.callee >= hostCalls.size() || instruction.callee >= program.hostBindings.size())
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "host connection is unavailable"));
                    }
                    const auto& binding = program.hostBindings[instruction.callee];
                    const auto available = [&]
                    {
                        if (context)
                        {
                            switch (context->executor())
                            {
                            case concurrency::JobExecutor::Worker:
                                return interop::HostExecutor::Worker;
                            case concurrency::JobExecutor::Blocking:
                                return interop::HostExecutor::Blocking;
                            default:
                                break;
                            }
                        }
                        return interop::HostExecutor::Caller;
                    }();
                    if (const auto status = hostCalls[instruction.callee].executionStatus(available))
                    {
                        if (status == 9)
                        {
                            state.poisoned = true;
                        }
                        return std::unexpected(VmExecutionError{
                            VmInvocationError{.kind = status == 9 ? VmInvocationErrorKind::InternalFailure
                                                                  : VmInvocationErrorKind::HostCallFailure,
                                              .range = instruction.range,
                                              .hostStatus = status}});
                    }
                    ensureHostTypes();
                    std::pmr::vector<VmHostValue> arguments(memoryResource);
                    arguments.reserve(binding.parameters.size());
                    for (std::size_t index = 0; index < binding.parameters.size(); ++index)
                    {
                        const auto& input =
                            frame.registers.get(program.callArguments[instruction.argumentOffset + index]);
                        const VmValue* source = &input;
                        if (input.type == ValueType::Reference)
                        {
                            auto referent = resolveReference(input, false);
                            if (!referent)
                            {
                                return std::unexpected(referent.error());
                            }
                            source = *referent;
                        }
                        VmHostValue argument;
                        argument.storage_ = runtime::makeResourceObject<VmHostValue::Storage>(memoryResource);
                        argument.storage_->value = *source;
                        argument.storage_->types = hostTypes;
                        argument.storage_->copyable = !hostOwnership.containsUnique(detail::valueMetadata(*source));
                        argument.storage_->borrowed = true;
                        argument.storage_->objectTable =
                            hostOwnership.containsHost(detail::valueMetadata(*source)) ? hostObjects : nullptr;
                        arguments.push_back(std::move(argument));
                    }
                    VmValue result{.managed = detail::VmManagedPayload(memoryResource)};
                    bool resultWritten = false;
                    auto writeValue = [&](std::size_t index,
                                          bool returning,
                                          const VmHostValue& input) noexcept -> std::expected<void, VmExecutionError>
                    {
                        auto written = containVmBoundary<void>(
                            [&]() -> std::expected<void, VmExecutionError>
                            {
                                const runtime::ScopedFloatingEnvironment floating;
                                if (!floating.valid())
                                {
                                    return std::unexpected(VmExecutionError{
                                        VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
                                }
                                IrTypeMetadata expected = binding.result;
                                if (!returning)
                                {
                                    if (index >= binding.parameters.size())
                                    {
                                        return std::unexpected(VmExecutionError{
                                            VmInvocationError{.kind = VmInvocationErrorKind::InvalidArgument}});
                                    }
                                    const auto parameter = binding.parameters[index];
                                    if (parameter.type != ValueType::Reference ||
                                        program.referenceTypes[parameter.referenceType].readOnly)
                                    {
                                        return std::unexpected(VmExecutionError{
                                            VmInvocationError{.kind = VmInvocationErrorKind::InvalidArgument}});
                                    }
                                    expected = program.referenceTypes[parameter.referenceType].target;
                                }
                                if (expected.type == ValueType::Void || !input.storage_ ||
                                    !input.storage_->value.initialized)
                                {
                                    return std::unexpected(VmExecutionError{
                                        VmInvocationError{.kind = VmInvocationErrorKind::TypeMismatch}});
                                }
                                if (input.storage_->objectTable && input.storage_->objectTable != hostObjects)
                                {
                                    return std::unexpected(VmExecutionError{
                                        VmInvocationError{.kind = VmInvocationErrorKind::TypeMismatch}});
                                }
                                static const runtime::TypeSchema primitiveTypes(std::pmr::new_delete_resource());
                                const auto& sourceTypes =
                                    input.storage_->types ? *input.storage_->types : primitiveTypes;
                                if (!detail::compatibleHostTypes(sourceTypes,
                                                                 detail::valueMetadata(input.storage_->value),
                                                                 *hostTypes,
                                                                 expected))
                                {
                                    return std::unexpected(VmExecutionError{
                                        VmInvocationError{.kind = VmInvocationErrorKind::TypeMismatch}});
                                }
                                auto converted =
                                    detail::remapHostValue(input.storage_->value, sourceTypes, *hostTypes, expected);
                                if (returning)
                                {
                                    result = std::move(converted);
                                    resultWritten = true;
                                    return {};
                                }
                                // Prepare the new readable snapshot before committing the
                                // actual reference. Resolve its live path after allocation;
                                // never cache an interior pointer across foreign writes.
                                VmValue snapshot = converted;
                                const auto& reference =
                                    frame.registers.get(program.callArguments[instruction.argumentOffset + index]);
                                auto target = resolveReference(reference, true);
                                if (!target)
                                {
                                    return std::unexpected(VmExecutionError{std::move(target.error())});
                                }
                                if (hostOwnership.containsHost(expected))
                                {
                                    const std::array<const VmValue*, 2> previous{*target,
                                                                                 &arguments[index].storage_->value};
                                    const auto released = detail::checkHostValueRelease(previous, activeHostObjects);
                                    if (!released)
                                    {
                                        const auto kind =
                                            released.error() == runtime::HostObjectError::ResourceLimit
                                                ? VmInvocationErrorKind::ResourceLimitExceeded
                                            : released.error() == runtime::HostObjectError::InternalFailure
                                                ? VmInvocationErrorKind::InternalFailure
                                                : VmInvocationErrorKind::HostCallFailure;
                                        return std::unexpected(VmExecutionError{VmInvocationError{
                                            .kind = kind,
                                            .hostStatus = kind == VmInvocationErrorKind::HostCallFailure ? 4 : 0}});
                                    }
                                }
                                **target = std::move(converted);
                                arguments[index].storage_->value = std::move(snapshot);
                                arguments[index].storage_->types = hostTypes;
                                arguments[index].storage_->copyable = !hostOwnership.containsUnique(expected);
                                arguments[index].storage_->objectTable =
                                    hostOwnership.containsHost(expected) ? hostObjects : nullptr;
                                return {};
                            });
                        if (!written)
                        {
                            if (const auto* error = std::get_if<VmInvocationError>(&written.error());
                                error && error->kind == VmInvocationErrorKind::InternalFailure)
                            {
                                state.poisoned = true;
                            }
                        }
                        return written;
                    };
                    VmHostCallFrame callbackFrame(
                        arguments,
                        binding,
                        &writeValue,
                        [](void* state, std::size_t index, bool returning, const VmHostValue& value) noexcept
                        {
                            return (*static_cast<decltype(writeValue)*>(state))(index, returning, value);
                        },
                        activeHostObjects);
                    const auto& hostEnvironment = tasks ? tasks->floatingEnvironment : floatingEnvironment;
                    const auto status = hostCalls[instruction.callee].invokeResolved(
                        callbackFrame, hostEnvironment, hostCache[instruction.callee], available);
                    if (state.poisoned || status == 9 || resourcesPoisoned())
                    {
                        state.poisoned = true;
                        return std::unexpected(VmExecutionError{VmInvocationError{
                            .kind = VmInvocationErrorKind::InternalFailure, .range = instruction.range}});
                    }
                    if (status != 0)
                    {
                        return std::unexpected(VmExecutionError{
                            VmInvocationError{.kind = status == 8 ? callbackFrame.adapterFailureKind()
                                                                  : VmInvocationErrorKind::HostCallFailure,
                                              .range = instruction.range,
                                              .hostStatus = status}});
                    }
                    if (binding.result.type != ValueType::Void)
                    {
                        if (!resultWritten)
                        {
                            state.poisoned = true;
                            return std::unexpected(VmExecutionError{VmInvocationError{
                                .kind = VmInvocationErrorKind::InternalFailure, .range = instruction.range}});
                        }
                        frame.registers.get(instruction.result) = std::move(result);
                    }
                    break;
                }
                case BytecodeOpcode::NativeCall:
                {
                    if (!workBudget.consumeShared())
                    {
                        return std::unexpected(workExhausted(instruction.range));
                    }
                    if (instruction.callee >= nativeCalls.size() || instruction.callee >= program.nativeBindings.size())
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "native connection is unavailable"));
                    }
                    const auto& binding = program.nativeBindings[instruction.callee];
                    if (binding.threading == interop::NativeThreading::Caller && context &&
                        context->executor() != concurrency::JobExecutor::Caller)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "Caller native call reached a concurrent executor"));
                    }
                    const auto foreignCount = binding.parameters.size() + binding.lengths.size();
                    if (instruction.argumentCount != binding.parameters.size() ||
                        (foreignCount > kInlineNativeArgumentWords && foreignCount > wideNativeArguments.size()))
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "native argument count is invalid"));
                    }

                    // NativeCall borrows these words only through its synchronous call.
                    // Wider signatures retain the invocation's preallocated storage.
                    std::array<std::uint64_t, kInlineNativeArgumentWords> inlineNativeArguments{};
                    const auto nativeArguments =
                        foreignCount <= kInlineNativeArgumentWords
                            ? std::span<std::uint64_t>(inlineNativeArguments).first(foreignCount)
                            : std::span(wideNativeArguments).first(foreignCount);
                    auto* nativeResource = wideNativeArguments.get_allocator().resource();

                    interop::NativeTextStorage* converted = nullptr;
                    interop::NativeReferenceStorage* references = nullptr;
                    interop::NativeBufferStorage* buffers = nullptr;
                    bool borrowedPrepared = false;
                    std::size_t foreignIndex = 0;
                    std::size_t lengthIndex = 0;
                    for (std::uint32_t i = 0; i < instruction.argumentCount; ++i)
                    {
                        while (lengthIndex < binding.lengths.size() &&
                               binding.lengths[lengthIndex].position == foreignIndex)
                        {
                            ++lengthIndex;
                            ++foreignIndex;
                        }
                        const auto type = nativeValueType(binding.parameters[i]);
                        const auto value = read(program.callArguments[instruction.argumentOffset + i], type);
                        if (!value)
                        {
                            return std::unexpected(value.error());
                        }
                        switch (type)
                        {
                        case ValueType::Reference:
                        {
                            if (!borrowedPrepared)
                            {
                                borrowedPrepared = true;
                                // Materialize every writable COW path before retaining any element address.
                                for (std::uint32_t argument = 0; argument < instruction.argumentCount; ++argument)
                                {
                                    const auto parameter = binding.parameters[argument];
                                    if (!interop::nativeBorrowedType(parameter) ||
                                        interop::nativeBorrowedReadOnly(parameter))
                                    {
                                        continue;
                                    }
                                    const auto input =
                                        read(program.callArguments[instruction.argumentOffset + argument],
                                             ValueType::Reference);
                                    if (!input)
                                    {
                                        return std::unexpected(input.error());
                                    }
                                    const auto prepared = resolveReference(**input, true);
                                    if (!prepared)
                                    {
                                        return std::unexpected(prepared.error());
                                    }
                                    if (interop::nativeBufferType(parameter) && !mutableAggregateValues(**prepared))
                                    {
                                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                                    instruction.range,
                                                                    "native buffer has no array storage"));
                                    }
                                }
                            }
                            const auto target = resolveReference(**value, false);
                            if (!target)
                            {
                                return std::unexpected(target.error());
                            }
                            if (interop::nativeBufferType(binding.parameters[i]))
                            {
                                if ((*target)->type != ValueType::FixedArray &&
                                    (*target)->type != ValueType::DynamicArray)
                                {
                                    return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                                instruction.range,
                                                                "native buffer target is not an array"));
                                }
                                auto* elements = aggregateValues(**target);
                                if (!elements)
                                {
                                    return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                                instruction.range,
                                                                "native buffer has no array storage"));
                                }
                                if (!buffers)
                                {
                                    if (!execution.nativeBuffers)
                                    {
                                        execution.nativeBuffers =
                                            runtime::makeResourceObject<interop::NativeBufferStorage>(nativeResource,
                                                                                                      nativeResource);
                                    }
                                    buffers = execution.nativeBuffers.get();
                                    buffers->reset(instruction.argumentCount);
                                }
                                void* identity = elements->empty() ? static_cast<void*>(*target) : &elements->front();
                                if (!buffers->declare(i,
                                                      identity,
                                                      elements,
                                                      nativeCalls[instruction.callee].referenceKind(i),
                                                      !interop::nativeBorrowedReadOnly(binding.parameters[i]),
                                                      elements->size()))
                                {
                                    return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                                instruction.range,
                                                                "native buffer declaration failed"));
                                }
                                break;
                            }
                            if (!references)
                            {
                                if (!execution.nativeReferences)
                                {
                                    execution.nativeReferences =
                                        runtime::makeResourceObject<interop::NativeReferenceStorage>(nativeResource,
                                                                                                     nativeResource);
                                }
                                references = execution.nativeReferences.get();
                                references->reset(instruction.argumentCount);
                            }
                            const auto targetType =
                                nativeValueType(interop::nativeReferenceValueType(binding.parameters[i]));
                            if ((*target)->type != targetType)
                            {
                                return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                            instruction.range,
                                                            "native reference target type is invalid"));
                            }
                            const auto bits =
                                targetType == ValueType::F32
                                    ? std::bit_cast<std::uint32_t>(static_cast<float>((*target)->scalar.floating()))
                                    : (*target)->scalar.unsignedInteger();
                            if (!references->prepare(i,
                                                     *target,
                                                     nativeCalls[instruction.callee].referenceKind(i),
                                                     !interop::nativeReferenceReadOnly(binding.parameters[i]),
                                                     bits))
                            {
                                return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                            instruction.range,
                                                            "native reference preparation failed"));
                            }
                            break;
                        }
                        case ValueType::String:
                        {
                            const auto& text = (*value)->stringValue();
                            if (!text)
                            {
                                return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                            instruction.range,
                                                            "native text input has no string storage"));
                            }
                            if (!interop::nativeTextConverted(binding.parameters[i]) &&
                                !interop::nativeTextCounted(binding.parameters[i]) &&
                                text->find('\0') != std::string::npos)
                            {
                                return std::unexpected(trap(RuntimeTrapKind::InvalidArgument,
                                                            instruction.range,
                                                            "native UTF-8 text input contains NUL"));
                            }
                            if (interop::nativeTextConverted(binding.parameters[i]))
                            {
                                if (!converted)
                                {
                                    if (!execution.nativeText)
                                    {
                                        execution.nativeText = runtime::makeResourceObject<interop::NativeTextStorage>(
                                            nativeResource, nativeResource);
                                    }
                                    converted = execution.nativeText.get();
                                    converted->reset(instruction.argumentCount);
                                }
                                const auto prepared =
                                    converted->prepare(i,
                                                       *text,
                                                       interop::nativeTextWide(binding.parameters[i]),
                                                       !interop::nativeTextCounted(binding.parameters[i]));
                                if (!prepared)
                                {
                                    return std::unexpected(
                                        trap(prepared.error() == interop::NativeTextError::EmbeddedNul
                                                 ? RuntimeTrapKind::InvalidArgument
                                                 : RuntimeTrapKind::InvalidBytecode,
                                             instruction.range,
                                             "native UTF-16 input cannot satisfy its connection contract"));
                                }
                            }
                            else
                            {
                                // The argument register retains immutable string storage through the call.
                                nativeArguments[foreignIndex] = interop::encodeNativePointer(text->c_str());
                            }
                            break;
                        }
                        case ValueType::F32:
                            nativeArguments[foreignIndex] =
                                std::bit_cast<std::uint32_t>(static_cast<float>((*value)->scalar.floating()));
                            break;
                        default:
                            nativeArguments[foreignIndex] = (*value)->scalar.unsignedInteger();
                            break;
                        }
                        ++foreignIndex;
                    }
                    if (references && !references->finish())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                    instruction.range,
                                                    "native reference arguments have incompatible storage aliases"));
                    }
                    if (buffers)
                    {
                        if (!buffers->resolveAliases())
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                        instruction.range,
                                                        "native buffers have incompatible storage aliases"));
                        }
                        for (std::size_t i = 0; i < binding.parameters.size(); ++i)
                        {
                            if (!interop::nativeBufferType(binding.parameters[i]))
                            {
                                continue;
                            }
                            const auto* elements = static_cast<const ResourceVector<VmValue>*>(buffers->source(i));
                            const auto elementType =
                                nativeValueType(interop::nativeReferenceValueType(binding.parameters[i]));
                            if (!buffers->prepare(i,
                                                  [&](std::size_t index) -> std::optional<std::uint64_t>
                                                  {
                                                      const auto& element = (*elements)[index];
                                                      if (!element.initialized || element.type != elementType)
                                                      {
                                                          return std::nullopt;
                                                      }
                                                      return elementType == ValueType::F32
                                                                 ? std::bit_cast<std::uint32_t>(
                                                                       static_cast<float>(element.scalar.floating()))
                                                                 : element.scalar.unsignedInteger();
                                                  }))
                            {
                                return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                            instruction.range,
                                                            "native buffer element preparation failed"));
                            }
                        }
                        if (!buffers->finish() ||
                            (references && !buffers->bindReferences(*references,
                                                                    [](void* source, std::size_t element) -> void*
                                                                    {
                                                                        return &(*static_cast<ResourceVector<VmValue>*>(
                                                                            source))[element];
                                                                    })))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidReferenceAccess,
                                                        instruction.range,
                                                        "native buffer and scalar reference aliases are incompatible"));
                        }
                    }
                    if (converted || references || buffers)
                    {
                        foreignIndex = 0;
                        lengthIndex = 0;
                        for (std::size_t i = 0; i < binding.parameters.size(); ++i)
                        {
                            while (lengthIndex < binding.lengths.size() &&
                                   binding.lengths[lengthIndex].position == foreignIndex)
                            {
                                ++lengthIndex;
                                ++foreignIndex;
                            }
                            if (interop::nativeTextConverted(binding.parameters[i]))
                            {
                                nativeArguments[foreignIndex] = interop::encodeNativePointer(
                                    converted->address(i, interop::nativeTextWide(binding.parameters[i])));
                            }
                            else if (interop::nativeReferenceType(binding.parameters[i]))
                            {
                                nativeArguments[foreignIndex] = interop::encodeNativePointer(references->address(i));
                            }
                            else if (interop::nativeBufferType(binding.parameters[i]))
                            {
                                nativeArguments[foreignIndex] = interop::encodeNativePointer(buffers->address(i));
                            }
                            ++foreignIndex;
                        }
                    }
                    for (const auto& length : binding.lengths)
                    {
                        if (interop::nativeBufferType(binding.parameters[length.source]))
                        {
                            const auto count = buffers->length(length.source);
                            if (count > interop::nativeLengthMaximum(length.type))
                            {
                                return std::unexpected(trap(RuntimeTrapKind::InvalidArgument,
                                                            instruction.range,
                                                            "native buffer length exceeds the foreign integer range"));
                            }
                            nativeArguments[length.position] = count;
                            continue;
                        }
                        const auto value =
                            read(program.callArguments[instruction.argumentOffset + length.source], ValueType::String);
                        if (!value)
                        {
                            return std::unexpected(value.error());
                        }
                        const auto& text = (*value)->stringValue();
                        const auto units = interop::nativeTextConverted(binding.parameters[length.source])
                                               ? converted->length(length.source)
                                               : text->size();
                        if (units > interop::nativeLengthMaximum(length.type))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidArgument,
                                                        instruction.range,
                                                        "native text length exceeds the foreign integer range"));
                        }
                        nativeArguments[length.position] = units;
                    }
                    std::uint64_t result = 0;
                    std::optional<NativeReturnedString> returnedString;
                    std::optional<interop::NativeTextResultSink> resultSink;
                    if (interop::nativeReturnedTextType(binding.result))
                    {
                        returnedString.emplace(NativeReturnedString{.resource = memoryResource});
                        resultSink.emplace(interop::NativeTextResultSink{
                            .state = &*returnedString,
                            .copy = interop::nativeTextConverted(binding.result) ? NativeReturnedString::copyUtf16
                                                                                 : NativeReturnedString::copy});
                    }
                    const auto status = nativeCalls[instruction.callee].invoke(
                        nativeArguments,
                        binding.result == interop::NativeValueType::Void ? nullptr : &result,
                        floatingEnvironment,
                        resultSink ? &*resultSink : nullptr);
                    const auto assignScalar = [](VmValue& destination, ValueType type, std::uint64_t bits)
                    {
                        if (isSignedIntegerType(type))
                        {
                            const auto width = integerBitWidth(type);
                            if (width < 64 && (bits & (std::uint64_t{1} << (width - 1))) != 0)
                            {
                                bits |= std::numeric_limits<std::uint64_t>::max() << width;
                            }
                            destination.scalar.setSignedInteger(std::bit_cast<std::int64_t>(bits));
                        }
                        else if (type == ValueType::F32)
                        {
                            destination.scalar.setFloating(
                                static_cast<double>(std::bit_cast<float>(static_cast<std::uint32_t>(bits))));
                        }
                        else
                        {
                            destination.scalar.setUnsignedInteger(bits);
                        }
                        destination.initialized = true;
                    };
                    // Foreign exceptions do not roll back writes already made through valid references.
                    if (buffers)
                    {
                        for (std::size_t i = 0; i < binding.parameters.size(); ++i)
                        {
                            if (!buffers->writable(i))
                            {
                                continue;
                            }
                            auto& elements = *static_cast<ResourceVector<VmValue>*>(buffers->source(i));
                            const auto elementType =
                                nativeValueType(interop::nativeReferenceValueType(binding.parameters[i]));
                            buffers->copyValues(i,
                                                [&](std::size_t element, std::uint64_t bits) noexcept
                                                {
                                                    assignScalar(elements[element], elementType, bits);
                                                });
                        }
                    }
                    if (references)
                    {
                        for (std::uint32_t i = 0; i < instruction.argumentCount; ++i)
                        {
                            if (references->writable(i))
                            {
                                assignScalar(*static_cast<VmValue*>(references->source(i)),
                                             nativeValueType(interop::nativeReferenceValueType(binding.parameters[i])),
                                             references->value(i));
                            }
                        }
                    }
                    if (!status)
                    {
                        switch (status.error().kind)
                        {
                        case interop::NativeCallErrorKind::HostFailure:
                            return std::unexpected(
                                VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::HostCallFailure,
                                                                   .range = instruction.range,
                                                                   .hostStatus = status.error().hostStatus}});
                        case interop::NativeCallErrorKind::ResourceLimit:
                            return std::unexpected(VmExecutionError{VmInvocationError{
                                .kind = VmInvocationErrorKind::ResourceLimitExceeded, .range = instruction.range}});
                        case interop::NativeCallErrorKind::OutOfMemory:
                            return std::unexpected(VmExecutionError{VmInvocationError{
                                .kind = VmInvocationErrorKind::OutOfMemory, .range = instruction.range}});
                        default:
                            break;
                        }
                        state.poisoned = true;
                        return std::unexpected(VmExecutionError{VmInvocationError{
                            .kind = VmInvocationErrorKind::InternalFailure,
                            .range = instruction.range,
                            .message = "native connection violated its no-unwind/invocation contract"}});
                    }
                    if (binding.result != interop::NativeValueType::Void)
                    {
                        const auto type = nativeValueType(binding.result);
                        auto& destination = frame.registers.get(instruction.result);
                        if (returnedString)
                        {
                            destination.stringValue() = std::move(returnedString->value);
                            destination.initialized = true;
                        }
                        else
                        {
                            assignScalar(destination, type, result);
                        }
                    }
                    break;
                }
                case BytecodeOpcode::CreateOperation:
                case BytecodeOpcode::SpawnOperation:
                case BytecodeOpcode::GeneratorCreate:
                {
                    if (instruction.opcode != BytecodeOpcode::GeneratorCreate && (!context || !tasks))
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "async creation requires a structured executor"));
                    }
                    if (instruction.opcode == BytecodeOpcode::SpawnOperation && context->cancellationPoint())
                    {
                        execution.step = detail::VmStep::Wait;
                        captureTrapStack = false;
                        VmValue cancelled;
                        return cancelled;
                    }
                    if (frame.operations.empty())
                    {
                        frame.operations.resize(function.concurrency->callees.size());
                    }
                    auto*& slot = frame.operations.at(instruction.operation);
                    if (slot)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "creation would overwrite a live operation"));
                    }
                    auto* child = execution.createChild(instruction.callee);
                    child->initialArguments.reserve(instruction.argumentCount);
                    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                    {
                        child->initialArguments.push_back(
                            frame.registers.get(program.callArguments[instruction.argumentOffset + index]));
                    }
                    slot = child;
                    if (instruction.opcode != BytecodeOpcode::GeneratorCreate)
                    {
                        child->task = runtime::makeResourceObject<detail::VmTaskState>(memoryResource, memoryResource);
                        auto& task = *child->task;
                        task.execution = child;
                        task.invocation = tasks;
                        task.local = execution.task->local;
                        task.function = instruction.callee;
                        task.arguments = child->initialArguments;
                        captureExecutionStack(program, execution, task.ancestors, false);
                        task.ancestorOwner = execution.task.get();
                        child->parentDepth = execution.parentDepth + task.ancestors.size();
                        child->parentStackBytes = execution.parentStackBytes + execution.stackBytes;
                        if (instruction.opcode == BytecodeOpcode::SpawnOperation)
                        {
                            auto started = tasks->start(*child, *context, true, instruction.range);
                            if (!started)
                            {
                                return std::unexpected(std::move(started.error()));
                            }
                            if (!*started)
                            {
                                execution.step = detail::VmStep::Wait;
                                captureTrapStack = false;
                                return VmValue{.managed = detail::VmManagedPayload(memoryResource)};
                            }
                        }
                    }
                    break;
                }
                case BytecodeOpcode::GeneratorNext:
                {
                    auto* child = frame.operations.at(instruction.operation);
                    if (!child)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "generator next requires a live operation"));
                    }
                    if (child->step == detail::VmStep::Completed)
                    {
                        auto& condition = frame.registers.get(instruction.result);
                        condition.scalar.setBoolean(false);
                        condition.initialized = true;
                        auto& element = frame.registers.get(instruction.first);
                        element.managed.clear();
                        element.initialized = false;
                        break;
                    }
                    if (execution.parentDepth >= maximumCallDepth ||
                        frames.size() >= maximumCallDepth - execution.parentDepth)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::CallStackOverflow,
                                                    instruction.range,
                                                    "maximum Litrity call depth exceeded"));
                    }
                    execution.requestedOperation = child;
                    execution.step = detail::VmStep::Pull;
                    captureTrapStack = false;
                    VmValue pending;
                    return pending;
                }
                case BytecodeOpcode::GeneratorYield:
                {
                    auto element = read(instruction.first, function.returnType);
                    if (!element)
                    {
                        return std::unexpected(element.error());
                    }
                    auto& source = frame.registers.get(instruction.first);
                    const bool transfers = !source.managed.empty() &&
                                           std::binary_search(transferredYields.begin(),
                                                              transferredYields.end(),
                                                              std::pair{frame.function, frame.instructionPointer});
                    VmValue yielded = transfers ? std::move(source) : source;
                    if (transfers)
                    {
                        source.initialized = false;
                    }
                    ++frame.instructionPointer;
                    execution.step = detail::VmStep::Element;
                    captureTrapStack = false;
                    return yielded;
                }
                case BytecodeOpcode::GeneratorClose:
                {
                    auto*& slot = frame.operations.at(instruction.operation);
                    detail::VmExecutionState::destroyChild(std::exchange(slot, nullptr));
                    break;
                }
                case BytecodeOpcode::AwaitOperation:
                case BytecodeOpcode::AwaitAll:
                case BytecodeOpcode::OperationScopeEnd:
                {
                    if (!context || !tasks || !execution.task)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "async operation requires a structured executor"));
                    }
                    const auto suspend = [&](detail::VmStep step) -> VmValue
                    {
                        execution.step = step;
                        captureTrapStack = false;
                        VmValue pending;
                        return pending;
                    };
                    if (context->cancellationPoint())
                    {
                        return suspend(detail::VmStep::Wait);
                    }
                    auto& task = *execution.task;
                    const bool aggregate = instruction.opcode == BytecodeOpcode::AwaitAll;
                    const bool closing = instruction.opcode == BytecodeOpcode::OperationScopeEnd;
                    const std::uint32_t count = aggregate ? instruction.argumentCount : 1U;
                    const auto operationAt = [&](std::uint32_t index) noexcept
                    {
                        return aggregate ? function.concurrency->arguments[instruction.argumentOffset + index]
                                         : instruction.operation;
                    };
                    task.waiting.clear();
                    task.waiting.reserve(count - task.joinedArguments);
                    for (auto index = task.joinedArguments; index < count; ++index)
                    {
                        auto*& child = frame.operations.at(operationAt(index));
                        if (closing && !child)
                        {
                            break; // Guarded cleanup after a prior await or an untaken creation path.
                        }
                        if (!child || !child->task)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "await requires an unconsumed operation"));
                        }
                        if (closing)
                        {
                            if (!child->task->registered)
                            {
                                detail::VmExecutionState::destroyChild(std::exchange(child, nullptr));
                                break;
                            }
                            const auto cancelled = tasks->scheduler.cancel(child->task->handle);
                            if (!cancelled)
                            {
                                return std::unexpected(TaskRuntime::error(cancelled.error(), instruction.range));
                            }
                        }
                        else
                        {
                            auto started = tasks->start(*child, *context, aggregate, instruction.range);
                            if (!started)
                            {
                                return std::unexpected(std::move(started.error()));
                            }
                            if (!*started)
                            {
                                return suspend(detail::VmStep::Wait);
                            }
                        }
                        task.waiting.push_back(child->task->handle);
                    }
                    if (task.waiting.empty())
                    {
                        break; // Closing a cold, unstarted operation.
                    }
                    const auto ready = context->waitFor(task.waiting);
                    if (!ready)
                    {
                        if (ready.error() == concurrency::SchedulerError::Cancelled)
                        {
                            return suspend(detail::VmStep::Wait);
                        }
                        return std::unexpected(TaskRuntime::error(ready.error(), instruction.range));
                    }
                    if (!*ready)
                    {
                        return suspend(detail::VmStep::Wait);
                    }
                    VmValue* destination =
                        instruction.result == kInvalidIrRegister ? nullptr : &frame.registers.get(instruction.result);
                    if (aggregate && destination && task.joinedArguments == 0)
                    {
                        auto values = std::allocate_shared<VmArrayStorage>(
                            std::pmr::polymorphic_allocator<VmArrayStorage>(memoryResource), memoryResource);
                        values->values.reserve(count);
                        destination->dynamicArray() = std::move(values);
                        destination->initialized = false;
                    }
                    while (task.joinedArguments < count)
                    {
                        auto*& child = frame.operations.at(operationAt(task.joinedArguments));
                        const auto joined = context->join(child->task->handle);
                        if (!joined)
                        {
                            if (joined.error() == concurrency::SchedulerError::InvalidState)
                            {
                                return suspend(detail::VmStep::Yield);
                            }
                            return std::unexpected(TaskRuntime::error(joined.error(), instruction.range));
                        }
                        if (!closing &&
                            (*joined != concurrency::OperationOutcome::Completed || !child->task->result.initialized))
                        {
                            return std::unexpected(VmExecutionError{VmInvocationError{
                                .kind = VmInvocationErrorKind::InternalFailure, .range = instruction.range}});
                        }
                        if (destination)
                        {
                            if (aggregate)
                            {
                                destination->dynamicArray()->values.push_back(std::move(child->task->result));
                            }
                            else
                            {
                                *destination = std::move(child->task->result);
                            }
                        }
                        detail::VmExecutionState::destroyChild(std::exchange(child, nullptr));
                        ++task.joinedArguments;
                    }
                    if (destination)
                    {
                        destination->initialized = true;
                    }
                    task.joinedArguments = 0;
                    task.waiting.clear();
                    break;
                }
                case BytecodeOpcode::YieldTask:
                {
                    if (!context)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "task yield requires a structured executor"));
                    }
                    execution.step = context->cancellationPoint() ? detail::VmStep::Wait : detail::VmStep::Yield;
                    if (execution.step == detail::VmStep::Yield)
                    {
                        ++frame.instructionPointer;
                    }
                    captureTrapStack = false;
                    VmValue yielded;
                    return yielded;
                }
                [[likely]] case BytecodeOpcode::Call:
                {
                    if (instruction.callee >= program.functions.size())
                    {
                        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                    instruction.range,
                                                    "call target is outside the bytecode program"));
                    }
                    const BytecodeFunction& callee = program.functions[instruction.callee];
                    if (callee.parameterRegisters.size() != instruction.argumentCount ||
                        static_cast<std::size_t>(instruction.argumentOffset) + instruction.argumentCount >
                            program.callArguments.size())
                    {
                        return std::unexpected(trap(
                            RuntimeTrapKind::InvalidBytecode, instruction.range, "call argument metadata is invalid"));
                    }

                    if (execution.parentDepth >= maximumCallDepth ||
                        frames.size() >= maximumCallDepth - execution.parentDepth)
                    {
                        return std::unexpected(trap(RuntimeTrapKind::CallStackOverflow,
                                                    instruction.range,
                                                    "maximum Litrity call depth exceeded"));
                    }
                    const std::uint64_t calleeBytes = maximumStackBytes == 0 ? 0 : frameBytes(instruction.callee);
                    if (!runtime::callFrameFits(
                            maximumStackBytes, execution.parentStackBytes + execution.stackBytes, calleeBytes))
                    {
                        return std::unexpected(stackExhausted(instruction.range));
                    }
                    CallFrame calleeFrame = makeFrame(instruction.callee, instruction.result, instruction.range);
                    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
                    {
                        const IrRegister sourceRegister = program.callArguments[instruction.argumentOffset + index];
                        const IrRegister destinationRegister = callee.parameterRegisters[index];
                        const auto* source = frame.registers.find(sourceRegister);
                        auto* target = calleeFrame.registers.find(destinationRegister);
                        if (!source || !target || !source->initialized || source->type != target->type ||
                            source->enumType != target->enumType || source->structType != target->structType ||
                            source->arrayType != target->arrayType || source->containerType != target->containerType ||
                            source->referenceType != target->referenceType)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "call argument register is invalid or has the wrong type"));
                        }
                        if (canCopyScalarBits(*source, *target))
                        {
                            target->scalar = source->scalar;
                            target->initialized = true;
                        }
                        else
                        {
                            *target = *source;
                        }
                    }

                    ++frame.instructionPointer;
                    frames.push_back(std::move(calleeFrame));
                    activeFrame = &frames.back();
                    activeFunction = &callee;
                    execution.stackBytes += calleeBytes;
                    if (!callee.isInitializerDispatcher && !workBudget.consumeShared())
                    {
                        entryWorkFailure = true;
                        return std::unexpected(workExhausted(callee.range));
                    }
                    continue;
                }
                case BytecodeOpcode::Assert:
                {
                    auto condition = read(instruction.first, ValueType::Bool);
                    if (!condition)
                    {
                        return std::unexpected(condition.error());
                    }
                    if (!(*condition)->scalar.boolean())
                    {
                        return std::unexpected(
                            trap(RuntimeTrapKind::AssertionFailed, instruction.range, "assertion failed"));
                    }
                    break;
                }
                [[likely]] case BytecodeOpcode::Return:
                {
                    VmValue returnedValue{.managed = detail::VmManagedPayload(memoryResource)};
                    const bool returnsValue =
                        function.returnType != ValueType::Void &&
                        (!function.concurrency || function.concurrency->kind != FunctionKind::Generator);
                    if (returnsValue)
                    {
                        auto result = read(instruction.first, function.returnType);
                        if (!result)
                        {
                            return std::unexpected(result.error());
                        }
                        if (!matchesMetadata(**result,
                                             IrTypeMetadata{
                                                 .type = function.returnType,
                                                 .enumType = function.returnEnumType,
                                                 .structType = function.returnStructType,
                                                 .arrayType = function.returnArrayType,
                                                 .containerType = function.returnContainerType,
                                             }))
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "return value does not match the function return metadata"));
                        }
                        auto& source = frame.registers.get(instruction.first);
                        returnedValue = std::move(source);
                        source.initialized = false;
                    }

                    if (frames.size() == 1)
                    {
                        if (!returnsValue)
                        {
                            returnedValue.type = ValueType::Void;
                            returnedValue.initialized = true;
                        }
                        captureTrapStack = false;
                        execution.step = detail::VmStep::Completed;
                        return returnedValue;
                    }

                    const IrRegister destination = frame.returnDestination;
                    if (maximumStackBytes != 0)
                    {
                        execution.stackBytes -= frameBytes(frame.function);
                    }
                    registerPool.release(std::move(frame.registers));
                    frames.pop_back();
                    CallFrame& caller = frames.back();
                    activeFrame = &caller;
                    activeFunction = &program.functions[caller.function];
                    if (returnsValue)
                    {
                        auto* output = caller.registers.find(destination);
                        if (!output ||
                            output->type != returnedValue.type ||
                            output->enumType != returnedValue.enumType ||
                            output->structType != returnedValue.structType ||
                            output->arrayType != returnedValue.arrayType ||
                            output->containerType != returnedValue.containerType ||
                            output->referenceType != returnedValue.referenceType)
                        {
                            return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode,
                                                        instruction.range,
                                                        "call return register is invalid or has the wrong type"));
                        }
                        *output = std::move(returnedValue);
                    }
                    continue;
                }
                }

                ++frame.instructionPointer;
            }

            return std::unexpected(trap(
                RuntimeTrapKind::InvalidBytecode, {}, "execution reached the end of the function without returning"));
        },
        [&](VmInvocationErrorKind kind) noexcept -> VmExecutionError
        {
            // A dispatch exception unwinds to this boundary before its frame is retired.
            // The bytecode still supplies its location even when stack capture cannot allocate.
            SourceRange range;
            if (!execution.domain.frames.empty())
            {
                const auto& frame = execution.domain.frames.back();
                if (frame.function < executable->functions.size())
                {
                    const auto& instructions = executable->functions[frame.function].instructions;
                    if (frame.instructionPointer < instructions.size())
                    {
                        range = instructions[frame.instructionPointer].range;
                    }
                }
            }
            return VmInvocationError{.kind = kind, .range = range};
        });
    if (entryWorkFailure && !trapStack.empty())
    {
        // The rejected checkpoint precedes the frame's first IR instruction.
        trapStack.front().range = std::get<VmInvocationError>(outcome.error()).range;
    }
    // Slice-local releases can poison the resource without replacing a first
    // fatal. The owner checks again after retained frame/domain teardown.
    if (resourcesPoisoned())
    {
        state.poisoned = true;
        if (outcome)
        {
            return std::unexpected(VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
        }
    }
    if (!outcome && stackIncomplete)
    {
        if (auto* failed = std::get_if<RuntimeTrap>(&outcome.error()))
        {
            failed->detailsIncomplete = true;
        }
        else
        {
            std::get<VmInvocationError>(outcome.error()).detailsIncomplete = true;
        }
    }
    return outcome;
}

namespace
{

VmInvocationError invocationError(VmInvocationErrorKind kind, std::string message, SourceRange range = {})
{
    return VmInvocationError{
        .kind = kind,
        .range = range,
        .message = std::move(message),
    };
}

ValueType callValueType(const VmCallValue& value) noexcept
{
    switch (value.index())
    {
    case 0:
        return ValueType::Void;
    case 1:
        return ValueType::Bool;
    case 2:
        return ValueType::I8;
    case 3:
        return ValueType::I16;
    case 4:
        return ValueType::I32;
    case 5:
        return ValueType::I64;
    case 6:
        return ValueType::U8;
    case 7:
        return ValueType::U16;
    case 8:
        return ValueType::U32;
    case 9:
        return ValueType::U64;
    case 10:
        return ValueType::F32;
    case 11:
        return ValueType::F64;
    case 12:
        return ValueType::Char;
    case 13:
        return ValueType::String;
    default:
        return ValueType::Invalid;
    }
}

bool isSupportedCallType(ValueType type) noexcept
{
    return type == ValueType::Void || type == ValueType::Bool || isIntegerType(type) || isFloatingType(type) ||
           type == ValueType::Char || type == ValueType::String;
}

std::expected<VmValue, VmInvocationError>
importCallValue(const VmCallValue& input, ValueType expectedType, std::pmr::memory_resource* resource)
{
    if (!isSupportedCallType(expectedType) || expectedType == ValueType::Void)
    {
        return std::unexpected(invocationError(VmInvocationErrorKind::UnsupportedType,
                                               "VM invocation does not yet support parameter type '" +
                                                   std::string(valueTypeName(expectedType)) + "'"));
    }

    const ValueType actualType = callValueType(input);
    if (actualType != expectedType)
    {
        return std::unexpected(invocationError(VmInvocationErrorKind::InvalidArgument,
                                               "VM invocation expected parameter type '" +
                                                   std::string(valueTypeName(expectedType)) + "' but received '" +
                                                   std::string(valueTypeName(actualType)) + "'"));
    }

    VmValue result;
    result.type = expectedType;
    result.initialized = true;
    switch (expectedType)
    {
    case ValueType::Bool:
        result.scalar.setBoolean(std::get<bool>(input));
        break;
    case ValueType::I8:
        result.scalar.setSignedInteger(std::get<std::int8_t>(input));
        break;
    case ValueType::I16:
        result.scalar.setSignedInteger(std::get<std::int16_t>(input));
        break;
    case ValueType::I32:
        result.scalar.setSignedInteger(std::get<std::int32_t>(input));
        break;
    case ValueType::I64:
        result.scalar.setSignedInteger(std::get<std::int64_t>(input));
        break;
    case ValueType::U8:
        result.scalar.setUnsignedInteger(std::get<std::uint8_t>(input));
        break;
    case ValueType::U16:
        result.scalar.setUnsignedInteger(std::get<std::uint16_t>(input));
        break;
    case ValueType::U32:
        result.scalar.setUnsignedInteger(std::get<std::uint32_t>(input));
        break;
    case ValueType::U64:
        result.scalar.setUnsignedInteger(std::get<std::uint64_t>(input));
        break;
    case ValueType::F32:
        result.scalar.setFloating(static_cast<double>(std::get<float>(input)));
        break;
    case ValueType::F64:
        result.scalar.setFloating(std::get<double>(input));
        break;
    case ValueType::Char:
    {
        const char32_t character = std::get<char32_t>(input);
        if (!unicode::isScalar(static_cast<std::uint32_t>(character)))
        {
            return std::unexpected(invocationError(VmInvocationErrorKind::InvalidArgument,
                                                   "VM invocation character is not a Unicode scalar"));
        }
        result.scalar.setCharacter(static_cast<std::uint32_t>(character));
        break;
    }
    case ValueType::String:
    {
        const std::string& stringValue = std::get<std::string>(input);
        if (!unicode::isValidUtf8(stringValue))
        {
            return std::unexpected(
                invocationError(VmInvocationErrorKind::InvalidArgument, "VM invocation string is not valid UTF-8"));
        }
        result.stringValue() = makeString(resource, std::string_view(stringValue));
        break;
    }
    default:
        return std::unexpected(
            invocationError(VmInvocationErrorKind::UnsupportedType, "VM invocation parameter type is unsupported"));
    }
    return result;
}

std::expected<VmCallValue, VmInvocationError> exportCallValue(const VmValue& value)
{
    if (!value.initialized)
    {
        return std::unexpected(
            invocationError(VmInvocationErrorKind::InvalidProgram, "VM invocation produced an uninitialized result"));
    }
    if (!isSupportedCallType(value.type))
    {
        return std::unexpected(invocationError(VmInvocationErrorKind::UnsupportedType,
                                               "VM invocation does not yet support result type '" +
                                                   std::string(valueTypeName(value.type)) + "'"));
    }

    switch (value.type)
    {
    case ValueType::Void:
        return VmCallValue{std::monostate{}};
    case ValueType::Bool:
        return VmCallValue{value.scalar.boolean()};
    case ValueType::I8:
        return VmCallValue{static_cast<std::int8_t>(value.scalar.signedInteger())};
    case ValueType::I16:
        return VmCallValue{static_cast<std::int16_t>(value.scalar.signedInteger())};
    case ValueType::I32:
        return VmCallValue{static_cast<std::int32_t>(value.scalar.signedInteger())};
    case ValueType::I64:
        return VmCallValue{value.scalar.signedInteger()};
    case ValueType::U8:
        return VmCallValue{static_cast<std::uint8_t>(value.scalar.unsignedInteger())};
    case ValueType::U16:
        return VmCallValue{static_cast<std::uint16_t>(value.scalar.unsignedInteger())};
    case ValueType::U32:
        return VmCallValue{static_cast<std::uint32_t>(value.scalar.unsignedInteger())};
    case ValueType::U64:
        return VmCallValue{value.scalar.unsignedInteger()};
    case ValueType::F32:
        return VmCallValue{static_cast<float>(value.scalar.floating())};
    case ValueType::F64:
        return VmCallValue{value.scalar.floating()};
    case ValueType::Char:
        if (!unicode::isScalar(value.scalar.character()))
        {
            return std::unexpected(invocationError(VmInvocationErrorKind::InvalidProgram,
                                                   "VM invocation produced an invalid Unicode scalar"));
        }
        return VmCallValue{static_cast<char32_t>(value.scalar.character())};
    case ValueType::String:
        if (value.stringValue() == nullptr)
        {
            return std::unexpected(invocationError(VmInvocationErrorKind::InvalidProgram,
                                                   "VM invocation produced a string without storage"));
        }
        if (!unicode::isValidUtf8(*value.stringValue()))
        {
            return std::unexpected(invocationError(VmInvocationErrorKind::InvalidProgram,
                                                   "VM invocation produced a string that is not valid UTF-8"));
        }
        return VmCallValue{std::string(*value.stringValue())};
    default:
        return std::unexpected(
            invocationError(VmInvocationErrorKind::UnsupportedType, "VM invocation result type is unsupported"));
    }
}

RuntimeTrap enrichRuntimeTrap(const BytecodeProgram& program,
                              RuntimeTrap trapValue,
                              runtime::ResourceVector<RuntimeStackFrame> trapStack);

} // namespace

static IrFunctionId findTrapFunction(const BytecodeProgram& program, SourceRange range) noexcept
{
    if (!range.isValid())
    {
        return kInvalidIrFunctionId;
    }

    for (IrFunctionId functionId = 0; functionId < program.functions.size(); ++functionId)
    {
        for (const BytecodeInstruction& instruction : program.functions[functionId].instructions)
        {
            if (instruction.range.sourceId == range.sourceId && instruction.range.beginOffset == range.beginOffset &&
                instruction.range.endOffset == range.endOffset)
            {
                return functionId;
            }
        }
    }

    IrFunctionId best = kInvalidIrFunctionId;
    std::size_t bestLength = std::numeric_limits<std::size_t>::max();
    for (IrFunctionId functionId = 0; functionId < program.functions.size(); ++functionId)
    {
        const SourceRange functionRange = program.functions[functionId].range;
        if (!functionRange.isValid() || functionRange.sourceId != range.sourceId ||
            functionRange.beginOffset > range.beginOffset || functionRange.endOffset < range.endOffset)
        {
            continue;
        }
        if (functionRange.length() < bestLength)
        {
            best = functionId;
            bestLength = functionRange.length();
        }
    }
    return best;
}

namespace
{

RuntimeTrap enrichRuntimeTrap(const BytecodeProgram& program,
                              RuntimeTrap trapValue,
                              runtime::ResourceVector<RuntimeStackFrame> trapStack)
{
    trapValue.callStack = std::move(trapStack);
    trapValue.function = !trapValue.callStack.empty() ? trapValue.callStack.front().function
                                                      : findTrapFunction(program, trapValue.range);
    return trapValue;
}

VmExecutionError enrichExecutionError(const BytecodeProgram& program,
                                      VmExecutionError error,
                                      runtime::ResourceVector<RuntimeStackFrame> trapStack)
{
    if (auto* runtimeTrap = std::get_if<RuntimeTrap>(&error))
    {
        return enrichRuntimeTrap(program, std::move(*runtimeTrap), std::move(trapStack));
    }
    std::get<VmInvocationError>(error).callStack = std::move(trapStack);
    return error;
}

RuntimeTrap invocationErrorAsLegacyTrap(const BytecodeProgram& program, VmInvocationError error)
{
    return enrichRuntimeTrap(
        program, trap(RuntimeTrapKind::InvalidBytecode, error.range, std::move(error.message)), {});
}

} // namespace

VmExecutionSession::VmExecutionSession(runtime::ResourceObject<Impl> impl) noexcept
    : impl_(std::move(impl))
{
}

VmExecutionSession::VmExecutionSession(VmExecutionSession&&) noexcept = default;
VmExecutionSession& VmExecutionSession::operator=(VmExecutionSession&&) noexcept = default;
VmExecutionSession::~VmExecutionSession() = default;

detail::QuickeningStatistics VmExecutionSession::quickeningStatistics() const noexcept
{
    if (!impl_)
    {
        return {};
    }
    auto result = impl_->local.quickening.statistics();
    const auto& retired = impl_->retiredWorkers;
    const auto add = [](auto first, auto second)
    {
        return first > std::numeric_limits<decltype(first)>::max() - second
                   ? std::numeric_limits<decltype(first)>::max()
                   : first + second;
    };
    result.decodedFunctions = add(result.decodedFunctions, retired.decodedFunctions);
    result.executedInstructions = add(result.executedInstructions, retired.executedInstructions);
    result.allocationFallbacks = add(result.allocationFallbacks, retired.allocationFallbacks);
    return result;
}

std::expected<VmExecutionSession, VmExecutionError> VmExecutionSession::create(const BytecodeProgram& program,
                                                                               VmExecutionOptions options) noexcept
{
    return createImpl(program, options, nullptr);
}

std::expected<VmExecutionSession, VmExecutionError> VmExecutionSession::create(const VerifiedBytecodeArtifact& artifact,
                                                                               VmExecutionOptions options) noexcept
{
    return createImpl(artifact.artifact().program, options, &artifact);
}

std::expected<VmExecutionSession, VmExecutionError> VmExecutionSession::createImpl(
    const BytecodeProgram& program, VmExecutionOptions options, const VerifiedBytecodeArtifact* verified) noexcept
{
    return containVmBoundary<VmExecutionSession>(
        [&]() -> std::expected<VmExecutionSession, VmExecutionError>
        {
            const runtime::ScopedFloatingEnvironment floatingEnvironment;
            if (!floatingEnvironment.valid())
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
            }
            if (options.maximumConcurrentJobs == 0 ||
                options.maximumConcurrentJobs > concurrency::kMaximumConcurrentJobs)
            {
                return std::unexpected(VmExecutionError{invocationError(
                    VmInvocationErrorKind::InvalidArgument, "concurrent job capacity must be between 1 and 65536")});
            }
            if (options.maximumCallDepth == 0)
            {
                return std::unexpected(VmExecutionError{invocationError(
                    VmInvocationErrorKind::InvalidArgument, "maximum call depth must be greater than zero")});
            }
            if (options.maximumCallDepth > kMaximumConfigurableCallFrames)
            {
                return std::unexpected(VmExecutionError{invocationError(
                    VmInvocationErrorKind::InvalidArgument, "maximum call depth exceeds the VM implementation limit")});
            }

            if (!options.memoryResource)
            {
                return std::unexpected(VmExecutionError{invocationError(VmInvocationErrorKind::InvalidArgument,
                                                                        "VM allocation resource must be non-null")});
            }
            options.verifierLimits.memoryResource = options.memoryResource;
            // The proof is attached to this exact, privately decoded immutable
            // owner. Raw programs cannot supply it, and changed resource/limits
            // require their own verifier admission before any session work.
            const bool reuseVerification =
                verified != nullptr && verified->artifact_->kind == BytecodeArtifactKind::Executable &&
                &verified->artifact_->program == &program &&
                verified->verification_.maximumWorkUnits == options.verifierLimits.maximumWorkUnits &&
                verified->verification_.maximumScratchBytes == options.verifierLimits.maximumScratchBytes &&
                verified->verification_.memoryResource == options.verifierLimits.memoryResource;
            const auto verification = reuseVerification ? std::expected<void, BytecodeVerificationError>{}
                                                        : verifyBytecodeProgram(program, true, options.verifierLimits);
            if (!verification)
            {
                if (verification.error().kind == BytecodeVerificationErrorKind::OutOfMemory)
                {
                    return std::unexpected(VmExecutionError{VmInvocationError{
                        .kind = VmInvocationErrorKind::OutOfMemory,
                        .range = verification.error().range,
                    }});
                }
                if (verification.error().kind == BytecodeVerificationErrorKind::InternalFailure)
                {
                    return std::unexpected(VmExecutionError{VmInvocationError{
                        .kind = VmInvocationErrorKind::InternalFailure,
                        .range = verification.error().range,
                    }});
                }
                const VmInvocationErrorKind kind =
                    verification.error().kind == BytecodeVerificationErrorKind::ResourceLimitExceeded
                        ? VmInvocationErrorKind::ResourceLimitExceeded
                        : VmInvocationErrorKind::InvalidProgram;
                return std::unexpected(
                    VmExecutionError{invocationError(kind,
                                                     "bytecode verification failed: " + verification.error().message,
                                                     verification.error().range)});
            }

            if (options.hostCalls.size() != program.hostBindings.size())
            {
                return std::unexpected(VmExecutionError{
                    invocationError(VmInvocationErrorKind::InvalidArgument,
                                    "all typed host imports require explicit authorized connections")});
            }

            auto impl = runtime::makeResourceObject<Impl>(options.memoryResource,
                                                          program,
                                                          options.memoryResource,
                                                          options.quickening,
                                                          options.maximumExecutionWork);
            if (verified != nullptr)
            {
                impl->verifiedArtifact = verified->artifact_;
            }

            impl->scheduling = detail::schedulingRequirements(program, options.memoryResource);
            impl->prepareGeneratorTransfers(program);
            impl->workerCount = options.workerCount;
            impl->parallelResourceAllowed =
                options.parallelMemoryResource || options.memoryResource == std::pmr::new_delete_resource();
            impl->parallelAllowed =
                options.workerCount != std::numeric_limits<std::uint32_t>::max() && impl->parallelResourceAllowed;

            impl->hostCache.reserve(options.hostCalls.size());
            for (std::size_t index = 0; index < options.hostCalls.size(); ++index)
            {
                auto resolved = options.hostCalls[index].resolve(program.hostBindings[index]);
                if (!resolved)
                {
                    return std::unexpected(VmExecutionError{
                        invocationError(VmInvocationErrorKind::InvalidArgument,
                                        "host connection does not match verified import identity/signature")});
                }
                impl->hostCache.push_back(*resolved);
            }

            impl->allocationPoison = options.allocationPoison;
            impl->hostObjects = options.hostObjects;
            if (impl->resourcesPoisoned())
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
            }

            if (options.nativeCalls.size() != program.nativeBindings.size())
            {
                return std::unexpected(
                    VmExecutionError{invocationError(VmInvocationErrorKind::InvalidArgument,
                                                     "all native imports require explicit authorized connections")});
            }
            for (std::size_t i = 0; i < options.nativeCalls.size(); ++i)
            {
                if (options.nativeCalls[i].binding() != program.nativeBindings[i])
                {
                    return std::unexpected(VmExecutionError{
                        invocationError(VmInvocationErrorKind::InvalidArgument,
                                        "native connection does not match verified import identity/signature")});
                }
            }

            impl->nativeCalls = options.nativeCalls;
            impl->hostCalls = options.hostCalls;
            impl->executable = &program;

            // Worker callbacks read one immutable schema. Publish it before any job can
            // execute; the ordinary synchronous path retains lazy preparation.
            for (const auto& binding : program.hostBindings)
            {
                if (interop::requiresConcurrentHost(binding.executor))
                {
                    impl->ensureHostTypes();
                    break;
                }
            }

            impl->maximumCallDepth = program.callLimits.selectedCallDepth();
            if (options.maximumCallDepth)
            {
                impl->maximumCallDepth = program.callLimits.maximumCallDepth == 0
                                             ? *options.maximumCallDepth
                                             : std::min(*options.maximumCallDepth, impl->maximumCallDepth);
            }
            impl->maximumStackBytes = program.callLimits.maximumStackBytes;
            impl->maximumConcurrentJobs = options.maximumConcurrentJobs;

            impl->globals.reserve(program.globalTypes.size());
            for (std::size_t index = 0; index < program.globalTypes.size(); ++index)
            {
                impl->globals.push_back(VmValue{
                    .type = program.globalTypes[index],
                    .enumType = program.globalEnumTypes[index],
                    .structType = program.globalStructTypes[index],
                    .arrayType = program.globalArrayTypes[index],
                    .containerType = program.globalContainerTypes[index],
                    .referenceType = program.globalReferenceTypes[index],
                    .managed = detail::VmManagedPayload(options.memoryResource),
                });
            }

            impl->stringConstants.reserve(program.stringConstants.size());
            for (const auto& value : program.stringConstants)
            {
                impl->stringConstants.push_back(makeString(options.memoryResource, std::string_view(value)));
            }

            if (program.initializerFunction != kInvalidIrFunctionId)
            {
                runtime::ResourceVector<RuntimeStackFrame> trapStack{
                    runtime::ResourceAllocator<RuntimeStackFrame>(options.memoryResource)};
                auto initialized = impl->execute(program.initializerFunction, {}, trapStack, floatingEnvironment);
                if (!initialized)
                {
                    // Unpublished globals may already own host objects. Reclaim
                    // them in the saved host environment, preserving the first
                    // initialization failure even if their cleanup also fails.
                    {
                        runtime::ScopedHostFloatingEnvironment host(floatingEnvironment);
                        impl.reset();
                    }
                    return std::unexpected(
                        enrichExecutionError(program, std::move(initialized.error()), std::move(trapStack)));
                }
                if (initialized->type != ValueType::Void)
                {
                    return std::unexpected(VmExecutionError{invocationError(
                        VmInvocationErrorKind::InvalidProgram, "program initializer did not return void")});
                }
            }

            return VmExecutionSession(std::move(impl));
        });
}

std::expected<VmHostValue, VmExecutionError> VmHostValue::fromScalar(const VmCallValue& input,
                                                                     std::pmr::memory_resource* resource) noexcept
{
    return containVmBoundary<VmHostValue>(
        [&]() -> std::expected<VmHostValue, VmExecutionError>
        {
            const runtime::ScopedFloatingEnvironment floating;
            if (!floating.valid())
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
            }
            VmHostValue result;
            if (!resource)
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InvalidArgument}});
            }
            if (std::holds_alternative<std::monostate>(input))
            {
                return result;
            }
            auto value = importCallValue(input, callValueType(input), resource);
            if (!value)
            {
                return std::unexpected(VmExecutionError{std::move(value.error())});
            }
            result.storage_ = runtime::makeResourceObject<Storage>(resource);
            result.storage_->value = std::move(*value);
            return result;
        });
}

std::expected<VmHostValue, VmExecutionError>
VmHostValue::fromTypedScalar(const VmCallValue& input,
                             std::shared_ptr<const runtime::TypeSchema> types,
                             IrTypeMetadata type,
                             std::pmr::memory_resource* resource) noexcept
{
    return containVmBoundary<VmHostValue>(
        [&]() -> std::expected<VmHostValue, VmExecutionError>
        {
            auto value = fromScalar(input, resource);
            if (!value)
            {
                return value;
            }
            if (!types || !value->storage_ || value->storage_->value.type != type.type ||
                !detail::compatibleHostTypes(*types, type, *types, type))
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::TypeMismatch}});
            }
            if (type.enumType != kInvalidIrEnumId)
            {
                if (type.enumType >= types->enumTypes.size() ||
                    types->enumTypes[type.enumType].underlyingType != type.type ||
                    !types->enumTypes[type.enumType].containsValue(integerValueBits(value->storage_->value)))
                {
                    return std::unexpected(
                        VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::TypeMismatch}});
                }
            }
            value->storage_->value.enumType = type.enumType;
            value->storage_->types = std::move(types);
            return value;
        });
}

std::expected<VmHostValue, VmExecutionError> VmHostValue::fromString(std::string_view input,
                                                                     std::pmr::memory_resource* resource) noexcept
{
    return containVmBoundary<VmHostValue>(
        [&]() -> std::expected<VmHostValue, VmExecutionError>
        {
            if (!resource || !unicode::isValidUtf8(input))
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InvalidArgument}});
            }
            VmHostValue result;
            result.storage_ = runtime::makeResourceObject<Storage>(resource);
            result.storage_->value.type = ValueType::String;
            result.storage_->value.initialized = true;
            result.storage_->value.stringValue() = makeString(resource, input);
            return result;
        });
}

std::expected<VmHostValue, VmExecutionError>
VmHostValue::fromAggregate(std::shared_ptr<const runtime::TypeSchema> types,
                           IrTypeMetadata type,
                           std::span<VmHostValue* const> children,
                           std::pmr::memory_resource* resource) noexcept
{
    return containVmBoundary<VmHostValue>(
        [&]() -> std::expected<VmHostValue, VmExecutionError>
        {
            const auto failure = [](VmInvocationErrorKind kind)
            {
                return std::unexpected(VmExecutionError{VmInvocationError{.kind = kind}});
            };
            if (!resource || !types)
            {
                return failure(VmInvocationErrorKind::InvalidArgument);
            }
            switch (type.type)
            {
            case ValueType::Struct:
                if (type.structType >= types->structTypes.size() ||
                    types->structTypes[type.structType].hostObject.kind != interop::HostObjectKind::None ||
                    children.size() != types->structTypes[type.structType].fields.size())
                {
                    return failure(VmInvocationErrorKind::TypeMismatch);
                }
                break;
            case ValueType::FixedArray:
            case ValueType::DynamicArray:
                if (type.arrayType >= types->arrayTypes.size() ||
                    types->arrayTypes[type.arrayType].dynamic != (type.type == ValueType::DynamicArray) ||
                    (type.type == ValueType::FixedArray && children.size() != types->arrayTypes[type.arrayType].length))
                {
                    return failure(VmInvocationErrorKind::TypeMismatch);
                }
                break;
            case ValueType::Container:
                if (type.containerType >= types->containerTypes.size() || children.size() % 2 != 0 ||
                    types->containerTypes[type.containerType].kind != ContainerKind::FlatMap)
                {
                    return failure(VmInvocationErrorKind::TypeMismatch);
                }
                break;
            default:
                return failure(VmInvocationErrorKind::UnsupportedType);
            }
            if (!detail::compatibleHostTypes(*types, type, *types, type))
            {
                return failure(VmInvocationErrorKind::TypeMismatch);
            }
            const auto expectedType = [&](std::size_t index) noexcept
            {
                switch (type.type)
                {
                case ValueType::Struct:
                    return types->structTypes[type.structType].fields[index];
                case ValueType::Container:
                    return index % 2 == 0 ? types->containerTypes[type.containerType].key
                                          : types->containerTypes[type.containerType].value;
                default:
                    return types->arrayTypes[type.arrayType].element;
                }
            };
            // Distinct owning slots establish unique ownership inductively:
            // borrowed unique graphs cannot enter, and no slot is moved twice.
            // Common shallow factories need no scratch allocation.
            std::array<VmHostValue*, 8> local;
            std::pmr::vector<VmHostValue*> overflow(resource);
            std::span<VmHostValue*> ordered;
            if (children.size() <= local.size())
            {
                ordered = std::span(local).first(children.size());
                std::ranges::copy(children, ordered.begin());
            }
            else
            {
                overflow.assign(children.begin(), children.end());
                ordered = overflow;
            }
            std::ranges::sort(ordered, std::less<VmHostValue*>{});
            if (std::ranges::adjacent_find(ordered) != ordered.end())
            {
                return failure(VmInvocationErrorKind::InvalidArgument);
            }
            static const runtime::TypeSchema primitiveTypes(std::pmr::new_delete_resource());
            const runtime::HostObjectTable* objectTable = nullptr;
            bool copyable = true;
            for (std::size_t index = 0; index < children.size(); ++index)
            {
                const auto* child = children[index];
                if (!child || !child->storage_ || !child->storage_->value.initialized || !child->isTransferable())
                {
                    return failure(VmInvocationErrorKind::InvalidArgument);
                }
                const auto& source = *child->storage_;
                const auto& sourceTypes = source.types ? *source.types : primitiveTypes;
                const auto expected = expectedType(index);
                const auto actual = detail::valueMetadata(source.value);
                if (!(source.types.get() == types.get() && actual == expected) &&
                    !detail::compatibleHostTypes(sourceTypes, actual, *types, expected))
                {
                    return failure(VmInvocationErrorKind::TypeMismatch);
                }
                if (source.objectTable)
                {
                    if (source.objectTable->poisoned())
                    {
                        return failure(VmInvocationErrorKind::InternalFailure);
                    }
                    if (objectTable && objectTable != source.objectTable)
                    {
                        return failure(VmInvocationErrorKind::TypeMismatch);
                    }
                    objectTable = source.objectTable;
                }
                copyable &= source.copyable;
            }
            if (children.empty() && type.type != ValueType::Struct)
            {
                // Nonempty children already carry their verified static
                // ownership, including empty unique subcontainers. Only an
                // empty root container needs its element schema classified.
                const auto ownership = runtime::HostOwnershipTypes::build(types->view(), resource);
                if (!ownership)
                {
                    throw ownership.error();
                }
                copyable = !ownership->containsUnique(type);
            }
            VmHostValue result;
            result.storage_ = runtime::makeResourceObject<Storage>(resource);
            auto& destination = result.storage_->value;
            destination = VmValue{.type = type.type,
                                  .initialized = true,
                                  .structType = type.structType,
                                  .arrayType = type.arrayType,
                                  .containerType = type.containerType,
                                  .managed = detail::VmManagedPayload(resource)};
            detail::VmCells flatKeys{runtime::ResourceAllocator<VmValue>(resource)};
            detail::VmCells flatValues{runtime::ResourceAllocator<VmValue>(resource)};
            runtime::ResourceVector<std::size_t> keyOrder{runtime::ResourceAllocator<std::size_t>(resource)};
            if (type.type == ValueType::Container)
            {
                auto created = allocateMapStorage(resource);
                if (!created)
                {
                    return std::unexpected(VmExecutionError{mapExecutionError(created.error(), {})});
                }
                destination.containerStorage() = std::move(*created);
                const auto count = children.size() / 2;
                flatKeys.resize(count);
                flatValues.resize(count);
                keyOrder.reserve(count);
                for (std::size_t index = 0; index < count; ++index)
                {
                    if (!isCanonicalMapKey(children[index * 2]->storage_->value))
                    {
                        return failure(VmInvocationErrorKind::TypeMismatch);
                    }
                    keyOrder.push_back(index);
                }
                // Every key was already proven to have the same target type.
                // Private nominal IDs can differ before remapping; compare the
                // payloads without using those source-local IDs as sort keys.
                const auto less = [&](std::size_t left, std::size_t right)
                {
                    return detail::VmKeyLess::sameType(children[left * 2]->storage_->value,
                                                       children[right * 2]->storage_->value);
                };
                std::sort(keyOrder.begin(), keyOrder.end(), less);
                for (std::size_t index = 1; index < count; ++index)
                {
                    if (!less(keyOrder[index - 1], keyOrder[index]))
                    {
                        return failure(VmInvocationErrorKind::InvalidArgument);
                    }
                }
            }
            else if (type.type == ValueType::DynamicArray)
            {
                destination.dynamicArray() = std::allocate_shared<VmArrayStorage>(
                    std::pmr::polymorphic_allocator<VmArrayStorage>(resource), resource);
                destination.dynamicArray()->values.resize(children.size());
            }
            else
            {
                destination.fields().resize(children.size());
            }
            const auto slot = [&](std::size_t index) -> VmValue&
            {
                switch (type.type)
                {
                case ValueType::Container:
                {
                    return index % 2 == 0 ? flatKeys[index / 2] : flatValues[index / 2];
                }
                case ValueType::DynamicArray:
                    return destination.dynamicArray()->values[index];
                default:
                    return destination.fields()[index];
                }
            };
            const auto sourceIndex = [&](std::size_t index) noexcept
            {
                return type.type == ValueType::Container ? keyOrder[index / 2] * 2 + index % 2 : index;
            };
            const auto needsRemap = [&](std::size_t index) noexcept
            {
                const auto& source = *children[sourceIndex(index)]->storage_;
                return source.types && source.types.get() != types.get();
            };
            for (std::size_t index = 0; index < children.size(); ++index)
            {
                if (needsRemap(index))
                {
                    const auto& source = *children[sourceIndex(index)]->storage_;
                    slot(index) =
                        detail::remapHostValue(source.value, *source.types, *types, expectedType(sourceIndex(index)));
                }
            }
            result.storage_->types = std::move(types);
            result.storage_->copyable = copyable;
            result.storage_->objectTable = objectTable;
            // Every fallible operation is complete. VmValue moves and clearing
            // the old (now shared or moved-from) transport slots cannot fail.
            for (std::size_t index = 0; index < children.size(); ++index)
            {
                auto& child = *children[sourceIndex(index)];
                if (!child.storage_->types || child.storage_->types == result.storage_->types)
                {
                    slot(index) = std::move(child.storage_->value);
                }
                child.storage_.reset();
            }
            if (type.type == ValueType::Container)
            {
                destination.containerStorage()->replaceFlat(std::move(flatKeys), std::move(flatValues));
            }
            return result;
        });
}

std::expected<VmHostValue, VmExecutionError>
VmHostValue::fromHostObject(runtime::HostObjectValue&& input,
                            std::uint32_t registeredType,
                            std::shared_ptr<const runtime::TypeSchema> types,
                            IrStructId type,
                            std::pmr::memory_resource* resource) noexcept
{
    return containVmBoundary<VmHostValue>(
        [&]() -> std::expected<VmHostValue, VmExecutionError>
        {
            if (!resource || !input || !types || type >= types->structTypes.size() ||
                input.token().type != registeredType)
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InvalidArgument}});
            }
            if (input.table()->poisoned())
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
            }
            if (input.threadAffine() && interop::requiresConcurrentHost(input.hostObjectType().executor))
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::UnsupportedType}});
            }
            const auto& definition = types->structTypes[type];
            if (definition.hostObject != input.hostObjectType() || !definition.fields.empty())
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::TypeMismatch}});
            }
            const IrTypeMetadata metadata{.type = ValueType::Struct, .structType = type};
            if (!detail::compatibleHostTypes(*types, metadata, *types, metadata))
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::TypeMismatch}});
            }
            VmHostValue result;
            result.storage_ = runtime::makeResourceObject<Storage>(resource);
            auto object = std::allocate_shared<runtime::HostObjectValue>(
                std::pmr::polymorphic_allocator<runtime::HostObjectValue>(resource));
            auto& storage = *result.storage_;
            storage.value = detail::VmValue{.type = ValueType::Struct,
                                            .initialized = true,
                                            .structType = type,
                                            .managed = detail::VmManagedPayload(resource)};
            storage.value.hostObject() = std::move(object);
            storage.types = std::move(types);
            storage.copyable = input.hostObjectType().kind == interop::HostObjectKind::Immutable;
            storage.objectTable = input.table();
            *storage.value.hostObject() = std::move(input);
            return result;
        });
}

std::expected<VmHostValue, VmExecutionError>
VmHostValue::adoptHostObject(runtime::HostObjectTable& table,
                             const runtime::HostObjectExecution* execution,
                             runtime::HostObjectDescriptor descriptor,
                             std::shared_ptr<const runtime::TypeSchema> types,
                             IrStructId type,
                             std::pmr::memory_resource* resource) noexcept
{
    return containVmBoundary<VmHostValue>(
        [&]() -> std::expected<VmHostValue, VmExecutionError>
        {
            const interop::HostObjectType ownership{descriptor.immutable ? interop::HostObjectKind::Immutable
                                                                         : interop::HostObjectKind::Unique,
                                                    descriptor.executor};
            if (!resource || !types || (execution && execution->table() != &table) ||
                type >= types->structTypes.size() || types->structTypes[type].hostObject != ownership ||
                !types->structTypes[type].fields.empty() ||
                (descriptor.threadAffine && interop::requiresConcurrentHost(descriptor.executor)))
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InvalidArgument}});
            }
            const IrTypeMetadata metadata{.type = ValueType::Struct, .structType = type};
            if (!detail::compatibleHostTypes(*types, metadata, *types, metadata))
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::TypeMismatch}});
            }
            VmHostValue result;
            result.storage_ = runtime::makeResourceObject<Storage>(resource);
            auto object = std::allocate_shared<runtime::HostObjectValue>(
                std::pmr::polymorphic_allocator<runtime::HostObjectValue>(resource));
            auto& storage = *result.storage_;
            storage.types = std::move(types);
            storage.value = detail::VmValue{.type = ValueType::Struct,
                                            .initialized = true,
                                            .structType = type,
                                            .managed = detail::VmManagedPayload(resource)};
            storage.value.hostObject() = std::move(object);
            storage.copyable = descriptor.immutable;
            storage.objectTable = &table;
            auto adopted = execution ? runtime::HostObjectValue::create(*execution, descriptor)
                                     : runtime::HostObjectValue::create(table, descriptor);
            if (!adopted)
            {
                auto kind = VmInvocationErrorKind::InvalidArgument;
                switch (adopted.error())
                {
                case runtime::HostObjectError::OutOfMemory:
                    kind = VmInvocationErrorKind::OutOfMemory;
                    break;
                case runtime::HostObjectError::ResourceLimit:
                    kind = VmInvocationErrorKind::ResourceLimitExceeded;
                    break;
                case runtime::HostObjectError::InternalFailure:
                    kind = VmInvocationErrorKind::InternalFailure;
                    break;
                default:
                    break;
                }
                return std::unexpected(VmExecutionError{VmInvocationError{.kind = kind}});
            }
            *storage.value.hostObject() = std::move(*adopted);
            return result;
        });
}

std::expected<runtime::HostObjectLease, runtime::HostObjectError>
VmHostValue::borrowHostObject(const runtime::HostObjectTable& table,
                              std::uint32_t registeredType,
                              std::uint32_t permissions,
                              const runtime::HostObjectExecution* execution,
                              runtime::HostObjectAccess access) const noexcept
{
    if (!storage_)
    {
        return std::unexpected(runtime::HostObjectError::WrongType);
    }
    const auto& value = storage_->value;
    if (value.type != ValueType::Struct || !value.hostObject())
    {
        return std::unexpected(runtime::HostObjectError::WrongType);
    }
    const auto& owner = *value.hostObject();
    if (owner.table() != &table)
    {
        return std::unexpected(runtime::HostObjectError::WrongContext);
    }
    return owner.borrow(registeredType, permissions, execution, access);
}

std::expected<std::uint64_t, runtime::HostObjectError> VmHostValue::hostObjectArraySize() const noexcept
{
    if (!storage_ || !storage_->types)
    {
        return std::unexpected(runtime::HostObjectError::WrongType);
    }
    const auto& value = storage_->value;
    const auto& types = *storage_->types;
    if ((value.type != ValueType::FixedArray && value.type != ValueType::DynamicArray) ||
        value.arrayType >= types.arrayTypes.size())
    {
        return std::unexpected(runtime::HostObjectError::WrongType);
    }
    const auto& definition = types.arrayTypes[value.arrayType];
    const auto& element = definition.element;
    if (element.type != ValueType::Struct || element.structType >= types.structTypes.size() ||
        types.structTypes[element.structType].hostObject.kind == interop::HostObjectKind::None)
    {
        return std::unexpected(runtime::HostObjectError::WrongType);
    }
    const auto* values = aggregateValues(value);
    if (!values || (value.type == ValueType::FixedArray && values->size() != definition.length))
    {
        return std::unexpected(runtime::HostObjectError::InternalFailure);
    }
    if (!std::in_range<std::uint64_t>(values->size()))
    {
        return std::unexpected(runtime::HostObjectError::ResourceLimit);
    }
    return static_cast<std::uint64_t>(values->size());
}

std::expected<runtime::HostObjectLease, runtime::HostObjectError>
VmHostValue::borrowHostObjectElement(std::uint64_t index,
                                     const runtime::HostObjectTable& table,
                                     std::uint32_t registeredType,
                                     const runtime::HostObjectExecution* execution,
                                     runtime::HostObjectAccess access) const noexcept
{
    const auto size = hostObjectArraySize();
    if (!size)
    {
        return std::unexpected(size.error());
    }
    if (index >= *size)
    {
        return std::unexpected(runtime::HostObjectError::InternalFailure);
    }
    const auto& source = storage_->value;
    const auto& value = (*aggregateValues(std::as_const(source)))[static_cast<std::size_t>(index)];
    const auto& element = storage_->types->arrayTypes[source.arrayType].element;
    if (value.type != ValueType::Struct || value.structType != element.structType || !value.hostObject())
    {
        return std::unexpected(runtime::HostObjectError::InternalFailure);
    }
    const auto& owner = *value.hostObject();
    if (owner.table() != &table)
    {
        return std::unexpected(runtime::HostObjectError::WrongContext);
    }
    return owner.borrow(registeredType, runtime::kHostRead, execution, access);
}

bool VmHostValue::isCopyable() const noexcept
{
    return !storage_ || storage_->copyable;
}

bool VmHostValue::isTransferable() const noexcept
{
    return !storage_ || storage_->copyable || !storage_->borrowed;
}

std::expected<runtime::HostObjectLease, runtime::HostObjectError>
VmHostValue::borrowHostObjectPath(std::span<const std::uint64_t> path,
                                  IrStructId nominal,
                                  const runtime::HostObjectTable& table,
                                  std::uint32_t registeredType,
                                  const runtime::HostObjectExecution* execution,
                                  runtime::HostObjectAccess access) const noexcept
{
    if (!storage_ || !storage_->types || storage_->objectTable != &table)
    {
        return std::unexpected(runtime::HostObjectError::WrongContext);
    }
    const auto& types = *storage_->types;
    const auto* value = &storage_->value;
    for (const auto index : path)
    {
        IrTypeMetadata expected;
        const VmValue* selected = nullptr;
        if (value->type == ValueType::Container)
        {
            if (value->containerType >= types.containerTypes.size() || !value->containerStorage() ||
                value->containerStorage()->kind() != ContainerKind::FlatMap ||
                index >= value->containerStorage()->size())
            {
                return std::unexpected(runtime::HostObjectError::InternalFailure);
            }
            expected = types.containerTypes[value->containerType].value;
            selected = &value->containerStorage()->flatMapped()[static_cast<std::size_t>(index)];
        }
        else
        {
            const auto* values = aggregateValues(*value);
            if (!values || index >= values->size())
            {
                return std::unexpected(runtime::HostObjectError::InternalFailure);
            }
            if (value->type == ValueType::Struct)
            {
                if (value->structType >= types.structTypes.size())
                {
                    return std::unexpected(runtime::HostObjectError::WrongType);
                }
                const auto& structure = types.structTypes[value->structType];
                if (structure.hostObject.kind != interop::HostObjectKind::None || index >= structure.fields.size() ||
                    values->size() != structure.fields.size())
                {
                    return std::unexpected(runtime::HostObjectError::WrongType);
                }
                expected = structure.fields[static_cast<std::size_t>(index)];
            }
            else if (value->type == ValueType::FixedArray || value->type == ValueType::DynamicArray)
            {
                if (value->arrayType >= types.arrayTypes.size())
                {
                    return std::unexpected(runtime::HostObjectError::WrongType);
                }
                const auto& array = types.arrayTypes[value->arrayType];
                if (!array.dynamic && values->size() != array.length)
                {
                    return std::unexpected(runtime::HostObjectError::InternalFailure);
                }
                expected = array.element;
            }
            else
            {
                return std::unexpected(runtime::HostObjectError::WrongType);
            }
            selected = &(*values)[static_cast<std::size_t>(index)];
        }
        if (detail::valueMetadata(*selected) != expected)
        {
            return std::unexpected(runtime::HostObjectError::WrongType);
        }
        value = selected;
    }
    if (value->type != ValueType::Struct || value->structType != nominal || !value->hostObject() ||
        nominal >= types.structTypes.size() ||
        types.structTypes[nominal].hostObject.kind == interop::HostObjectKind::None)
    {
        return std::unexpected(runtime::HostObjectError::WrongType);
    }
    return value->hostObject()->borrow(registeredType, runtime::kHostRead, execution, access);
}

std::expected<VmCallValue, VmExecutionError> VmHostValue::scalar() const noexcept
{
    return containVmBoundary<VmCallValue>(
        [&]() -> std::expected<VmCallValue, VmExecutionError>
        {
            const runtime::ScopedFloatingEnvironment floating;
            if (!floating.valid())
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
            }
            if (!storage_)
            {
                return VmCallValue{};
            }
            if (storage_->value.enumType != kInvalidIrEnumId || storage_->value.structType != kInvalidIrStructId ||
                storage_->value.arrayType != kInvalidIrArrayId ||
                storage_->value.containerType != kInvalidIrContainerId)
            {
                return std::unexpected(
                    VmExecutionError{invocationError(VmInvocationErrorKind::InvalidArgument,
                                                     "opaque nominal/aggregate value is not a primitive scalar")});
            }
            auto result = exportCallValue(storage_->value);
            if (!result)
            {
                return std::unexpected(VmExecutionError{std::move(result.error())});
            }
            return std::move(*result);
        });
}

std::expected<VmHostValue, VmExecutionError> VmHostValue::clone() const noexcept
{
    return containVmBoundary<VmHostValue>(
        [&]() -> std::expected<VmHostValue, VmExecutionError>
        {
            if (!isCopyable())
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InvalidArgument}});
            }
            VmHostValue result;
            if (storage_)
            {
                result.storage_ = runtime::makeResourceObject<Storage>(storage_.get_deleter().resource, *storage_);
            }
            return result;
        });
}

std::expected<VmHostValue, VmExecutionError>
VmExecutionSession::invokeHost(std::size_t publicIndex,
                               std::span<VmHostValue> arguments,
                               FunctionKind expectedKind,
                               const runtime::ScopedFloatingEnvironment* hostEnvironment,
                               VmGeneratorConsumer generator) noexcept
{
    return detail::withVmFloatingEnvironment<VmHostValue>(
        impl_ ? &impl_->local.poisoned : nullptr,
        [&](const runtime::ScopedFloatingEnvironment& localFloating) -> std::expected<VmHostValue, VmExecutionError>
        {
            const auto& floating = hostEnvironment ? *hostEnvironment : localFloating;
            if (!floating.valid())
            {
                return std::unexpected(
                    VmExecutionError{VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
            }
            if (!impl_ || !impl_->executable || publicIndex >= impl_->executable->publicFunctions.size())
            {
                return std::unexpected(VmExecutionError{
                    invocationError(VmInvocationErrorKind::InvalidArgument, "invalid public callable")});
            }
            const auto& program = *impl_->executable;
            const auto& exposed = program.publicFunctions[publicIndex];
            const bool iterating = expectedKind == FunctionKind::Generator && generator.consume;
            if ((!iterating && expectedKind != FunctionKind::Ordinary && expectedKind != FunctionKind::Async) ||
                exposed.executionKind != expectedKind || (generator.consume && !iterating))
            {
                return std::unexpected(VmExecutionError{
                    invocationError(VmInvocationErrorKind::UnsupportedType,
                                    "public callable kind does not match the host invocation contract")});
            }
            const auto& function = program.functions[exposed.function];
            if (exposed.arguments.size() != arguments.size())
            {
                return std::unexpected(VmExecutionError{
                    invocationError(VmInvocationErrorKind::InvalidArgument, "public argument count mismatch")});
            }
            impl_->ensureHostTypes();
            static const runtime::TypeSchema primitiveTypes(std::pmr::new_delete_resource());
            std::pmr::vector<VmValue> imported(impl_->memoryResource);
            imported.reserve(arguments.size());
            bool hasReferences = false;
            for (std::size_t i = 0; i < arguments.size(); ++i)
            {
                const auto& argument = exposed.arguments[i];
                hasReferences |= argument.mode != BytecodePublicArgumentMode::Value;
                const auto* storage = arguments[i].storage_.get();
                if (storage && storage->objectTable && storage->objectTable != impl_->hostObjects)
                {
                    return std::unexpected(VmExecutionError{invocationError(
                        VmInvocationErrorKind::TypeMismatch, "host object belongs to a different execution context")});
                }
                if (!arguments[i].isCopyable() && argument.mode == BytecodePublicArgumentMode::Value)
                {
                    return std::unexpected(VmExecutionError{
                        invocationError(VmInvocationErrorKind::InvalidArgument,
                                        "borrowed host invocation cannot copy unique object ownership")});
                }
                if (!storage || !storage->value.initialized ||
                    !detail::compatibleHostTypes(storage->types ? *storage->types : primitiveTypes,
                                                 detail::valueMetadata(storage->value),
                                                 *impl_->hostTypes,
                                                 argument.type))
                {
                    return std::unexpected(VmExecutionError{invocationError(
                        VmInvocationErrorKind::TypeMismatch, "public argument has a different exact type")});
                }
                imported.push_back(detail::remapHostValue(storage->value,
                                                          storage->types ? *storage->types : primitiveTypes,
                                                          *impl_->hostTypes,
                                                          argument.type));
            }
            std::pmr::vector<VmValue*> referents(impl_->memoryResource);
            std::pmr::vector<VmValue> parameters(impl_->memoryResource);
            if (!hasReferences)
            {
                parameters.swap(imported);
            }
            else
            {
                referents.resize(arguments.size(), nullptr);
                parameters.reserve(arguments.size());
                for (std::size_t i = 0; i < arguments.size(); ++i)
                {
                    const auto mode = exposed.arguments[i].mode;
                    if (mode == BytecodePublicArgumentMode::Value)
                    {
                        parameters.push_back(std::move(imported[i]));
                    }
                    else
                    {
                        const auto reg = function.parameterRegisters[i];
                        parameters.push_back(
                            VmValue{.type = ValueType::Reference,
                                    .initialized = true,
                                    .referenceType = program.registerReferenceTypes[reg],
                                    .referenceFrame = static_cast<std::size_t>(-2),
                                    .referenceStorage = static_cast<std::uint32_t>(i),
                                    .managed = detail::VmManagedPayload::forReference(impl_->memoryResource)});
                        parameters.back().scalar.setReferenceOwner(nullptr);
                        referents[i] = &imported[i];
                    }
                }
            }
            VmHostValue result;
            if (!iterating && exposed.returnType.type != ValueType::Void)
            {
                result.storage_ = runtime::makeResourceObject<VmHostValue::Storage>(impl_->memoryResource);
            }
            // All boundary conversion/allocation succeeds before any carrier can
            // change. Mutable ref slots are the live referents, so even a later
            // trap/OOM preserves completed writes without fallible copy-back.
            for (std::size_t i = 0; i < arguments.size(); ++i)
            {
                if (exposed.arguments[i].mode == BytecodePublicArgumentMode::MutableReference ||
                    exposed.arguments[i].mode == BytecodePublicArgumentMode::MutableReceiver)
                {
                    arguments[i].storage_->value = std::move(imported[i]);
                    arguments[i].storage_->types = impl_->hostTypes;
                    arguments[i].storage_->copyable = !impl_->hostOwnership.containsUnique(exposed.arguments[i].type);
                    arguments[i].storage_->objectTable =
                        impl_->hostOwnership.containsHost(exposed.arguments[i].type) ? impl_->hostObjects : nullptr;
                    referents[i] = &arguments[i].storage_->value;
                }
            }
            runtime::ResourceVector<RuntimeStackFrame> trapStack{
                runtime::ResourceAllocator<RuntimeStackFrame>(impl_->memoryResource)};
            struct Delivery
            {
                Impl& vm;
                VmGeneratorConsumer consumer;
                IrTypeMetadata type;
            } delivery{*impl_, generator, exposed.returnType};
            const Impl::GeneratorConsumer consume{
                &delivery,
                [](void* raw, VmValue&& value, const runtime::HostObjectExecution* objects) noexcept
                {
                    auto& sink = *static_cast<Delivery*>(raw);
                    return containVmBoundary<bool>(
                        [&]() -> std::expected<bool, VmExecutionError>
                        {
                            if (!matchesMetadata(value, sink.type))
                            {
                                return std::unexpected(VmExecutionError{
                                    VmInvocationError{.kind = VmInvocationErrorKind::InternalFailure}});
                            }
                            if (sink.consumer.consumeScalar && value.type != ValueType::String &&
                                value.enumType == kInvalidIrEnumId && value.structType == kInvalidIrStructId &&
                                value.arrayType == kInvalidIrArrayId && value.containerType == kInvalidIrContainerId)
                            {
                                const auto bits =
                                    value.type == ValueType::F32
                                        ? std::bit_cast<std::uint32_t>(static_cast<float>(value.scalar.floating()))
                                        : value.scalar.unsignedInteger();
                                return sink.consumer.consumeScalar(sink.consumer.state, value.type, bits, objects);
                            }
                            VmHostValue element;
                            element.storage_ =
                                runtime::makeResourceObject<VmHostValue::Storage>(sink.vm.memoryResource);
                            element.storage_->value = std::move(value);
                            element.storage_->types = sink.vm.hostTypes;
                            element.storage_->copyable = !sink.vm.hostOwnership.containsUnique(sink.type);
                            element.storage_->objectTable =
                                sink.vm.hostOwnership.containsHost(sink.type) ? sink.vm.hostObjects : nullptr;
                            return sink.consumer.consume(sink.consumer.state, std::move(element), objects);
                        });
                }};
            auto executed = impl_->execute(
                exposed.function, parameters, trapStack, floating, referents, iterating ? &consume : nullptr);
            if (!executed)
            {
                return std::unexpected(
                    enrichExecutionError(program, std::move(executed.error()), std::move(trapStack)));
            }
            if (iterating)
            {
                return result;
            }
            if (!matchesMetadata(*executed, exposed.returnType))
            {
                return std::unexpected(VmExecutionError{
                    invocationError(VmInvocationErrorKind::InternalFailure, "public return type invariant failed")});
            }
            if (result.storage_)
            {
                result.storage_->value = std::move(*executed);
                result.storage_->types = impl_->hostTypes;
                result.storage_->copyable = !impl_->hostOwnership.containsUnique(exposed.returnType);
                result.storage_->objectTable =
                    impl_->hostOwnership.containsHost(exposed.returnType) ? impl_->hostObjects : nullptr;
            }
            return result;
        });
}

std::expected<VmCallValue, VmExecutionError> VmExecutionSession::invoke(IrFunctionId functionId,
                                                                        std::span<const VmCallValue> arguments) noexcept
{
    return detail::withVmFloatingEnvironment<VmCallValue>(
        impl_ ? &impl_->local.poisoned : nullptr,
        [&](const runtime::ScopedFloatingEnvironment& floatingEnvironment)
            -> std::expected<VmCallValue, VmExecutionError>
        {
            if (impl_ == nullptr || impl_->executable == nullptr)
            {
                return std::unexpected(VmExecutionError{invocationError(VmInvocationErrorKind::InvalidArgument,
                                                                        "VM execution session is not initialized")});
            }
            const BytecodeProgram& program = *impl_->executable;
            if (functionId >= program.functions.size())
            {
                return std::unexpected(
                    VmExecutionError{invocationError(VmInvocationErrorKind::InvalidArgument,
                                                     "VM invocation function ID is outside the executable program")});
            }
            if (functionId == program.initializerFunction)
            {
                return std::unexpected(VmExecutionError{invocationError(
                    VmInvocationErrorKind::InvalidArgument, "the program initializer cannot be invoked explicitly")});
            }

            const BytecodeFunction& function = program.functions[functionId];
            if (function.concurrency && function.concurrency->kind != FunctionKind::Ordinary)
            {
                return std::unexpected(VmExecutionError{invocationError(
                    VmInvocationErrorKind::InvalidArgument, "VM scalar invocation requires an ordinary function")});
            }
            if (function.parameterRegisters.size() != arguments.size())
            {
                return std::unexpected(
                    VmExecutionError{invocationError(VmInvocationErrorKind::InvalidArgument,
                                                     "VM invocation argument count does not match the function")});
            }
            if (!isSupportedCallType(function.returnType))
            {
                return std::unexpected(
                    VmExecutionError{invocationError(VmInvocationErrorKind::UnsupportedType,
                                                     "VM invocation does not yet support result type '" +
                                                         std::string(valueTypeName(function.returnType)) + "'")});
            }

            const bool hasSingleArgument = arguments.size() == 1;
            std::optional<VmValue> singleArgument;
            // Only temporary value slots use local storage. Imported managed
            // payloads keep the session resource through execution and export.
            InitialStorageResource<VmValue, 4> argumentResource(impl_->memoryResource);
            ResourceVector<VmValue> importedArguments{runtime::ResourceAllocator<VmValue>(&argumentResource)};
            if (!hasSingleArgument)
            {
                importedArguments.reserve(arguments.size());
            }
            for (std::size_t index = 0; index < arguments.size(); ++index)
            {
                const IrRegister parameter = function.parameterRegisters[index];
                if (parameter >= program.registerTypes.size())
                {
                    return std::unexpected(VmExecutionError{invocationError(
                        VmInvocationErrorKind::InvalidProgram, "VM function contains an invalid parameter register")});
                }
                auto imported =
                    importCallValue(arguments[index], program.registerTypes[parameter], impl_->memoryResource);
                if (!imported)
                {
                    return std::unexpected(VmExecutionError{std::move(imported.error())});
                }
                const IrEnumId enumType = program.registerEnumTypes[parameter];
                if (enumType != kInvalidIrEnumId)
                {
                    if (enumType >= program.enumTypes.size() ||
                        program.enumTypes[enumType].underlyingType != imported->type)
                    {
                        return std::unexpected(
                            VmExecutionError{invocationError(VmInvocationErrorKind::InvalidProgram,
                                                             "VM function parameter contains invalid enum metadata")});
                    }
                    if (!program.enumTypes[enumType].containsValue(integerValueBits(*imported)))
                    {
                        return std::unexpected(VmExecutionError{
                            invocationError(VmInvocationErrorKind::InvalidArgument,
                                            program.enumTypes[enumType].isFlags
                                                ? "VM invocation flags argument contains an undeclared bit"
                                                : "VM invocation enum argument is not a declared member")});
                    }
                }
                imported->enumType = enumType;
                imported->structType = program.registerStructTypes[parameter];
                imported->arrayType = program.registerArrayTypes[parameter];
                imported->containerType = program.registerContainerTypes[parameter];
                imported->referenceType = program.registerReferenceTypes[parameter];
                if (hasSingleArgument)
                {
                    singleArgument.emplace(std::move(*imported));
                }
                else
                {
                    importedArguments.push_back(std::move(*imported));
                }
            }

            runtime::ResourceVector<RuntimeStackFrame> trapStack{
                runtime::ResourceAllocator<RuntimeStackFrame>(impl_->memoryResource)};
            const std::span<const VmValue> values = singleArgument ? std::span<const VmValue>(&*singleArgument, 1)
                                                                   : std::span<const VmValue>(importedArguments);
            auto executed = impl_->execute(functionId, values, trapStack, floatingEnvironment);
            if (!executed)
            {
                return std::unexpected(
                    enrichExecutionError(program, std::move(executed.error()), std::move(trapStack)));
            }
            if (executed->type != function.returnType || executed->enumType != function.returnEnumType ||
                executed->structType != function.returnStructType || executed->arrayType != function.returnArrayType ||
                executed->containerType != function.returnContainerType)
            {
                return std::unexpected(VmExecutionError{
                    invocationError(VmInvocationErrorKind::InvalidProgram,
                                    "VM invocation result does not match the function return metadata")});
            }
            if (function.returnEnumType != kInvalidIrEnumId &&
                (function.returnEnumType >= program.enumTypes.size() ||
                 !program.enumTypes[function.returnEnumType].containsValue(integerValueBits(*executed))))
            {
                return std::unexpected(
                    VmExecutionError{invocationError(VmInvocationErrorKind::InvalidProgram,
                                                     "VM invocation produced a value outside its enum return domain")});
            }
            auto exported = exportCallValue(*executed);
            if (!exported)
            {
                return std::unexpected(VmExecutionError{std::move(exported.error())});
            }
            return std::move(*exported);
        });
}

std::expected<std::int32_t, VmExecutionError>
VmExecutionSession::runEntry(std::span<const std::string_view> arguments) noexcept
{
    return detail::withVmFloatingEnvironment<std::int32_t>(
        impl_ ? &impl_->local.poisoned : nullptr,
        [&](const runtime::ScopedFloatingEnvironment& floatingEnvironment)
            -> std::expected<std::int32_t, VmExecutionError>
        {
            if (impl_ == nullptr || impl_->executable == nullptr)
            {
                return std::unexpected(VmExecutionError{invocationError(VmInvocationErrorKind::InvalidArgument,
                                                                        "VM execution session is not initialized")});
            }
            const BytecodeProgram& program = *impl_->executable;
            if (program.entryFunction >= program.functions.size())
            {
                return std::unexpected(VmExecutionError{
                    invocationError(VmInvocationErrorKind::InvalidProgram, "program entry function is invalid")});
            }
            const BytecodeFunction& entry = program.functions[program.entryFunction];
            if (entry.returnType != ValueType::I32)
            {
                return std::unexpected(VmExecutionError{invocationError(VmInvocationErrorKind::InvalidProgram,
                                                                        "program entry function does not return i32")});
            }

            std::optional<VmValue> importedArgument;
            if (entry.parameterRegisters.empty())
            {
                if (!arguments.empty())
                {
                    return std::unexpected(
                        VmExecutionError{invocationError(VmInvocationErrorKind::InvalidArgument,
                                                         "parameterless entry function does not accept arguments")});
                }
            }
            else if (entry.parameterRegisters.size() == 1)
            {
                const IrRegister parameter = entry.parameterRegisters.front();
                if (parameter >= program.registerTypes.size() ||
                    program.registerTypes[parameter] != ValueType::DynamicArray ||
                    program.registerArrayTypes[parameter] >= program.arrayTypes.size())
                {
                    return std::unexpected(VmExecutionError{invocationError(
                        VmInvocationErrorKind::InvalidProgram, "entry argument register is not string[]")});
                }
                const IrArrayId arrayId = program.registerArrayTypes[parameter];
                const BytecodeArrayType& arrayType = program.arrayTypes[arrayId];
                if (!arrayType.dynamic || arrayType.element.type != ValueType::String)
                {
                    return std::unexpected(VmExecutionError{invocationError(
                        VmInvocationErrorKind::InvalidProgram, "entry argument register is not string[]")});
                }

                auto& argumentArray = importedArgument.emplace();
                argumentArray.type = ValueType::DynamicArray;
                argumentArray.arrayType = arrayId;
                argumentArray.dynamicArray() = std::allocate_shared<VmArrayStorage>(
                    std::pmr::polymorphic_allocator<VmArrayStorage>(impl_->memoryResource), impl_->memoryResource);
                argumentArray.dynamicArray()->values.reserve(arguments.size());
                for (const std::string_view argument : arguments)
                {
                    if (!unicode::isValidUtf8(argument))
                    {
                        return std::unexpected(VmExecutionError{invocationError(VmInvocationErrorKind::InvalidArgument,
                                                                                "entry argument is not valid UTF-8")});
                    }
                    auto& value = argumentArray.dynamicArray()->values.emplace_back();
                    value.type = ValueType::String;
                    value.stringValue() = makeString(impl_->memoryResource, argument);
                    value.initialized = true;
                }
                argumentArray.initialized = true;
            }
            else
            {
                return std::unexpected(VmExecutionError{invocationError(
                    VmInvocationErrorKind::InvalidProgram, "entry function has an invalid parameter list")});
            }

            runtime::ResourceVector<RuntimeStackFrame> trapStack{
                runtime::ResourceAllocator<RuntimeStackFrame>(impl_->memoryResource)};
            const auto values =
                importedArgument ? std::span<const VmValue>(&*importedArgument, 1) : std::span<const VmValue>{};
            auto executed = impl_->execute(program.entryFunction, values, trapStack, floatingEnvironment);
            if (!executed)
            {
                return std::unexpected(
                    enrichExecutionError(program, std::move(executed.error()), std::move(trapStack)));
            }
            if (executed->type != ValueType::I32 || !executed->initialized)
            {
                return std::unexpected(VmExecutionError{invocationError(VmInvocationErrorKind::InvalidProgram,
                                                                        "entry function produced an invalid result")});
            }
            return static_cast<std::int32_t>(executed->scalar.signedInteger());
        });
}

std::expected<std::int32_t, RuntimeTrap> VirtualMachine::run(const BytecodeProgram& program,
                                                             std::span<const std::string_view> arguments) const noexcept
{
    return containLegacyVmBoundary(
        [&]() -> std::expected<std::int32_t, RuntimeTrap>
        {
            auto session = VmExecutionSession::create(program);
            if (!session)
            {
                if (auto* runtimeTrap = std::get_if<RuntimeTrap>(&session.error()))
                {
                    return std::unexpected(std::move(*runtimeTrap));
                }
                return std::unexpected(
                    invocationErrorAsLegacyTrap(program, std::move(std::get<VmInvocationError>(session.error()))));
            }

            const std::span<const std::string_view> legacyArguments =
                program.entryFunction < program.functions.size() &&
                        program.functions[program.entryFunction].parameterRegisters.empty()
                    ? std::span<const std::string_view>{}
                    : arguments;
            auto result = session->runEntry(legacyArguments);
            if (result)
            {
                return *result;
            }
            if (auto* runtimeTrap = std::get_if<RuntimeTrap>(&result.error()))
            {
                return std::unexpected(std::move(*runtimeTrap));
            }
            return std::unexpected(
                invocationErrorAsLegacyTrap(program, std::move(std::get<VmInvocationError>(result.error()))));
        });
}

} // namespace litrity
