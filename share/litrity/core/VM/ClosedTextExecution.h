#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/Csv.h"
#include "VM/ClosedLibraryValue.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>

namespace litrity::detail
{
template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeClosedText(const BytecodeProgram& program,
                                                                 const BytecodeInstruction& instruction,
                                                                 std::pmr::memory_resource* memory,
                                                                 Read&& read,
                                                                 Write&& write,
                                                                 Resolve&& resolve,
                                                                 Trap&& trap,
                                                                 Checkpoint checkpoint)
{
    using runtime::LibraryOperation;
    using runtime::stdlib::JsonKind;
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto failure = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidArgument, instruction.range, message));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::ClosedText ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 5 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset)
    {
        return invalid("closed text arguments are outside verified storage");
    }
    std::array<const VmValue*, 5> args{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("closed text argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        args[index] = *value;
    }
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    const auto text = [&](std::uint32_t index) -> std::string_view
    {
        return *args[index]->stringValue();
    };
    const auto scalar = [&](VmScalarPayload value) -> std::expected<void, RuntimeTrap>
    {
        const auto target = write(instruction.result, program.registerTypes[instruction.result]);
        if (!target)
        {
            return std::unexpected(target.error());
        }
        (*target)->scalar = value;
        return {};
    };
    const auto boolean = [&](bool value) -> std::expected<void, RuntimeTrap>
    {
        VmScalarPayload payload;
        payload.setBoolean(value);
        return scalar(payload);
    };
    const auto outputScalar = [&](std::uint32_t index, VmScalarPayload value) -> std::expected<void, RuntimeTrap>
    {
        const auto target = resolve(*args[index], true);
        if (!target)
        {
            return std::unexpected(target.error());
        }
        (*target)->scalar = value;
        return boolean(true);
    };
    const auto outputClosed = [&](std::uint32_t index, VmClosedLibrary value) -> std::expected<void, RuntimeTrap>
    {
        const auto target = index == 5 ? write(instruction.result, ValueType::Struct) : resolve(*args[index], true);
        if (!target)
        {
            return std::unexpected(target.error());
        }
        (*target)->managed.closedLibrary() = std::move(value);
        return index == 5 ? std::expected<void, RuntimeTrap>{} : boolean(true);
    };
    const auto outputText = [&](std::uint32_t index, std::pmr::string value) -> std::expected<void, RuntimeTrap>
    {
        auto owned = std::allocate_shared<const std::pmr::string>(
            std::pmr::polymorphic_allocator<std::pmr::string>(memory), std::move(value));
        const auto target = index == 5 ? write(instruction.result, ValueType::String) : resolve(*args[index], true);
        if (!target)
        {
            return std::unexpected(target.error());
        }
        (*target)->stringValue() = std::move(owned);
        return index == 5 ? std::expected<void, RuntimeTrap>{} : boolean(true);
    };
    switch (operation)
    {
    case LibraryOperation::RegexEmpty:
        return outputClosed(5, makeRegexPattern(memory, {}));
    case LibraryOperation::JsonNull:
        return outputClosed(5, makeJsonValue(memory, {}));
    case LibraryOperation::RegexTryCompile:
    {
        auto value = runtime::stdlib::compilePattern(text(0), memory, checkpoint);
        return value ? outputClosed(1, makeRegexPattern(memory, std::move(*value))) : boolean(false);
    }
    case LibraryOperation::JsonTryParse:
    {
        auto value = runtime::stdlib::parseJson(text(0), memory, checkpoint);
        return value ? outputClosed(1, makeJsonValue(memory, std::move(*value))) : boolean(false);
    }
    case LibraryOperation::RegexMatches:
    {
        const auto value = readPattern(args[0]->managed.closedLibrary()).matches(text(1), memory, checkpoint);
        return value ? boolean(*value) : std::expected<void, RuntimeTrap>{failure("invalid regular expression input")};
    }
    case LibraryOperation::RegexTryFind:
    {
        const auto value = readPattern(args[0]->managed.closedLibrary())
                               .find(text(1), args[2]->scalar.unsignedInteger(), memory, checkpoint);
        if (!value)
        {
            return failure("regex starting byte is outside the text or not a scalar boundary");
        }
        if (!*value)
        {
            return boolean(false);
        }
        const auto first = resolve(*args[3], true);
        if (!first)
        {
            return std::unexpected(first.error());
        }
        (*first)->scalar.setUnsignedInteger((**value).start);
        VmScalarPayload count;
        count.setUnsignedInteger((**value).count);
        return outputScalar(4, count);
    }
    case LibraryOperation::RegexReplaceAll:
    {
        auto value = readPattern(args[0]->managed.closedLibrary()).replaceAll(text(1), text(2), memory, checkpoint);
        return value ? outputText(5, std::move(*value))
                     : std::expected<void, RuntimeTrap>{failure("invalid regex replacement input")};
    }
    case LibraryOperation::JsonFromBool:
        return outputClosed(5, makeJsonValue(memory, runtime::stdlib::jsonFromBool(args[0]->scalar.boolean(), memory)));
    case LibraryOperation::JsonFromString:
    case LibraryOperation::JsonFromI64:
    case LibraryOperation::JsonFromU64:
    case LibraryOperation::JsonTryFromF32:
    case LibraryOperation::JsonTryFromF64:
    {
        auto value = [&]() -> std::expected<runtime::stdlib::JsonValue, runtime::stdlib::ParseError>
        {
            switch (operation)
            {
            case LibraryOperation::JsonFromString:
                return runtime::stdlib::jsonFromString(text(0), memory, checkpoint);
            case LibraryOperation::JsonFromI64:
                return runtime::stdlib::jsonFromNumber(args[0]->scalar.signedInteger(), memory);
            case LibraryOperation::JsonFromU64:
                return runtime::stdlib::jsonFromNumber(args[0]->scalar.unsignedInteger(), memory);
            case LibraryOperation::JsonTryFromF32:
                return runtime::stdlib::jsonFromNumber(static_cast<float>(args[0]->scalar.floating()), memory);
            default:
                return runtime::stdlib::jsonFromNumber(args[0]->scalar.floating(), memory);
            }
        }();
        const bool attempt =
            operation == LibraryOperation::JsonTryFromF32 || operation == LibraryOperation::JsonTryFromF64;
        if (!value)
        {
            return attempt ? boolean(false) : std::expected<void, RuntimeTrap>{failure("invalid JSON scalar")};
        }
        return outputClosed(attempt ? 1U : 5U, makeJsonValue(memory, std::move(*value)));
    }
    case LibraryOperation::JsonArray:
    case LibraryOperation::JsonObject:
    {
        const auto input = resolve(*args[operation == LibraryOperation::JsonArray ? 0U : 1U], false);
        if (!input)
        {
            return std::unexpected(input.error());
        }
        const auto& source = (*input)->dynamicArray();
        std::pmr::vector<runtime::stdlib::JsonValue> values(memory);
        if (source)
        {
            values.reserve(source->values.size());
            for (const auto& value : source->values)
            {
                checkpoint(1);
                values.push_back(readJson(value.managed.closedLibrary()));
            }
        }
        if (operation == LibraryOperation::JsonArray)
        {
            return outputClosed(5, makeJsonValue(memory, runtime::stdlib::jsonArray(values, memory, checkpoint)));
        }
        const auto keyInput = resolve(*args[0], false);
        if (!keyInput)
        {
            return std::unexpected(keyInput.error());
        }
        std::pmr::vector<std::string_view> keys(memory);
        if (const auto& keyValues = (*keyInput)->dynamicArray())
        {
            keys.reserve(keyValues->values.size());
            for (const auto& key : keyValues->values)
            {
                checkpoint(1);
                keys.push_back(*key.stringValue());
            }
        }
        auto value = runtime::stdlib::jsonObject(keys, values, memory, checkpoint);
        return value ? outputClosed(5, makeJsonValue(memory, std::move(*value)))
                     : std::expected<void, RuntimeTrap>{
                           failure("JSON object keys must be unique and match the value count")};
    }
    case LibraryOperation::CsvTryParse:
    {
        std::pmr::vector<runtime::stdlib::CsvRow> rows(memory);
        if (!runtime::stdlib::tryParseCsv(text(0), rows, checkpoint))
        {
            return boolean(false);
        }
        checkpoint(static_cast<std::uint64_t>(rows.size()));
        for (const auto& row : rows)
        {
            checkpoint(static_cast<std::uint64_t>(row.fields.size()));
        }
        const auto& type = program.referenceTypes[args[1]->referenceType].target;
        const auto& rowType = program.arrayTypes[type.arrayType].element;
        const auto& fieldType = program.structTypes[rowType.structType].fields[0];
        auto owned =
            std::allocate_shared<VmArrayStorage>(std::pmr::polymorphic_allocator<VmArrayStorage>(memory), memory);
        owned->values.reserve(rows.size());
        for (auto& row : rows)
        {
            VmValue item{.type = ValueType::Struct,
                         .initialized = true,
                         .structType = rowType.structType,
                         .managed = VmManagedPayload(memory)};
            auto& fields = item.fields();
            fields.emplace_back(VmValue{.type = ValueType::DynamicArray,
                                        .initialized = true,
                                        .arrayType = fieldType.arrayType,
                                        .managed = VmManagedPayload(memory)});
            auto contents =
                std::allocate_shared<VmArrayStorage>(std::pmr::polymorphic_allocator<VmArrayStorage>(memory), memory);
            contents->values.reserve(row.fields.size());
            for (auto& field : row.fields)
            {
                VmValue string{.type = ValueType::String, .initialized = true, .managed = VmManagedPayload(memory)};
                string.stringValue() = std::allocate_shared<const std::pmr::string>(
                    std::pmr::polymorphic_allocator<std::pmr::string>(memory), std::move(field));
                contents->values.push_back(std::move(string));
            }
            fields[0].dynamicArray() = std::move(contents);
            owned->values.push_back(std::move(item));
        }
        const auto target = resolve(*args[1], true);
        if (!target)
        {
            return std::unexpected(target.error());
        }
        (*target)->dynamicArray() = std::move(owned);
        return boolean(true);
    }
    case LibraryOperation::CsvToText:
    {
        const auto input = resolve(*args[0], false);
        if (!input)
        {
            return std::unexpected(input.error());
        }
        std::pmr::string output(memory);
        if (const auto& rows = (*input)->dynamicArray())
        {
            for (const auto& row : rows->values)
            {
                const auto& fields = row.fields();
                if (fields.size() != 1 || fields[0].type != ValueType::DynamicArray)
                {
                    return invalid("CSV row storage is invalid");
                }
                const auto& items = fields[0].dynamicArray();
                if (!items || items->values.empty())
                {
                    return failure("CSV row must contain at least one field");
                }
                for (std::size_t column = 0; column < items->values.size(); ++column)
                {
                    const auto& field = *items->values[column].stringValue();
                    checkpoint(static_cast<std::uint64_t>(field.size()) + 1);
                    if (column != 0)
                    {
                        output.push_back(',');
                    }
                    runtime::stdlib::appendCsvField(field, output);
                }
                output.append("\r\n");
            }
        }
        return outputText(5, std::move(output));
    }
    default:
        break;
    }
    const auto& value = readJson(args[0]->managed.closedLibrary());
    switch (operation)
    {
    case LibraryOperation::JsonKind:
    {
        VmScalarPayload kind;
        kind.setUnsignedInteger(static_cast<std::uint32_t>(value.kind()));
        return scalar(kind);
    }
    case LibraryOperation::JsonToText:
        return outputText(5, runtime::stdlib::jsonText(value, memory, checkpoint));
    case LibraryOperation::JsonTryGetMember:
    case LibraryOperation::JsonTryGetIndex:
    {
        runtime::stdlib::JsonValue child;
        const bool found = operation == LibraryOperation::JsonTryGetMember
                               ? value.tryGetMember(text(1), child, checkpoint)
                               : value.tryGetIndex(args[1]->scalar.unsignedInteger(), child, checkpoint);
        return found ? outputClosed(2, makeJsonValue(memory, std::move(child))) : boolean(false);
    }
    case LibraryOperation::JsonTryGetKey:
    case LibraryOperation::JsonTryGetString:
    case LibraryOperation::JsonTryGetNumberText:
    {
        std::string_view output;
        const bool found = operation == LibraryOperation::JsonTryGetKey
                               ? value.tryGetKey(args[1]->scalar.unsignedInteger(), output, checkpoint)
                               : value.kind() == (operation == LibraryOperation::JsonTryGetString ? JsonKind::String
                                                                                                  : JsonKind::Number) &&
                                     value.tryGetText(output);
        if (found)
        {
            checkpoint(static_cast<std::uint64_t>(output.size()));
        }
        return found ? outputText(operation == LibraryOperation::JsonTryGetKey ? 2U : 1U,
                                  std::pmr::string(output, memory))
                     : boolean(false);
    }
    case LibraryOperation::JsonTryGetBool:
    {
        bool output = false;
        VmScalarPayload payload;
        if (!value.tryGetBool(output))
        {
            return boolean(false);
        }
        payload.setBoolean(output);
        return outputScalar(1, payload);
    }
    case LibraryOperation::JsonTryGetI64:
    {
        std::int64_t output = 0;
        VmScalarPayload payload;
        if (!value.tryGetInteger(output, checkpoint))
        {
            return boolean(false);
        }
        payload.setSignedInteger(output);
        return outputScalar(1, payload);
    }
    case LibraryOperation::JsonTryGetU64:
    case LibraryOperation::JsonTryGetLength:
    {
        std::uint64_t output = 0;
        VmScalarPayload payload;
        if (!(operation == LibraryOperation::JsonTryGetLength ? value.tryGetLength(output)
                                                              : value.tryGetInteger(output, checkpoint)))
        {
            return boolean(false);
        }
        payload.setUnsignedInteger(output);
        return outputScalar(1, payload);
    }
    case LibraryOperation::JsonTryGetF32:
    {
        float output = 0;
        VmScalarPayload payload;
        if (!value.tryGetFloat(output, checkpoint))
        {
            return boolean(false);
        }
        payload.setFloating(output);
        return outputScalar(1, payload);
    }
    case LibraryOperation::JsonTryGetF64:
    {
        double output = 0;
        VmScalarPayload payload;
        if (!value.tryGetFloat(output, checkpoint))
        {
            return boolean(false);
        }
        payload.setFloating(output);
        return outputScalar(1, payload);
    }
    default:
        return invalid("unknown closed text operation");
    }
}
}
