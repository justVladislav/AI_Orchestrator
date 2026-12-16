#pragma once

#include "ai/providers/IProviderAgentSession.hpp"

#include <memory>

namespace ai::providers {

/**
 * L4-h A2: a session that belongs to ONE model identity.
 *
 * It owns the session it wraps and the three identity strings (provider id, model id, exact apiModelId) BY VALUE - no reference to any
 * factory, catalog or repository, so it stays valid after all of them are gone. beginSession() compares the request's three fields byte for
 * byte with the pin; a mismatch is the fixed failure "agent_admission.request_identity_mismatch" and the wrapped session is NOT called (it
 * stays Idle, so a correct request is still accepted afterwards). A match delegates unchanged; every other state, failure and result is the
 * wrapped session's own. submitToolResults() delegates results, stop token and next-turn policy untouched and reads nothing.
 *
 * It does not retry, downgrade, repair, read the catalog again or perform any tool action; it only keeps a session created under one
 * admission decision from being used for another model.
 */
class PinnedAgentSession final : public IProviderAgentSession {
public:
    PinnedAgentSession(std::unique_ptr<IProviderAgentSession> inner, AgentSessionModelRef pin);

    [[nodiscard]] common::Result<ProviderAgentTurnResponse> beginSession(
        const ProviderAgentSessionRequest& request,
        std::stop_token stopToken) override;

    [[nodiscard]] common::Result<ProviderAgentTurnResponse> submitToolResults(
        std::vector<application::AgentToolResult> results,
        std::stop_token stopToken,
        std::optional<NextTurnToolPolicy> nextTurnPolicy = std::nullopt) override;

    /**
     * L4-h B1: the facts of the last call. An identity mismatch (or a missing inner session) is the pin's OWN refusal: NotSent, returned
     * once, and any facts the inner session still held from an earlier delegated call are dropped, never returned for this call. After a
     * call that really reached the inner session the getter asks it exactly once; afterwards (and when nothing is pending) {}.
     */
    [[nodiscard]] FailedTurnFacts takeFailedTurnFacts() noexcept override;

    /**
     * D3-1: the size fact of the last call. It has its OWN pending flag: reading it never consumes the failed-turn facts and vice versa, in
     * either order. A call the pin refused itself (identity mismatch, no inner session) has none; an inner size fact left from an earlier
     * delegated call is dropped on such a refusal and never returned for it. After a delegated call the getter asks the inner session
     * exactly once; afterwards (and when nothing is pending) {}.
     */
    [[nodiscard]] RequestSizeFacts takeRequestSizeFacts() noexcept override;

private:
    std::unique_ptr<IProviderAgentSession> inner_;
    AgentSessionModelRef pin_;
    std::optional<FailedTurnFacts> ownFacts_;   // the pin's own refusal of the last call, until taken
    bool innerPending_ {false};                  // the last call was delegated and its facts are still with the inner session
    bool innerSizePending_ {false};              // D3-1: the same for the size fact, a flag of its own
};

} // namespace ai::providers
