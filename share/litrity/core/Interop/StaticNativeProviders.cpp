#include "Interop/StaticNativeProviders.h"
#include "Interop/NativeCallFailure.h"

#include <algorithm>
#include <tuple>

namespace litrity::interop
{
std::expected<std::vector<NativeCall>, NativeCallError>
connectStaticNativeProviders(std::span<const NativeBinding> bindings,
                             std::span<const StaticNativeProviderEntry> providers) noexcept
{
    return detail::contain<std::vector<NativeCall>>(
        [&]() -> std::expected<std::vector<NativeCall>, NativeCallError>
        {
            if (bindings.empty())
            {
                return std::vector<NativeCall>{};
            }
            if (bindings.size() > kMaximumNativeDeclarations || providers.size() > kMaximumNativeDeclarations)
            {
                return std::unexpected(NativeCallError{NativeCallErrorKind::ResourceLimit});
            }
            const auto key = [](const StaticNativeProviderEntry* entry)
            {
                return std::tie(entry->provider, entry->declaration);
            };
            std::vector<const StaticNativeProviderEntry*> index;
            index.reserve(providers.size());
            for (const auto& provider : providers)
            {
                if (!provider.connect || provider.provider.empty() || provider.declaration.empty() ||
                    provider.target.empty() ||
                    (provider.languageLinkage != NativeLanguageLinkage::C &&
                     provider.languageLinkage != NativeLanguageLinkage::Cpp) ||
                    (provider.threading != NativeThreading::Caller &&
                     provider.threading != NativeThreading::Concurrent))
                {
                    return std::unexpected(NativeCallError{NativeCallErrorKind::InvalidArgument});
                }
                index.push_back(&provider);
            }
            std::ranges::sort(index, {}, key);
            if (std::ranges::adjacent_find(index, {}, key) != index.end())
            {
                return std::unexpected(NativeCallError{NativeCallErrorKind::SignatureMismatch});
            }
            std::vector<NativeCall> connections;
            connections.reserve(bindings.size());
            for (const auto& binding : bindings)
            {
                const auto desired =
                    std::tuple(std::string_view(binding.provider), std::string_view(binding.declarationIdentity));
                const auto found = std::ranges::lower_bound(index, desired, {}, key);
                if (found == index.end() || key(*found) != desired)
                {
                    return std::unexpected(NativeCallError{NativeCallErrorKind::MissingSymbol});
                }
                if (binding.target != (*found)->target || binding.languageLinkage != (*found)->languageLinkage ||
                    binding.releaseLanguageLinkage != (*found)->releaseLanguageLinkage ||
                    (binding.threading == NativeThreading::Concurrent &&
                     (*found)->threading != NativeThreading::Concurrent))
                {
                    return std::unexpected(NativeCallError{NativeCallErrorKind::SignatureMismatch});
                }
                auto connected = (*found)->connect(binding);
                if (!connected)
                {
                    return std::unexpected(std::move(connected.error()));
                }
                if (connected->binding() != binding)
                {
                    return std::unexpected(NativeCallError{NativeCallErrorKind::SignatureMismatch});
                }
                connections.push_back(std::move(*connected));
            }
            return connections;
        });
}
}
