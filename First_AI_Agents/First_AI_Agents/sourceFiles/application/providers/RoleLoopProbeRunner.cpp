#include "ai/application/providers/RoleLoopProbeRunner.hpp"

#include "ai/application/catalog/AgentToolAdmission.hpp"
#include "ai/application/providers/ProviderConfigGate.hpp"

#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace ai::application {

namespace {

using Outcome = RoleLoopProbeOutcome;
using TurnResult = common::Result<providers::ProviderAgentTurnResponse>;

using GateSnapshot = RoleLoopProbeGateSnapshot;

GateSnapshot takeSnapshot(const ProviderCatalogService& catalog, const ProviderId& providerId)
{
    return takeRoleLoopProbeGates(catalog, providerId);
}

bool isBusy(const GateSnapshot& snapshot) noexcept
{
    return snapshot.provider.mutating != 0 || snapshot.model.mutating != 0;
}

bool isUnchanged(const GateSnapshot& before, const GateSnapshot& now) noexcept
{
    return roleLoopProbeGatesUnchanged(before, now);
}

// A code that reaches a result is reduced to [a-z0-9._-] and bounded; anything else (or an empty text) becomes the fallback.
std::string safeCode(const std::string& raw, const char* fallback)
{
    if (raw.empty() || raw.size() > kRoleLoopProbeMaxCodeLength) return fallback;
    for (const char c : raw) {
        const bool allowed = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!allowed) return fallback;
    }
    return raw;
}

// The end a run reported that was caused by the interruption itself (its own watchdog, its own barrier): never a refusal of the model, so it
// is not recorded as a replaced end.
bool isInterruptionArtifact(Outcome outcome, const std::string& code)
{
    return outcome == Outcome::Cancelled || (outcome == Outcome::TurnFailed && code == "provider.cancelled");
}

// What the run knows while it goes. EVERY end goes through finish(). finish() looks at the interruption (a stop or the deadline) and, once the
// gates were taken (arm()), at both gates once more, whatever the run was about to report: the facts of the turns (attempted, dispatch, usage,
// diagnostic, evaluations) are already stored in the result by then, and only the final status is decided here. The order is fixed: an
// interruption outranks a moved gate, and both outrank any other end (a refusal, a failed turn, a mismatch, even Verified). Among
// interruptions the injected decision is the only judge (it latches ONE reason, see IRoleLoopProbeInterruption); without one a requested
// stop is Cancelled. The replaced end stays visible in overriddenOutcome / overriddenCode, except an end that the interruption itself
// caused (isInterruptionArtifact) and except when an earlier replacement was already recorded.
class ProbeRun {
public:
    ProbeRun(const ProviderCatalogService& catalog, ProviderId providerId, std::stop_token stopToken,
        IRoleLoopProbeInterruption* interruption, RoleLoopProbeRole role)
        : catalog_(catalog)
        , providerId_(std::move(providerId))
        , stopToken_(std::move(stopToken))
        , interruption_(interruption)
    {
        result_.role = role;
    }

    RoleLoopProbeResult& result() noexcept { return result_; }

    // The gate states taken BEFORE the catalog was read, and not busy. From here on every end is checked against them.
    void arm(const GateSnapshot& before) { before_ = before; }

    // The decision NOW. The clock is read here, at every call: nothing relies on a watchdog having fired. A stop token that is set while the
    // injected decision still says None is read as a stop (Cancelled) - the safe side.
    [[nodiscard]] IRoleLoopProbeInterruption::Reason interruption() const noexcept
    {
        using Reason = IRoleLoopProbeInterruption::Reason;
        if (interruption_ != nullptr) {
            const Reason reason = interruption_->check();
            if (reason != Reason::None) return reason;
        }
        return stopToken_.stop_requested() ? Reason::Cancelled : Reason::None;
    }
    [[nodiscard]] bool interrupted() const noexcept { return interruption() != IRoleLoopProbeInterruption::Reason::None; }

    [[nodiscard]] bool gatesMoved() const
    {
        return before_.has_value() && !isUnchanged(*before_, takeSnapshot(catalog_, providerId_));
    }

