#pragma once

#include "VM/FrameRegisters.h"
#include "VM/QuickeningPolicy.h"
#include "VM/VirtualMachine.h"

#include <array>
#include <cstdint>
#include <limits>

namespace litrity::detail
{
struct QuickenedInstruction;
using QuickenedHandler = std::expected<void, RuntimeTrap> (*)(const QuickenedInstruction&,
                                                              FrameRegisters&,
                                                              SourceRange);

// Only local offsets and a closed set of internal handlers. Never serialized,
// never a host/code pointer supplied by a file. Unsupported opcodes keep a null
// handler and execute the original interpreter instruction at the same offset.
struct QuickenedInstruction
{
    QuickenedHandler handler = nullptr;
    std::uint32_t result = 0;
    std::uint32_t first = 0;
    std::uint32_t second = 0;
};

// Bound to the same immutable, verified program borrowed by a VM session.
// Published slots never move or evict while frames may retain spans. Rejected
// empty slots may be reused when the directory fills. Teardown releases
// everything with the session. Failed optional allocation disables promotion,
// but does not invalidate existing frames or prevent portable execution.
class QuickeningState
{
public:
    QuickeningState(std::pmr::memory_resource* resource, QuickeningOptions options) noexcept
        : resource_(resource)
        , options_(options)
    {
    }

    [[nodiscard]] std::span<const QuickenedInstruction> observe(const BytecodeProgram& program, IrFunctionId function);

    void recordExecution() noexcept
    {
        if (statistics_.executedInstructions != std::numeric_limits<std::uint64_t>::max())
        {
            ++statistics_.executedInstructions;
        }
    }

    [[nodiscard]] QuickeningStatistics statistics() const noexcept
    {
        return statistics_;
    }

private:
    struct Heat
    {
        IrFunctionId function = kInvalidIrFunctionId;
        std::uint32_t heat = 0;
    };

    struct Slot : Heat
    {
        bool fallback = false;
        runtime::ResourceVector<QuickenedInstruction> instructions;
    };

    struct Cache
    {
        explicit Cache(std::pmr::memory_resource* resource)
        {
            for (auto& slot : slots)
            {
                slot.instructions = runtime::ResourceVector<QuickenedInstruction>(
                    runtime::ResourceAllocator<QuickenedInstruction>(resource));
            }
        }

        std::array<Slot, 64> slots;
    };

    std::pmr::memory_resource* resource_;
    QuickeningOptions options_;
    QuickeningStatistics statistics_;
    runtime::ResourceObject<Cache> cache_;
    std::array<Heat, 2> firstFunctions_;
    bool promotionDisabled_ = false;
};
}
