#pragma once

#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/providers/RoleLoopProbeScenario.hpp"
#include "ai/models/TokenUsage.hpp"
#include "ai/providers/IProviderAgentSession.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>

namespace ai::application {

/**
 * R1-B/C 3c: the SYNCHRONOUS driver of one role-loop check (RoleLoopProbeScenario.hpp) over ONE stored local model.
 *
 * run() reads the stored provider and model, builds the plan, asks the factory for ONE session bound to that stored identity, sends the
 * two turns of the scenario through it and returns a bounded verdict. It writes nothing: no database row, no Run, no budget, no usage
 * record. It starts no thread and owns no clock: the deadline, the queue wait and the cancellation of a send that is already in flight
 * belong to step 3d; the stop_token is handed to the adapter UNCHANGED and is only checked here (before every turn and before the result).
 *
 * ---- the dependency invariant (not checkable at run time, therefore stated here) ----------------------------------------------------
 * The factory MUST be the production ModelAdmittingAgentSessionFactory over a factory whose local / openai_compatible sessions are
 * OpenAICompatibleAgentSession with CompatibleToolSchemaPolicy::ValidateInApplication. Two things "Verified" rests on come from it:
 *   - the per-model agent-tool admission (the runner never evaluates it itself and never reads the credential store);
 *   - the argument-schema validation of every answer, which happens inside the adapter BEFORE a call is released. The runner does not call
 *     the validator a second time: a terminal call it receives has already passed the real schema of the role's terminal tool. With any
 *     other factory a "Verified" proves nothing about the schema and must not be recorded.
 *
 * ---- what is read, what is compared ---------------------------------------------------------------------------------------------------
 * Before the catalog is read the runner takes BOTH gate states of the provider id (configGate() and modelConfigGate()). A busy gate (a
 * mutation in progress) refuses the check before any read. The same two states are compared again after the session was created, before
 * the second turn and before the result is returned; any difference (or a busy gate) is ConfigChanged: a model or provider edit made while
 * the check ran never yields Verified.
 *
 * EVERY end after the gates were taken goes through one place that looks at the stop token and at both gates once more - a refusal of the
 * factory, a failed turn, a provider error, a limit, a mismatch and Verified alike. The facts of the turns are stored first; then the status
 * is decided: a requested stop is Cancelled, otherwise a moved or busy gate is ConfigChanged, otherwise the end the run reached. So a model
 * edited during the second POST whose answer failed the schema is ConfigChanged (not TurnFailed), with the failed turn's dispatch, usage and
 * diagnostic intact and the replaced end in overriddenOutcome / overriddenCode.
 *
 * ---- the result ---------------------------------------------------------------------------------------------------------------------
 * Verified needs, in this order: the adapter's schema validation passed (implicit), evaluateRoleLoopFinal == FieldsMatch, no stop was
 * requested, both gates unchanged. Every other end is its own outcome: a refusal before any turn, a stop, a moved gate, a failed turn
 * (a Result failure of the adapter, including agent_session.arguments_schema_mismatch), a provider error turn, a response cut at the output
 * limit, the turn limit, and - separately - a synthetic mismatch of the first or of the terminal reply. Nothing from the model or the
 * server is stored: no argument text, call id, marker, assistant text or error message; a code is copied only after it was reduced to
 * [a-z0-9._-], at most kRoleLoopProbeMaxCodeLength characters.
 */

inline constexpr std::size_t kRoleLoopProbeMaxCodeLength = 80;

enum class RoleLoopProbeOutcome : std::uint8_t {
    Verified,           // both replies as agreed, schema-valid, no stop, both gates unchanged
    NotStarted,         // refused before any turn was attempted (bad request, busy gate, unusable provider or model, factory refusal)
    ConfigChanged,      // a gate moved or is busy after the check began (outranks every other end except a stop)
    Cancelled,          // the stop token was set (before a turn, or during one); outranks every other end, a moved gate included
    TurnFailed,         // the session returned a failure for a turn (code; dispatch and diagnostic from the failed-turn facts)
    ProviderError,      // a valid reply whose finish reason is Error
    OutputLimit,        // a reply cut at the per-request output limit (MaxOutputTokens)
    TurnLimit,          // the session stopped at its turn limit (MaxTurns)
    FirstTurnRejected,  // a complete first reply that is not the agreed read call (see firstTurn)
    FinalRejected       // a complete terminal reply that is not the agreed final call (see final)
};

// What is known about ONE turn that was handed to the session.
struct RoleLoopProbeTurnReport {
    bool attempted {false};   // the session method was called (false: the check ended before this turn)
    providers::TurnDispatch dispatch {providers::TurnDispatch::Unspecified};
    // Only a figure the server REPORTED for that turn (an explicit 0/0 included). Unknown stays nullopt, never zero.
    std::optional<models::TokenUsage> usage;

