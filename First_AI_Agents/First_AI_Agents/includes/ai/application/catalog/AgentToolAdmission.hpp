#pragma once

#include "ai/application/catalog/ProviderCatalogTypes.hpp"
#include "ai/common/Result.hpp"

#include <cstddef>
#include <string>
#include <string_view>

namespace ai::application {

/**
 * L4-h A1: the user's per-model permission for application-validated agent tools, as PURE policy.
 *
 * The permission is one string stored on the model (Model::agentToolAdmission): empty means "not allowed", a v1 token means
 * "the user allowed THIS tuple" - provider id, STORED provider kind, canonical endpoint, model id and the exact apiModelId.
 * Nothing here reads a database, a network, a clock or any state; the decision is a deterministic function of the stored
 * provider, the stored model and the token on that model. Price, display name, limits, enabled, the credential reference and
 * anything a server says are NOT part of the tuple, so editing them never changes the decision. Changing the model
 * identifier or the server address makes the old token stale (BindingChanged); changing it back makes the SAME token match
 * again unless the user revoked it in between (the revoke clears the string, see IModelRepository).
 *
 * Which kinds need the permission: "local" and "openai_compatible". "openai" and "anthropic" do not need it
 * (NotRequired). Any other kind is neither: it is never allowed and never NotRequired - an unknown spelling does not become
 * permitted by being "not local".
 *
 * Token v1 (81 ASCII bytes): "app_validated.v1:" + lower-case hex SHA-256 of the preimage
 *   "ai-orchestrator.agent-tool-admission.app_validated.v1" LF, then for each of [provider id, stored provider kind,
 *   canonical endpoint, model id, exact apiModelId] in this order: <decimal byte length without leading zeros> ":" <raw bytes> LF.
 * The length prefix keeps the concatenation unambiguous even if a value contains a colon, LF or NUL. The canonical endpoint is
 * produced by the existing parseProviderEndpoint(...).canonical(); no second canonicaliser exists.
 */

inline constexpr std::size_t kAgentToolAdmissionTokenLength = 81;
inline constexpr const char* kAgentToolAdmissionTokenPrefix = "app_validated.v1:";

// "local" / "openai_compatible": a model of such a provider needs the user's permission before agent tools may run.
[[nodiscard]] bool isAgentAdmissionGatedKind(std::string_view kind) noexcept;
// "openai" / "anthropic": no permission is required.
[[nodiscard]] bool isAgentAdmissionCloudKind(std::string_view kind) noexcept;

// The tuple a token is bound to. `canonicalEndpoint` is the output of parseProviderEndpoint(kind, baseUrl).endpoint.canonical().
struct AgentToolAdmissionTuple {
    ProviderId providerId;
    std::string providerKind;
    std::string canonicalEndpoint;
    ModelId modelId;
    std::string apiModelId;
};

// The exact preimage bytes of the token (exposed for the literal golden tests).
[[nodiscard]] std::string agentToolAdmissionPreimage(const AgentToolAdmissionTuple& tuple);
// "app_validated.v1:" + sha256Hex(preimage).
[[nodiscard]] std::string agentToolAdmissionTokenForTuple(const AgentToolAdmissionTuple& tuple);

// Exactly the v1 shape: 81 bytes, the v1 prefix, then 64 characters of [0-9a-f]. Any NUL, uppercase hex, other version or other
// length is not well formed. A well-formed token is not necessarily the right token for a model.
[[nodiscard]] bool isWellFormedAgentToolAdmissionToken(std::string_view token) noexcept;

// The tuple of a STORED provider and model, or a failure:
//   "agent_admission.not_applicable" - the provider kind is openai/anthropic (nothing to allow);
//   "agent_admission.identity_invalid" - unknown kind, an empty id or apiModelId, a model that does not belong to the provider,
//     or an address the endpoint parser refuses (legacy or non-loopback text is never repaired).
[[nodiscard]] common::Result<AgentToolAdmissionTuple> agentToolAdmissionTuple(const Provider& provider, const Model& model);

// The token for a stored provider and model: agentToolAdmissionTuple + agentToolAdmissionTokenForTuple (same failures).
[[nodiscard]] common::Result<std::string> buildAgentToolAdmissionToken(const Provider& provider, const Model& model);

enum class AgentToolAdmissionState {
    NotRequired,    // known cloud kind
    NotAdmitted,    // empty token (also an unknown kind without a token)
    Admitted,       // the token matches the stored tuple exactly
    BindingChanged, // a well-formed token for another tuple, or for an address/identity that can no longer be built
    Unrecognized    // a stored value that is not a v1 token (or any token on an unknown kind)
};

struct AgentToolAdmissionDecision {
    AgentToolAdmissionState state {AgentToolAdmissionState::NotAdmitted};
    // true only for NotRequired and Admitted.
    bool allowed {false};
    // A fixed stable code ("agent_admission.not_admitted" | ".binding_changed" | ".unrecognized") and a fixed safe message; both empty
    // when allowed. Neither ever contains the token, an address, an id or any value of the model or the provider.
    std::string code;
    std::string message;
};

// THE decision, over the STORED provider and model. Order: known cloud kind -> NotRequired; unknown kind -> NotAdmitted (empty
// token) or Unrecognized, never allowed; gated kind: empty token -> NotAdmitted, malformed token -> Unrecognized, a tuple that
// cannot be built (including a model that is not this provider's) -> BindingChanged, equal token -> Admitted, any other -> BindingChanged.
[[nodiscard]] AgentToolAdmissionDecision evaluateAgentToolAdmission(const Provider& provider, const Model& model);

} // namespace ai::application
