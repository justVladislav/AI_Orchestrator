// L4-h B1: the settlement of a provider turn that was admitted, handed to a session and failed (FailedProviderTurnSettlement) over the REAL
// shared budget guard (ProviderSessionBudgetGuard), plus the guard's two new operations (completeProviderTurn with an explicit usage flag,
// abandonUnrecordedProviderTurn) and the audit row of a refused answer.
//
// Application-only: no Qt, HTTP, SQLite or file. Every expected number is a literal of the input facts, never the result of the accumulator
// under test. A failing check or any setup failure makes the process exit non-zero (the checks are not assert()s and stay active under NDEBUG).
// "The slot was released" is measured, not assumed: with one request allowed at a time, a following admission would block if the slot were
// still held, so it is probed on a helper thread that is given up after a bounded wait.

#include "ai/application/agents/FailedProviderTurnSettlement.hpp"
#include "ai/application/budget/ProviderExecutionBudget.hpp"

#include <chrono>
#include <cstdint>
#include <exception>
#include <future>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <vector>

using namespace ai::application;
namespace providers = ai::providers;
namespace models = ai::models;
namespace common = ai::common;

namespace {

int failures = 0;
int checks = 0;

void check(bool condition, const std::string& what)
{
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

models::TokenUsage usageOf(std::uint64_t input, std::uint64_t output)
{
    models::TokenUsage usage;
    usage.inputTokens = input;
    usage.outputTokens = output;
    return usage;
}

providers::FailedTurnFacts facts(providers::TurnDispatch dispatch, std::optional<models::TokenUsage> usage = std::nullopt)
{
    providers::FailedTurnFacts value;
    value.dispatch = dispatch;
    value.reportedUsage = std::move(usage);
    return value;
}

ProviderExecutionBudgetPolicy roomyPolicy()
{
    ProviderExecutionBudgetPolicy policy;
    policy.maxInputTokens = 1'000'000;
    policy.maxOutputTokens = 1'000'000;
    policy.maxTurns = 24;
    return policy;
}

// With ONE request allowed at a time: is the slot free? An admission blocks while another request is in flight; it is given up after a
// bounded wait and the stop token ends the wait (the guard honours it), so a held slot is a failed check, never a hung test.
bool slotIsFree(ProviderSessionBudgetGuard& guard)
{
    std::stop_source source;
    auto probe = std::async(std::launch::async, [&guard, token = source.get_token()] { return guard.beginProviderTurn(token); });
    if (probe.wait_for(std::chrono::seconds(3)) == std::future_status::ready) {
        const auto admitted = probe.get();
        if (admitted.success()) guard.abandonProviderTurn();   // give the probe's own slot back
        return admitted.success();
    }
    source.request_stop();
    probe.wait();
    return false;
}

// ---- the settlement -------------------------------------------------------------------------------------------------------------------

void testKnownUsageIsCountedOnceInTheLocalAggregateAndOnceInTheGuard()
{
    ProviderSessionBudgetGuard guard(roomyPolicy());
    check(guard.beginProviderTurn().success(), "admit the turn");
    models::TokenUsage local = usageOf(100, 20);   // an earlier turn of this operation
    std::uint64_t gap = 0;
    const auto settled = settleFailedProviderTurn(facts(providers::TurnDispatch::MaybeSent, usageOf(37, 11)), local, 0, gap, &guard);
    check(settled.kind == FailedTurnSettlementKind::KnownUsage && settled.countedUsage.has_value() && !settled.budgetError.has_value(), "a reported usage is KnownUsage, no error");
    check(settled.countedUsage->inputTokens == 37 && settled.countedUsage->outputTokens == 11, "...and says which numbers were counted");
    check(local.inputTokens == 137 && local.outputTokens == 31, "the local aggregate gained exactly 37/11 once (100/20 + 37/11)");
    check(gap == 0, "no gap");
    const auto usage = guard.usage();
    check(usage.inputTokens == 37 && usage.outputTokens == 11 && usage.turnsCompleted == 1 && usage.turnsStarted == 1, "the guard counted the turn once: 37/11, 1 completed");
    check(usage.usageAuthoritative && usage.unrecordedUsageTurns == 0 && usage.stopCode.empty(), "the accounting stays authoritative, no gap, no stop");
    check(slotIsFree(guard), "the slot was released");
}

void testAReportedZeroIsAKnownZeroNotAGap()
{
    ProviderSessionBudgetGuard guard(roomyPolicy());
    check(guard.beginProviderTurn().success(), "admit the turn");
    models::TokenUsage local;
    std::uint64_t gap = 0;
    const auto settled = settleFailedProviderTurn(facts(providers::TurnDispatch::MaybeSent, usageOf(0, 0)), local, 0, gap, &guard);
    check(settled.kind == FailedTurnSettlementKind::KnownUsage && settled.countedUsage.has_value() && !settled.budgetError.has_value(), "an explicit 0/0 is a known usage");
    check(local.inputTokens == 0 && local.outputTokens == 0 && gap == 0, "nothing was added and no gap was recorded");
    const auto usage = guard.usage();
    check(usage.turnsCompleted == 1 && usage.usageAuthoritative && usage.stopCode.empty() && usage.unrecordedUsageTurns == 0,
        "the guard completed the turn without 'usage unavailable' and stays authoritative");
    check(slotIsFree(guard), "the slot was released");

    // the same 0/0 through the OLD overload is still 'unavailable' (default adapters keep the old rule)
    ProviderSessionBudgetGuard oldRule(roomyPolicy());
    check(oldRule.beginProviderTurn().success(), "admit");
    const auto old = oldRule.completeProviderTurn(usageOf(0, 0));
    check(!old.success() && old.error()->code == "provider_budget.usage_unavailable" && !oldRule.usage().usageAuthoritative,
        "the one-argument completeProviderTurn keeps treating 0/0 as unavailable");
}

// B1-R1: an explicitly reported 0/0 is a known zero ONLY when its cache fields are consistent too. Each case below is a report whose input/output are
// zero but whose cache part is malformed: the guard must stop with usage_invalid and must not stay authoritative, and nothing may be added.
void requireReportedZeroIsInvalid(const models::TokenUsage& usage, const std::string& label)
{
    ProviderSessionBudgetGuard guard(roomyPolicy());
    check(guard.beginProviderTurn().success(), label + ": admit the turn");
    const auto completed = guard.completeProviderTurn(usage, true);
    check(!completed.success() && completed.error()->code == "provider_budget.usage_invalid", label + ": the report is refused as usage_invalid");
    const auto after = guard.usage();
    check(!after.usageAuthoritative && after.stopCode == "provider_budget.usage_invalid", label + ": the accounting is no longer authoritative and stopped");
    check(after.inputTokens == 0 && after.outputTokens == 0 && after.cacheReadInputTokens == 0 && after.cacheCreationInputTokens == 0,
        label + ": no cache discount or token was invented");
    check(after.turnsCompleted == 1 && after.unrecordedUsageTurns == 0, label + ": the turn is completed, not a gap");
}

void testAReportedZeroWithMalformedCacheFieldsIsInvalid()
{
    models::TokenUsage cacheRead = usageOf(0, 0);
    cacheRead.cacheReadInputTokens = 1;
    requireReportedZeroIsInvalid(cacheRead, "0/0 with cacheRead 1");

    models::TokenUsage cacheCreation = usageOf(0, 0);
    cacheCreation.cacheCreationInputTokens = 1;
    requireReportedZeroIsInvalid(cacheCreation, "0/0 with cacheCreation 1");

    models::TokenUsage partition = usageOf(0, 0);
    partition.cacheCreationDuration.known = true;
    partition.cacheCreationDuration.fiveMinuteTokens = 1;
    requireReportedZeroIsInvalid(partition, "0/0 with a duration partition that does not match a zero cacheCreation");

    // the controls next to them: a clean explicit 0/0 stays a known zero, and the old overload still says 'unavailable'
    ProviderSessionBudgetGuard clean(roomyPolicy());
    check(clean.beginProviderTurn().success(), "clean: admit");
    check(clean.completeProviderTurn(usageOf(0, 0), true).success() && clean.usage().usageAuthoritative && clean.usage().stopCode.empty(), "a clean explicit 0/0 stays completed and authoritative");
    ProviderSessionBudgetGuard legacy(roomyPolicy());
    check(legacy.beginProviderTurn().success(), "legacy: admit");
    const auto old = legacy.completeProviderTurn(usageOf(0, 0), false);
    check(!old.success() && old.error()->code == "provider_budget.usage_unavailable", "an unreported 0/0 is still usage_unavailable");
}

void testAnUnknownUsageIsAGapEvenWithoutAGuard()
{
    models::TokenUsage local = usageOf(5, 6);
    std::uint64_t gap = 0;
    const auto settled = settleFailedProviderTurn(facts(providers::TurnDispatch::MaybeSent), local, 0, gap, nullptr);
    check(settled.kind == FailedTurnSettlementKind::UnknownUsage && !settled.countedUsage.has_value() && !settled.budgetError.has_value(), "UnknownUsage without a guard");
    check(gap == 1, "the local gap counter grew by one with no guard");
    check(local.inputTokens == 5 && local.outputTokens == 6, "the local usage was not touched (no guessed number)");
    settleFailedProviderTurn(facts(providers::TurnDispatch::MaybeSent), local, 0, gap, nullptr);
    check(gap == 2, "a second unknown turn is a second gap");
}

void testAnUnknownUsageIsRecordedByTheGuardAndTheSlotIsReleasedOnce()
{
    std::vector<ProviderExecutionBudgetUsage> persisted;
    ProviderSessionBudgetGuard guard(roomyPolicy(), {}, [&](const ProviderExecutionBudgetUsage& usage) {
        persisted.push_back(usage);
        return common::Result<void>::ok();
    });
    check(guard.beginProviderTurn().success(), "admit the turn");
    models::TokenUsage local;
    std::uint64_t gap = 0;
    const auto settled = settleFailedProviderTurn(facts(providers::TurnDispatch::MaybeSent), local, 0, gap, &guard);
    check(settled.kind == FailedTurnSettlementKind::UnknownUsage && !settled.budgetError.has_value(), "UnknownUsage");
    const auto usage = guard.usage();
    check(usage.unrecordedUsageTurns == 1 && !usage.usageAuthoritative, "one unrecorded turn, no longer authoritative");
    check(usage.turnsStarted == 1 && usage.turnsCompleted == 0 && usage.inputTokens == 0 && usage.outputTokens == 0,
        "turnsStarted is not rolled back, nothing completed, no tokens");
    check(usage.stopCode.empty(), "a recorded gap does not stop the Run by itself");
    check(!persisted.empty() && persisted.back().unrecordedUsageTurns == 1 && !persisted.back().usageAuthoritative, "the gap was persisted BEFORE the slot was released");
    check(slotIsFree(guard), "exactly one slot was released (the next admission is not blocked)");
    check(gap == 1, "the local gap counter grew by one");
}

void testNotSentAndUnspecifiedOnlyReleaseTheSlot()
{
    for (const auto dispatch : {providers::TurnDispatch::NotSent, providers::TurnDispatch::Unspecified}) {
        ProviderSessionBudgetGuard guard(roomyPolicy());
        check(guard.beginProviderTurn().success(), "admit");
        models::TokenUsage local = usageOf(1, 2);
        std::uint64_t gap = 0;
        const auto settled = settleFailedProviderTurn(facts(dispatch), local, 0, gap, &guard);
        check(settled.kind == (dispatch == providers::TurnDispatch::NotSent ? FailedTurnSettlementKind::NotSent : FailedTurnSettlementKind::Unchanged),
            "the kind follows the adapter's dispatch fact");
        check(!settled.countedUsage.has_value() && !settled.budgetError.has_value() && gap == 0, "nothing counted, no gap, no error");
        check(local.inputTokens == 1 && local.outputTokens == 2, "the local usage is untouched");
        const auto usage = guard.usage();
        check(usage.unrecordedUsageTurns == 0 && usage.usageAuthoritative && usage.turnsCompleted == 0 && usage.inputTokens == 0, "the guard counted nothing and stays authoritative");
        check(slotIsFree(guard), "the slot was released");
    }
    // Unspecified without a guard changes nothing at all (the old behaviour is NOT a proof of zero spend, and not a gap either)
    models::TokenUsage local;
    std::uint64_t gap = 0;
    settleFailedProviderTurn(facts(providers::TurnDispatch::Unspecified), local, 0, gap, nullptr);
    check(gap == 0 && local.inputTokens == 0, "Unspecified without a guard changes nothing");
}

void testAGapOfAnotherWorkerIsNotThisOutcomesGap()
{
    ProviderExecutionBudgetUsage initial;
    initial.unrecordedUsageTurns = 5;
    initial.usageAuthoritative = false;
    ProviderSessionBudgetGuard guard(roomyPolicy(), initial);
    check(guard.beginProviderTurn().success(), "admit");
    models::TokenUsage local;
    std::uint64_t gap = 0;
    settleFailedProviderTurn(facts(providers::TurnDispatch::MaybeSent), local, 0, gap, &guard);
    check(gap == 1, "this outcome's own counter is 1, not the guard's total");
    check(guard.usage().unrecordedUsageTurns == 6, "the shared guard counts all gaps of the Run: 5 + 1");
}

void testAPersistenceFailureIsAVisibleBudgetErrorAndNothingIsLost()
{
    // The admission itself persists the started turn; only the SETTLEMENT's write fails.
    int calls = 0;
    bool failing = false;
    ProviderSessionBudgetGuard guard(roomyPolicy(), {}, [&](const ProviderExecutionBudgetUsage&) {
        if (!failing) return common::Result<void>::ok();
        ++calls;
        return common::Result<void>::failure({"persistence.write_failed", "disk"});
    });
    check(guard.beginProviderTurn().success(), "admit");
    failing = true;
    models::TokenUsage local;
    std::uint64_t gap = 0;
    const auto settled = settleFailedProviderTurn(facts(providers::TurnDispatch::MaybeSent), local, 0, gap, &guard);
    check(settled.budgetError.has_value() && settled.budgetError->code == "provider_budget.persistence_failed", "the failure to persist the gap is a typed budget error");
    check(gap == 1, "the local gap is kept");
    const auto usage = guard.usage();
    check(usage.unrecordedUsageTurns == 1 && !usage.usageAuthoritative && usage.stopCode == "provider_budget.persistence_failed", "the guard holds the gap and the typed stop");
    check(calls == 1, "persisted once");

    // a known usage whose persistence fails: the usage stays counted locally, the error is visible
    bool knownFailing = false;
    ProviderSessionBudgetGuard other(roomyPolicy(), {}, [&](const ProviderExecutionBudgetUsage&) {
        if (!knownFailing) return common::Result<void>::ok();
        return common::Result<void>::failure({"persistence.write_failed", "disk"});
    });
    check(other.beginProviderTurn().success(), "admit");
    knownFailing = true;
    models::TokenUsage knownLocal;
    std::uint64_t knownGap = 0;
    const auto known = settleFailedProviderTurn(facts(providers::TurnDispatch::MaybeSent, usageOf(9, 4)), knownLocal, 0, knownGap, &other);
    check(known.budgetError.has_value() && known.budgetError->code == "provider_budget.persistence_failed", "a known usage whose persistence fails is a visible error");
    check(knownLocal.inputTokens == 9 && knownLocal.outputTokens == 4, "...and the usage stays counted locally");
}

void testAnAlreadyTrippedStopCodeIsKept()
{
    ProviderExecutionBudgetPolicy policy = roomyPolicy();
    policy.maxInputTokens = 10;
    ProviderSessionBudgetGuard guard(policy);
    check(guard.beginProviderTurn().success(), "admit");
    const auto tripped = guard.completeProviderTurn(usageOf(50, 1));
    check(!tripped.success() && guard.usage().stopCode == "provider_budget.input_token_limit_reached", "a cap was tripped by a completed turn");
    // a second turn, admitted before that, is settled late
    ProviderSessionBudgetGuard twoSlots(policy, {}, {}, {}, 2);
    check(twoSlots.beginProviderTurn().success() && twoSlots.beginProviderTurn().success(), "two turns in flight");
    check(!twoSlots.completeProviderTurn(usageOf(50, 1)).success() && twoSlots.usage().stopCode == "provider_budget.input_token_limit_reached", "the first one trips the cap");
    models::TokenUsage local;
    std::uint64_t gap = 0;
    const auto settled = settleFailedProviderTurn(facts(providers::TurnDispatch::MaybeSent), local, 0, gap, &twoSlots);
    check(!settled.budgetError.has_value(), "a late gap is not a new failure");
    check(gap == 1 && twoSlots.usage().unrecordedUsageTurns == 1, "the gap is counted");
    check(twoSlots.usage().stopCode == "provider_budget.input_token_limit_reached", "the original stop code is never rewritten by a later fact");
    // a known usage that itself trips a cap is not a settlement failure either (the guard drives the Run through its stop code)
    ProviderSessionBudgetGuard capped(policy);
    check(capped.beginProviderTurn().success(), "admit");
    models::TokenUsage cappedLocal;
    std::uint64_t cappedGap = 0;
    const auto over = settleFailedProviderTurn(facts(providers::TurnDispatch::MaybeSent, usageOf(40, 3)), cappedLocal, 0, cappedGap, &capped);
    check(over.kind == FailedTurnSettlementKind::KnownUsage && !over.budgetError.has_value(), "a cap tripped by a refused answer is not a settlement failure");
    check(cappedLocal.inputTokens == 40 && capped.usage().inputTokens == 40 && capped.usage().stopCode == "provider_budget.input_token_limit_reached",
        "the usage is counted in both totals and the guard carries its typed stop");
}

void testTheGapCounterNeverWrapsPastTheDurableRange()
{
    ProviderExecutionBudgetUsage initial;
    initial.unrecordedUsageTurns = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    initial.usageAuthoritative = false;
    ProviderSessionBudgetGuard guard(roomyPolicy(), initial);
    check(guard.beginProviderTurn().success(), "admit");
    models::TokenUsage local;
    std::uint64_t gap = 0;
    const auto settled = settleFailedProviderTurn(facts(providers::TurnDispatch::MaybeSent), local, 0, gap, &guard);
    check(settled.budgetError.has_value() && settled.budgetError->code == "provider_budget.usage_overflow", "one more than INT64_MAX is a typed overflow");
    check(guard.usage().unrecordedUsageTurns == static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()), "the counter did not wrap or grow");
    check(!guard.usage().usageAuthoritative && guard.usage().stopCode == "provider_budget.usage_overflow", "the accounting is not authoritative and the typed stop is set");
    check(gap == 1, "the local gap is still counted");

    // the local counter itself saturates instead of wrapping
    std::uint64_t saturated = std::numeric_limits<std::uint64_t>::max();
    settleFailedProviderTurn(facts(providers::TurnDispatch::MaybeSent), local, 0, saturated, nullptr);
    check(saturated == std::numeric_limits<std::uint64_t>::max(), "the local counter saturates");
}

void testTheAuditRowOfARefusedAnswer()
{
    const auto now = std::chrono::system_clock::now();
    const auto row = refusedTurnRecord("turn-1", "session-1", 3, usageOf(37, 11), now, 4096);
    check(row.has_value() && row->finishReason == "refused" && row->callCount == 0, "finish reason 'refused', no calls");
    check(row.has_value() && row->inputTokens == 37 && row->outputTokens == 11 && row->turnIndex == 3 && row->turnId == "turn-1" && row->sessionId == "session-1",
        "the numbers and the identity are exactly the given ones");
    check(row.has_value() && row->diagnostics.requestedMaxOutputTokens.has_value() && *row->diagnostics.requestedMaxOutputTokens == 4096, "the requested limit is kept");
    check(row.has_value() && row->diagnostics.providerStatus.empty() && row->diagnostics.incompleteReason.empty(), "no provider text of the refused answer");
    check(!refusedTurnRecord("t", "s", 0, usageOf(static_cast<std::uint64_t>(std::numeric_limits<int>::max()) + 1, 0), now, std::nullopt).has_value(),
        "an input count beyond the audit row's int range is not narrowed");
    check(!refusedTurnRecord("t", "s", 0, usageOf(0, 5'000'000'000ULL), now, std::nullopt).has_value(), "nor an output count");
    check(refusedTurnRecord("t", "s", 0, usageOf(0, 0), now, std::nullopt).has_value(), "a known zero is a normal row");
}

void testTheGuardOperationsDirectly()
{
    // abandonUnrecordedProviderTurn on a guard that is not stopped: the first call records, the contract is 'one gap per call'
    ProviderSessionBudgetGuard guard(roomyPolicy(), {}, {}, {}, 2);
    check(guard.beginProviderTurn().success() && guard.beginProviderTurn().success(), "two admitted turns");
    check(guard.abandonUnrecordedProviderTurn().success() && guard.abandonUnrecordedProviderTurn().success(), "two gaps");
    check(guard.usage().unrecordedUsageTurns == 2 && guard.usage().turnsStarted == 2 && guard.usage().turnsCompleted == 0, "two gaps, started 2, completed 0");
    check(slotIsFree(guard), "both slots are free again");
}

// R1-B: the ONE report line of a failed turn (describeFailedTurn), shared by the Planner and the Worker report. Every expected text is a literal.
void testTheFailedTurnLine()
{
    using providers::ToolArgumentViolationKind;
    check(!describeFailedTurn(facts(providers::TurnDispatch::MaybeSent), "provider.timeout").has_value(),
        "an adapter that reports no diagnostic gives no line (nothing is invented)");

    auto first = facts(providers::TurnDispatch::MaybeSent);
    first.diagnostic.available = true;
    first.diagnostic.turnIndex = 0;
    check(describeFailedTurn(first, "agent_session.tool_policy_violation") == std::optional<std::string>("turn 0 (first reply) failed: agent_session.tool_policy_violation"),
        "the first reply: the turn and the code only, no tool and no violation");

    auto later = first;
    later.diagnostic.turnIndex = 7;
    later.diagnostic.afterToolResult = true;
    check(describeFailedTurn(later, "provider.timeout") == std::optional<std::string>("turn 7 (after tool result) failed: provider.timeout"),
        "a later turn is marked as after a tool result");

    auto mismatch = later;
    mismatch.diagnostic.turnIndex = 1;
    mismatch.diagnostic.toolName = "submit_execution_manifest_draft";
    mismatch.diagnostic.violation = ToolArgumentViolationKind::MissingRequired;
    mismatch.diagnostic.fieldPath = "$/workTasks/[]/id";
    check(describeFailedTurn(mismatch, "agent_session.arguments_schema_mismatch")
              == std::optional<std::string>("turn 1 (after tool result) failed: agent_session.arguments_schema_mismatch; tool=submit_execution_manifest_draft; "
                                            "violation=missing_required; field=$/workTasks/[]/id"),
        "an argument-schema refusal names the tool, the violation kind and the schema path");

    // Whatever reaches the line is reduced to the closed alphabet and bounded: a defensive layer under the adapter.
    auto hostile = mismatch;
    hostile.diagnostic.toolName = "bad tool\nname with spaces and a very very very very very long tail that must be cut";
    hostile.diagnostic.fieldPath = "$/a b;x=y";
    const auto line = describeFailedTurn(hostile, "code with spaces");
    check(line.has_value() && line->find('\n') == std::string::npos && line->find("code with") == std::string::npos
              && line->find("tool=bad?tool?name?with?spaces?and?a?very?very?very?very?long?tail?that?must?be?cut") == std::string::npos
              && line->find("tool=bad?tool?name?with") != std::string::npos && line->find("...") != std::string::npos
              && line->find("field=$/a?b?x?y") != std::string::npos && line->find("failed: code?with?spaces") != std::string::npos,
        "text outside the closed alphabet becomes '?', a long tool name is cut and marked");
    check(line.has_value() && line->size() < 300, "the whole line stays well below the 320-byte report bound");
}

} // namespace

int main()
{
    try {
        testTheFailedTurnLine();
        testKnownUsageIsCountedOnceInTheLocalAggregateAndOnceInTheGuard();
        testAReportedZeroIsAKnownZeroNotAGap();
        testAReportedZeroWithMalformedCacheFieldsIsInvalid();
        testAnUnknownUsageIsAGapEvenWithoutAGuard();
        testAnUnknownUsageIsRecordedByTheGuardAndTheSlotIsReleasedOnce();
        testNotSentAndUnspecifiedOnlyReleaseTheSlot();
        testAGapOfAnotherWorkerIsNotThisOutcomesGap();
        testAPersistenceFailureIsAVisibleBudgetErrorAndNothingIsLost();
        testAnAlreadyTrippedStopCodeIsKept();
        testTheGapCounterNeverWrapsPastTheDurableRange();
        testTheAuditRowOfARefusedAnswer();
        testTheGuardOperationsDirectly();
    } catch (const std::exception& failure) {
        std::cerr << "FATAL: " << failure.what() << '\n';
        return 2;
    }
    std::cout << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}
