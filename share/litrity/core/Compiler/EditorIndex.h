#pragma once

#include "Runtime/PhysicalSize.h"

#include "Compiler/Ast.h"
#include "Compiler/TypedIR.h"
#include "Compiler/BuiltinMethods.h"

#include <algorithm>
#include <span>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>
#include <cstdint>
#include <limits>

namespace litrity
{
enum class EditorBindingKind : std::uint8_t
{
    Local,
    Global,
    Enumeration,
    Structure,
    Field,
    EnumMember,
    Module,
    NativeNamespace,
};

struct EditorBinding
{
    SourceRange declaration;
    IrTypeMetadata type;
    SourceRange visibility;
    SourceRange initializer;
    bool parameter = false;
    EditorBindingKind kind = EditorBindingKind::Local;
    std::uint32_t container = std::numeric_limits<std::uint32_t>::max();
    ModuleId module = kInvalidModuleId;
    bool exported = false;
    bool writable = true;
    std::optional<BuiltinScope> methods{};
};

struct EditorOccurrence
{
    SourceRange use;
    SourceRange declaration;
};

struct EditorCall
{
    SourceRange range;
    SourceRange callee;
    std::size_t argumentOffset = 0;
    std::size_t argumentCount = 0;
    IrTypeMetadata result;
};

struct EditorNativeCandidate
{
    SourceId source = kInvalidSourceId;
    ModuleId module = kInvalidModuleId;
    interop::NativeBinding binding;
    std::string qualifier;
    // The frontend's Native namespace lookup is hidden by live value bindings.
    std::uint32_t blockingKinds = (std::uint32_t{1} << static_cast<std::uint32_t>(EditorBindingKind::Local)) |
                                  (std::uint32_t{1} << static_cast<std::uint32_t>(EditorBindingKind::Global));
};

struct EditorNamespace
{
    SourceId source;
    std::string_view name;
    BuiltinScope methods;
    IrTypeMetadata receiver;
    std::uint32_t blockingKinds = 0;
};

enum class EditorKeywordKind : std::uint8_t
{
    Await,
    Spawn,
    All,
    Yield,
};

struct EditorKeyword
{
    SourceRange range;
    EditorKeywordKind kind;
};

// Optional compiler-owned analysis output. Offsets refer to the corresponding
// SourceManager; no borrowed names, AST pointers or executable artifact fields.
// The consumer may publish it only after compilation and finish both succeed.
class EditorIndex
{
public:
    static constexpr std::size_t kMaximumEntries = runtime::physicalSizeLimit(262144);
    static constexpr std::uint64_t kMaximumCandidateWork = std::uint64_t{16} * 1024U * 1024U;

    void invalidate() noexcept
    {
        failed_ = true;
        ready_ = false;
    }

    void nativeCandidate(SourceId source,
                         ModuleId module,
                         interop::NativeBinding binding,
                         std::string_view qualifier = "native")
    {
        if (nativeCandidates_.size() >= kMaximumEntries)
        {
            failed_ = true;
            return;
        }
        nativeCandidates_.emplace_back(source, module, std::move(binding), std::string(qualifier));
    }

    void expression(ExprId id, IrTypeMetadata type)
    {
        if (id >= kMaximumEntries)
        {
            failed_ = true;
            return;
        }
        if (id >= expressionTypes_.size())
        {
            expressionTypes_.resize(static_cast<std::size_t>(id) + 1);
        }
        expressionTypes_[id] = type;
    }

    void keyword(SourceRange range, EditorKeywordKind kind)
    {
        if (keywords_.size() >= kMaximumEntries)
        {
            failed_ = true;
            return;
        }
        keywords_.push_back({range, kind});
    }

    void declare(SourceRange declaration,
                 IrTypeMetadata type,
                 bool parameter,
                 EditorBindingKind kind = EditorBindingKind::Local,
                 std::uint32_t container = std::numeric_limits<std::uint32_t>::max(),
                 ModuleId module = kInvalidModuleId,
                 bool exported = false,
                 bool writable = true)
    {
        if (bindings_.size() >= kMaximumEntries)
        {
            failed_ = true;
            return;
        }
        const SourceRange visibility = kind == EditorBindingKind::Local
                                           ? SourceRange{}
                                           : SourceRange{declaration.sourceId, 0, static_cast<std::size_t>(-1)};
        bindings_.push_back(
            {declaration, type, visibility, {}, parameter, kind, container, module, exported, writable});
    }

