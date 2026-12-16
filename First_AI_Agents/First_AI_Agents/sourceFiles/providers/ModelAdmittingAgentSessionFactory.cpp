#include "ai/providers/ModelAdmittingAgentSessionFactory.hpp"

#include "ai/application/catalog/AgentToolAdmission.hpp"
#include "ai/application/providers/ProviderConfigGate.hpp"
#include "ai/providers/PinnedAgentSession.hpp"

#include <utility>

namespace ai::providers {

namespace {

using Result = common::Result<std::unique_ptr<IProviderAgentSession>>;

Result refuse(const char* code, const char* message)
{
    return Result::failure({code, message});
}

Result requestIdentityMismatch()
{
    return refuse("agent_admission.request_identity_mismatch",
        "The model settings changed after this Run was prepared. Start the Run again.");
}

Result modelRequired()
{
    return refuse("agent_admission.model_required", "This model could not be checked for agent use.");
}

Result configChanged()
{
    return refuse("provider.config_changed", "The provider configuration changed");
}

} // namespace

ModelAdmittingAgentSessionFactory::ModelAdmittingAgentSessionFactory(
    std::unique_ptr<IProviderAgentSessionFactory> inner,
    const application::ProviderCatalogService& catalog)
    : inner_(std::move(inner))
    , catalog_(catalog)
{
}

Result ModelAdmittingAgentSessionFactory::createSession(
    const application::ProviderId& providerId,
    const std::string& providerKind)
{
    // No model identity: a kind that needs admission is refused (below), a cloud kind is delegated, exactly as for the overload.
    return createSession(providerId, providerKind, AgentSessionModelRef {});
}

Result ModelAdmittingAgentSessionFactory::createSession(
    const application::ProviderId& providerId,
    const std::string& providerKind,
    const AgentSessionModelRef& modelRef)
{
    // 1. The gate state, before anything is read.
    const application::GateState g0 = catalog_.configGate().read(providerId);
    if (g0.mutating != 0) {
        return refuse("provider.config_busy", "The provider configuration is being changed; try again");
    }

    // 2. The STORED provider decides; the caller's kind only has to agree with it.
    const auto foundProvider = catalog_.findProvider(providerId);
    if (!foundProvider.success()) return Result::failure(*foundProvider.error());
    if (!foundProvider.value().has_value()) return refuse("provider.not_found", "Provider not found");
    const application::Provider& provider = *foundProvider.value();
    if (provider.kind != providerKind) return configChanged();

    // 3. Known cloud kinds need no permission; nothing else that is not a gated kind is trusted.
    if (application::isAgentAdmissionCloudKind(provider.kind)) {
        return inner_->createSession(providerId, provider.kind);
    }
    if (!application::isAgentAdmissionGatedKind(provider.kind)) {
        return refuse("provider.unsupported_kind", "No agent session adapter exists for this provider kind");
    }

    // 4. The identity this session is for.
    if (modelRef.providerId.empty() || modelRef.modelId.empty() || modelRef.apiModelId.empty()) return modelRequired();
    if (modelRef.providerId != providerId) return requestIdentityMismatch();

    // 5. The STORED model.
    const auto foundModel = catalog_.findModel(modelRef.modelId);
    if (!foundModel.success()) return Result::failure(*foundModel.error());
    if (!foundModel.value().has_value()) return refuse("model.not_found", "Model not found");
    const application::Model& model = *foundModel.value();
    if (model.providerId != providerId) {
        return refuse("model.provider_mismatch", "Model does not belong to the given provider");
    }
    if (!provider.enabled) return refuse("provider.disabled", "Provider is disabled");
    if (!model.enabled) return refuse("model.disabled", "Model is disabled");
    if (modelRef.apiModelId != model.apiModelId) return requestIdentityMismatch();

    // 6. The pure policy, over the stored records.
    const application::AgentToolAdmissionDecision decision = application::evaluateAgentToolAdmission(provider, model);
    if (!decision.allowed) {
        return Result::failure({decision.code, decision.message});
    }

    // 7. The wrapped factory (credential, address), then the gate again - also after a failure.
    auto created = inner_->createSession(providerId, provider.kind);
    const application::GateState g1 = catalog_.configGate().read(providerId);
    if (g1.mutating != 0 || !(g1 == g0)) return configChanged();
    if (!created.success()) return created;
    return Result::ok(std::make_unique<PinnedAgentSession>(
        std::move(created.value()), AgentSessionModelRef {providerId, model.id, model.apiModelId}));
}

} // namespace ai::providers