    // The ONE point where an end is accepted. Order: (1) the interruption as it stands, (2) the two gates, (3) accept(): the interruption's
    // own atomic step, which reads the clock and the external stop AGAIN after the gates were read and either latches a reason or latches
    // "accepted", after which late signals are ignored. Whatever (3) answers decides: an interruption outranks a moved gate, and both outrank
    // any other end, Verified included. Without an injected interruption only the stop token is left, read once more after the gates.
    RoleLoopProbeResult finish(Outcome outcome, std::string code = {})
    {
        using Reason = IRoleLoopProbeInterruption::Reason;
        const bool alreadyInterrupted = interruption() != Reason::None;
        const bool moved = !alreadyInterrupted && before_.has_value() && outcome != Outcome::ConfigChanged && gatesMoved();

        const Reason reason = interruption_ != nullptr
            ? interruption_->accept()
            : (stopToken_.stop_requested() ? Reason::Cancelled : Reason::None);

        Outcome replacement = outcome;
        if (reason == Reason::TimedOut) replacement = Outcome::TimedOut;
        else if (reason == Reason::Cancelled) replacement = Outcome::Cancelled;
        else if (moved) replacement = Outcome::ConfigChanged;

        if (replacement != outcome) {
            if (!result_.overriddenOutcome.has_value() && !isInterruptionArtifact(outcome, code)) {
                result_.overriddenOutcome = outcome;
                result_.overriddenCode = std::move(code);
            }
            outcome = replacement;
            code = replacement == Outcome::ConfigChanged ? std::string("role_probe.config_changed") : std::string {};
        }
        result_.outcome = outcome;
        result_.code = std::move(code);
        return std::move(result_);
    }

private:
    const ProviderCatalogService& catalog_;
    ProviderId providerId_;
    std::stop_token stopToken_;
    IRoleLoopProbeInterruption* interruption_;
    std::optional<GateSnapshot> before_;
    RoleLoopProbeResult result_;
};

// ONE session call. A failure is read once, right after it: the code and the failed-turn facts. An exception thrown by the session is a
// failed turn too (the send may have happened). Returns the response when there is one; otherwise the run is already finished in `ended`.
std::optional<providers::ProviderAgentTurnResponse> driveTurn(
    providers::IProviderAgentSession& session,
    RoleLoopProbeTurnReport& report,
    ProbeRun& run,
    std::optional<RoleLoopProbeResult>& ended,
    const std::function<TurnResult()>& send)
{
    report.attempted = true;

    std::optional<TurnResult> returned;
    bool threw = false;
    try {
        returned = send();
    } catch (const std::exception&) {
        threw = true;
    } catch (...) {
        threw = true;
    }

    if (threw || !returned->success()) {
        const providers::FailedTurnFacts facts = session.takeFailedTurnFacts();
        report.dispatch = threw && facts.dispatch == providers::TurnDispatch::Unspecified ? providers::TurnDispatch::MaybeSent
                                                                                           : facts.dispatch;
        report.usage = facts.reportedUsage;
        if (facts.diagnostic.available) run.result().diagnostic = facts.diagnostic;
        const char* fallback = "role_probe.turn_failed";
        ended = run.finish(Outcome::TurnFailed,
            threw ? std::string("role_probe.turn_exception") : safeCode(returned->error()->code, fallback));
        return std::nullopt;
    }

    providers::ProviderAgentTurnResponse response = std::move(returned->value());
    report.dispatch = response.dispatch;
    if (response.usageExplicitlyReported) report.usage = response.usage;
    return response;
}

// The finish reasons that are not a synthetic mismatch. Returns true when the reply is a candidate for the scenario's evaluation.
bool isEvaluable(const providers::ProviderAgentTurnResponse& response, ProbeRun& run, std::optional<RoleLoopProbeResult>& ended)
{
    switch (response.finishReason) {
    case providers::ProviderAgentFinishReason::Stop:
    case providers::ProviderAgentFinishReason::ToolUse:
        return true;
    case providers::ProviderAgentFinishReason::StopRequested:
        ended = run.finish(Outcome::Cancelled);
        return false;
    case providers::ProviderAgentFinishReason::MaxOutputTokens:
        ended = run.finish(Outcome::OutputLimit);
        return false;
    case providers::ProviderAgentFinishReason::MaxTurns:
        ended = run.finish(Outcome::TurnLimit);
        return false;
    case providers::ProviderAgentFinishReason::Error:
        ended = run.finish(Outcome::ProviderError, safeCode(response.errorCode, "role_probe.provider_error"));
        return false;
    }
    ended = run.finish(Outcome::TurnFailed, "role_probe.finish_reason_unknown");
    return false;
}

