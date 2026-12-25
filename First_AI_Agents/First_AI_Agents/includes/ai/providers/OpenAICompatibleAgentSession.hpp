#pragma once

#include "ai/http/IHttpClient.hpp"
#include "ai/providers/CompatibleToolSchemaPolicy.hpp"
#include "ai/providers/IProviderAgentSession.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace ai::providers {

/**
 * @brief ONE multi-turn agent session over OpenAI-compatible Chat Completions (provider kinds "local" and
 * "openai_compatible"), driven by OUR tool loop.
 *
 * The application owns the history: every turn is ONE POST of the system prompt plus the whole accumulated conversation
 * (user message, assistant tool_calls with their exact argument strings, role=tool results). There is no previous_response_id,
 * no server-side session, no native /api/chat, no retry and no fallback. The adapter never executes a tool: it returns the
 * validated calls and waits for submitToolResults().
 *
 * Ownership: the session owns copies of the ready URL and the optional key, and shares the transport (a null transport is
 * refused with agent_session.transport_unavailable before any send). It reads no catalog, no environment, no credential store,
 * starts no thread and does no network work in its destructor. One sequential owner per object: concurrent entry into the same
 * object is outside the contract; different objects share nothing (no static state). Copy and move are deleted.
 *
 * Contract highlights (the full table is in L4 design section 4):
 *  - admission failures (bad request / key / schema / policy / UTF-8) leave the session Idle and send nothing;
 *  - a bad tool-result submission or next-turn policy leaves it Waiting, sends nothing and changes no history;
 *  - any failure AFTER a request was attempted ends the session (Terminal); nothing is re-sent or repaired;
 *  - a stop before the request sends nothing; a stop after a COMPLETE valid answer yields StopRequested carrying that answer's
 *    usage and no calls; a stop that interrupted the transport carries nothing (usage of such a turn is not known - an open
 *    accounting item of the price/usage work, not something this adapter can prove);
 *  - R1-B/C 3d.1: ProviderAgentSessionRequest::deadlineExpired (optional, copied at admission) is treated exactly like a requested stop in the pre-send
 *    check, in the transport cancellation callback (request queue, after the slot was granted, while waiting) and after a complete answer. Empty by
 *    default: every other caller behaves as before.
 *  - strictInputSchema=true is refused by default (CompatibleToolSchemaPolicy::PreserveStrictRequirements): provider-enforced strict
 *    schemas are not confirmed for these servers. L4-d: a caller may instead choose ValidateInApplication AT CONSTRUCTION. Then the same
 *    unchanged definitions are accepted, every declared schema must pass checkToolArgumentSchema at admission (any refusal: Idle, no
 *    send, the L4-c code) and every answer's calls are checked with validateToolArguments against their own tool's schema before any
 *    call is released (whole batch or nothing, Terminal, never repaired or re-sent; a stop does not outrank this refusal). That is a
 *    DIFFERENT guarantee: it does not promise what the server generates, it refuses what it generated. The usage of a refused turn is
 *    not reported (failed-turn accounting stays an L2/K1 item). An out-of-range policy value is agent_session.schema_policy_invalid
 *    at beginSession, before any other check and with no send;
 *  - tools declared => a tool call is mandatory (tool_choice required, or the named function for a one-name policy); the
 *    ANSWER is checked, because local servers may ignore tool_choice / parallel_tool_calls (agent_session.tool_policy_violation).
 */
class OpenAICompatibleAgentSession final : public IProviderAgentSession {
public:
    OpenAICompatibleAgentSession(
        std::string providerKind,
        std::string chatCompletionsUrl,
        std::optional<std::string> apiKey,
        std::shared_ptr<http::IHttpClient> transport);

    /// Explicit schema policy (L4-d), fixed for the lifetime of the object (no setter). The four-argument constructor above is
    /// exactly PreserveStrictRequirements.
    OpenAICompatibleAgentSession(
        std::string providerKind,
        std::string chatCompletionsUrl,
        std::optional<std::string> apiKey,
        std::shared_ptr<http::IHttpClient> transport,
        CompatibleToolSchemaPolicy schemaPolicy);

    OpenAICompatibleAgentSession(const OpenAICompatibleAgentSession&) = delete;
    OpenAICompatibleAgentSession& operator=(const OpenAICompatibleAgentSession&) = delete;
    OpenAICompatibleAgentSession(OpenAICompatibleAgentSession&&) = delete;
    OpenAICompatibleAgentSession& operator=(OpenAICompatibleAgentSession&&) = delete;

