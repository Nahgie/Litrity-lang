#include "Compiler/SemanticAnalyzer.h"

namespace litrity
{
SemanticAnalyzer::TypedValue SemanticAnalyzer::lowerFileStreamCall(const Expr& call, const Expr& member)
{
    return lowerClosedTextCall(call, member, {});
}
}