// Only a reply that asks for tools has calls to evaluate; any other finish reason is "no call".
const std::vector<AgentToolCall>& callsOf(const providers::ProviderAgentTurnResponse& response)
{
    static const std::vector<AgentToolCall> kNone;
    return response.finishReason == providers::ProviderAgentFinishReason::ToolUse ? response.toolCalls : kNone;
}

} // namespace

RoleLoopProbeGateSnapshot takeRoleLoopProbeGates(const ProviderCatalogService& catalog, const ProviderId& providerId)
{
    RoleLoopProbeGateSnapshot snapshot;
    snapshot.provider = catalog.configGate().read(providerId);
    snapshot.model = catalog.modelConfigGate().read(providerId);
    return snapshot;
}

bool roleLoopProbeGatesUnchanged(const RoleLoopProbeGateSnapshot& before, const RoleLoopProbeGateSnapshot& now) noexcept
{
    const bool busy = now.provider.mutating != 0 || now.model.mutating != 0;
    return !busy && now.provider == before.provider && now.model == before.model;
}

RoleLoopProbeResult RoleLoopProbeRunner::run(
    const RoleLoopProbeRequest& request,
    std::stop_token stopToken,
    IRoleLoopProbeInterruption* interruption,
    const RoleLoopProbeGateSnapshot* expectedGates)
{
    ProbeRun run(catalog_, request.providerId, stopToken, interruption, request.role);
    RoleLoopProbeResult& result = run.result();
    std::optional<RoleLoopProbeResult> ended;

    // 0. A stop before anything: nothing is read.
    if (run.interrupted()) return run.finish(Outcome::Cancelled);

    // 1. The request itself, before the catalog.
    if (!isValidRoleLoopProbeMarker(request.marker)) return run.finish(Outcome::NotStarted, "role_probe.marker_invalid");
    if (request.roleTurnTimeout.count() <= 0) return run.finish(Outcome::NotStarted, "role_probe.timeout_invalid");
    if (request.providerId.empty() || request.modelId.empty()) return run.finish(Outcome::NotStarted, "role_probe.target_invalid");

    // 2. Both gates BEFORE the catalog is read.
    const GateSnapshot before = takeSnapshot(catalog_, request.providerId);
    // A caller that accepted the request earlier (RoleLoopProbeCoordinator) names the epochs it saw: a difference, or a mutation in progress, means
    // the check would describe another configuration. Nothing has been read from the catalog yet.
    if (expectedGates != nullptr && !isUnchanged(*expectedGates, before)) return run.finish(Outcome::ConfigChanged, "role_probe.config_changed");
    if (isBusy(before)) return run.finish(Outcome::NotStarted, "role_probe.config_busy");
    run.arm(before);   // from here on every end re-checks the stop token and both gates (ProbeRun::finish)

    // 3. The stored provider and model; the plan is built from them, never from what the caller says about them.
    const auto foundProvider = catalog_.findProvider(request.providerId);
    if (!foundProvider.success()) return run.finish(Outcome::NotStarted, safeCode(foundProvider.error()->code, "role_probe.provider_unreadable"));
    if (!foundProvider.value().has_value()) return run.finish(Outcome::NotStarted, "provider.not_found");
    const Provider& provider = *foundProvider.value();
    // Only the two local kinds are checked here; a cloud or unknown kind never reaches the factory.
    if (!isAgentAdmissionGatedKind(provider.kind)) return run.finish(Outcome::NotStarted, "role_probe.unsupported_kind");

    const auto foundModel = catalog_.findModel(request.modelId);
    if (!foundModel.success()) return run.finish(Outcome::NotStarted, safeCode(foundModel.error()->code, "role_probe.model_unreadable"));
    if (!foundModel.value().has_value()) return run.finish(Outcome::NotStarted, "model.not_found");
    const Model& model = *foundModel.value();
    if (model.providerId != request.providerId) return run.finish(Outcome::NotStarted, "model.provider_mismatch");

    RoleLoopProbeInputs inputs;
    inputs.role = request.role;
    inputs.marker = request.marker;
    inputs.modelMaxOutputTokens = model.maxOutputTokens;
    inputs.roleTurnTimeout = request.roleTurnTimeout;
    auto built = buildRoleLoopProbePlan(inputs);
    if (!built.success()) return run.finish(Outcome::NotStarted, safeCode(built.error()->code, "role_probe.plan_failed"));
    RoleLoopProbePlan plan = std::move(built.value());
    plan.sessionRequest.providerId = request.providerId;
    plan.sessionRequest.modelId = model.id;
    plan.sessionRequest.apiModelId = model.apiModelId;
    result.requestedOutputTokens = plan.requestedOutputTokens;
    // The barrier of the send itself: the session reads the same decision in the request queue, again after the slot was granted and before the
    // inner transport is entered, and while it waits for the answer (ProviderAgentSessionRequest::deadlineExpired).
    if (interruption != nullptr) {
        plan.sessionRequest.deadlineExpired = [interruption] {
            return interruption->check() != IRoleLoopProbeInterruption::Reason::None;
        };
    }

    // 4. The one session, bound by the factory to the stored identity. The factory decides the admission (see the header).
    if (run.interrupted()) return run.finish(Outcome::Cancelled);
    auto created = factory_.createSession(
        request.providerId, provider.kind, providers::AgentSessionModelRef {request.providerId, model.id, model.apiModelId});
    if (!created.success()) return run.finish(Outcome::NotStarted, safeCode(created.error()->code, "role_probe.session_refused"));
    std::unique_ptr<providers::IProviderAgentSession> session = std::move(created.value());
    if (!session) return run.finish(Outcome::NotStarted, "role_probe.session_unavailable");
    if (run.gatesMoved()) return run.finish(Outcome::ConfigChanged, "role_probe.config_changed");

    // 5. Turn 0.
    if (run.interrupted()) return run.finish(Outcome::Cancelled);
    const auto first = driveTurn(*session, result.turns[0], run, ended, [&]() {
        return session->beginSession(plan.sessionRequest, stopToken);
    });
    if (!first.has_value()) return std::move(*ended);
    if (!isEvaluable(*first, run, ended)) return std::move(*ended);

    const std::vector<AgentToolCall>& firstCalls = callsOf(*first);
    const RoleLoopFirstTurnEvaluation firstEvaluation = evaluateRoleLoopFirstTurn(plan, firstCalls);
    result.firstTurn = firstEvaluation.kind;
    if (firstEvaluation.kind != RoleLoopFirstTurnKind::Accepted) return run.finish(Outcome::FirstTurnRejected);

    // 6. The synthetic result, under the same call id, and the second turn.
    if (run.gatesMoved()) return run.finish(Outcome::ConfigChanged, "role_probe.config_changed");
    if (run.interrupted()) return run.finish(Outcome::Cancelled);
    std::vector<AgentToolResult> results;
    results.push_back(makeRoleLoopProbeToolResult(plan, firstCalls.front()));
    const auto second = driveTurn(*session, result.turns[1], run, ended, [&]() {
        return session->submitToolResults(std::move(results), stopToken, plan.secondTurnPolicy);
    });
    if (!second.has_value()) return std::move(*ended);
    if (!isEvaluable(*second, run, ended)) return std::move(*ended);

    const RoleLoopFinalEvaluation finalEvaluation = evaluateRoleLoopFinal(plan, callsOf(*second));
    result.final = finalEvaluation.kind;
    if (finalEvaluation.kind != RoleLoopFinalKind::FieldsMatch) return run.finish(Outcome::FinalRejected);

    // 7. The verdict: the adapter validated the schema before it released the call; finish() looks at the stop token and both gates once more
    // and only then keeps Verified.
    return run.finish(Outcome::Verified);
}

} // namespace ai::application
