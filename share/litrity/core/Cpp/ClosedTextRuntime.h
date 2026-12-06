#pragma once

#include "Cpp/ClosedLibraryValue.h"
#include "Cpp/LibraryWork.h"
#include "Cpp/InlineArrayValue.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/CppAdapter.h"
#include "Runtime/StandardLibrary/Csv.h"

#include <tuple>

namespace litrity::cpp_runtime
{
namespace closed_text_detail
{
template <class Reference> [[nodiscard]] auto read(const Reference& reference) noexcept
{
    if constexpr (std::is_pointer_v<Reference>)
    {
        return reference
                   ? std::expected<Reference, DiagnosticCode>{reference}
                   : std::expected<Reference, DiagnosticCode>{std::unexpected(DiagnosticCode::InvalidReferenceAccess)};
    }
    else
    {
        return reference.readPointer();
    }
}

template <class Reference, class Kernel>
[[nodiscard]] std::expected<bool, DiagnosticCode>
publish(MemoryDomain& memory, const Reference& output, Kernel value) noexcept
{
    ClosedLibraryValue<Kernel> prepared;
    const auto initialized = prepared.initialize(std::move(value));
    if (!initialized)
    {
        return std::unexpected(initialized.error());
    }
    const auto stored = [&]() -> std::expected<void, DiagnosticCode>
    {
        if constexpr (std::is_pointer_v<Reference>)
        {
            return output
                       ? output->copyFrom(prepared)
                       : std::expected<void, DiagnosticCode>{std::unexpected(DiagnosticCode::InvalidReferenceAccess)};
        }
        else
        {
            return output.store(memory, prepared);
        }
    }();
    return stored ? std::expected<bool, DiagnosticCode>{true}
                  : std::expected<bool, DiagnosticCode>{std::unexpected(stored.error())};
}

template <class Reference>
[[nodiscard]] std::expected<bool, DiagnosticCode>
publishText(MemoryDomain& memory, const Reference& output, std::string_view text) noexcept
{
    auto value = String::copy(memory, text);
    if (!value)
    {
        return std::unexpected(value.error());
    }
    return system_detail::store(memory, output, std::move(*value));
}

}

// Every instruction writes its final result register in place. This permits
// closed structs to use immovable destination storage throughout generated code.
template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
closedText(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    using runtime::LibraryOperation;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            const auto args = std::forward_as_tuple(arguments...);
            const auto status = [&](std::expected<bool, DiagnosticCode> value) -> std::expected<void, DiagnosticCode>
            {
                if (!value)
                {
                    return std::unexpected(value.error());
                }
                if constexpr (std::same_as<Result, bool>)
                {
                    result = *value;
                }
                return {};
            };
            // Tail-return callers retain the staged buffer through publication.
            // Adoption performs its ownership transfer without an extra string move.
            const auto textResult = [&](std::pmr::string&& text) -> std::expected<void, DiagnosticCode>
            {
                auto owned = String::adopt(memory, std::move(text));
                if (!owned)
                {
                    return std::unexpected(owned.error());
                }
                if constexpr (std::same_as<Result, String>)
                {
                    result = std::move(*owned);
                }
                return {};
            };
            if constexpr (Operation == LibraryOperation::RegexEmpty)
            {
                return result.initialize(runtime::stdlib::Pattern{});
            }
            else if constexpr (Operation == LibraryOperation::JsonNull)
            {
                return result.initialize(runtime::stdlib::JsonValue{});
            }
            else if constexpr (Operation == LibraryOperation::RegexTryCompile ||
                               Operation == LibraryOperation::JsonTryParse)
            {
                auto parsed = [&]
                {
                    if constexpr (Operation == LibraryOperation::RegexTryCompile)
                    {
                        return runtime::stdlib::compilePattern(std::get<0>(args).view(), &memory, checkpoint);
                    }
                    else
                    {
                        return runtime::stdlib::parseJson(std::get<0>(args).view(), &memory, checkpoint);
                    }
                }();
                if (!parsed)
                {
                    return status(false);
                }
                return status(closed_text_detail::publish(memory, std::get<1>(args), std::move(*parsed)));
            }
            else if constexpr (Operation == LibraryOperation::RegexMatches ||
                               Operation == LibraryOperation::RegexTryFind ||
                               Operation == LibraryOperation::RegexReplaceAll)
            {
                const auto pattern = std::get<0>(args).get();
                if (!pattern)
                {
                    return std::unexpected(pattern.error());
                }
                if constexpr (Operation == LibraryOperation::RegexMatches)
                {
                    const auto matched = (*pattern)->matches(std::get<1>(args).view(), &memory, checkpoint);
                    if (!matched)
                    {
                        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                    }
                    result = *matched;
                    return {};
                }
                else if constexpr (Operation == LibraryOperation::RegexTryFind)
                {
                    const auto found =
                        (*pattern)->find(std::get<1>(args).view(), std::get<2>(args), &memory, checkpoint);
                    if (!found)
                    {
                        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                    }
                    if (!*found)
                    {
                        return status(false);
                    }
                    const auto first = system_detail::store(memory, std::get<3>(args), std::uint64_t{(**found).start});
                    if (!first)
                    {
                        return std::unexpected(first.error());
                    }
                    return status(system_detail::store(memory, std::get<4>(args), std::uint64_t{(**found).count}));
                }
                else
                {
                    auto replaced =
                        (*pattern)->replaceAll(std::get<1>(args).view(), std::get<2>(args).view(), &memory, checkpoint);
                    if (!replaced)
                    {
                        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                    }
                    return textResult(std::move(*replaced));
                }
            }
            else if constexpr (Operation == LibraryOperation::JsonFromBool)
            {
                return result.initialize(runtime::stdlib::jsonFromBool(std::get<0>(args), &memory));
            }
            else if constexpr (Operation == LibraryOperation::JsonFromString ||
                               Operation == LibraryOperation::JsonFromI64 ||
                               Operation == LibraryOperation::JsonFromU64 ||
                               Operation == LibraryOperation::JsonTryFromF32 ||
                               Operation == LibraryOperation::JsonTryFromF64)
            {
                auto value = [&]
                {
                    if constexpr (Operation == LibraryOperation::JsonFromString)
                    {
                        return runtime::stdlib::jsonFromString(std::get<0>(args).view(), &memory, checkpoint);
                    }
                    else
                    {
                        return runtime::stdlib::jsonFromNumber(std::get<0>(args), &memory);
                    }
                }();
                if constexpr (Operation == LibraryOperation::JsonTryFromF32 ||
                              Operation == LibraryOperation::JsonTryFromF64)
                {
                    if (!value)
                    {
                        return status(false);
                    }
                    return status(closed_text_detail::publish(memory, std::get<1>(args), std::move(*value)));
                }
                else
                {
                    if (!value)
                    {
                        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                    }
                    return result.initialize(std::move(*value));
                }
            }
            else if constexpr (Operation == LibraryOperation::JsonArray || Operation == LibraryOperation::JsonObject)
            {
                constexpr auto kValues = Operation == LibraryOperation::JsonArray ? 0U : 1U;
                const auto input = closed_text_detail::read(std::get<kValues>(args));
                if (!input)
                {
                    return std::unexpected(input.error());
                }
                std::pmr::vector<runtime::stdlib::JsonValue> values(&memory);
                values.reserve((*input)->size());
                for (std::size_t index = 0; index < (*input)->size(); ++index)
                {
                    checkpoint(1);
                    const auto element = (*input)->element(index);
                    if (!element)
                    {
                        return std::unexpected(element.error());
                    }
                    const auto value = (*element)->get();
                    if (!value)
                    {
                        return std::unexpected(value.error());
                    }
                    values.push_back(**value);
                }
                if constexpr (Operation == LibraryOperation::JsonArray)
                {
                    return result.initialize(runtime::stdlib::jsonArray(values, &memory, checkpoint));
                }
                else
                {
                    const auto inputKeys = closed_text_detail::read(std::get<0>(args));
                    if (!inputKeys)
                    {
                        return std::unexpected(inputKeys.error());
                    }
                    std::pmr::vector<std::string_view> keys(&memory);
                    keys.reserve((*inputKeys)->size());
                    for (std::size_t index = 0; index < (*inputKeys)->size(); ++index)
                    {
                        checkpoint(1);
                        const auto key = (*inputKeys)->element(index);
                        if (!key)
                        {
                            return std::unexpected(key.error());
                        }
                        keys.push_back((*key)->view());
                    }
                    auto value = runtime::stdlib::jsonObject(keys, values, &memory, checkpoint);
                    if (!value)
                    {
                        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                    }
                    return result.initialize(std::move(*value));
                }
            }
            else if constexpr (Operation == LibraryOperation::CsvTryParse)
            {
                std::pmr::vector<runtime::stdlib::CsvRow> rows(&memory);
                if (!runtime::stdlib::tryParseCsv(std::get<0>(args).view(), rows, checkpoint))
                {
                    return status(false);
                }
                checkpoint(static_cast<std::uint64_t>(rows.size()));
                for (const auto& row : rows)
                {
                    checkpoint(static_cast<std::uint64_t>(row.fields.size()));
                }
                using Pointer = typename decltype(closed_text_detail::read(std::get<1>(args)))::value_type;
                using Array = std::remove_cv_t<std::remove_pointer_t<Pointer>>;
                auto output =
                    Array::create(memory,
                                  rows.size(),
                                  [&](auto& target) noexcept -> std::expected<void, DiagnosticCode>
                                  {
                                      for (auto& row : rows)
                                      {
                                          auto fields = DynamicArray<String>::create(
                                              memory,
                                              row.fields.size(),
                                              [&](auto& destination) noexcept -> std::expected<void, DiagnosticCode>
                                              {
                                                  for (auto& field : row.fields)
                                                  {
                                                      auto text = String::adopt(memory, std::move(field));
                                                      if (!text)
                                                      {
                                                          return std::unexpected(text.error());
                                                      }
                                                      destination.emplace_back(std::move(*text));
                                                  }
                                                  return {};
                                              });
                                          if (!fields)
                                          {
                                              return std::unexpected(fields.error());
                                          }
                                          const auto item = target.appendConstruct();
                                          if (!item)
                                          {
                                              return std::unexpected(item.error());
                                          }
                                          const auto initialized = (*item)->initialize(
                                              [&](auto& value) noexcept -> std::expected<void, DiagnosticCode>
                                              {
                                                  return value.template appendFieldMove<0>(*fields);
                                              });
                                          if (!initialized)
                                          {
                                              return initialized;
                                          }
                                      }
                                      return {};
                                  });
                if (!output)
                {
                    return std::unexpected(output.error());
                }
                return status(system_detail::store(memory, std::get<1>(args), std::move(*output)));
            }
            else if constexpr (Operation == LibraryOperation::CsvToText)
            {
                const auto input = closed_text_detail::read(std::get<0>(args));
                if (!input)
                {
                    return std::unexpected(input.error());
                }
                std::pmr::string output(&memory);
                for (std::size_t index = 0; index < (*input)->size(); ++index)
                {
                    const auto row = (*input)->element(index);
                    if (!row)
                    {
                        return std::unexpected(row.error());
                    }
                    const auto fields = (*row)->template field<0>();
                    if (!fields)
                    {
                        return std::unexpected(fields.error());
                    }
                    if ((*fields)->size() == 0)
                    {
                        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                    }
                    for (std::size_t column = 0; column < (*fields)->size(); ++column)
                    {
                        const auto field = (*fields)->element(column);
                        if (!field)
                        {
                            return std::unexpected(field.error());
                        }
                        checkpoint(static_cast<std::uint64_t>((*field)->view().size()) + 1);
                        if (column != 0)
                        {
                            output.push_back(',');
                        }
                        runtime::stdlib::appendCsvField((*field)->view(), output);
                    }
                    output.append("\r\n");
                }
                return textResult(std::move(output));
            }
            else
            {
                const auto json = std::get<0>(args).get();
                if (!json)
                {
                    return std::unexpected(json.error());
                }
                const auto& value = **json;
                if constexpr (Operation == LibraryOperation::JsonKind)
                {
                    result = static_cast<Result>(value.kind());
                    return {};
                }
                else if constexpr (Operation == LibraryOperation::JsonToText)
                {
                    return textResult(runtime::stdlib::jsonText(value, &memory, checkpoint));
                }
                else if constexpr (Operation == LibraryOperation::JsonTryGetMember ||
                                   Operation == LibraryOperation::JsonTryGetIndex)
                {
                    runtime::stdlib::JsonValue child;
                    const bool found = [&]
                    {
                        if constexpr (Operation == LibraryOperation::JsonTryGetMember)
                        {
                            return value.tryGetMember(std::get<1>(args).view(), child, checkpoint);
                        }
                        else
                        {
                            return value.tryGetIndex(std::get<1>(args), child, checkpoint);
                        }
                    }();
                    return found ? status(closed_text_detail::publish(memory, std::get<2>(args), std::move(child)))
                                 : status(false);
                }
                else if constexpr (Operation == LibraryOperation::JsonTryGetKey ||
                                   Operation == LibraryOperation::JsonTryGetString ||
                                   Operation == LibraryOperation::JsonTryGetNumberText)
                {
                    std::string_view text;
                    const bool found = [&]
                    {
                        if constexpr (Operation == LibraryOperation::JsonTryGetKey)
                        {
                            return value.tryGetKey(std::get<1>(args), text, checkpoint);
                        }
                        else
                        {
                            return value.kind() == (Operation == LibraryOperation::JsonTryGetString
                                                        ? runtime::stdlib::JsonKind::String
                                                        : runtime::stdlib::JsonKind::Number) &&
                                   value.tryGetText(text);
                        }
                    }();
                    constexpr auto kOutput = Operation == LibraryOperation::JsonTryGetKey ? 2U : 1U;
                    if (found)
                    {
                        checkpoint(static_cast<std::uint64_t>(text.size()));
                    }
                    return found ? status(closed_text_detail::publishText(memory, std::get<kOutput>(args), text))
                                 : status(false);
                }
                else
                {
                    using Scalar = std::conditional_t<
                        Operation == LibraryOperation::JsonTryGetBool,
                        bool,
                        std::conditional_t<
                            Operation == LibraryOperation::JsonTryGetI64,
                            std::int64_t,
                            std::conditional_t<Operation == LibraryOperation::JsonTryGetF32,
                                               float,
                                               std::conditional_t<Operation == LibraryOperation::JsonTryGetF64,
                                                                  double,
                                                                  std::uint64_t>>>>;
                    Scalar output{};
                    const bool found = [&]
                    {
                        if constexpr (Operation == LibraryOperation::JsonTryGetBool)
                        {
                            return value.tryGetBool(output);
                        }
                        else if constexpr (Operation == LibraryOperation::JsonTryGetLength)
                        {
                            return value.tryGetLength(output);
                        }
                        else if constexpr (std::is_floating_point_v<Scalar>)
                        {
                            return value.tryGetFloat(output, checkpoint);
                        }
                        else
                        {
                            return value.tryGetInteger(output, checkpoint);
                        }
                    }();
                    return found ? status(system_detail::store(memory, std::get<1>(args), std::move(output)))
                                 : status(false);
                }
            }
        });
}
}
