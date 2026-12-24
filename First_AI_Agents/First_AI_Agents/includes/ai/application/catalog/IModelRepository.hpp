#pragma once

#include "ai/application/catalog/ProviderCatalogTypes.hpp"
#include "ai/common/Result.hpp"

#include <optional>
#include <string>
#include <vector>

namespace ai::application {

/**
 * The conditions under which one model's agent-tool admission may be written. They are the identity the token was computed for,
 * read from the STORED rows by the caller: a write is accepted only if the repository still holds exactly this identity at the
 * moment of the write (compare-and-set), so an edit made in between can never be overwritten by a stale permission.
 */
struct AgentToolAdmissionGrant {
    ModelId modelId;
    ProviderId providerId;
    std::string expectedApiModelId;
    std::string expectedProviderKind;
    std::string expectedProviderBaseUrl;   // the raw stored bytes, not the canonical text
    std::string token;                     // a well-formed v1 token (AgentToolAdmission.hpp)
};

/** Persistence port for model metadata under a Provider. */
class IModelRepository {
public:
    virtual ~IModelRepository() = default;

    // insert never stores Model::agentToolAdmission (a new model is always not allowed) and returns the model with it cleared;
    // update never writes that column and returns the model with the value that is actually stored (not the input's).
    virtual common::Result<Model> insert(Model model) = 0;
    virtual common::Result<Model> update(Model model) = 0;
    [[nodiscard]] virtual common::Result<std::optional<Model>> findById(const ModelId& id) const = 0;
    // Deterministic order (createdAt, then id). providerId filters to one
    // provider's models when set; std::nullopt lists every model.
    [[nodiscard]] virtual common::Result<std::vector<Model>> listAll(
        const std::optional<ProviderId>& providerId = std::nullopt) const = 0;

    // R1-B/C 3b: the owner (providerId) of one model, read WITHOUT interpreting the rest of the row, so a row whose other columns are
    // damaged (an unreadable admission, an unknown price spelling) still names its owner. This is how the two recovery commands - revoke
    // of an admission and Unspecified of a price declaration - learn which model gate to open before they repair the row. nullopt = no
    // such model. Not pure virtual: the default reads the full model (a repository without a narrower read, a test double, keeps the
    // behaviour of findById, including its failures). A storage implementation overrides it with a read of the owner column only.
    [[nodiscard]] virtual common::Result<std::optional<ProviderId>> findOwnerProviderId(const ModelId& id) const
    {
        const auto found = findById(id);
        if (!found.success()) return common::Result<std::optional<ProviderId>>::failure(*found.error());
        if (!found.value().has_value()) return common::Result<std::optional<ProviderId>>::ok(std::nullopt);
        return common::Result<std::optional<ProviderId>>::ok(found.value()->providerId);
    }

    // Atomically unsets any previous default model for providerId (if one
    // exists) and sets modelId as the new default, or leaves both untouched
    // on failure (e.g. modelId does not belong to providerId). Implementations
    // must never leave two models under the same provider marked default,
    // and must never leave zero committed changes plus a partially-applied
    // unset.
    virtual common::Result<void> setDefaultModel(
        const ProviderId& providerId,
        const ModelId& modelId) = 0;

    // Fails with "model.in_use" (not a generic write failure) when the model
    // is still referenced by any run/comparison/chat execution history,
    // execution profile assignment, run stage assignment, or run draft
    // roster entry - every such table's model_id column is
    // ON DELETE RESTRICT by design, so this can never silently orphan a
    // historical record.
    virtual common::Result<void> remove(const ModelId& id) = 0;

    // The ONLY writers of Model::agentToolAdmission. Neither is pure virtual: an implementation that does not know them (a test
    // double) answers "agent_admission.unsupported" and never pretends to have stored anything.
    //
    // grant writes grant.token into exactly that column of exactly that model, and nothing else (no timestamp, price, identity
    // or default), in ONE atomic step, only while the model is still grant.providerId's with apiModelId ==
    // grant.expectedApiModelId and the provider still has kind == grant.expectedProviderKind and baseUrl ==
    // grant.expectedProviderBaseUrl. Failures: "model.not_found" (no such model), "agent_admission.conflict" (the model exists but
    // the conditions no longer hold; nothing was written), "agent_admission.unrecognized" (the token is not a well-formed v1 token),
    // "agent_admission.identity_invalid" (an empty id/kind/apiModelId in the grant). Granting the token that is already stored
    // succeeds.
    virtual common::Result<void> grantAgentToolAdmission(const AgentToolAdmissionGrant& grant)
    {
        static_cast<void>(grant);
        return common::Result<void>::failure({"agent_admission.unsupported",
            "This model repository cannot store agent-tool admission."});
    }

    // Clears the permission of the model unconditionally (whatever value it holds, even a malformed one) and changes nothing else.
    // "model.not_found" if there is no such model; clearing an already empty value succeeds.
    virtual common::Result<void> revokeAgentToolAdmission(const ModelId& id)
    {
        static_cast<void>(id);
        return common::Result<void>::failure({"agent_admission.unsupported",
            "This model repository cannot store agent-tool admission."});
    }

    // L2-1: the ONLY writer of Model::priceDeclaration (insert never stores a given value, update never writes it). Neither is it
    // pure virtual: a repository that does not know it (a test double) answers "price_declaration.unsupported" and never pretends.
    //   ExplicitFree  is written in ONE atomic step and ONLY while all ten rates of the stored model are still zero at that moment
    //                 (not only in an earlier read): otherwise "model.price_conflicts_with_free_declaration" and nothing is written.
    //   Unspecified   is written unconditionally and changes no rate.
    // Nothing else of the model changes (no timestamp, rate, identity, default or admission). "model.not_found" for an unknown id.
    // Setting the value that is already stored succeeds.
    virtual common::Result<void> setPriceDeclaration(const ModelId& id, ModelPriceDeclaration declaration)
    {
        static_cast<void>(id);
        static_cast<void>(declaration);
        return common::Result<void>::failure({"price_declaration.unsupported",
            "This model repository cannot store a price declaration."});
    }
};

} // namespace ai::application
