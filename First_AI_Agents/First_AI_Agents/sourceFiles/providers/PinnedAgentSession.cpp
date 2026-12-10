#include "ai/providers/PinnedAgentSession.hpp"

#include <utility>

namespace ai::providers {

PinnedAgentSession::PinnedAgentSession(std::unique_ptr<IProviderAgentSession> inner, AgentSessionModelRef pin)
    : inner_(std::move(inner))
    , pin_(std::move(pin))
{
}

common::Result<ProviderAgentTurnResponse> PinnedAgentSession::beginSession(
    const ProviderAgentSessionRequest& request,
    std::stop_token stopToken)
{
    if (request.providerId != pin_.providerId || request.modelId != pin_.modelId || request.apiModelId != pin_.apiModelId) {
        if (inner_ != nullptr) {   // stale facts of an earlier call are not this call's
            static_cast<void>(inner_->takeFailedTurnFacts());
            static_cast<void>(inner_->takeRequestSizeFacts());
        }
        innerPending_ = false;
        innerSizePending_ = false;
        ownFacts_ = FailedTurnFacts {TurnDispatch::NotSent, std::nullopt};
        return common::Result<ProviderAgentTurnResponse>::failure({"agent_admission.request_identity_mismatch",
            "The model settings changed after this Run was prepared. Start the Run again."});
    }
    if (inner_ == nullptr) {
        innerPending_ = false;
        innerSizePending_ = false;
        ownFacts_ = FailedTurnFacts {TurnDispatch::NotSent, std::nullopt};
        return common::Result<ProviderAgentTurnResponse>::failure(
            {"agent_session.unavailable", "No agent session is available"});
    }
    ownFacts_.reset();
    innerPending_ = true;
    innerSizePending_ = true;
    return inner_->beginSession(request, std::move(stopToken));
}

common::Result<ProviderAgentTurnResponse> PinnedAgentSession::submitToolResults(
    std::vector<application::AgentToolResult> results,
    std::stop_token stopToken,
    std::optional<NextTurnToolPolicy> nextTurnPolicy)
{
    if (inner_ == nullptr) {
        innerPending_ = false;
        innerSizePending_ = false;
        ownFacts_ = FailedTurnFacts {TurnDispatch::NotSent, std::nullopt};
        return common::Result<ProviderAgentTurnResponse>::failure(
            {"agent_session.unavailable", "No agent session is available"});
    }
    ownFacts_.reset();
    innerPending_ = true;
    innerSizePending_ = true;
    return inner_->submitToolResults(std::move(results), std::move(stopToken), std::move(nextTurnPolicy));
}

FailedTurnFacts PinnedAgentSession::takeFailedTurnFacts() noexcept
{
    if (ownFacts_.has_value()) {
        FailedTurnFacts own = std::move(*ownFacts_);
        ownFacts_.reset();
        return own;
    }
    if (innerPending_ && inner_ != nullptr) {
        innerPending_ = false;
        return inner_->takeFailedTurnFacts();
    }
    return {};
}

RequestSizeFacts PinnedAgentSession::takeRequestSizeFacts() noexcept
{
    if (innerSizePending_ && inner_ != nullptr) {
        innerSizePending_ = false;
        return inner_->takeRequestSizeFacts();
    }
    return {};
}

} // namespace ai::providers
