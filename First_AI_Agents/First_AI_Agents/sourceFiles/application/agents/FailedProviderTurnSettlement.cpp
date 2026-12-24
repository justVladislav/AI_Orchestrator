#include "ai/application/agents/FailedProviderTurnSettlement.hpp"

#include "ai/application/budget/CostCalculation.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

namespace ai::application {

namespace {

// Only these two are new failures of the SETTLEMENT itself; any other stop code of the guard (a cap this turn tripped, an inconsistent cache
// breakdown) is the guard's own business and keeps driving the Run through checkActive()/the next admission.
bool isSettlementFailure(const common::Error& error)
{
    return error.code == "provider_budget.persistence_failed" || error.code == "provider_budget.usage_overflow";
}

// The closed alphabet of a report token; anything else becomes '?'. Bounded by `maxBytes` (a cut is marked with "...").
std::string boundedReportToken(std::string_view text, std::size_t maxBytes)
{
    std::string out;
    out.reserve(std::min(text.size(), maxBytes) + 3);
    for (const char ch : text) {
        if (out.size() >= maxBytes) {
            out += "...";
            break;
        }
        const bool plain = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '.'
            || ch == ':' || ch == '-' || ch == '$' || ch == '/' || ch == '[' || ch == ']';
        out.push_back(plain ? ch : '?');
    }
    return out;
}

} // namespace

std::optional<std::string> describeFailedTurn(const providers::FailedTurnFacts& facts, std::string_view errorCode)
{
    const auto& diagnostic = facts.diagnostic;
    if (!diagnostic.available) return std::nullopt;
    std::string line = "turn " + std::to_string(diagnostic.turnIndex)
        + (diagnostic.afterToolResult ? " (after tool result)" : " (first reply)") + " failed: " + boundedReportToken(errorCode, 48);
    if (diagnostic.violation != providers::ToolArgumentViolationKind::None) {
        line += "; tool=" + boundedReportToken(diagnostic.toolName, 48);
        line += std::string("; violation=") + providers::toolArgumentViolationName(diagnostic.violation);
        line += "; field=" + boundedReportToken(diagnostic.fieldPath, providers::kToolArgumentViolationPathMaxBytes + 3);
    }
    return line;
}

FailedTurnSettlement settleFailedProviderTurn(
    const providers::FailedTurnFacts& facts,
    models::TokenUsage& localUsage,
    std::uint64_t longContextThresholdInputTokens,
    std::uint64_t& localUnrecordedTurns,
    ProviderSessionBudgetGuard* guard)
{
    FailedTurnSettlement settlement;

    if (facts.reportedUsage.has_value()) {
        // A reported usage (an explicit 0/0 included) is KNOWN and counted exactly once in each of the two different totals.
        settlement.kind = FailedTurnSettlementKind::KnownUsage;
        settlement.countedUsage = *facts.reportedUsage;
        accumulateResponseUsage(localUsage, *facts.reportedUsage, longContextThresholdInputTokens);
        if (guard != nullptr) {
            const auto completed = guard->completeProviderTurn(*facts.reportedUsage, true);
            if (!completed.success() && isSettlementFailure(*completed.error())) settlement.budgetError = *completed.error();
        }
        return settlement;
    }

    if (facts.dispatch == providers::TurnDispatch::MaybeSent) {
        // Possibly paid for, nothing usable: a gap in the totals, never a guessed number and never a "known zero".
        settlement.kind = FailedTurnSettlementKind::UnknownUsage;
        if (localUnrecordedTurns < std::numeric_limits<std::uint64_t>::max()) ++localUnrecordedTurns;
        if (guard != nullptr) {
            const auto recorded = guard->abandonUnrecordedProviderTurn();
            if (!recorded.success() && isSettlementFailure(*recorded.error())) settlement.budgetError = *recorded.error();
        }
        return settlement;
    }

    settlement.kind = facts.dispatch == providers::TurnDispatch::NotSent ? FailedTurnSettlementKind::NotSent
                                                                           : FailedTurnSettlementKind::Unchanged;
    if (guard != nullptr) guard->abandonProviderTurn();
    return settlement;
}

std::optional<AgentProviderTurn> refusedTurnRecord(
    const std::string& turnId,
    const std::string& sessionId,
    std::size_t turnIndex,
    const models::TokenUsage& usage,
    std::chrono::system_clock::time_point createdAt,
    std::optional<std::uint64_t> requestedMaxOutputTokens)
{
    constexpr std::uint64_t kIntMax = static_cast<std::uint64_t>(std::numeric_limits<int>::max());
    if (usage.inputTokens > kIntMax || usage.outputTokens > kIntMax) return std::nullopt;
    AgentProviderTurn record;
    record.turnId = turnId;
    record.sessionId = sessionId;
    record.turnIndex = turnIndex;
    record.finishReason = "refused";
    record.inputTokens = static_cast<int>(usage.inputTokens);
    record.outputTokens = static_cast<int>(usage.outputTokens);
    record.callCount = 0;
    record.createdAt = createdAt;
    record.diagnostics.requestedMaxOutputTokens = requestedMaxOutputTokens;
    return record;
}

} // namespace ai::application
