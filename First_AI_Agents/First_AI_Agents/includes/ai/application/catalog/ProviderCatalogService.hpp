#pragma once

#include "ai/application/catalog/IModelRepository.hpp"
#include "ai/application/catalog/IProviderRepository.hpp"
#include "ai/application/providers/ProviderConfigGate.hpp"

#include <optional>

namespace ai::application {

/**
 * Validates and coordinates Provider/Model catalog commands. Never talks to
 * SQL directly - every operation goes through IProviderRepository/
 * IModelRepository. Never accepts, returns, or logs a credential value:
 * only Provider::credentialReference (an opaque pointer into a future
 * ICredentialStore) ever crosses this boundary.
 *
 * L1-3b: the service owns the ONE ProviderConfigGate of this catalog instance (design section 3.5, rule M). Every
 * operation that writes provider metadata (create, update, enable/disable, setCredentialReference) opens a MutationScope
 * of that gate before its first side effect and closes it after its last; CredentialManagementService uses the same gate
 * through configGate(). The guarantee covers the services that share this instance; a write made directly through a
 * repository, or to the OS credential store behind the service's back, is not seen by the gate. The class is therefore
 * neither copyable nor movable (the gate must outlive every scope).
 *
 * For "local" and "openai_compatible" a NEW or CHANGED address is validated and stored in canonical form
 * (parseProviderEndpoint, loopback policy); an address already stored keeps its exact bytes whenever the request does not
 * change the kind and the address bytes. "openai"/"anthropic" keep the old semantics: the given bytes are stored.
 */
class ProviderCatalogService {
public:
    ProviderCatalogService(IProviderRepository& providers, IModelRepository& models);

    ProviderCatalogService(const ProviderCatalogService&) = delete;
    ProviderCatalogService& operator=(const ProviderCatalogService&) = delete;
    ProviderCatalogService(ProviderCatalogService&&) = delete;
    ProviderCatalogService& operator=(ProviderCatalogService&&) = delete;

    [[nodiscard]] common::Result<std::vector<Provider>> listProviders() const;
    [[nodiscard]] common::Result<std::optional<Provider>> findProvider(const ProviderId& id) const;
    common::Result<ProviderId> createProvider(CreateProviderRequest request);
    common::Result<void> updateProvider(UpdateProviderRequest request);
    common::Result<void> setProviderEnabled(const ProviderId& id, bool enabled);

    // Changes ONLY credentialReference (and updatedAt) of the CURRENT stored provider; name, kind, address, enabled and
    // createdAt are never rewritten from an earlier copy and the address is not validated. Never takes a secret.
    // "provider.not_found" when the provider does not exist.
    common::Result<void> setCredentialReference(const ProviderId& id, std::optional<std::string> credentialReference);

    // The gate of this catalog (see the class comment). The const overload is for readers (discovery, admission).
    [[nodiscard]] ProviderConfigGate& configGate() noexcept { return configGate_; }
    [[nodiscard]] const ProviderConfigGate& configGate() const noexcept { return configGate_; }

    // Opens a MutationScope of this catalog's gate for `id` into `scope` (which must be empty and should be declared
    // BEFORE any other local of the calling operation, so it is destroyed last). Returns an error only when the gate's
    // range is exhausted ("provider.config_gate_exhausted"); in that case no scope is open and nothing was changed, so the
    // caller must return before any side effect. Only the construction of the scope is guarded: nothing the caller does
    // afterwards is intercepted, and other exceptions (e.g. std::bad_alloc) propagate unchanged.
    [[nodiscard]] std::optional<common::Error> openMutationScope(
        std::optional<MutationScope>& scope, const ProviderId& id);

    [[nodiscard]] common::Result<std::vector<Model>> listModels(
        std::optional<ProviderId> providerId = std::nullopt) const;
    [[nodiscard]] common::Result<std::optional<Model>> findModel(const ModelId& id) const;
    common::Result<ModelId> createModel(CreateModelRequest request);
    common::Result<void> updateModel(UpdateModelRequest request);
    // Rejects disabling a model that is currently its provider's default
    // ("model.default_must_stay_enabled"): callers must set a different
    // default (or clear it by picking another model) before disabling this
    // one, so "default Model must be enabled" is never violated even
    // momentarily.
    common::Result<void> setModelEnabled(const ModelId& id, bool enabled);

    // L4-h A1: the user's permission for application-validated agent tools on one model (AgentToolAdmission.hpp).
    // granted=false clears it through the port WITHOUT reading or validating the provider, so a stale, malformed or cloud model can
    // always be cleared ("model.not_found" if the model does not exist). granted=true reads the stored model and provider, builds
    // the token from those stored values and writes it with the SAME stored values as compare-and-set preconditions; it fails with
    // "model.not_found"/"provider.not_found", "agent_admission.not_applicable" (openai/anthropic), "agent_admission.identity_invalid"
    // (unknown kind, empty identity, an address the endpoint parser refuses) or "agent_admission.conflict" (the model or the provider
    // changed between the read and the write: the caller must review and try again; nothing is retried or substituted here).
    // Never changes enabled, default, prices or identity and does not open the provider configuration gate (a model-only change).
    // Neither updateModel nor any provider mutation resets or sets this permission.
    common::Result<void> setModelAgentToolAdmission(const ModelId& id, bool granted);

    // L2-1: the owner's price declaration of one model (ModelPriceDeclaration). The only service command that changes it; neither
    // createModel nor updateModel accepts, sets, clears or silently adjusts it (a rate edit that contradicts an active free declaration
    // is refused with "model.price_conflicts_with_free_declaration" and nothing is written; the declaration is removed by this command).
    // ExplicitFree requires all ten rates to be zero: refused with the same code when the stored model has one, and the repository checks
    // it again atomically in the write itself. Unspecified is always allowed and leaves every rate as it is (the zero rates stay zero:
    // the model is then "price not set", never silently priced). "model.not_found" for an unknown model. No provider is read and the
    // provider configuration gate is not opened (a model-only change); admission (A1/A2) is never touched.
    common::Result<void> setModelPriceDeclaration(const ModelId& id, ModelPriceDeclaration declaration);

    // Requires modelId to belong to providerId and to be enabled before it
    // may become the provider's default.
    common::Result<void> setDefaultModel(const ProviderId& providerId, const ModelId& modelId);
    // Rejects deleting the provider's current default model
    // ("model.default_cannot_be_deleted") for the same reason
    // setModelEnabled() rejects disabling it - pick a different default
    // first. Fails with "model.in_use" when the model still has execution
    // history, saved profiles, drafts, or chats referencing it (enforced by
    // the repository's own foreign keys, not re-checked here).
    common::Result<void> deleteModel(const ModelId& id);

private:
    IProviderRepository& providers_;
    IModelRepository& models_;
    ProviderConfigGate configGate_;
};

} // namespace ai::application
