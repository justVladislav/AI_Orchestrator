#include "ai/application/catalog/AgentToolAdmission.hpp"

#include "ai/application/Sha256.hpp"
#include "ai/application/providers/ProviderEndpoint.hpp"

#include <utility>

namespace ai::application {

namespace {

constexpr const char* kPreimageDomain = "ai-orchestrator.agent-tool-admission.app_validated.v1\n";

void appendField(std::string& out, const std::string& value)
{
    out += std::to_string(value.size());
    out += ':';
    out += value;
    out += '\n';
}

common::Error error(const char* code, const char* message)
{
    return {code, message};
}

AgentToolAdmissionDecision allowedDecision(AgentToolAdmissionState state)
{
    AgentToolAdmissionDecision decision;
    decision.state = state;
    decision.allowed = true;
    return decision;
}

AgentToolAdmissionDecision refusedDecision(AgentToolAdmissionState state, const char* code, const char* message)
{
    AgentToolAdmissionDecision decision;
    decision.state = state;
    decision.allowed = false;
    decision.code = code;
    decision.message = message;
    return decision;
}

AgentToolAdmissionDecision notAdmitted()
{
    return refusedDecision(AgentToolAdmissionState::NotAdmitted, "agent_admission.not_admitted",
        "This model is not allowed to run agent tools. Allow it on the Providers page, then start the Run again.");
}

AgentToolAdmissionDecision bindingChanged()
{
    return refusedDecision(AgentToolAdmissionState::BindingChanged, "agent_admission.binding_changed",
        "This model changed after agent tools were allowed. Allow it again on the Providers page.");
}

AgentToolAdmissionDecision unrecognized()
{
    return refusedDecision(AgentToolAdmissionState::Unrecognized, "agent_admission.unrecognized",
        "The saved agent setting for this model is not recognized. Turn it on again on the Providers page.");
}

bool isLowerHex(char ch) noexcept
{
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
}

} // namespace

bool isAgentAdmissionGatedKind(std::string_view kind) noexcept
{
    return kind == "local" || kind == "openai_compatible";
}

bool isAgentAdmissionCloudKind(std::string_view kind) noexcept
{
    return kind == "openai" || kind == "anthropic";
}

std::string agentToolAdmissionPreimage(const AgentToolAdmissionTuple& tuple)
{
    std::string preimage = kPreimageDomain;
    appendField(preimage, tuple.providerId);
    appendField(preimage, tuple.providerKind);
    appendField(preimage, tuple.canonicalEndpoint);
    appendField(preimage, tuple.modelId);
    appendField(preimage, tuple.apiModelId);
    return preimage;
}

std::string agentToolAdmissionTokenForTuple(const AgentToolAdmissionTuple& tuple)
{
    return std::string(kAgentToolAdmissionTokenPrefix) + sha256Hex(agentToolAdmissionPreimage(tuple));
}

bool isWellFormedAgentToolAdmissionToken(std::string_view token) noexcept
{
    constexpr std::size_t prefixLength = 17;   // "app_validated.v1:"
    if (token.size() != kAgentToolAdmissionTokenLength) return false;
    if (token.substr(0, prefixLength) != std::string_view(kAgentToolAdmissionTokenPrefix)) return false;
    for (std::size_t index = prefixLength; index < token.size(); ++index) {
        if (!isLowerHex(token[index])) return false;
    }
    return true;
}

common::Result<AgentToolAdmissionTuple> agentToolAdmissionTuple(const Provider& provider, const Model& model)
{
    if (isAgentAdmissionCloudKind(provider.kind)) {
        return common::Result<AgentToolAdmissionTuple>::failure(error("agent_admission.not_applicable",
            "This provider does not need permission for agent tools."));
    }
    const auto identityInvalid = [] {
        return common::Result<AgentToolAdmissionTuple>::failure(error("agent_admission.identity_invalid",
            "The server address or model identifier cannot be used for agent runs. Check the provider settings."));
    };
    if (!isAgentAdmissionGatedKind(provider.kind)) return identityInvalid();
    if (provider.id.empty() || model.id.empty() || model.apiModelId.empty()) return identityInvalid();
    if (model.providerId != provider.id) return identityInvalid();
    const auto parsed = parseProviderEndpoint(provider.kind, provider.baseUrl);
    if (!parsed.success()) return identityInvalid();

    AgentToolAdmissionTuple tuple;
    tuple.providerId = provider.id;
    tuple.providerKind = provider.kind;
    tuple.canonicalEndpoint = parsed.value().endpoint.canonical();
    tuple.modelId = model.id;
    tuple.apiModelId = model.apiModelId;
    return common::Result<AgentToolAdmissionTuple>::ok(std::move(tuple));
}

common::Result<std::string> buildAgentToolAdmissionToken(const Provider& provider, const Model& model)
{
    const auto tuple = agentToolAdmissionTuple(provider, model);
    if (!tuple.success()) return common::Result<std::string>::failure(*tuple.error());
    return common::Result<std::string>::ok(agentToolAdmissionTokenForTuple(tuple.value()));
}

AgentToolAdmissionDecision evaluateAgentToolAdmission(const Provider& provider, const Model& model)
{
    if (isAgentAdmissionCloudKind(provider.kind)) {
        return allowedDecision(AgentToolAdmissionState::NotRequired);
    }
    if (!isAgentAdmissionGatedKind(provider.kind)) {
        // An unknown kind is never allowed: it cannot hold a token that grant would have written.
        return model.agentToolAdmission.empty() ? notAdmitted() : unrecognized();
    }
    if (model.agentToolAdmission.empty()) return notAdmitted();
    if (!isWellFormedAgentToolAdmissionToken(model.agentToolAdmission)) return unrecognized();

    const auto expected = buildAgentToolAdmissionToken(provider, model);
    if (!expected.success()) return bindingChanged();
    if (expected.value() == model.agentToolAdmission) {
        return allowedDecision(AgentToolAdmissionState::Admitted);
    }
    return bindingChanged();
}

} // namespace ai::application
