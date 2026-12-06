#pragma once

#include "Compiler/NativeTypes.h"
#include "Cpp/CppEmitter.h"
#include "Cpp/CppExports.h"
#include "Cpp/NativeReferenceEmitter.h"
#include "Cpp/NativeBufferEmitter.h"

#include <algorithm>
#include <bit>
#include <iterator>
#include <string_view>
#include <utility>

namespace litrity::cpp_detail
{
struct NativeMacroGroup
{
    std::size_t macroOffset = 0;
    std::size_t macroCount = 0;
    std::size_t headerOffset = 0;
    std::size_t headerCount = 0;
    std::size_t bindingOffset = 0;
    std::size_t bindingCount = 0;
    std::size_t environment = 0;
};

struct NativeHeaderChoice
{
    std::size_t index = 0;
    std::size_t group = 0;
    std::uint64_t hash = 0;
};

struct NativeBindingChoice
{
    std::size_t index = 0;
    std::size_t group = 0;
};

// Exact declarations and call-scoped text use the original header. An exact
// function-pointer cast resolves overloads and rejects stale C++ types at
// development compilation; width checks reject a mismatched prepared target.
template <typename Writer> class NativeEmitter
{
public:
    explicit NativeEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    [[nodiscard]] bool supported()
    {
        const auto& bindings = writer_.program_.nativeBindings();
        if (bindings.empty())
        {
            return true;
        }
        const auto headers = this->headers();
        const auto origins = writer_.program_.nativeHeaders();
        if (headers.empty() || origins.empty())
        {
            return false;
        }
        for (std::size_t index = 1; index < headers.size(); ++index)
        {
            if (!sameEnvironment(0, index))
            {
                writer_.nativeMacroHeader_ = 0;
                break;
            }
        }
        if (headers.size() == 1)
        {
            if (origins.size() != 1 ||
                localProvider(origins[0].provider) != interop::nativeHeaderProvider(headers[0]) ||
                std::string_view(origins[0].include) != headers[0].include || !validHeader(headers[0]))
            {
                return false;
            }
            for (const auto& binding : bindings)
            {
                const auto provider = localProvider(binding.provider);
                if (cancelled() || !supportedBinding(binding) || provider.empty() ||
                    provider != interop::nativeHeaderProvider(headers[0]) ||
                    (binding.threading == interop::NativeThreading::Concurrent &&
                     headers[0].threading != interop::NativeThreading::Concurrent))
                {
                    return false;
                }
            }
            return selectMacros();
        }
        return selectHeaders() && selectMacros();
    }

private:
    [[nodiscard]] bool compiledHeaders() const noexcept
    {
        return !writer_.program_.nativeConfigurations().empty();
    }

    [[nodiscard]] std::span<const interop::NativeHeaderConfiguration> headers() const noexcept
    {
        return compiledHeaders() ? writer_.program_.nativeConfigurations() : writer_.options_.nativeHeaders;
    }

    [[nodiscard]] std::size_t providerPrefixBytes() const noexcept
    {
        return compiledHeaders() ? 0 : writer_.options_.nativeProject.size() + 2;
    }

    [[nodiscard]] bool sameEnvironment(std::size_t left, std::size_t right) const noexcept
    {
        if (!compiledHeaders())
        {
            return true;
        }
        const auto& first = headers()[left];
        const auto& second = headers()[right];
        const auto project = [](std::string_view provider)
        {
            return provider.substr(0, provider.find("::"));
        };
        return project(first.provider) == project(second.provider) &&
               first.includeDirectories == second.includeDirectories &&
               first.systemIncludeDirectories == second.systemIncludeDirectories;
    }

    [[nodiscard]] bool supportedBinding(const interop::NativeBinding& binding) noexcept
    {
        if (binding.callingConvention != 1 ||
            (binding.result > interop::NativeValueType::F64 && !interop::nativeReturnedTextType(binding.result)))
        {
            return false;
        }
        if (interop::nativeReturnedTextType(binding.result))
        {
            writer_.hasNativeTextResults_ = true;
            writer_.hasManaged_ = true;
        }
        bool textScratch = false;
        std::size_t references = 0;
        for (const auto type : binding.parameters)
        {
            if (type > interop::NativeValueType::F64)
            {
                if (interop::nativeBufferType(type))
                {
                    writer_.hasNativeBuffers_ = true;
                    writer_.hasManaged_ = true;
                    continue;
                }
                if (interop::nativeReferenceType(type))
                {
                    writer_.hasNativeReferences_ = true;
                    ++references;
                    continue;
                }
                if (!interop::nativeTextType(type))
                {
                    return false;
                }
                textScratch |= type != interop::NativeValueType::Utf8Text;
            }
        }
        if (references > 8)
        {
            writer_.hasManaged_ = true;
        }
        if (textScratch)
        {
            writer_.hasNativeTextScratch_ = true;
            writer_.hasManaged_ = true;
        }
        for (const auto& length : binding.lengths)
        {
            if (!interop::nativeTextType(binding.parameters[length.source]) &&
                !interop::nativeBufferType(binding.parameters[length.source]))
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool selectHeaders()
    {
        const auto headers = this->headers();
        const auto origins = writer_.program_.nativeHeaders();
        for (const auto& binding : writer_.program_.nativeBindings())
        {
            if (cancelled())
            {
                return false;
            }
            if (!supportedBinding(binding))
            {
                return false;
            }
            const auto provider = localProvider(binding.provider);
            if (provider.empty() || !std::ranges::binary_search(origins,
                                                                std::string_view(binding.provider),
                                                                {},
                                                                [](const IrNativeHeader& origin)
                                                                {
                                                                    return std::string_view(origin.provider);
                                                                }))
            {
                return false;
            }
        }
        for (const auto& origin : origins)
        {
            if (localProvider(origin.provider).empty())
            {
                return false;
            }
        }
        // Query the IR's sorted names directly. The same allocation holds the
        // output mask, temporary origin coverage and concurrency qualification.
        // Qualification is root-owned; an artifact cannot grant it to itself.
        const auto outputWords = headers.size() / kHeaderWordBits + (headers.size() % kHeaderWordBits != 0);
        const auto originWords = origins.size() / kHeaderWordBits + (origins.size() % kHeaderWordBits != 0);
        writer_.nativeHeaderMask_.resize(outputWords + 2 * originWords);
        auto remaining = origins.size();
        const auto keyOf = [prefixBytes = providerPrefixBytes()](const IrNativeHeader& origin)
        {
            // Every origin's project prefix was checked above; removing that
            // common prefix preserves the IR's provider/include sort order.
            return std::pair(std::string_view(origin.provider).substr(prefixBytes), std::string_view(origin.include));
        };
        for (std::size_t index = 0; index < headers.size(); ++index)
        {
            if (cancelled())
            {
                return false;
            }
            const auto& header = headers[index];
            const auto key = std::pair(interop::nativeHeaderProvider(header), std::string_view(header.include));
            const auto found = std::ranges::lower_bound(origins, key, {}, keyOf);
            if (found == origins.end() || keyOf(*found) != key)
            {
                continue;
            }
            const auto originIndex = static_cast<std::size_t>(found - origins.begin());
            auto& coverage = writer_.nativeHeaderMask_[outputWords + originIndex / kHeaderWordBits];
            const std::uint64_t bit = std::uint64_t{1} << (originIndex % kHeaderWordBits);
            if ((coverage & bit) != 0 || !validHeader(header))
            {
                return false;
            }
            coverage |= bit;
            if (header.threading == interop::NativeThreading::Concurrent)
            {
                writer_.nativeHeaderMask_[outputWords + originWords + found->id / kHeaderWordBits] |=
                    std::uint64_t{1} << (found->id % kHeaderWordBits);
            }
            --remaining;
            writer_.nativeHeaderMask_[index / kHeaderWordBits] |= std::uint64_t{1} << (index % kHeaderWordBits);
        }
        if (remaining != 0)
        {
            return false;
        }
        const auto qualified = [&](std::size_t binding, IrNativeHeaderId header)
        {
            return writer_.program_.nativeBindings()[binding].threading != interop::NativeThreading::Concurrent ||
                   (header < origins.size() &&
                    (writer_.nativeHeaderMask_[outputWords + originWords + header / kHeaderWordBits] &
                     (std::uint64_t{1} << (header % kHeaderWordBits))) != 0);
        };
        for (std::uint32_t binding = 0; binding < writer_.program_.nativeBindings().size(); ++binding)
        {
            if (!qualified(binding, writer_.program_.nativeBindingHeader(binding)))
            {
                return false;
            }
        }
        for (const auto& origin : writer_.program_.nativeBindingExtraHeaders())
        {
            if (!qualified(origin.binding, origin.header))
            {
                return false;
            }
        }
        writer_.nativeHeaderMask_.resize(outputWords);
        return true;
    }

public:
    void emitIncludes()
    {
        for (std::size_t index = 0; index < headers().size(); ++index)
        {
            if (selectedHeader(index))
            {
                writer_.nativeAdapter_.primaryHeader = index;
                break;
            }
        }
        append("#include \"Cpp/NativeScalar.h\"\n");
        if (writer_.hasNativeReferences_)
        {
            append("#include \"Cpp/NativeReference.h\"\n");
        }
        if (writer_.hasNativeBuffers_)
        {
            append("#include \"Cpp/NativeBuffer.h\"\n");
        }
        if (writer_.hasNativeTextScratch_)
        {
            append("#include \"Cpp/NativeTextInput.h\"\n");
        }
        if (writer_.hasNativeTextResults_)
        {
            append("#include \"Cpp/NativeTextOutput.h\"\n");
        }
        if (writer_.nativeMacroHeader_ != std::string_view::npos)
        {
            emitNamespace();
            emitBindingSet(BindingOutput::Declaration);
            append("}\n");
            return;
        }
        for (const auto& leaf : writer_.options_.nativeIntegerLeaves)
        {
            const auto& bindings = writer_.program_.nativeBindings();
            if (!std::ranges::any_of(bindings,
                                     [&](const auto& binding)
                                     {
                                         return integerLeafSignature(binding) &&
                                                std::string_view(binding.qualifiedName) == leaf.name();
                                     }))
            {
                continue;
            }
            // Capture the proven C symbol before a foreign header can remap
            // its spelling. Check it against the actual typed overload below.
            append("namespace litrity::native_leaf_binding\n{\nextern \"C\" int ");
            append(leaf.name());
            append("(int);\ninline constexpr auto ");
            append(leaf.entry());
            append(" = &");
            append(leaf.name());
            append(";\n}\n");
            append("extern \"C\" int ");
            append(leaf.entry());
            append("(int);\n");
        }
        emitSelectedIncludes();
    }

    void emitAdapter(std::size_t group)
    {
        const auto header =
            writer_.nativeGroups_.empty() ? writer_.nativeMacroHeader_ : writer_.nativeGroups_[group].environment;
        if (group == 0)
        {
            writer_.nativeAdapter_.primaryHeader = header;
        }
        else
        {
            writer_.nativeAdapter_.additional[group - 1].header = header;
        }
        append("#include <cstdint>\n#include \"Cpp/NativeScalar.h\"\n");
        // The external compiler applies this group's admitted replacement lists
        // only to this adapter translation unit, using the bundle build settings.
        emitSelectedIncludes(group);
        emitNamespace();
        emitBindingSet(BindingOutput::Definition, group);
        append("}\n");
    }

    void emitBindings()
    {
        if (writer_.nativeMacroHeader_ == std::string_view::npos)
        {
            emitBindingSet(BindingOutput::Direct);
            if (writer_.integerNativeRoots_)
            {
                emitIntegerLeafPolicies();
            }
            return;
        }
        for (std::size_t index = 0; index < writer_.program_.nativeBindings().size(); ++index)
        {
            append("using ::");
            namespaceName();
            append("::kNativeFunction");
            writer_.number(index);
            append(";\n");
            if (writer_.program_.nativeBindings()[index].returnOwnership == interop::NativeReturnOwnership::Owned)
            {
                append("using ::");
                namespaceName();
                append("::kNativeRelease");
                writer_.number(index);
                append(";\n");
            }
        }
        append("\n");
        if (writer_.integerNativeRoots_)
        {
            append("inline constexpr bool kAllNativeLeavesProven = false;\n");
        }
    }

private:
    [[nodiscard]] std::string_view integerLeafEntry(const interop::NativeBinding& binding) const noexcept
    {
        const auto leaves = writer_.options_.nativeIntegerLeaves;
        if (leaves.empty() || writer_.nativeMacroHeader_ != std::string_view::npos || !integerLeafSignature(binding))
        {
            return {};
        }
        const auto found =
            std::ranges::find(leaves, std::string_view(binding.qualifiedName), &CppNativeIntegerLeaf::name);
        return found == leaves.end() ? std::string_view{} : found->entry();
    }

    void emitIntegerLeafPolicies()
    {
        const auto bindings = writer_.program_.nativeBindings();
        bool all = !bindings.empty() && !writer_.options_.nativeIntegerLeaves.empty();
        for (std::size_t index = 0; index < bindings.size() && !writer_.options_.nativeIntegerLeaves.empty(); ++index)
        {
            const auto entry = integerLeafEntry(bindings[index]);
            if (entry.empty())
            {
                all = false;
                continue;
            }
            append("[[maybe_unused]] inline constexpr bool kProvenNativeLeaf");
            writer_.number(index);
            append(" = kNativeFunction");
            writer_.number(index);
            append(" == ::litrity::native_leaf_binding::");
            append(entry);
            append(";\n");
        }
        append("inline constexpr bool kAllNativeLeavesProven = ");
        if (all)
        {
            for (std::size_t index = 0; index < bindings.size(); ++index)
            {
                if (index != 0)
                {
                    append(" && ");
                }
                append("kProvenNativeLeaf");
                writer_.number(index);
            }
        }
        else
        {
            append("false");
        }
        append(";\n");
    }

    static bool integerLeafSignature(const interop::NativeBinding& binding) noexcept
    {
        return binding.languageLinkage == interop::NativeLanguageLinkage::C && binding.nativeResult == "int" &&
               binding.nativeParameters.size() == 1 && binding.nativeParameters.front() == "int" &&
               binding.lengths.empty();
    }

    enum class BindingOutput : std::uint8_t
    {
        Direct,
        Declaration,
        Definition,
    };

    void namespaceName()
    {
        append("litrity::native_");
        constexpr char kHex[] = "0123456789abcdef";
        for (const std::uint8_t byte : writer_.options_.nativeProject)
        {
            const char encoded[]{kHex[byte >> 4], kHex[byte & 15]};
            append(std::string_view(encoded, 2));
        }
        append("_unit");
        writer_.number(writer_.options_.unitId);
    }

    void emitNamespace()
    {
        append("\nnamespace ");
        namespaceName();
        append("\n{\n");
    }

    [[nodiscard]] bool selectedHeader(std::size_t index) const noexcept
    {
        return headers().size() == 1 || (writer_.nativeHeaderMask_[index / kHeaderWordBits] &
                                         (std::uint64_t{1} << (index % kHeaderWordBits))) != 0;
    }

    [[nodiscard]] bool selectMacros()
    {
        // Header admission already observed every selected configuration.
        // The ordinary no-macro path needs no second traversal or storage.
        if (writer_.nativeMacroHeader_ == std::string_view::npos)
        {
            return true;
        }
        const auto headers = this->headers();
        std::size_t first = 0;
        while (first < headers.size() && !selectedHeader(first))
        {
            ++first;
        }
        if (first == headers.size())
        {
            return false;
        }
        if (!writer_.options_.nativeAdapterOutput)
        {
            return false;
        }
        writer_.nativeMacroHeader_ = first;
        const auto& definitions = headers[first].definitions;
        if (!definitions.empty())
        {
            if (!writer_.options_.nativeAdapterOutput || definitions.size() > 1024)
            {
                return false;
            }
            writer_.nativeMacroHeader_ = first;
            writer_.nativeMacros_.reserve(definitions.size());
            if (!appendMacros(definitions))
            {
                return false;
            }
        }
        for (std::size_t index = first + 1; index < headers.size(); ++index)
        {
            if (cancelled())
            {
                return false;
            }
            if (!selectedHeader(index))
            {
                continue;
            }
            const auto& candidate = headers[index].definitions;
            if (!sameEnvironment(first, index) || candidate.size() != definitions.size())
            {
                return selectGroups();
            }
            if (candidate.empty())
            {
                continue;
            }
            interop::NativeBindingSourceMask matched;
            for (const auto& definition : candidate)
            {
                const auto found = std::ranges::lower_bound(writer_.nativeMacros_,
                                                            std::string_view(definition.name),
                                                            {},
                                                            [](const auto* value)
                                                            {
                                                                return std::string_view(value->name);
                                                            });
                if (found == writer_.nativeMacros_.end() || (*found)->name != definition.name ||
                    (*found)->value != definition.value)
                {
                    return selectGroups();
                }
                const auto position = static_cast<std::size_t>(found - writer_.nativeMacros_.begin());
                if (matched.test(position))
                {
                    return false;
                }
                matched.set(position);
            }
        }
        return true;
    }

    [[nodiscard]] static bool validMacroName(std::string_view name) noexcept
    {
        if (!isCppExportName(name))
        {
            return false;
        }
        // C++23 also reserves contextual identifiers and standard attribute
        // tokens for macro use. Library-declared names remain an external
        // header/producer precondition; this is not a C++ header frontend.
        constexpr std::string_view kReserved[]{"final",
                                               "import",
                                               "module",
                                               "override",
                                               "assume",
                                               "carries_dependency",
                                               "deprecated",
                                               "fallthrough",
                                               "likely",
                                               "maybe_unused",
                                               "no_unique_address",
                                               "nodiscard",
                                               "noreturn",
                                               "unlikely"};
        return std::ranges::find(kReserved, name) == std::end(kReserved);
    }

    [[nodiscard]] std::span<const interop::NativeHeaderDefinition* const> groupMacros(std::size_t group) const noexcept
    {
        const auto definitions = std::span(writer_.nativeMacros_);
        if (writer_.nativeGroups_.empty())
        {
            return definitions;
        }
        const auto& selected = writer_.nativeGroups_[group];
        return definitions.subspan(selected.macroOffset, selected.macroCount);
    }

    [[nodiscard]] bool appendMacros(std::span<const interop::NativeHeaderDefinition> definitions)
    {
        if (definitions.size() > interop::kMaximumNativeBindingSources)
        {
            return false;
        }
        const auto offset = writer_.nativeMacros_.size();
        for (const auto& definition : definitions)
        {
            auto replacement = std::string_view(definition.value);
            while (!replacement.empty() && (replacement.back() == ' ' || replacement.back() == '\t'))
            {
                replacement.remove_suffix(1);
            }
            if (cancelled() || !validMacroName(definition.name) || replacement.ends_with('\\') ||
                std::ranges::any_of(definition.value,
                                    [](std::uint8_t byte)
                                    {
                                        return (byte < 0x20 && byte != '\t') || byte == 0x7F;
                                    }))
            {
                return false;
            }
            writer_.nativeMacros_.push_back(&definition);
        }
        auto stored = std::span(writer_.nativeMacros_).subspan(offset);
        std::ranges::sort(stored,
                          {},
                          [](const auto* definition)
                          {
                              return std::string_view(definition->name);
                          });
        for (std::size_t index = 1; index < stored.size(); ++index)
        {
            if (stored[index - 1]->name == stored[index]->name)
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool matchesMacros(std::span<const interop::NativeHeaderDefinition> definitions,
                                     std::size_t group) const noexcept
    {
        const auto stored = groupMacros(group);
        if (stored.size() != definitions.size())
        {
            return false;
        }
        interop::NativeBindingSourceMask matched;
        for (const auto& definition : definitions)
        {
            const auto found = std::ranges::lower_bound(stored,
                                                        std::string_view(definition.name),
                                                        {},
                                                        [](const auto* value)
                                                        {
                                                            return std::string_view(value->name);
                                                        });
            if (found == stored.end() || (*found)->name != definition.name || (*found)->value != definition.value)
            {
                return false;
            }
            const auto position = static_cast<std::size_t>(found - stored.begin());
            if (matched.test(position))
            {
                return false;
            }
            matched.set(position);
        }
        return true;
    }

    [[nodiscard]] static std::uint64_t macroHash(std::span<const interop::NativeHeaderDefinition> definitions) noexcept
    {
        // A deterministic order-independent bucket key, never proof of equality.
        // Exact names/values and duplicate detection decide every match.
        std::uint64_t combined = definitions.size();
        for (const auto& definition : definitions)
        {
            std::uint64_t hash = 14695981039346656037ULL;
            for (const auto bytes : {std::string_view(definition.name), std::string_view(definition.value)})
            {
                for (const std::uint8_t byte : bytes)
                {
                    hash = (hash ^ byte) * 1099511628211ULL;
                }
                hash = (hash ^ 0xFFU) * 1099511628211ULL;
            }
            combined ^= hash;
        }
        return combined;
    }

    [[nodiscard]] bool selectGroups()
    {
        if (!writer_.options_.nativeAdapterOutput)
        {
            return false;
        }
        const auto headers = this->headers();
        auto& choices = writer_.nativeGroupHeaders_;
        // Header admission has already proved unique coverage of these origins.
        choices.reserve(writer_.program_.nativeHeaders().size());
        for (std::size_t index = 0; index < headers.size(); ++index)
        {
            if (cancelled())
            {
                return false;
            }
            if (selectedHeader(index))
            {
                auto hash = macroHash(headers[index].definitions);
                if (compiledHeaders())
                {
                    const auto mix = [&](std::string_view value)
                    {
                        for (const std::uint8_t byte : value)
                        {
                            hash = (hash ^ byte) * 1099511628211ULL;
                        }
                        hash = (hash ^ 0xFFU) * 1099511628211ULL;
                    };
                    const auto provider = interop::nativeHeaderProvider(headers[index]);
                    mix(provider.substr(0, provider.find("::")));
                    for (const auto group : {std::span(headers[index].includeDirectories),
                                             std::span(headers[index].systemIncludeDirectories)})
                    {
                        for (const auto& directory : group)
                        {
                            mix(directory);
                        }
                        mix({});
                    }
                }
                choices.push_back({index, 0, hash});
            }
        }
        std::ranges::sort(choices,
                          {},
                          [](const NativeHeaderChoice& choice)
                          {
                              return std::pair(choice.hash, choice.index);
                          });
        writer_.nativeMacros_.clear();
        auto& groups = writer_.nativeGroups_;
        std::size_t bucket = 0;
        std::uint64_t previousHash = 0;
        for (auto& choice : choices)
        {
            if (cancelled())
            {
                return false;
            }
            if (groups.empty() || previousHash != choice.hash)
            {
                bucket = groups.size();
                previousHash = choice.hash;
            }
            const auto& definitions = headers[choice.index].definitions;
            auto group = bucket;
            while (group < groups.size() &&
                   (!sameEnvironment(choice.index, groups[group].environment) || !matchesMacros(definitions, group)))
            {
                ++group;
            }
            if (group == groups.size())
            {
                const auto offset = writer_.nativeMacros_.size();
                if (!appendMacros(definitions))
                {
                    return false;
                }
                groups.push_back(
                    {.macroOffset = offset, .macroCount = definitions.size(), .environment = choice.index});
            }
            choice.group = group;
        }
        std::ranges::sort(choices,
                          {},
                          [](const NativeHeaderChoice& choice)
                          {
                              return std::pair(choice.group, choice.index);
                          });
        for (std::size_t position = 0; position < choices.size(); ++position)
        {
            auto& group = groups[choices[position].group];
            if (group.headerCount == 0)
            {
                group.headerOffset = position;
            }
            ++group.headerCount;
        }

        struct HeaderEnvironment
        {
            std::size_t group = 0;
            const IrNativeHeader* origin = nullptr;
        };

        const auto origins = writer_.program_.nativeHeaders();
        std::pmr::vector<HeaderEnvironment> environments(origins.size(), writer_.output_.get_allocator().resource());
        const auto keyOf = [prefixBytes = providerPrefixBytes()](const IrNativeHeader& origin)
        {
            // Header admission already validated the common project prefix.
            return std::pair(origin.provider.substr(prefixBytes), origin.include);
        };
        for (const auto& choice : choices)
        {
            const auto& header = headers[choice.index];
            const auto key = std::pair(interop::nativeHeaderProvider(header), std::string_view(header.include));
            const auto found = std::ranges::lower_bound(origins, key, {}, keyOf);
            if (cancelled() || found == origins.end() || keyOf(*found) != key || found->id >= environments.size() ||
                environments[found->id].origin)
            {
                return false;
            }
            environments[found->id] = {choice.group, &*found};
        }
        const auto validOrigin = [&](std::size_t binding, IrNativeHeaderId header)
        {
            return header < environments.size() && environments[header].origin &&
                   environments[header].origin->provider == writer_.program_.nativeBindings()[binding].provider;
        };
        auto& bindings = writer_.nativeGroupBindings_;
        bindings.reserve(writer_.program_.nativeBindings().size());
        for (std::size_t index = 0; index < writer_.program_.nativeBindings().size(); ++index)
        {
            const auto header = writer_.program_.nativeBindingHeader(static_cast<std::uint32_t>(index));
            if (cancelled() || !validOrigin(index, header))
            {
                return false;
            }
            bindings.push_back({index, environments[header].group});
        }
        // Equivalent declaration origins must agree. Distinct functions in one
        // provider may use independent environments without listing-order choice.
        for (const auto& origin : writer_.program_.nativeBindingExtraHeaders())
        {
            if (cancelled() || origin.binding >= bindings.size() || !validOrigin(origin.binding, origin.header) ||
                bindings[origin.binding].group != environments[origin.header].group)
            {
                return false;
            }
        }
        std::ranges::sort(bindings,
                          {},
                          [](const NativeBindingChoice& choice)
                          {
                              return std::pair(choice.group, choice.index);
                          });
        for (std::size_t position = 0; position < bindings.size(); ++position)
        {
            auto& group = groups[bindings[position].group];
            if (group.bindingCount == 0)
            {
                group.bindingOffset = position;
            }
            ++group.bindingCount;
        }
        return true;
    }

    void emitSelectedIncludes(std::size_t group = 0)
    {
        if (!writer_.nativeGroups_.empty())
        {
            const auto& selected = writer_.nativeGroups_[group];
            const auto headers =
                std::span(writer_.nativeGroupHeaders_).subspan(selected.headerOffset, selected.headerCount);
            for (const auto& header : headers)
            {
                emitInclude(header.index);
            }
        }
        else if (headers().size() == 1)
        {
            emitInclude(0);
        }
        else
        {
            for (std::size_t word = 0; word < writer_.nativeHeaderMask_.size(); ++word)
            {
                auto selected = writer_.nativeHeaderMask_[word];
                while (selected != 0)
                {
                    emitInclude(word * kHeaderWordBits + static_cast<std::size_t>(std::countr_zero(selected)));
                    // Remove the lowest selected bit; selected is known nonzero.
                    selected &= selected - 1;
                }
            }
        }
    }

    void emitBindingSet(BindingOutput mode, std::size_t group = 0)
    {
        const bool grouped = mode == BindingOutput::Definition && !writer_.nativeGroups_.empty();
        const std::size_t offset = grouped ? writer_.nativeGroups_[group].bindingOffset : 0;
        const auto bindingCount =
            grouped ? writer_.nativeGroups_[group].bindingCount : writer_.program_.nativeBindings().size();
        for (std::size_t position = 0; position < bindingCount; ++position)
        {
            const auto index = grouped ? writer_.nativeGroupBindings_[offset + position].index : position;
            const auto& binding = writer_.program_.nativeBindings()[index];
            append("using NativeFunction");
            writer_.number(index);
            append(" = ");
            nativeType(binding.nativeResult);
            append(" (*)(");
            const auto parameterCount = binding.parameters.size() + binding.lengths.size();
            if (parameterCount > 1)
            {
                append("\n    ");
            }
            std::size_t source = 0;
            std::size_t length = 0;
            for (std::size_t parameter = 0; parameter < binding.parameters.size() + binding.lengths.size(); ++parameter)
            {
                if (parameter != 0)
                {
                    append(",\n    ");
                }
                if (length < binding.lengths.size() && binding.lengths[length].position == parameter)
                {
                    nativeType(binding.lengths[length++].nativeType);
                }
                else
                {
                    nativeType(binding.nativeParameters[source++]);
                }
            }
            append(parameterCount > 1 ? "\n);\n" : ");\n");
            append(mode == BindingOutput::Direct ? "constexpr NativeFunction" : "extern const NativeFunction");
            writer_.number(index);
            append(" kNativeFunction");
            writer_.number(index);
            if (mode == BindingOutput::Declaration)
            {
                append(";\n");
            }
            else
            {
                append(" = static_cast<NativeFunction");
                writer_.number(index);
                append(">(&::");
                append(binding.qualifiedName);
                append(");\n");
            }
            if (interop::nativeReturnedTextType(binding.result))
            {
                if (binding.returnOwnership == interop::NativeReturnOwnership::Owned)
                {
                    append("using NativeRelease");
                    writer_.number(index);
                    append(" = void (*)(");
                    nativeType(binding.nativeResult);
                    append(");\n");
                    append(mode == BindingOutput::Direct ? "constexpr NativeRelease" : "extern const NativeRelease");
                    writer_.number(index);
                    append(" kNativeRelease");
                    writer_.number(index);
                    if (mode == BindingOutput::Declaration)
                    {
                        append(";\n");
                    }
                    else
                    {
                        append(" = static_cast<NativeRelease");
                        writer_.number(index);
                        append(">(&::");
                        append(binding.releaseName);
                        append(");\n");
                    }
                }
            }
            else
            {
                compatible(binding.nativeResult, binding.result);
            }
            for (std::size_t parameter = 0; parameter < binding.parameters.size(); ++parameter)
            {
                if (interop::nativeBorrowedType(binding.parameters[parameter]))
                {
                    compatible(interop::nativeReferenceElementSpelling(binding.nativeParameters[parameter]),
                               interop::nativeReferenceValueType(binding.parameters[parameter]));
                }
                else if (!interop::nativeTextType(binding.parameters[parameter]))
                {
                    compatible(binding.nativeParameters[parameter], binding.parameters[parameter]);
                }
            }
            for (const auto& count : binding.lengths)
            {
                compatible(count.nativeType, count.type);
            }
            append("\n");
        }
    }

public:
    // Only a closed integer body may hold callback admission across its local
    // calls. A Litrity callee must enter with its own ordinary boundary.
    [[nodiscard]] bool groupsIntegerLeaves(IrFunctionId id) const
    {
        if (!writer_.integerNativeRoots_ || writer_.options_.nativeIntegerLeaves.empty() ||
            writer_.nativeMacroHeader_ != std::string_view::npos ||
            !writer_.integerInvocations_.environmentIndependent(id))
        {
            return false;
        }
        const auto& function = writer_.program_.function(id);
        bool found = false;
        for (std::uint32_t index = 0; index < function.blockCount; ++index)
        {
            const auto& block = writer_.program_.block(function.firstBlock + index);
            for (auto it = block.firstInstruction; it != kInvalidIrInstructionId;)
            {
                const auto& op = writer_.program_.instruction(it);
                if (writer_.stop_.stop_requested() || op.opcode == IrOpcode::Call)
                {
                    return false;
                }
                if (op.opcode == IrOpcode::NativeCall)
                {
                    if (integerLeafEntry(writer_.program_.nativeBindings()[op.callee]).empty())
                    {
                        return false;
                    }
                    found = true;
                }
                it = op.next;
            }
        }
        return found;
    }

    void emitCall(const IrInstruction& instruction)
    {
        writer_.emitWorkCharge();
        const auto& binding = writer_.program_.nativeBindings()[instruction.callee];
        const bool result = binding.result != interop::NativeValueType::Void;
        const bool textResult = interop::nativeReturnedTextType(binding.result);
        append("    {\n");
        if (writer_.hasScheduled_ && binding.threading == interop::NativeThreading::Caller)
        {
            append("        if (cpp_runtime::TaskRuntime::hostExecutor(state.job) != interop::HostExecutor::Caller)\n");
            append("        {\n");
            textFailure("DiagnosticCode::InternalFailure");
            append("        }\n");
        }
        emitTextPreparation(instruction, binding);
        NativeReferenceEmitter<Writer> references(writer_);
        NativeBufferEmitter<Writer> buffers(writer_);
        const auto referenceCount =
            writer_.hasNativeReferences_ ? std::ranges::count_if(binding.parameters, interop::nativeReferenceType) : 0;
        const auto bufferCount =
            writer_.hasNativeBuffers_ ? std::ranges::count_if(binding.parameters, interop::nativeBufferType) : 0;
        if (bufferCount != 0)
        {
            buffers.materialize(instruction, binding);
        }
        if (referenceCount != 0)
        {
            references.prepare(instruction, binding, static_cast<std::size_t>(referenceCount), bufferCount != 0);
        }
        if (bufferCount != 0)
        {
            buffers.prepare(
                instruction, binding, static_cast<std::size_t>(bufferCount), static_cast<std::size_t>(referenceCount));
            for (const auto& length : binding.lengths)
            {
                if (!interop::nativeBufferType(binding.parameters[length.source]))
                {
                    continue;
                }
                append("        if (");
                buffers.length(length.source);
                append(" > ");
                writer_.number(interop::nativeLengthMaximum(length.type));
                append("ULL)\n        {\n");
                textFailure("DiagnosticCode::RuntimeInvalidArgument");
                append("        }\n");
            }
        }
        if (textResult)
        {
            append("        cpp_runtime::NativeTextOutput nativeResult(state.memory, state.host);\n");
        }
        // Each physical worker already owns its HostExecution. Native calls use
        // that current synchronous boundary; Concurrent never dispatches or locks.
        const bool integerBody =
            writer_.integerNativeRoots_ && writer_.integerInvocations_.environmentIndependent(writer_.function_);
        const auto entry = integerBody ? integerLeafEntry(binding) : std::string_view{};
        if (!entry.empty())
        {
            append("        constexpr bool provenLeaf = kProvenNativeLeaf");
            writer_.number(instruction.callee);
            append(";\n        constexpr auto selectedLeaf = provenLeaf ? &::");
            append(entry);
            append(" : kNativeFunction");
            writer_.number(instruction.callee);
            append(";\n");
            if (writer_.groupedNativeLeaves_)
            {
                append("        if constexpr (AdmittedLeaves && provenLeaf)\n        {\n            ");
                writer_.reg(instruction.result);
                append(" = selectedLeaf(");
                writer_.reg(writer_.program_.callArgument(instruction.argumentOffset));
                append(");\n        }\n        else\n        {\n");
            }
        }
        const auto ordinaryStart = writer_.output_.size();
        append("        const auto value = state.host.invoke<interop::HostExecutor::Caller");
        if (integerBody)
        {
            append(", true");
        }
        if (!entry.empty())
        {
            append(", provenLeaf");
        }
        append(">(\n");
        append("            0, [&]()");
        if (!entry.empty())
        {
            append(" noexcept(provenLeaf)");
        }
        append(" -> cpp_runtime::HostResult<");
        writer_.type(textResult ? ValueType::Void : nativeValueType(binding.result));
        append(">\n            {\n                ");
        if (textResult)
        {
            append("const auto returned = ");
        }
        else if (result)
        {
            append("return ");
        }
        if (entry.empty())
        {
            append("kNativeFunction");
            writer_.number(instruction.callee);
        }
        else
        {
            append("selectedLeaf");
        }
        append("(");
        const auto argumentCount = instruction.argumentCount + binding.lengths.size();
        if (argumentCount > 1)
        {
            append("\n                    ");
        }
        std::uint32_t source = 0;
        std::size_t length = 0;
        std::size_t reference = 0;
        std::size_t buffer = 0;
        for (std::uint32_t index = 0; index < instruction.argumentCount + binding.lengths.size(); ++index)
        {
            if (index != 0)
            {
                append(",\n                    ");
            }
            if (length < binding.lengths.size() && binding.lengths[length].position == index)
            {
                const auto& count = binding.lengths[length++];
                append("static_cast<");
                nativeType(count.nativeType);
                append(">(");
                if (interop::nativeBufferType(binding.parameters[count.source]))
                {
                    buffers.length(count.source);
                }
                else
                {
                    textSize(binding.parameters[count.source], count.source);
                }
                append(")");
            }
            else
            {
                const auto type = binding.parameters[source];
                if (type == interop::NativeValueType::Utf8Text)
                {
                    append("(");
                    textName(source);
                    append(".empty() ? \"\" : ");
                    textName(source);
                    append(".data())");
                }
                else if (interop::nativeTextType(type))
                {
                    append(textBuffer(textKind(type)));
                    append(".address(*");
                    textName(source);
                    append(")");
                }
                else if (interop::nativeReferenceType(type))
                {
                    references.argument(binding, source, reference++, referenceCount > 1 || bufferCount != 0);
                }
                else if (interop::nativeBufferType(type))
                {
                    buffers.argument(binding, source, buffer++);
                }
                else
                {
                    writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + source));
                }
                ++source;
            }
        }
        append(argumentCount > 1 ? "\n                );\n" : ");\n");
        if (textResult)
        {
            emitTextResult(instruction, binding);
        }
        else if (!result)
        {
            append("                return {};\n");
        }
        append("            });\n");
        if (writer_.options_.publishManagedReferences && (referenceCount != 0 || bufferCount != 0))
        {
            append("        [[maybe_unused]] auto publicWriteFailure = DiagnosticCode::None;\n");
        }
        if (referenceCount != 0)
        {
            references.commit(instruction, binding);
        }
        if (bufferCount != 0)
        {
            buffers.commit(instruction, binding);
        }
        if (writer_.options_.publishManagedReferences && (referenceCount != 0 || bufferCount != 0))
        {
            append("        if (value && publicWriteFailure != DiagnosticCode::None)\n        {\n");
            append("            return std::unexpected(Failure{publicWriteFailure, ");
            writer_.location(writer_.range_);
            append(", ");
            writer_.number(writer_.function_);
            append("U});\n        }\n");
        }
        if (textResult)
        {
            append("        const auto finished = nativeResult.finish(value, ");
            writer_.reg(instruction.result);
            append(");\n");
        }
        append(textResult ? "        if (!finished)\n        {\n" : "        if (!value)\n        {\n");
        append(textResult ? "            return state.host.failure(finished.error(), "
                          : "            return state.host.failure(value.error(), ");
        writer_.location(writer_.range_);
        append(", ");
        writer_.number(writer_.function_);
        append("U);\n        }\n");
        if (result && !textResult)
        {
            append("        ");
            writer_.reg(instruction.result);
            append(" = *value;\n");
        }
        if (writer_.groupedNativeLeaves_)
        {
            writer_.indentOutput(ordinaryStart);
            append("        }\n");
        }
        append("    }\n");
    }

private:
    void emitTextResult(const IrInstruction& instruction, const interop::NativeBinding& binding)
    {
        const bool counted = interop::nativeTextCounted(binding.result);
        append("                const auto copied = nativeResult.copy<");
        writer_.number(binding.maximumReturnCodeUnits);
        append(counted ? ", true>(returned, *nativeRefs.r" : ", false>(returned");
        if (counted)
        {
            // The contract stores original foreign positions. Derived input
            // lengths have no source register or reference cell of their own.
            auto source = binding.returnLengthParameter;
            for (const auto& length : binding.lengths)
            {
                if (length.position >= binding.returnLengthParameter)
                {
                    break;
                }
                --source;
            }
            writer_.number(source);
            append(".address()");
        }
        append(");\n");
        if (binding.returnOwnership == interop::NativeReturnOwnership::Owned)
        {
            append("                if (returned != nullptr)\n                {\n                    kNativeRelease");
            writer_.number(instruction.callee);
            append("(returned);\n                }\n");
        }
        append("                return copied;\n");
    }

    static constexpr std::size_t kHeaderWordBits = 64;
    static constexpr std::uint8_t kUtf8 = 1;
    static constexpr std::uint8_t kUtf16 = 2;
    static constexpr std::uint8_t kWide = 4;

    Writer& writer_;

    [[nodiscard]] static std::uint8_t textKind(interop::NativeValueType type) noexcept
    {
        switch (type)
        {
        case interop::NativeValueType::Utf8CString:
            return kUtf8;
        case interop::NativeValueType::Utf16CString:
        case interop::NativeValueType::Utf16Text:
            return kUtf16;
        case interop::NativeValueType::WideCString:
        case interop::NativeValueType::WideText:
            return kWide;
        default:
            return 0;
        }
    }

    [[nodiscard]] static std::string_view textBuffer(std::uint8_t kind) noexcept
    {
        switch (kind)
        {
        case kUtf8:
            return "nativeUtf8";
        case kUtf16:
            return "nativeUtf16";
        default:
            return "nativeWide";
        }
    }

    void textName(std::size_t index)
    {
        append("nativeText");
        writer_.number(index);
    }

    void textSize(interop::NativeValueType type, std::size_t index)
    {
        textName(index);
        append(type == interop::NativeValueType::Utf8Text ? ".size()" : "->size");
    }

    void textFailure(std::string_view code)
    {
        append("            return std::unexpected(Failure{");
        append(code);
        append(", ");
        writer_.location(writer_.range_);
        append(", ");
        writer_.number(writer_.function_);
        append("U});\n");
    }

    void emitTextPreparation(const IrInstruction& instruction, const interop::NativeBinding& binding)
    {
        std::uint8_t created = 0;
        for (std::size_t index = 0; index < binding.parameters.size(); ++index)
        {
            const auto type = binding.parameters[index];
            if (!interop::nativeTextType(type))
            {
                continue;
            }
            const auto kind = textKind(type);
            if (kind != 0 && (created & kind) == 0)
            {
                append("        cpp_runtime::NativeTextBuffer<");
                append(kind == kUtf8 ? "char" : kind == kUtf16 ? "char16_t" : "wchar_t");
                append("> ");
                append(textBuffer(kind));
                append("(state.memory);\n");
                created |= kind;
            }
            append("        const auto ");
            textName(index);
            append(" = ");
            if (kind != 0)
            {
                append(textBuffer(kind));
                append(interop::nativeTextCounted(type) ? ".prepare<false>(" : ".prepare<true>(");
            }
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + static_cast<std::uint32_t>(index)));
            append(kind == 0 ? ".view();\n" : ".view());\n");
            if (kind != 0)
            {
                append("        if (!");
                textName(index);
                append(")\n        {\n            return std::unexpected(Failure{");
                textName(index);
                append(".error(), ");
                writer_.location(writer_.range_);
                append(", ");
                writer_.number(writer_.function_);
                append("U});\n        }\n");
            }
        }
        for (const auto& length : binding.lengths)
        {
            if (interop::nativeBufferType(binding.parameters[length.source]))
            {
                continue;
            }
            append("        if (");
            textSize(binding.parameters[length.source], length.source);
            append(" > ");
            writer_.number(interop::nativeLengthMaximum(length.type));
            append("ULL)\n        {\n");
            textFailure("DiagnosticCode::RuntimeInvalidArgument");
            append("        }\n");
        }
    }

    [[nodiscard]] std::string_view localProvider(std::string_view qualified) const noexcept
    {
        if (compiledHeaders())
        {
            return qualified.find("::") == std::string_view::npos ? std::string_view{} : qualified;
        }
        const auto project = writer_.options_.nativeProject;
        if (project.empty() || !qualified.starts_with(project))
        {
            return {};
        }
        qualified.remove_prefix(project.size());
        return qualified.starts_with("::") ? qualified.substr(2) : std::string_view{};
    }

    [[nodiscard]] bool cancelled() const noexcept
    {
        if (!writer_.stop_.stop_requested())
        {
            return false;
        }
        writer_.fail(CppEmissionErrorKind::Cancelled, "Native header selection cancelled");
        return true;
    }

    [[nodiscard]] bool validHeader(const interop::NativeHeaderConfiguration& header) noexcept
    {
        if (!header.definitions.empty())
        {
            writer_.nativeMacroHeader_ = 0;
        }
        const auto& include = compiledHeaders() ? header.path : header.include;
        return (header.threading == interop::NativeThreading::Caller ||
                header.threading == interop::NativeThreading::Concurrent) &&
               !include.empty() &&
               std::ranges::none_of(include,
                                    [](std::uint8_t byte)
                                    {
                                        return byte < 0x20 || byte == 0x7F || byte == '"';
                                    });
    }

    void emitInclude(std::size_t index)
    {
        const auto& header = headers()[index];
        append("#include \"");
        append(compiledHeaders() ? header.path : header.include);
        append("\"\n");
    }

    void append(std::string_view text)
    {
        writer_.append(text);
    }

    void nativeType(std::string_view spelling)
    {
        if (spelling.starts_with("const "))
        {
            append("const ");
            spelling.remove_prefix(6);
        }
        if (spelling.starts_with("_Bool") && (spelling.size() == 5 || spelling[5] == ' '))
        {
            append("bool");
            append(spelling.substr(5));
        }
        else
        {
            append(spelling);
        }
    }

    void compatible(std::string_view spelling, interop::NativeValueType type)
    {
        append("static_assert(cpp_runtime::nativeScalarCompatible<");
        nativeType(spelling);
        append(", ");
        writer_.type(nativeValueType(type));
        append(">(),\n              \"Litrity Native numeric representation mismatch\");\n");
    }
};
}
