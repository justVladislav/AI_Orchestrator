#include "ai/application/providers/ModelMembership.hpp"

#include <unordered_map>

namespace ai::application {

const char* modelMembershipToken(ModelMembership membership) noexcept
{
    switch (membership) {
    case ModelMembership::InCatalog: return "in_catalog";
    case ModelMembership::NotInCatalog: return "not_in_catalog";
    case ModelMembership::Unknown: return "unknown";
    }
    return "unknown";
}

ModelMembershipResult computeModelMembership(
    const ProviderId& providerId, const std::vector<std::string>& rawModelIds, const CatalogReadOutcome& catalog)
{
    ModelMembershipResult result;
    result.rows.assign(rawModelIds.size(), ModelMembershipRow {});   // every row starts Unknown / not enabled

    if (catalog.status != CatalogReadStatus::Ok) {
        result.catalogRead = false;
        result.catalogErrorCode =
            catalog.status == CatalogReadStatus::Exception ? kCatalogReadExceptionCode : kCatalogReadFailedCode;
        return result;
    }

    // apiModelId -> enabled, for this provider only (the filter is explicit, whatever the read already narrowed).
    std::unordered_map<std::string, bool> byApiId;
    byApiId.reserve(catalog.models.size());
    for (const Model& model : catalog.models) {
        if (model.providerId != providerId) continue;
        byApiId.emplace(model.apiModelId, model.enabled);   // the first one wins; ids are unique per provider in the catalog
    }

    result.catalogRead = true;
    for (std::size_t i = 0; i < rawModelIds.size(); ++i) {
        const auto found = byApiId.find(rawModelIds[i]);
        if (found == byApiId.end()) {
            result.rows[i].membership = ModelMembership::NotInCatalog;
            result.rows[i].catalogEnabled = false;
        } else {
            result.rows[i].membership = ModelMembership::InCatalog;
            result.rows[i].catalogEnabled = found->second;
        }
    }
    return result;
}

} // namespace ai::application