    void use(SourceRange range, SourceRange declaration)
    {
        if (!occurrences_.empty() && key(occurrences_.back().use) == key(range) &&
            key(occurrences_.back().declaration) == key(declaration))
        {
            return;
        }
        if (occurrences_.size() >= kMaximumEntries)
        {
            failed_ = true;
            return;
        }
        occurrences_.push_back({range, declaration});
    }

    void namedUse(SourceRange range, std::string_view name, SourceRange declaration)
    {
        if (range.endOffset >= range.beginOffset && range.endOffset - range.beginOffset >= name.size())
        {
            use({range.sourceId, range.endOffset - name.size(), range.endOffset}, declaration);
        }
    }

    [[nodiscard]] bool finish(const Ast& ast, const TypedProgram& program, std::stop_token stop)
    {
        if (failed_ || stop.stop_requested())
        {
            return false;
        }
        std::ranges::sort(bindings_,
                          {},
                          [](const EditorBinding& binding)
                          {
                              return key(binding.declaration);
                          });

        for (const auto& declaration : ast.enums())
        {
            if (stop.stop_requested())
            {
                return false;
            }
            extent(declaration.nameRange,
                   {declaration.range.sourceId, 0, static_cast<std::size_t>(-1)},
                   declaration.range);
        }
        for (const auto& declaration : ast.structs())
        {
            if (stop.stop_requested())
            {
                return false;
            }
            extent(declaration.nameRange,
                   {declaration.range.sourceId, 0, static_cast<std::size_t>(-1)},
                   declaration.range);
        }
        for (const auto& expression : ast.expressions())
        {
            if (stop.stop_requested())
            {
                return false;
            }
            if (!expression.selected)
            {
                continue;
            }
            if (expression.kind == ExprKind::Await || expression.kind == ExprKind::Spawn)
            {
                keyword(expression.range,
                        expression.kind == ExprKind::Await ? EditorKeywordKind::Await : EditorKeywordKind::Spawn);
                if (failed_)
                {
                    return false;
                }
            }
            if (expression.kind != ExprKind::Call)
            {
                continue;
            }
            if (calls_.size() >= kMaximumEntries || expression.argumentCount > kMaximumEntries - arguments_.size())
            {
                return false;
            }
            calls_.push_back({expression.range,
                              ast.expr(expression.first).range,
                              arguments_.size(),
                              expression.argumentCount,
                              expressionType(static_cast<ExprId>(&expression - ast.expressions().data()))});
            for (auto argument = expression.firstArgument; argument != kInvalidArgumentId;)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = ast.argument(argument);
                arguments_.push_back(value.range);
                argumentTypes_.push_back(expressionType(value.expression));
                argument = value.next;
            }
        }
        std::ranges::sort(calls_,
                          {},
                          [](const EditorCall& call)
                          {
                              return key(call.range);
                          });
        std::vector<BlockId> work;
        for (const auto& function : ast.functions())
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto body = ast.block(function.body).range;
            for (auto parameter = function.firstParameter; parameter != kInvalidParameterId;)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = ast.parameter(parameter);
                extent(value.nameRange, body);
                parameter = value.next;
            }
            work.push_back(function.body);
        }
        while (!work.empty())
        {
            const auto item = work.back();
            work.pop_back();
            const auto& block = ast.block(item);
            for (auto id = block.firstStatement; id != kInvalidStatementId;)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& statement = ast.statement(id);
                id = statement.next;
                switch (statement.kind)
                {
                case StatementKind::LocalDeclaration:
                case StatementKind::ConstDeclaration:
                case StatementKind::StructInitialization:
                case StatementKind::MapInitialization:
                    extent(statement.nameRange,
                           {statement.range.sourceId, statement.range.endOffset, block.range.endOffset},
                           statement.kind == StatementKind::StructInitialization ||
                                   statement.kind == StatementKind::MapInitialization
                               ? statement.range
                               : SourceRange{});
                    if (statement.kind == StatementKind::ConstDeclaration)
                    {
                        const auto binding = std::ranges::lower_bound(bindings_,
                                                                      key(statement.nameRange),
                                                                      {},
                                                                      [](const EditorBinding& value)
                                                                      {
                                                                          return key(value.declaration);
                                                                      });
                        if (binding != bindings_.end() && key(binding->declaration) == key(statement.nameRange))
                        {
                            binding->writable = false;
                        }
                    }
                    break;
                case StatementKind::For:
                    if (statement.initializer != kInvalidStatementId)
                    {
                        const auto& initializer = ast.statement(statement.initializer);
                        extent(initializer.nameRange,
                               {statement.range.sourceId, initializer.range.endOffset, statement.range.endOffset});
                    }
                    break;
                case StatementKind::Foreach:
                    extent(statement.nameRange, ast.block(statement.firstBlock).range);
                    extent(statement.secondNameRange, ast.block(statement.firstBlock).range);
                    break;
                default:
                    break;
                }
                if (statement.firstBlock != kInvalidBlockId)
                {
                    work.push_back(statement.firstBlock);
                }
                if (statement.secondBlock != kInvalidBlockId)
                {
                    work.push_back(statement.secondBlock);
                }
                for (auto clause = statement.firstSwitchCase; clause != kInvalidSwitchCaseId;)
                {
                    if (stop.stop_requested())
                    {
                        return false;
                    }
                    const auto& branch = ast.switchCase(clause);
                    work.push_back(branch.body);
                    clause = branch.next;
                }
            }
        }
        for (auto& binding : bindings_)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            if (binding.kind != EditorBindingKind::Local && binding.kind != EditorBindingKind::Global &&
                binding.kind != EditorBindingKind::Field)
            {
                continue;
            }
            auto type = binding.type;
            if (type.type == ValueType::Reference)
            {
                const auto& reference = program.referenceType(type.referenceType);
                binding.writable = binding.writable && !reference.readOnly;
                type = reference.target;
            }
            if (type.enumType != kInvalidIrEnumId)
            {
                if (program.enumType(type.enumType).isFlags)
                {
                    binding.methods = BuiltinScope::Flags;
                }
            }
            else if (isFloatingType(type.type))
            {
                binding.methods = BuiltinScope::Float;
            }
            else if (type.type == ValueType::String)
            {
                binding.methods = BuiltinScope::String;
            }
            else if (isStringViewType(type.type))
            {
                binding.methods = BuiltinScope::StringView;
            }
            else if (binding.kind != EditorBindingKind::Field && type.arrayType != kInvalidIrArrayId &&
                     program.arrayType(type.arrayType).dynamic)
            {
                binding.methods = BuiltinScope::DynamicArray;
            }
            else if (binding.kind != EditorBindingKind::Field && type.containerType < program.containerTypeCount() &&
                     program.containerType(type.containerType).kind == ContainerKind::FlatMap)
            {
                binding.methods = BuiltinScope::Map;
            }
        }
        constexpr std::uint32_t kNamespaceBlockers =
            (std::uint32_t{1} << static_cast<std::uint32_t>(EditorBindingKind::Local)) |
            (std::uint32_t{1} << static_cast<std::uint32_t>(EditorBindingKind::Global)) |
            (std::uint32_t{1} << static_cast<std::uint32_t>(EditorBindingKind::Enumeration)) |
            (std::uint32_t{1} << static_cast<std::uint32_t>(EditorBindingKind::Structure)) |
            (std::uint32_t{1} << static_cast<std::uint32_t>(EditorBindingKind::Module)) |
            (std::uint32_t{1} << static_cast<std::uint32_t>(EditorBindingKind::NativeNamespace));
        // Implicit namespaces are common to every source, including an empty
        // library module. Keep one template per namespace, not per binding/file.
        namespaces_.push_back({kInvalidSourceId, "math", BuiltinScope::Math, {}, kNamespaceBlockers});
        namespaces_.push_back({kInvalidSourceId, "unicode", BuiltinScope::Unicode, {}, kNamespaceBlockers});
        namespaces_.push_back({kInvalidSourceId, "f32", BuiltinScope::FloatType, {.type = ValueType::F32}});
        namespaces_.push_back({kInvalidSourceId, "f64", BuiltinScope::FloatType, {.type = ValueType::F64}});
        namespaces_.push_back({kInvalidSourceId, "i8", BuiltinScope::IntegerType, {.type = ValueType::I8}});
        namespaces_.push_back({kInvalidSourceId, "i16", BuiltinScope::IntegerType, {.type = ValueType::I16}});
        namespaces_.push_back({kInvalidSourceId, "i32", BuiltinScope::IntegerType, {.type = ValueType::I32}});
        namespaces_.push_back({kInvalidSourceId, "i64", BuiltinScope::IntegerType, {.type = ValueType::I64}});
        namespaces_.push_back({kInvalidSourceId, "u8", BuiltinScope::IntegerType, {.type = ValueType::U8}});
        namespaces_.push_back({kInvalidSourceId, "u16", BuiltinScope::IntegerType, {.type = ValueType::U16}});
        namespaces_.push_back({kInvalidSourceId, "u32", BuiltinScope::IntegerType, {.type = ValueType::U32}});
        namespaces_.push_back({kInvalidSourceId, "u64", BuiltinScope::IntegerType, {.type = ValueType::U64}});
        namespaces_.push_back({kInvalidSourceId, "string", BuiltinScope::StringType, {.type = ValueType::String}});
        ready_ = !stop.stop_requested();
        return ready_;
    }

    [[nodiscard]] bool ready() const noexcept
    {
        return ready_;
    }

    [[nodiscard]] std::span<const EditorBinding> bindings() const noexcept
    {
        return bindings_;
    }

    [[nodiscard]] std::span<const EditorOccurrence> occurrences() const noexcept
    {
        return occurrences_;
    }

    [[nodiscard]] std::span<const EditorCall> calls() const noexcept
    {
        return calls_;
    }

    [[nodiscard]] std::span<const SourceRange> arguments() const noexcept
    {
        return arguments_;
    }

    [[nodiscard]] std::span<const IrTypeMetadata> argumentTypes() const noexcept
    {
        return argumentTypes_;
    }

    [[nodiscard]] std::span<const EditorNativeCandidate> nativeCandidates() const noexcept
    {
        return nativeCandidates_;
    }

    [[nodiscard]] std::span<const EditorNamespace> namespaces() const noexcept
    {
        return namespaces_;
    }

    [[nodiscard]] std::span<const EditorKeyword> keywords() const noexcept
    {
        return keywords_;
    }

    static std::tuple<SourceId, std::size_t, std::size_t> key(SourceRange range) noexcept
    {
        return std::tuple(range.sourceId, range.beginOffset, range.endOffset);
    }

private:
    [[nodiscard]] IrTypeMetadata expressionType(ExprId id) const noexcept
    {
        return id < expressionTypes_.size() ? expressionTypes_[id] : IrTypeMetadata{};
    }

    void extent(SourceRange declaration, SourceRange visibility, SourceRange initializer = {})
    {
        const auto binding = std::ranges::lower_bound(bindings_,
                                                      key(declaration),
                                                      {},
                                                      [](const EditorBinding& value)
                                                      {
                                                          return key(value.declaration);
                                                      });
        if (binding != bindings_.end() && key(binding->declaration) == key(declaration))
        {
            binding->visibility = visibility;
            binding->initializer = initializer;
        }
    }

    std::vector<EditorBinding> bindings_;
    std::vector<EditorOccurrence> occurrences_;
    std::vector<EditorCall> calls_;
    std::vector<SourceRange> arguments_;
    std::vector<IrTypeMetadata> argumentTypes_;
    std::vector<IrTypeMetadata> expressionTypes_;
    std::vector<EditorNativeCandidate> nativeCandidates_;
    std::vector<EditorNamespace> namespaces_;
    std::vector<EditorKeyword> keywords_;
    bool failed_ = false;
    bool ready_ = false;
};
}
