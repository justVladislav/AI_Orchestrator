#pragma once

#include "ai/application/catalog/IExecutionProfileRepository.hpp"
#include "ai/application/catalog/IModelRepository.hpp"
#include "ai/application/catalog/IProviderRepository.hpp"
#include "ai/common/Result.hpp"
#include "ai/infrastructure/sqlite/SqliteDatabase.hpp"

#include <memory>
#include <optional>
#include <vector>

namespace ai::infrastructure {

/** SQLite implementation of the provider catalog's provider persistence port. */
class SqliteProviderRepository final : public application::IProviderRepository {
public:
    explicit SqliteProviderRepository(std::shared_ptr<SqliteDatabase> database);

    common::Result<application::Provider> insert(application::Provider provider) override;
    common::Result<application::Provider> update(application::Provider provider) override;
    [[nodiscard]] common::Result<std::optional<application::Provider>> findById(
        const application::ProviderId& id) const override;
    [[nodiscard]] common::Result<std::vector<application::Provider>> listAll() const override;

private:
    std::shared_ptr<SqliteDatabase> database_;
};

/** SQLite implementation of the provider catalog's model persistence port. */
class SqliteModelRepository final : public application::IModelRepository {
public:
    explicit SqliteModelRepository(std::shared_ptr<SqliteDatabase> database);

    common::Result<application::Model> insert(application::Model model) override;
    common::Result<application::Model> update(application::Model model) override;
    [[nodiscard]] common::Result<std::optional<application::Model>> findById(
        const application::ModelId& id) const override;
    [[nodiscard]] common::Result<std::vector<application::Model>> listAll(
        const std::optional<application::ProviderId>& providerId = std::nullopt) const override;
    // R1-B/C 3b: SELECT provider_id FROM models WHERE id=? and nothing else, so a row with a damaged admission or price column still
    // names its owner (findById would answer persistence.invalid_data for it).
    [[nodiscard]] common::Result<std::optional<application::ProviderId>> findOwnerProviderId(
        const application::ModelId& id) const override;
    common::Result<void> setDefaultModel(
        const application::ProviderId& providerId,
        const application::ModelId& modelId) override;
    common::Result<void> remove(const application::ModelId& id) override;
    // L4-h A1: the only writers of models.agent_tool_admission. grant is ONE conditional UPDATE (id, provider_id, api_model_id and
    // EXISTS(provider id, kind, raw base_url)); a result of zero rows is told apart as "model.not_found" or "agent_admission.conflict".
    common::Result<void> grantAgentToolAdmission(const application::AgentToolAdmissionGrant& grant) override;
    common::Result<void> revokeAgentToolAdmission(const application::ModelId& id) override;
    // L2-1: the only writer of models.price_declaration. ExplicitFree is ONE conditional UPDATE (id AND the ten rates are still zero), so
    // a rate written between an earlier read and this write can never be declared free; the column CHECK is the backstop.
    common::Result<void> setPriceDeclaration(
        const application::ModelId& id, application::ModelPriceDeclaration declaration) override;

private:
    std::shared_ptr<SqliteDatabase> database_;
};

/** SQLite implementation of execution profiles and their assignment lists. */
class SqliteExecutionProfileRepository final : public application::IExecutionProfileRepository {
public:
    explicit SqliteExecutionProfileRepository(std::shared_ptr<SqliteDatabase> database);

    common::Result<application::ExecutionProfile> insert(application::ExecutionProfile profile) override;
    common::Result<application::ExecutionProfile> update(application::ExecutionProfile profile) override;
    [[nodiscard]] common::Result<std::optional<application::ExecutionProfile>> findById(
        const application::ExecutionProfileId& id) const override;
    [[nodiscard]] common::Result<std::vector<application::ExecutionProfile>> listAll() const override;
    common::Result<void> setDefaultProfile(const application::ExecutionProfileId& profileId) override;

private:
    std::shared_ptr<SqliteDatabase> database_;
};

} // namespace ai::infrastructure
