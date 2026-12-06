#pragma once

#include "Cpp/CppEmitter.h"
#include "Support/Json.h"
#include "Support/Sha256.h"

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <utility>

namespace litrity::build
{
// The final build inspects and compiles the same preprocessed translation unit.
// Accept only complete, global C definitions. The original ABI and a private
// digest-qualified entry both reach the same body and the same provider state.
class NativeIntegerLeafProof
{
public:
    explicit NativeIntegerLeafProof(const JsonDocument& ast) noexcept
        : ast_(ast)
    {
    }

    void prepare(std::string& source, std::vector<CppNativeIntegerLeaf>& leaves)
    {
        if (field(0, "kind") != "TranslationUnitDecl")
        {
            return;
        }
        const auto children = ast_.member(0, "inner");
        for (auto n = ast_.first(children); n != kNoJson; n = ast_.next(children, n))
        {
            if (field(n, "kind") == "NamespaceDecl" && field(n, "name").empty())
            {
                const auto variables = ast_.member(n, "inner");
                for (auto v = ast_.first(variables); v != kNoJson; v = ast_.next(variables, v))
                {
                    if (constantCounter(v))
                    {
                        counters_.insert(field(v, "id"));
                    }
                }
            }
            if (field(n, "kind") == "LinkageSpecDecl" && field(n, "language") == "C")
            {
                const auto declarations = ast_.member(n, "inner");
                for (auto f = ast_.first(declarations); f != kNoJson; f = ast_.next(declarations, f))
                {
                    select(f, source);
                }
            }
        }
        if (entries_.empty())
        {
            return;
        }
        const auto digest = sha256Hex(std::as_bytes(std::span(source)));
        // Replace from the end so every offset refers to the inspected bytes.
        for (const auto& [position, name] : entries_)
        {
            auto entry = "litrity_leaf_" + digest + "_" + std::string(name);
            if (source.find(entry) != std::string::npos)
            {
                continue;
            }
            source.replace(position, name.size(), entry);
            source +=
                "\nextern \"C\" int " + std::string(name) + "(int value)\n{\n    return " + entry + "(value);\n}\n";
            leaves.push_back(CppNativeIntegerLeaf(std::string(name), std::move(entry)));
        }
    }

private:
    std::string_view field(JsonId node, std::string_view key) const noexcept
    {
        return ast_.string(ast_.member(node, key));
    }

    std::string_view type(JsonId node) const noexcept
    {
        const auto t = ast_.member(node, "type");
        const auto canonical = field(t, "desugaredQualType");
        return canonical.empty() ? field(t, "qualType") : canonical;
    }

    JsonId only(JsonId node) const noexcept
    {
        const auto list = ast_.member(node, "inner");
        const auto first = ast_.first(list);
        return first != kNoJson && ast_.next(list, first) == kNoJson ? first : kNoJson;
    }

    bool constantCounter(JsonId node) const noexcept
    {
        const auto t = type(node);
        if (field(node, "kind") != "VarDecl" || ast_.member(node, "tls") != kNoJson ||
            (t != "unsigned int" && t != "unsigned long" && t != "unsigned long long"))
        {
            return false;
        }
        auto value = only(node);
        if (field(value, "kind") == "ImplicitCastExpr" && field(value, "castKind") == "IntegralCast")
        {
            value = only(value);
        }
        return field(value, "kind") == "IntegerLiteral" && field(value, "value") == "0";
    }

    bool expression(JsonId node, std::string_view parameter) const noexcept
    {
        if (type(node) != "int")
        {
            return false;
        }
        const auto kind = field(node, "kind");
        if (kind == "DeclRefExpr")
        {
            return field(ast_.member(node, "referencedDecl"), "id") == parameter;
        }
        if (kind == "IntegerLiteral")
        {
            return true;
        }
        const auto cast = field(node, "castKind");
        if (kind == "ParenExpr" || (kind == "ImplicitCastExpr" && (cast == "LValueToRValue" || cast == "NoOp")))
        {
            return expression(only(node), parameter);
        }
        constexpr std::array<std::string_view, 8> operators{"+", "-", "*", "/", "%", "&", "|", "^"};
        if (kind != "BinaryOperator" || !std::ranges::contains(operators, field(node, "opcode")))
        {
            return false;
        }
        const auto list = ast_.member(node, "inner");
        const auto left = ast_.first(list);
        const auto right = ast_.next(list, left);
        return right != kNoJson && ast_.next(list, right) == kNoJson && expression(left, parameter) &&
               expression(right, parameter);
    }

    bool body(JsonId node, std::string_view parameter) const noexcept
    {
        const auto list = ast_.member(node, "inner");
        auto statement = ast_.first(list);
        if (field(statement, "kind") == "UnaryOperator" && field(statement, "opcode") == "++")
        {
            const auto operand = only(statement);
            if (field(operand, "kind") != "DeclRefExpr" ||
                !counters_.contains(field(ast_.member(operand, "referencedDecl"), "id")))
            {
                return false;
            }
            statement = ast_.next(list, statement);
        }
        return field(statement, "kind") == "ReturnStmt" && ast_.next(list, statement) == kNoJson &&
               expression(only(statement), parameter);
    }

    void select(JsonId f, std::string_view source)
    {
        const auto name = field(f, "name");
        const auto signature = type(f);
        if (field(f, "kind") != "FunctionDecl" || name.empty() || field(f, "mangledName") != name ||
            name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != name.npos ||
            ast_.member(f, "storageClass") != kNoJson || ast_.member(f, "inline") != kNoJson ||
            ast_.member(f, "constexpr") != kNoJson ||
            (signature != "int (int)" && signature != "std::int32_t (std::int32_t)"))
        {
            return;
        }
        const auto nodes = ast_.member(f, "inner");
        const auto param = ast_.first(nodes);
        const auto block = ast_.next(nodes, param);
        if (field(param, "kind") != "ParmVarDecl" || type(param) != "int" ||
            ast_.first(ast_.member(param, "inner")) != kNoJson || field(block, "kind") != "CompoundStmt" ||
            !body(block, field(param, "id")))
        {
            return;
        }
        for (auto attr = ast_.next(nodes, block); attr != kNoJson; attr = ast_.next(nodes, attr))
        {
            const auto kind = field(attr, "kind");
            if ((kind != "NoThrowAttr" && kind != "StrictFPAttr") || ast_.raw(ast_.member(attr, "implicit")) != "true")
            {
                return;
            }
        }
        const auto loc = ast_.member(f, "loc");
        const auto offset = ast_.integer(ast_.member(loc, "offset"));
        if (offset && *offset >= 0 && static_cast<std::size_t>(*offset) < source.size() &&
            source.substr(static_cast<std::size_t>(*offset), name.size()) == name)
        {
            entries_.emplace(static_cast<std::size_t>(*offset), name);
        }
    }

    const JsonDocument& ast_;
    std::set<std::string_view> counters_;
    std::map<std::size_t, std::string_view, std::greater<>> entries_;
};
}