    // NotSent proves that no request left this process; every other dispatch value may have cost tokens.
    [[nodiscard]] bool mayHaveReachedTheServer() const noexcept
    {
        return attempted && dispatch != providers::TurnDispatch::NotSent;
    }
};

struct RoleLoopProbeRequest {
    RoleLoopProbeRole role {RoleLoopProbeRole::Planner};
    ProviderId providerId;
    ModelId modelId;
    std::string marker;                             // formatRoleLoopProbeMarker output, owned by the caller
    std::chrono::milliseconds roleTurnTimeout {0};  // the role's effective per-turn timeout (> 0), resolved by the caller
};

struct RoleLoopProbeResult {
    RoleLoopProbeRole role {RoleLoopProbeRole::Planner};
    RoleLoopProbeOutcome outcome {RoleLoopProbeOutcome::NotStarted};
    // Stable code of the end (a refusal, a failed turn, a provider error, a gate). Empty for Verified, FirstTurnRejected, FinalRejected,
    // OutputLimit, TurnLimit and for a Cancelled that came from the stop token itself.
    std::string code;
    std::optional<RoleLoopFirstTurnKind> firstTurn;   // set when a complete first reply was evaluated
    std::optional<RoleLoopFinalKind> final;           // set when a complete terminal reply was evaluated
    std::array<RoleLoopProbeTurnReport, 2> turns;
    // The output limit the first request really asked for (plan.requestedOutputTokens); 0 until a plan existed.
    std::uint64_t requestedOutputTokens {0};
    // For a failed turn only: where it failed and, for agent_session.arguments_schema_mismatch, which tool / violation / schema path.
    providers::FailedTurnDiagnostic diagnostic;
    // Set only when the end was REPLACED by Cancelled or ConfigChanged (see the class comment): what the run would have reported otherwise.
    // The facts of the turns above are kept as they were taken.
    std::optional<RoleLoopProbeOutcome> overriddenOutcome;
    std::string overriddenCode;

    [[nodiscard]] bool verified() const noexcept { return outcome == RoleLoopProbeOutcome::Verified; }
};

class RoleLoopProbeRunner {
public:
    // Both must outlive the runner. `factory` carries the invariant above.
    RoleLoopProbeRunner(const ProviderCatalogService& catalog, providers::IProviderAgentSessionFactory& factory) noexcept
        : catalog_(catalog)
        , factory_(factory)
    {
    }

    RoleLoopProbeRunner(const RoleLoopProbeRunner&) = delete;
    RoleLoopProbeRunner& operator=(const RoleLoopProbeRunner&) = delete;

    // Synchronous; at most two session turns, one session. Never throws for a provider, catalog or session condition.
    [[nodiscard]] RoleLoopProbeResult run(const RoleLoopProbeRequest& request, std::stop_token stopToken);

private:
    const ProviderCatalogService& catalog_;
    providers::IProviderAgentSessionFactory& factory_;
};

} // namespace ai::application
