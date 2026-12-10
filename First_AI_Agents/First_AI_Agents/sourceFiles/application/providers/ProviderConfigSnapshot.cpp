#include "ai/application/providers/ProviderConfigSnapshot.hpp"

namespace ai::application {

namespace {

common::Error error(const char* code, const char* message)
{
    return common::Error {code, message};
}

} // namespace

common::Result<ProviderConfigSnapshot> captureProviderConfig(const ProviderCatalogService& catalog, const ProviderId& id)
{
    using Result = common::Result<ProviderConfigSnapshot>;

    const GateState before = catalog.configGate().read(id);
    if (before.mutating != 0) {
        return Result::failure(error("provider.config_busy", "The provider configuration is being changed; try again"));
    }

    const auto found = catalog.findProvider(id);
    if (!found.success()) {
        return Result::failure(*found.error());
    }
    if (!found.value().has_value()) {
        return Result::failure(error("provider.not_found", "Provider not found"));
    }

    const GateState after = catalog.configGate().read(id);
    if (!(after == before)) {
        return Result::failure(error("provider.config_changed", "The provider configuration changed while it was read"));
    }

    const Provider& provider = *found.value();
    ProviderConfigSnapshot snapshot;
    snapshot.providerId = provider.id;
    snapshot.kind = provider.kind;
    snapshot.baseUrlBytes = provider.baseUrl;
    snapshot.credentialReference = provider.credentialReference;
    snapshot.epoch = before.epoch;
    return Result::ok(std::move(snapshot));
}

} // namespace ai::application
