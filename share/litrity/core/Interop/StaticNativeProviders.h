#pragma once

#include "Interop/NativeCall.h"

namespace litrity::interop
{
struct StaticNativeProviderEntry
{
    std::string_view provider;
    std::string_view declaration;
    std::expected<NativeCall, NativeCallError> (*connect)(const NativeBinding&) noexcept = nullptr;
    std::string_view target;
    NativeLanguageLinkage languageLinkage = NativeLanguageLinkage::Unspecified;
    NativeLanguageLinkage releaseLanguageLinkage = NativeLanguageLinkage::Unspecified;
    NativeThreading threading = NativeThreading::Caller;
};

// Compiler-private build-root table. The CLI supplies a definition at link time;
// there is no runtime registration, loading, scripting context or public SDK.
[[nodiscard]] std::span<const StaticNativeProviderEntry> linkedNativeProviders() noexcept;

[[nodiscard]] std::expected<std::vector<NativeCall>, NativeCallError>
connectStaticNativeProviders(std::span<const NativeBinding> bindings,
                             std::span<const StaticNativeProviderEntry> providers) noexcept;
}
