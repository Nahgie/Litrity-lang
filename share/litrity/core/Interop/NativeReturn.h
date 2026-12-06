#pragma once

#include <cstdint>

namespace litrity::interop
{
enum class NativeReturnOwnership : std::uint8_t
{
    None,
    Borrowed,
    Owned,
};

inline constexpr std::uint32_t kMaximumNativeReturnCodeUnits = std::uint64_t{16} * std::uint64_t{1024} * 1024U;

// Compiler-private process-local frame. A text adapter receives its address in
// the initial scalar result slot; scalar adapters retain an ordinary result slot.
// The callback is selected from verified result metadata. Its byte pointer
// aliases either UTF-8 char storage or native-order UTF-16 char16_t storage;
// the count excludes the terminator and is measured in the declared code units.
// Copy owns a staged value and returns 0/success, 1/invalid text, 2/OOM,
// 3/resource limit or 8/internal failure. Release is fixed in the compiled adapter.
struct NativeTextResultSink
{
    void* state = nullptr;
    std::int32_t (*copy)(void*, const char*, std::uint64_t) noexcept = nullptr;
};
}
