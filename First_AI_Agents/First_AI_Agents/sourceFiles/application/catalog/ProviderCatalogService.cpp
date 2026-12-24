#include "ai/application/catalog/ProviderCatalogService.hpp"

#include "ai/application/IdGenerator.hpp"
#include "ai/application/catalog/AgentToolAdmission.hpp"
#include "ai/application/providers/ProviderEndpoint.hpp"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <utility>

namespace ai::application {

namespace {

common::Error error(std::string code, std::string message)
{
    return {std::move(code), std::move(message)};
}

bool hasDuplicateApiModelId(
    const std::vector<Model>& providerModels,
    const std::string& apiModelId,
    const ModelId& excludeId)
{
    return std::any_of(providerModels.begin(), providerModels.end(), [&](const Model& model) {
        return model.id != excludeId && model.apiModelId == apiModelId;
    });
}

// The rules of a long-context price tier (see checkLongContextPricing, shared with the
// SQLite layer), checked against the model as it would be SAVED - the context window
// included - so neither a create nor an update that only lowers the window can leave an
// unreachable or unpriced tier behind.
common::Result<void> validateLongContextPricing(
    std::uint64_t contextWindowTokens,
    const LongContextPricing& pricing)
{
    const auto problem = checkLongContextPricing(contextWindowTokens, pricing);
    if (problem == LongContextPricingProblem::None) {
        return common::Result<void>::ok();
    }
    return common::Result<void>::failure(error(
        longContextPricingProblemCode(problem), longContextPricingProblemMessage(problem)));
}

// The address to STORE for a new or changed address of `kind`: "local"/"openai_compatible" are validated against the
// accepted policy and stored in canonical form (never repaired); the fixed-endpoint kinds keep the given bytes.
common::Result<std::string> addressToStore(const std::string& kind, const std::string& baseUrl)
{
    const auto configurable = usesConfigurableEndpoint(kind);
    if (!configurable.success()) {
        return common::Result<std::string>::failure(*configurable.error());
    }
    if (!configurable.value()) {
        return common::Result<std::string>::ok(baseUrl);
    }
    const auto parsed = parseProviderEndpoint(kind, baseUrl);
    if (!parsed.success()) {
        return common::Result<std::string>::failure(*parsed.error());
    }
    return common::Result<std::string>::ok(parsed.value().endpoint.canonical());
}

} // namespace

ProviderCatalogService::ProviderCatalogService(IProviderRepository& providers, IModelRepository& models)
    : providers_(providers)
    , models_(models)
{
}

std::optional<common::Error> ProviderCatalogService::openMutationScope(
    std::optional<MutationScope>& scope, const ProviderId& id)
{
    try {
        scope.emplace(configGate_, id);
    } catch (const std::overflow_error&) {
        // Only the construction is guarded: the gate refused to open (range exhausted), nothing was changed.
        return error("provider.config_gate_exhausted", "Provider configuration cannot be changed right now");
    }
    return std::nullopt;
}

std::optional<common::Error> ProviderCatalogService::openModelMutationScope(
    std::optional<MutationScope>& scope, const ProviderId& ownerProviderId)
{
    try {
        scope.emplace(modelConfigGate_, ownerProviderId);
    } catch (const std::overflow_error&) {
        // Only the construction is guarded: the gate refused to open (range exhausted), nothing was changed.
        return error("model.config_gate_exhausted", "Model records cannot be changed right now");
    }
    return std::nullopt;
}

common::Result<std::vector<Provider>> ProviderCatalogService::listProviders() const
{
    return providers_.listAll();
}

common::Result<std::optional<Provider>> ProviderCatalogService::findProvider(const ProviderId& id) const
{
    return providers_.findById(id);
}

common::Result<ProviderId> ProviderCatalogService::createProvider(CreateProviderRequest request)
{
    if (request.name.empty()) {
        return common::Result<ProviderId>::failure(
            error("provider.empty_name", "Provider name cannot be empty"));
    }
    if (!isKnownProviderKind(request.kind)) {
        return common::Result<ProviderId>::failure(
            error("provider.unknown_kind", "Provider kind must be one of: openai, anthropic, openai_compatible, local"));
    }

    // A new address of a configurable kind is validated and stored canonically before anything is written.
    auto address = addressToStore(request.kind, request.baseUrl);
    if (!address.success()) {
        return common::Result<ProviderId>::failure(*address.error());
    }

    Provider provider;
    provider.id = generateUuid();

    // Declared before the insert and destroyed after it: the new id is mutating for the whole write.
    std::optional<MutationScope> scope;
    if (const auto exhausted = openMutationScope(scope, provider.id)) {
        return common::Result<ProviderId>::failure(*exhausted);
    }

    provider.name = std::move(request.name);
    provider.kind = std::move(request.kind);
    provider.baseUrl = std::move(address.value());
    provider.enabled = request.enabled;
    provider.credentialReference = std::move(request.credentialReference);
    provider.createdAt = std::chrono::system_clock::now();
    provider.updatedAt = provider.createdAt;

    const auto inserted = providers_.insert(std::move(provider));
    if (!inserted.success()) {
        return common::Result<ProviderId>::failure(*inserted.error());
    }
    return common::Result<ProviderId>::ok(inserted.value().id);
}

common::Result<void> ProviderCatalogService::updateProvider(UpdateProviderRequest request)
{
    if (request.name.empty()) {
        return common::Result<void>::failure(
            error("provider.empty_name", "Provider name cannot be empty"));
    }
    if (!isKnownProviderKind(request.kind)) {
        return common::Result<void>::failure(
            error("provider.unknown_kind", "Provider kind must be one of: openai, anthropic, openai_compatible, local"));
    }

    // Opened before the first read-modify-write step and closed after the last write, on every path.
    std::optional<MutationScope> scope;
    if (const auto exhausted = openMutationScope(scope, request.id)) {
        return common::Result<void>::failure(*exhausted);
    }

    const auto found = providers_.findById(request.id);
    if (!found.success()) {
        return common::Result<void>::failure(*found.error());
    }
    if (!found.value().has_value()) {
        return common::Result<void>::failure(error("provider.not_found", "Provider not found"));
    }

    Provider provider = *found.value();

    // An address that is byte-for-byte the stored one under the same kind is NOT parsed, canonicalised or judged: legacy
    // text (invalid, non-canonical, non-UTF-8, embedded NUL) survives unrelated edits. Any change of address or kind
    // follows the rules of the NEW kind.
    std::string newBaseUrl;
    if (request.kind == provider.kind && request.baseUrl == provider.baseUrl) {
        newBaseUrl = std::move(request.baseUrl);
    } else {
        auto address = addressToStore(request.kind, request.baseUrl);
        if (!address.success()) {
            return common::Result<void>::failure(*address.error());
        }
        newBaseUrl = std::move(address.value());
    }

    provider.name = std::move(request.name);
    provider.kind = std::move(request.kind);
    provider.baseUrl = std::move(newBaseUrl);
    provider.credentialReference = std::move(request.credentialReference);
    provider.updatedAt = std::chrono::system_clock::now();

    const auto updated = providers_.update(std::move(provider));
    if (!updated.success()) {
        return common::Result<void>::failure(*updated.error());
    }
    return common::Result<void>::ok();
}

common::Result<void> ProviderCatalogService::setCredentialReference(
    const ProviderId& id, std::optional<std::string> credentialReference)
{
    std::optional<MutationScope> scope;
    if (const auto exhausted = openMutationScope(scope, id)) {
        return common::Result<void>::failure(*exhausted);
    }

    // The CURRENT stored provider is read here, so name/address/enabled changed since any earlier read by the caller are
    // preserved; only the reference and the update time change.
    const auto found = providers_.findById(id);
    if (!found.success()) {
        return common::Result<void>::failure(*found.error());
    }
    if (!found.value().has_value()) {
        return common::Result<void>::failure(error("provider.not_found", "Provider not found"));
    }

    Provider provider = *found.value();
    provider.credentialReference = std::move(credentialReference);
    provider.updatedAt = std::chrono::system_clock::now();

    const auto updated = providers_.update(std::move(provider));
    if (!updated.success()) {
        return common::Result<void>::failure(*updated.error());
    }
    return common::Result<void>::ok();
}

common::Result<void> ProviderCatalogService::setProviderEnabled(const ProviderId& id, bool enabled)
{
    // This writes the whole provider row, so it must not change connection metadata behind the gate's back.
    std::optional<MutationScope> scope;
    if (const auto exhausted = openMutationScope(scope, id)) {
        return common::Result<void>::failure(*exhausted);
    }

    const auto found = providers_.findById(id);
    if (!found.success()) {
        return common::Result<void>::failure(*found.error());
    }
    if (!found.value().has_value()) {
        return common::Result<void>::failure(error("provider.not_found", "Provider not found"));
    }

    // Disabling a provider never touches its models: they remain exactly as
    // they were and simply become unusable for new work until re-enabled.
    Provider provider = *found.value();
    provider.enabled = enabled;
    provider.updatedAt = std::chrono::system_clock::now();

    const auto updated = providers_.update(std::move(provider));
    if (!updated.success()) {
        return common::Result<void>::failure(*updated.error());
    }
    return common::Result<void>::ok();
}

common::Result<std::vector<Model>> ProviderCatalogService::listModels(
    std::optional<ProviderId> providerId) const
{
    return models_.listAll(providerId);
}

common::Result<std::optional<Model>> ProviderCatalogService::findModel(const ModelId& id) const
{
    return models_.findById(id);
}

common::Result<ModelId> ProviderCatalogService::createModel(CreateModelRequest request)
{
    if (request.apiModelId.empty()) {
        return common::Result<ModelId>::failure(
            error("model.empty_api_model_id", "Model apiModelId cannot be empty"));
    }

    const auto provider = providers_.findById(request.providerId);
    if (!provider.success()) {
        return common::Result<ModelId>::failure(*provider.error());
    }
    if (!provider.value().has_value()) {
        return common::Result<ModelId>::failure(error("provider.not_found", "Provider not found"));
    }

    const auto longContext =
        validateLongContextPricing(request.contextWindowTokens, request.longContextPricing);
    if (!longContext.success()) {
        return common::Result<ModelId>::failure(*longContext.error());
    }

    const auto existingModels = models_.listAll(request.providerId);
    if (!existingModels.success()) {
        return common::Result<ModelId>::failure(*existingModels.error());
    }
    if (hasDuplicateApiModelId(existingModels.value(), request.apiModelId, /*excludeId=*/{})) {
        return common::Result<ModelId>::failure(error(
            "model.duplicate_api_model_id",
            "A model with this apiModelId already exists for this provider"));
    }

    Model model;
    model.id = generateUuid();
    model.providerId = std::move(request.providerId);
    model.apiModelId = std::move(request.apiModelId);
    model.displayName = std::move(request.displayName);
    model.contextWindowTokens = request.contextWindowTokens;
    model.maxOutputTokens = request.maxOutputTokens;
    model.inputPriceMicrosPerMillionTokens = request.inputPriceMicrosPerMillionTokens;
    model.outputPriceMicrosPerMillionTokens = request.outputPriceMicrosPerMillionTokens;
    model.cacheWritePriceMicrosPerMillionTokens = request.cacheWritePriceMicrosPerMillionTokens;
    model.cacheReadPriceMicrosPerMillionTokens = request.cacheReadPriceMicrosPerMillionTokens;
    model.longContextPricing = request.longContextPricing;
    model.cacheWriteOneHourPriceMicrosPerMillionTokens =
        request.cacheWriteOneHourPriceMicrosPerMillionTokens;
    model.enabled = request.enabled;
    model.isDefault = false; // Only setDefaultModel() may set this.
    model.createdAt = std::chrono::system_clock::now();
    model.updatedAt = model.createdAt;

    // Every check and the owner lookup are done: the scope covers exactly the write attempt.
    std::optional<MutationScope> scope;
    if (const auto exhausted = openModelMutationScope(scope, model.providerId)) {
        return common::Result<ModelId>::failure(*exhausted);
    }
    const auto inserted = models_.insert(std::move(model));
    if (!inserted.success()) {
        return common::Result<ModelId>::failure(*inserted.error());
    }
    return common::Result<ModelId>::ok(inserted.value().id);
}

common::Result<void> ProviderCatalogService::updateModel(UpdateModelRequest request)
{
    if (request.apiModelId.empty()) {
        return common::Result<void>::failure(
            error("model.empty_api_model_id", "Model apiModelId cannot be empty"));
    }

    const auto found = models_.findById(request.id);
    if (!found.success()) {
        return common::Result<void>::failure(*found.error());
    }
    if (!found.value().has_value()) {
        return common::Result<void>::failure(error("model.not_found", "Model not found"));
    }

    Model model = *found.value();
    const auto siblingModels = models_.listAll(model.providerId);
    if (!siblingModels.success()) {
        return common::Result<void>::failure(*siblingModels.error());
    }
    if (hasDuplicateApiModelId(siblingModels.value(), request.apiModelId, model.id)) {
        return common::Result<void>::failure(error(
            "model.duplicate_api_model_id",
            "A model with this apiModelId already exists for this provider"));
    }

    model.apiModelId = std::move(request.apiModelId);
    model.displayName = std::move(request.displayName);
    model.contextWindowTokens = request.contextWindowTokens;
    model.maxOutputTokens = request.maxOutputTokens;
    model.inputPriceMicrosPerMillionTokens = request.inputPriceMicrosPerMillionTokens;
    model.outputPriceMicrosPerMillionTokens = request.outputPriceMicrosPerMillionTokens;
    model.cacheWritePriceMicrosPerMillionTokens = request.cacheWritePriceMicrosPerMillionTokens;
    model.cacheReadPriceMicrosPerMillionTokens = request.cacheReadPriceMicrosPerMillionTokens;
    if (request.cacheWriteOneHourPriceMicrosPerMillionTokens.has_value()) {
        model.cacheWriteOneHourPriceMicrosPerMillionTokens =
            *request.cacheWriteOneHourPriceMicrosPerMillionTokens;
    }
    // std::nullopt leaves the stored tier untouched; a value replaces it.
    if (request.longContextPricing.has_value()) {
        model.longContextPricing = *request.longContextPricing;
    }
    // Validated on the model as it will be saved, so lowering the context window
    // below an existing tier threshold is refused as well.
    const auto longContext =
        validateLongContextPricing(model.contextWindowTokens, model.longContextPricing);
    if (!longContext.success()) {
        return common::Result<void>::failure(*longContext.error());
    }
    // L2-1: the stored declaration is kept (found above carries it); a rate that contradicts an active free declaration is refused
    // here and again, atomically, by the repository.
    if (checkModelPriceDeclaration(model) != ModelPriceDeclarationProblem::None) {
        return common::Result<void>::failure(error(kModelPriceConflictCode,
            modelPriceDeclarationProblemMessage(ModelPriceDeclarationProblem::FreeWithNonZeroRate)));
    }
    model.updatedAt = std::chrono::system_clock::now();

    std::optional<MutationScope> scope;
    if (const auto exhausted = openModelMutationScope(scope, model.providerId)) {
        return common::Result<void>::failure(*exhausted);
    }
    const auto updated = models_.update(std::move(model));
    if (!updated.success()) {
        return common::Result<void>::failure(*updated.error());
    }
    return common::Result<void>::ok();
}

common::Result<void> ProviderCatalogService::setModelEnabled(const ModelId& id, bool enabled)
{
    const auto found = models_.findById(id);
    if (!found.success()) {
        return common::Result<void>::failure(*found.error());
    }
    if (!found.value().has_value()) {
        return common::Result<void>::failure(error("model.not_found", "Model not found"));
    }

    Model model = *found.value();
    if (!enabled && model.isDefault) {
        return common::Result<void>::failure(error(
            "model.default_must_stay_enabled",
            "Select a different default model before disabling the current default"));
    }
    model.enabled = enabled;
    model.updatedAt = std::chrono::system_clock::now();

    std::optional<MutationScope> scope;
    if (const auto exhausted = openModelMutationScope(scope, model.providerId)) {
        return common::Result<void>::failure(*exhausted);
    }
    const auto updated = models_.update(std::move(model));
    if (!updated.success()) {
        return common::Result<void>::failure(*updated.error());
    }
    return common::Result<void>::ok();
}

common::Result<void> ProviderCatalogService::setModelAgentToolAdmission(const ModelId& id, bool granted)
{
    if (!granted) {
        // Clearing needs no provider: a cloud, stale or malformed value is cleared the same way. Only the owner id is read (narrowly,
        // never the whole row, which a damaged admission would make unreadable) to learn the model gate that covers the write; an
        // unknown model opens nothing.
        const auto owner = models_.findOwnerProviderId(id);
        if (!owner.success()) {
            return common::Result<void>::failure(*owner.error());
        }
        if (!owner.value().has_value()) {
            return common::Result<void>::failure(error("model.not_found", "Model not found"));
        }
        std::optional<MutationScope> revokeScope;
        if (const auto exhausted = openModelMutationScope(revokeScope, *owner.value())) {
            return common::Result<void>::failure(*exhausted);
        }
        return models_.revokeAgentToolAdmission(id);
    }

    const auto foundModel = models_.findById(id);
    if (!foundModel.success()) {
        return common::Result<void>::failure(*foundModel.error());
    }
    if (!foundModel.value().has_value()) {
        return common::Result<void>::failure(error("model.not_found", "Model not found"));
    }
    const Model& model = *foundModel.value();

    const auto foundProvider = providers_.findById(model.providerId);
    if (!foundProvider.success()) {
        return common::Result<void>::failure(*foundProvider.error());
    }
    if (!foundProvider.value().has_value()) {
        return common::Result<void>::failure(error("provider.not_found", "Provider not found"));
    }
    const Provider& provider = *foundProvider.value();

    const auto token = buildAgentToolAdmissionToken(provider, model);
    if (!token.success()) {
        return common::Result<void>::failure(*token.error());
    }

    // The preconditions are the RAW stored values that were read above (not the canonical address): if any of them changed since,
    // the repository answers "agent_admission.conflict" and writes nothing. No retry and no fresh token is substituted here.
    AgentToolAdmissionGrant grant;
    grant.modelId = model.id;
    grant.providerId = provider.id;
    grant.expectedApiModelId = model.apiModelId;
    grant.expectedProviderKind = provider.kind;
    grant.expectedProviderBaseUrl = provider.baseUrl;
    grant.token = token.value();

    std::optional<MutationScope> scope;
    if (const auto exhausted = openModelMutationScope(scope, model.providerId)) {
        return common::Result<void>::failure(*exhausted);
    }
    return models_.grantAgentToolAdmission(grant);
}

common::Result<void> ProviderCatalogService::setModelPriceDeclaration(const ModelId& id, ModelPriceDeclaration declaration)
{
    // The enum is closed: an unknown value is refused here, before any read or write (the port refuses it again for a direct caller).
    if (!isKnownModelPriceDeclaration(declaration)) {
        return common::Result<void>::failure(error(kModelPriceDeclarationInvalidCode, modelPriceDeclarationInvalidMessage()));
    }
    // The owner is the key of the model gate and an unknown model is refused here. ExplicitFree needs the whole model (the rates are
    // checked); Unspecified is the recovery command that must also repair a row whose declaration column is damaged, so it learns the
    // owner through the narrow read and never interprets the rest of the row.
    ProviderId ownerProviderId;
    if (declaration == ModelPriceDeclaration::ExplicitFree) {
        const auto found = models_.findById(id);
        if (!found.success()) {
            return common::Result<void>::failure(*found.error());
        }
        if (!found.value().has_value()) {
            return common::Result<void>::failure(error("model.not_found", "Model not found"));
        }
        // An early, readable refusal. It is NOT the guarantee: the port checks the rates again in the very write.
        Model candidate = *found.value();
        candidate.priceDeclaration = declaration;
        if (checkModelPriceDeclaration(candidate) != ModelPriceDeclarationProblem::None) {
            return common::Result<void>::failure(error(kModelPriceConflictCode,
                modelPriceDeclarationProblemMessage(ModelPriceDeclarationProblem::FreeWithNonZeroRate)));
        }
        ownerProviderId = found.value()->providerId;
    } else {
        const auto owner = models_.findOwnerProviderId(id);
        if (!owner.success()) {
            return common::Result<void>::failure(*owner.error());
        }
        if (!owner.value().has_value()) {
            return common::Result<void>::failure(error("model.not_found", "Model not found"));
        }
        ownerProviderId = *owner.value();
    }
    std::optional<MutationScope> scope;
    if (const auto exhausted = openModelMutationScope(scope, ownerProviderId)) {
        return common::Result<void>::failure(*exhausted);
    }
    return models_.setPriceDeclaration(id, declaration);
}

common::Result<void> ProviderCatalogService::deleteModel(const ModelId& id)
{
    const auto found = models_.findById(id);
    if (!found.success()) {
        return common::Result<void>::failure(*found.error());
    }
    if (!found.value().has_value()) {
        return common::Result<void>::failure(error("model.not_found", "Model not found"));
    }
    if (found.value()->isDefault) {
        return common::Result<void>::failure(error(
            "model.default_cannot_be_deleted",
            "Select a different default model before deleting the current default"));
    }
    std::optional<MutationScope> scope;
    if (const auto exhausted = openModelMutationScope(scope, found.value()->providerId)) {
        return common::Result<void>::failure(*exhausted);
    }
    return models_.remove(id);
}

common::Result<void> ProviderCatalogService::setDefaultModel(
    const ProviderId& providerId,
    const ModelId& modelId)
{
    const auto found = models_.findById(modelId);
    if (!found.success()) {
        return common::Result<void>::failure(*found.error());
    }
    if (!found.value().has_value()) {
        return common::Result<void>::failure(error("model.not_found", "Model not found"));
    }
    if (found.value()->providerId != providerId) {
        return common::Result<void>::failure(error(
            "model.provider_mismatch", "Model does not belong to the given provider"));
    }
    if (!found.value()->enabled) {
        return common::Result<void>::failure(error(
            "model.disabled_cannot_be_default", "A disabled model cannot become the provider default"));
    }

    // The owner is the verified one (found->providerId == providerId above).
    std::optional<MutationScope> scope;
    if (const auto exhausted = openModelMutationScope(scope, providerId)) {
        return common::Result<void>::failure(*exhausted);
    }
    return models_.setDefaultModel(providerId, modelId);
}

} // namespace ai::application
