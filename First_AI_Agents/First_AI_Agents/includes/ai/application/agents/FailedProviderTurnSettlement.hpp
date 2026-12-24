#pragma once

#include "ai/application/agents/AgentToolTypes.hpp"
#include "ai/application/budget/ProviderExecutionBudget.hpp"
#include "ai/common/Result.hpp"
#include "ai/models/TokenUsage.hpp"
#include "ai/providers/ProviderAgentSessionTypes.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ai::application {

/**
 * L4-h B1: the ONE settlement of a provider turn that was admitted, really handed to a session, and did not end in a usable, accounted
 * answer - shared by the Runner's and the Planner's turn loops so the two never drift apart.
 *
 * What it decides, from the adapter's own facts (FailedTurnFacts) and nothing else:
 *   KnownUsage   the server reported the usage of the refused answer (an explicit 0/0 included): it is added ONCE to the caller's local
 *                aggregate and ONCE to the shared guard (two different totals), and the slot is released by completeProviderTurn.
 *   UnknownUsage the request MAY have been paid for and nothing usable came back: the caller's local gap counter grows by one even without
 *                a guard, and the shared guard records ONE unrecorded turn and releases the slot (abandonUnrecordedProviderTurn). No number
 *                is invented.
 *   NotSent      the request provably never left the process: only the slot is released.
 *   Unchanged    the adapter reports no fact (Unspecified, the cloud adapters, old doubles): the previous behaviour - the slot is released
 *                and nothing is counted. This is not a proof that nothing was spent.
 *
 * Contract for the caller: call it only after a REAL begin/submit call of the session of an ADMITTED slot, exactly once per such call. A
 * refused admission owns no slot and must never be settled here (it would release another worker's slot).
 *
 * budgetError is set only when the guard itself raised provider_budget.persistence_failed or provider_budget.usage_overflow during this
 * settlement; it takes priority over the session's own failure code. A cap that this turn tripped (the guard now carries its stop code) is
 * not an error of the settlement: the guard keeps driving the Run through its stop code. The local numbers are updated whatever the guard says.
 */
enum class FailedTurnSettlementKind { Unchanged, NotSent, KnownUsage, UnknownUsage };

struct FailedTurnSettlement {
    FailedTurnSettlementKind kind {FailedTurnSettlementKind::Unchanged};
    // The usage that was counted (KnownUsage only).
    std::optional<models::TokenUsage> countedUsage;
    std::optional<common::Error> budgetError;
};

/// `guard` may be null (no shared accounting): the local aggregate and the local gap counter are still updated.
[[nodiscard]] FailedTurnSettlement settleFailedProviderTurn(
    const providers::FailedTurnFacts& facts,
    models::TokenUsage& localUsage,
    std::uint64_t longContextThresholdInputTokens,
    std::uint64_t& localUnrecordedTurns,
    ProviderSessionBudgetGuard* guard);

/// R1-B: ONE bounded, content-free report line for a failed turn, built from the adapter's own FailedTurnDiagnostic and the failure's closed
/// error code - the same text for the Planner and for a Worker, so one and the same refusal reads identically in both reports. Shape:
///   "turn 1 (after tool result) failed: <code>[; tool=<declared tool>; violation=<kind>; field=<schema path>]"
/// The bracketed part exists only for agent_session.arguments_schema_mismatch. The text never contains an argument, a value, a key chosen by
/// the model, an answer text or a server message; every part is reduced to [A-Za-z0-9_.:$/\[\]-] and bounded. nullopt when the adapter
/// reported no diagnostic (the cloud adapters, old doubles): then nothing is invented.
[[nodiscard]] std::optional<std::string> describeFailedTurn(const providers::FailedTurnFacts& facts, std::string_view errorCode);

/// The audit row of a refused answer whose usage was reported: finish reason "refused", no calls, no text, no payload. nullopt when the
/// two counts do not fit the audit row's int fields (the caller then notes a lost turn record; the usage is already counted, never zeroed).
[[nodiscard]] std::optional<AgentProviderTurn> refusedTurnRecord(
    const std::string& turnId,
    const std::string& sessionId,
    std::size_t turnIndex,
    const models::TokenUsage& usage,
    std::chrono::system_clock::time_point createdAt,
    std::optional<std::uint64_t> requestedMaxOutputTokens);

} // namespace ai::application
