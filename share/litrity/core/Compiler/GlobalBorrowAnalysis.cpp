#include "Compiler/SemanticAnalyzer.h"
#include "Compiler/VerificationCancellation.h"

#include <algorithm>

namespace litrity
{
void SemanticAnalyzer::releaseGlobalBorrow(std::size_t symbol)
{
    const auto& global = globals_[symbol];
    if (global.mutableBorrow || global.readOnlyBorrowCount)
    {
        return;
    }
    const auto found = std::find(borrowedGlobals_.begin(), borrowedGlobals_.end(), symbol);
    if (found != borrowedGlobals_.end())
    {
        *found = borrowedGlobals_.back();
        borrowedGlobals_.resize(borrowedGlobals_.size() - 1);
    }
}

void SemanticAnalyzer::recordGlobalBorrowCall(IrFunctionId callee, SourceRange range)
{
    if (borrowedGlobals_.empty())
    {
        return;
    }
    detail::VerificationCancellation cancellation(stop_);
    for (const auto symbol : borrowedGlobals_)
    {
        if (cancellation.poll())
        {
            return;
        }
        globalBorrowCalls_.push_back({callee, symbol, range, globals_[symbol].mutableBorrow != 0});
    }
}

void SemanticAnalyzer::verifyGlobalBorrowCalls()
{
    if (globalBorrowCalls_.empty())
    {
        return;
    }
    auto remainingWork = detail::kGlobalBorrowWorkLimit;
    const auto globalId = [&](std::size_t symbol)
    {
        return globals_[symbol].irGlobal;
    };
    const auto conflict = [&](const detail::GlobalBorrowCall& call)
    {
        error(DiagnosticCode::CallConflictsWithGlobalBorrow,
              call.range,
              "call conflicts with a live global borrow of '" + std::string(globals_[call.globalSymbol].name) + "'");
    };
    const auto analyze = [&](auto& cancellation)
    {
        return detail::analyzeGlobalBorrowCalls(program_,
                                                std::span(globalBorrowCalls_),
                                                &globalBorrowMemory_,
                                                remainingWork,
                                                cancellation,
                                                globalId,
                                                conflict);
    };
    if (!stop_.stop_possible())
    {
        detail::UncancelledVerification cancellation;
        static_cast<void>(analyze(cancellation));
        return;
    }
    detail::VerificationCancellation cancellation(stop_);
    static_cast<void>(analyze(cancellation));
}
}