    [[nodiscard]] common::Result<ProviderAgentTurnResponse> beginSession(
        const ProviderAgentSessionRequest& request, std::stop_token stopToken) override;

    [[nodiscard]] common::Result<ProviderAgentTurnResponse> submitToolResults(
        std::vector<application::AgentToolResult> results,
        std::stop_token stopToken,
        std::optional<NextTurnToolPolicy> nextTurnPolicy = std::nullopt) override;

    /// L4-h B1: the facts of the last begin/submit that FAILED (consume-once, a new set per public call; {} after a success).
    /// NotSent: a refusal before the one send, a connection refused by the loopback-only policy. MaybeSent: everything from the send on
    /// (an exception, a transport error, a status, a malformed body, a usage defect); reportedUsage only when the server's usage of the
    /// refused answer was strictly valid (a tool-policy, count, id, schema or validation refusal of an otherwise complete answer).
    [[nodiscard]] FailedTurnFacts takeFailedTurnFacts() noexcept override;

    /// D3-1: the byte length of the request body that the last begin/submit handed to the transport, and its turn index (consume-once,
    /// reset at the start of every public call, independent of takeFailedTurnFacts()). Recorded AFTER the pre-send stop check and BEFORE the
    /// send, so it exists for every outcome that follows (success, failure, exception, late stop, a queue refusal) and does not exist for
    /// a refusal or a stop before a body was handed over. It is not a token count and not proof that the request left this process.
    [[nodiscard]] RequestSizeFacts takeRequestSizeFacts() noexcept override;

private:
    enum class State { Idle, WaitingForToolResults, Terminal };

    common::Result<ProviderAgentTurnResponse> beginImpl(const ProviderAgentSessionRequest& request, std::stop_token stopToken);
    common::Result<ProviderAgentTurnResponse> submitImpl(
        std::vector<application::AgentToolResult> results,
        std::stop_token stopToken,
        std::optional<NextTurnToolPolicy> nextTurnPolicy);

    // The one send of a turn: `candidateHistory` becomes the session history only after a complete, valid answer is accepted.
    common::Result<ProviderAgentTurnResponse> runTurn(
        std::vector<std::string> candidateHistory,
        const std::vector<std::string>& allowedNames,
        bool disableParallel,
        std::stop_token stopToken);

    // A requested stop OR an expired caller barrier (deadlineExpired_, a throwing barrier counts as expired). Both mean the same thing here.
    [[nodiscard]] bool interrupted(const std::stop_token& stopToken) const noexcept;

    common::Result<ProviderAgentTurnResponse> stopResponse(
        const models::TokenUsage& usage, TurnDispatch dispatch, bool usageExplicitlyReported);

    FailedTurnFacts facts_;   // L4-h B1
    RequestSizeFacts sizeFacts_;   // D3-1

    // ---- given at construction -------------------------------------------------------------------------------------------
    std::string providerKind_;
    std::string url_;
    std::optional<std::string> apiKey_;
    std::shared_ptr<http::IHttpClient> transport_;
    CompatibleToolSchemaPolicy schemaPolicy_ {CompatibleToolSchemaPolicy::PreserveStrictRequirements};

    // ---- the state machine ---------------------------------------------------------------------------------------------
    State state_ {State::Idle};
    std::size_t turnIndex_ {0};   // trusted: index of the NEXT turn to send

    // ---- copied at a successful admission of beginSession ------------------------------------------------------------------
    std::string model_;
    std::string systemPrompt_;
    std::vector<application::AgentToolDefinition> tools_;
    std::vector<std::string> declaredNames_;
    std::uint32_t maxOutputTokens_ {0};
    double temperature_ {0.0};
    std::size_t maxTurns_ {0};
    std::size_t maxTotalToolCalls_ {0};
    std::size_t maxToolCallsPerTurn_ {0};
    std::chrono::milliseconds turnTimeout_ {0};
    std::function<bool()> deadlineExpired_;   // R1-B/C 3d.1: the optional barrier of ProviderAgentSessionRequest::deadlineExpired (empty: none)
    bool disallowParallelToolCalls_ {false};

    // ---- accepted conversation ---------------------------------------------------------------------------------------------
    std::vector<std::string> history_;                       // serialized messages, in order
    std::vector<application::AgentToolCall> pendingCalls_;   // calls that still need a result
    std::size_t totalCalls_ {0};
    std::set<std::string> seenCallIds_;
};

} // namespace ai::providers
