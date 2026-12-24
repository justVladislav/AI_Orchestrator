#pragma once

#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/providers/IProviderAgentSession.hpp"

#include <memory>

namespace ai::providers {

/**
 * L4-h A2: the factory that enforces the user's per-model agent-tool permission (AgentToolAdmission.hpp) at the moment a session is created,
 * and returns it bound to the identity it was admitted for (PinnedAgentSession).
 *
 * It owns the factory it wraps and refers to the catalog service (which must outlive it; the sessions it returns hold neither). The decision
 * is made on the STORED provider and model - never on what the caller says about them - in this order (the first failure wins):
 *   1. g0 = configGate.read(providerId) BEFORE any catalog, secret or wrapped-factory access; a busy gate is "provider.config_busy".
 *   2. the stored provider: a read error as is, missing -> "provider.not_found", a caller kind other than the STORED kind ->
 *      "provider.config_changed" (a kind can never be swapped to turn local into cloud).
 *   3. openai / anthropic need no permission: delegated with the stored kind, result returned as is, no model read, no pin. Any other
 *      kind that is not local / openai_compatible -> "provider.unsupported_kind" ("not gated" never means "cloud").
 *   4. local / openai_compatible: the two-argument overload -> "agent_admission.model_required"; an empty field of the model reference ->
 *      the same; a reference whose providerId is not providerId -> "agent_admission.request_identity_mismatch".
 *   5. the stored model: read error as is, missing -> "model.not_found", another provider's -> "model.provider_mismatch", then
 *      "provider.disabled" / "model.disabled", then a requested apiModelId other than the stored one -> request_identity_mismatch.
 *   6. evaluateAgentToolAdmission(stored provider, stored model): a refusal is returned with its own code and fixed message.
 *   7. the wrapped factory creates the session; g1 is read AFTER it returned (also after a failure): only g1.mutating == 0 && g1 == g0 lets
 *      the result be used, otherwise it is discarded -> "provider.config_changed". A stable gate passes a failure on unchanged, a success
 *      comes back as a PinnedAgentSession holding a copy of the admitted identity.
 * Steps 1-6 touch neither the wrapped factory nor any secret and no network. The admission is read once, at creation: a later revoke or edit
 * applies to the NEXT creation, a session already returned keeps its own pin (a Run is stopped by cancelling it). Model edits do not open the
 * provider configuration gate; a write to the provider repository that bypasses the service is outside the gate (the existing boundary).
 *
 * Gates (R1-B/C 3b/3c): this factory reads ONLY the provider gate (ProviderCatalogService::configGate()) and only around its own creation step.
 * Every write of a model record moves a SECOND gate (modelConfigGate(), keyed by the owner's providerId); the factory neither reads nor compares
 * it. A caller that needs "the stored model did not change while my work ran" (the role-loop probe, RoleLoopProbeRunner) takes both gate states
 * itself before it reads the catalog and compares them again later; this factory is that caller's admission and identity pin, not its change
 * detector.
 */
class ModelAdmittingAgentSessionFactory final : public IProviderAgentSessionFactory {
public:
    ModelAdmittingAgentSessionFactory(
        std::unique_ptr<IProviderAgentSessionFactory> inner,
        const application::ProviderCatalogService& catalog);

    [[nodiscard]] common::Result<std::unique_ptr<IProviderAgentSession>> createSession(
        const application::ProviderId& providerId,
        const std::string& providerKind) override;

    [[nodiscard]] common::Result<std::unique_ptr<IProviderAgentSession>> createSession(
        const application::ProviderId& providerId,
        const std::string& providerKind,
        const AgentSessionModelRef& modelRef) override;

private:
    std::unique_ptr<IProviderAgentSessionFactory> inner_;
    const application::ProviderCatalogService& catalog_;
};

} // namespace ai::providers
