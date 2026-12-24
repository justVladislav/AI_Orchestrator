#include "../SqliteConnection.hpp"
#include "../SqlitePrimitives.hpp"

#include "ai/application/catalog/AgentToolAdmission.hpp"
#include "ai/application/catalog/ProviderCatalogTypes.hpp"

#include <sqlite3.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ai::infrastructure {
namespace {

using application::LongContextPricingProblem;
using application::Model;
using sqlite_detail::Statement;
using sqlite_detail::error;
using sqlite_detail::databaseError;
using sqlite_detail::execute;
using sqlite_detail::prepare;
using sqlite_detail::bindText;
using sqlite_detail::bindInt64;
using sqlite_detail::bindUnsigned;
using sqlite_detail::toMilliseconds;
using sqlite_detail::fromMilliseconds;
using sqlite_detail::columnText;

constexpr const char* modelColumns =
    "id, provider_id, api_model_id, display_name, context_window_tokens, max_output_tokens, "
    "input_price_micros_per_million_tokens, output_price_micros_per_million_tokens, enabled, "
    "is_default, created_at_ms, updated_at_ms, cache_write_price_micros_per_million_tokens, "
    "cache_read_price_micros_per_million_tokens, long_context_threshold_input_tokens, "
    "long_context_input_price_micros_per_million_tokens, "
    "long_context_output_price_micros_per_million_tokens, "
    "long_context_cache_write_price_micros_per_million_tokens, "
    "long_context_cache_read_price_micros_per_million_tokens, "
    "cache_write_one_hour_price_micros_per_million_tokens, "
    "long_context_cache_write_one_hour_price_micros_per_million_tokens, agent_tool_admission, price_declaration";

constexpr int kAdmissionColumn = 21;
constexpr int kPriceDeclarationColumn = 22;

// L2-1: the price declaration is read strictly: a TEXT value that is one of the two closed spellings, byte for byte. A value of another
// type, another spelling, a cut or padded one (compared by BYTES, never through the NUL-terminated columnText) fails the read instead of
// being treated as "unspecified" - and "explicit_free" is never inferred from anything.
common::Result<application::ModelPriceDeclaration> readPriceDeclarationColumn(sqlite3_stmt* statement, int column)
{
    if (sqlite3_column_type(statement, column) != SQLITE_TEXT) {
        return common::Result<application::ModelPriceDeclaration>::failure(error(
            "persistence.invalid_data", "Model row has a non-text price declaration"));
    }
    const unsigned char* text = sqlite3_column_text(statement, column);
    const int bytes = sqlite3_column_bytes(statement, column);
    if (bytes < 0 || (bytes > 0 && text == nullptr)) {
        return common::Result<application::ModelPriceDeclaration>::failure(error(
            "persistence.read_failed", "Could not read the price declaration of a model"));
    }
    const std::string_view token(reinterpret_cast<const char*>(text), static_cast<std::size_t>(bytes));
    const auto parsed = application::parseModelPriceDeclarationToken(token);
    if (!parsed.has_value()) {
        return common::Result<application::ModelPriceDeclaration>::failure(error(
            "persistence.invalid_data", "Model row has an unknown price declaration"));
    }
    return common::Result<application::ModelPriceDeclaration>::ok(*parsed);
}

// The agent-tool admission is the ONE protected string of a model, so it is read byte-preserving: sqlite3_column_text followed by
// sqlite3_column_bytes (that order), never through the NUL-terminated columnText(), which would cut a stored value at an embedded NUL
// and could turn a malformed value into a different, valid-looking prefix. A column that is not TEXT (NOT NULL and the storage CHECK
// make that impossible in a schema this code created) fails the read instead of being treated as "empty".
common::Result<std::string> readAdmissionColumn(sqlite3_stmt* statement, int column)
{
    if (sqlite3_column_type(statement, column) != SQLITE_TEXT) {
        return common::Result<std::string>::failure(error(
            "persistence.invalid_data", "Model row has a non-text agent admission value"));
    }
    const unsigned char* text = sqlite3_column_text(statement, column);
    const int bytes = sqlite3_column_bytes(statement, column);
    if (bytes < 0 || (bytes > 0 && text == nullptr)) {
        return common::Result<std::string>::failure(error(
            "persistence.read_failed", "Could not read the agent admission value of a model"));
    }
    return common::Result<std::string>::ok(
        bytes == 0 ? std::string {} : std::string(reinterpret_cast<const char*>(text), static_cast<std::size_t>(bytes)));
}

common::Result<Model> readModel(sqlite3_stmt* statement)
{
    const std::int64_t contextWindow = sqlite3_column_int64(statement, 4);
    const std::int64_t maxOutput = sqlite3_column_int64(statement, 5);
    const std::int64_t inputPrice = sqlite3_column_int64(statement, 6);
    const std::int64_t outputPrice = sqlite3_column_int64(statement, 7);
    const std::int64_t cacheWritePrice = sqlite3_column_int64(statement, 12);
    const std::int64_t cacheReadPrice = sqlite3_column_int64(statement, 13);
    const std::int64_t longThreshold = sqlite3_column_int64(statement, 14);
    const std::int64_t longInputPrice = sqlite3_column_int64(statement, 15);
    const std::int64_t longOutputPrice = sqlite3_column_int64(statement, 16);
    const std::int64_t longCacheWritePrice = sqlite3_column_int64(statement, 17);
    const std::int64_t longCacheReadPrice = sqlite3_column_int64(statement, 18);
    const std::int64_t cacheWriteOneHourPrice = sqlite3_column_int64(statement, 19);
    const std::int64_t longCacheWriteOneHourPrice = sqlite3_column_int64(statement, 20);
    if (contextWindow < 0 || maxOutput < 0 || inputPrice < 0 || outputPrice < 0
        || cacheWritePrice < 0 || cacheReadPrice < 0
        || longThreshold < 0 || longInputPrice < 0 || longOutputPrice < 0
        || longCacheWritePrice < 0 || longCacheReadPrice < 0
        || cacheWriteOneHourPrice < 0 || longCacheWriteOneHourPrice < 0) {
        return common::Result<Model>::failure(
            error("persistence.invalid_data", "Model row contains a negative unsigned value"));
    }

    Model model;
    model.id = columnText(statement, 0);
    model.providerId = columnText(statement, 1);
    model.apiModelId = columnText(statement, 2);
    model.displayName = columnText(statement, 3);
    model.contextWindowTokens = static_cast<std::uint64_t>(contextWindow);
    model.maxOutputTokens = static_cast<std::uint64_t>(maxOutput);
    model.inputPriceMicrosPerMillionTokens = static_cast<std::uint64_t>(inputPrice);
    model.outputPriceMicrosPerMillionTokens = static_cast<std::uint64_t>(outputPrice);
    model.enabled = sqlite3_column_int(statement, 8) != 0;
    model.isDefault = sqlite3_column_int(statement, 9) != 0;
    model.createdAt = fromMilliseconds(sqlite3_column_int64(statement, 10));
    model.updatedAt = fromMilliseconds(sqlite3_column_int64(statement, 11));
    model.cacheWritePriceMicrosPerMillionTokens = static_cast<std::uint64_t>(cacheWritePrice);
    model.cacheReadPriceMicrosPerMillionTokens = static_cast<std::uint64_t>(cacheReadPrice);
    model.longContextPricing.thresholdInputTokens = static_cast<std::uint64_t>(longThreshold);
    model.longContextPricing.inputPriceMicrosPerMillionTokens =
        static_cast<std::uint64_t>(longInputPrice);
    model.longContextPricing.outputPriceMicrosPerMillionTokens =
        static_cast<std::uint64_t>(longOutputPrice);
    model.longContextPricing.cacheWritePriceMicrosPerMillionTokens =
        static_cast<std::uint64_t>(longCacheWritePrice);
    model.longContextPricing.cacheReadPriceMicrosPerMillionTokens =
        static_cast<std::uint64_t>(longCacheReadPrice);
    model.cacheWriteOneHourPriceMicrosPerMillionTokens =
        static_cast<std::uint64_t>(cacheWriteOneHourPrice);
    model.longContextPricing.cacheWriteOneHourPriceMicrosPerMillionTokens =
        static_cast<std::uint64_t>(longCacheWriteOneHourPrice);
    auto admission = readAdmissionColumn(statement, kAdmissionColumn);
    if (!admission.success()) return common::Result<Model>::failure(*admission.error());
    model.agentToolAdmission = std::move(admission.value());
    auto declaration = readPriceDeclarationColumn(statement, kPriceDeclarationColumn);
    if (!declaration.success()) return common::Result<Model>::failure(*declaration.error());
    model.priceDeclaration = declaration.value();
    if (application::checkModelPriceDeclaration(model) != application::ModelPriceDeclarationProblem::None) {
        // Declared free yet holding a rate: the declaration cannot be trusted, so the row is never handed to a cost step.
        return common::Result<Model>::failure(error(
            "persistence.invalid_data", "Model row is declared free but has a non-zero rate"));
    }
    // A row that is self-consistent SQL but logically forbidden (long prices without a threshold -
    // which would read as FLAT pricing and understate a cost - or a threshold the window cannot
    // reach) is never trusted: the read fails closed instead of handing the cost step a wrong tier.
    const auto problem =
        checkLongContextPricing(model.contextWindowTokens, model.longContextPricing);
    if (problem != LongContextPricingProblem::None) {
        return common::Result<Model>::failure(error(
            "persistence.invalid_data",
            std::string("Model row has an invalid long-context price tier: ")
                + longContextPricingProblemMessage(problem)));
    }
    return common::Result<Model>::ok(std::move(model));
}

common::Result<void> bindModel(sqlite3* handle, sqlite3_stmt* statement, const Model& model)
{
    const common::Result<void> bindings[] = {
        bindText(handle, statement, 1, model.id),
        bindText(handle, statement, 2, model.providerId),
        bindText(handle, statement, 3, model.apiModelId),
        bindText(handle, statement, 4, model.displayName),
        bindUnsigned(handle, statement, 5, model.contextWindowTokens),
        bindUnsigned(handle, statement, 6, model.maxOutputTokens),
        bindUnsigned(handle, statement, 7, model.inputPriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement, 8, model.outputPriceMicrosPerMillionTokens),
        bindInt64(handle, statement, 9, model.enabled ? 1 : 0),
        bindInt64(handle, statement, 10, model.isDefault ? 1 : 0),
        bindInt64(handle, statement, 11, toMilliseconds(model.createdAt)),
        bindInt64(handle, statement, 12, toMilliseconds(model.updatedAt)),
        bindUnsigned(handle, statement, 13, model.cacheWritePriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement, 14, model.cacheReadPriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement, 15, model.longContextPricing.thresholdInputTokens),
        bindUnsigned(handle, statement, 16,
            model.longContextPricing.inputPriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement, 17,
            model.longContextPricing.outputPriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement, 18,
            model.longContextPricing.cacheWritePriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement, 19,
            model.longContextPricing.cacheReadPriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement, 20,
            model.cacheWriteOneHourPriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement, 21,
            model.longContextPricing.cacheWriteOneHourPriceMicrosPerMillionTokens)};
    for (const auto& binding : bindings) {
        if (!binding.success()) return common::Result<void>::failure(*binding.error());
    }
    return common::Result<void>::ok();
}

// The two protected values a model row keeps outside the ordinary UPDATE - the agent admission and (L2-1) the price declaration.
struct StoredProtectedValues {
    std::string admission;
    application::ModelPriceDeclaration priceDeclaration {application::ModelPriceDeclaration::Unspecified};
};

// The stored protected values of one model, read on the SAME connection and under the mutex the caller already holds (the public
// findById() would deadlock on that non-recursive mutex). nullopt = no such model.
common::Result<std::optional<StoredProtectedValues>> readStoredProtectedValues(sqlite3* handle, const std::string& modelId)
{
    using Out = common::Result<std::optional<StoredProtectedValues>>;
    Statement statement;
    const auto prepared = prepare(handle, "SELECT agent_tool_admission, price_declaration FROM models WHERE id=?;", statement);
    if (!prepared.success()) return Out::failure(*prepared.error());
    const auto bound = bindText(handle, statement.get(), 1, modelId);
    if (!bound.success()) return Out::failure(*bound.error());
    const int step = sqlite3_step(statement.get());
    if (step == SQLITE_DONE) return Out::ok(std::nullopt);
    if (step != SQLITE_ROW) {
        return Out::failure(databaseError(handle, "persistence.read_failed", "Could not read the protected values of a model"));
    }
    auto admission = readAdmissionColumn(statement.get(), 0);
    if (!admission.success()) return Out::failure(*admission.error());
    auto declaration = readPriceDeclarationColumn(statement.get(), 1);
    if (!declaration.success()) return Out::failure(*declaration.error());
    StoredProtectedValues stored;
    stored.admission = std::move(admission.value());
    stored.priceDeclaration = declaration.value();
    return Out::ok(std::move(stored));
}

bool modelExists(sqlite3* handle, const std::string& modelId, common::Error& failure)
{
    Statement statement;
    const auto prepared = prepare(handle, "SELECT 1 FROM models WHERE id=?;", statement);
    if (!prepared.success()) { failure = *prepared.error(); return false; }
    const auto bound = bindText(handle, statement.get(), 1, modelId);
    if (!bound.success()) { failure = *bound.error(); return false; }
    const int step = sqlite3_step(statement.get());
    if (step == SQLITE_ROW) return true;
    if (step != SQLITE_DONE) {
        failure = databaseError(handle, "persistence.read_failed", "Could not read model");
        return false;
    }
    failure = error("model.not_found", "Model not found");
    return false;
}

} // namespace

SqliteModelRepository::SqliteModelRepository(std::shared_ptr<SqliteDatabase> database)
    : database_(std::move(database))
{
}

common::Result<Model> SqliteModelRepository::insert(Model model)
{
    std::lock_guard lock(database_->impl_->mutex);
    sqlite3* handle = database_->impl_->handle;
    Statement statement;
    const auto prepared = prepare(handle,
        "INSERT INTO models (id,provider_id,api_model_id,display_name,context_window_tokens,"
        "max_output_tokens,input_price_micros_per_million_tokens,output_price_micros_per_million_tokens,"
        "enabled,is_default,created_at_ms,updated_at_ms,cache_write_price_micros_per_million_tokens,"
        "cache_read_price_micros_per_million_tokens,long_context_threshold_input_tokens,"
        "long_context_input_price_micros_per_million_tokens,"
        "long_context_output_price_micros_per_million_tokens,"
        "long_context_cache_write_price_micros_per_million_tokens,"
        "long_context_cache_read_price_micros_per_million_tokens,"
        "cache_write_one_hour_price_micros_per_million_tokens,"
        "long_context_cache_write_one_hour_price_micros_per_million_tokens) "
        "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?);",
        statement);
    if (!prepared.success()) return common::Result<Model>::failure(*prepared.error());
    const auto bound = bindModel(handle, statement.get(), model);
    if (!bound.success()) return common::Result<Model>::failure(*bound.error());
    if (sqlite3_step(statement.get()) != SQLITE_DONE) {
        const int code = sqlite3_extended_errcode(handle);
        if (code == SQLITE_CONSTRAINT_PRIMARYKEY) {
            return common::Result<Model>::failure(error("model.duplicate_id", "Model id already exists"));
        }
        if (code == SQLITE_CONSTRAINT_UNIQUE) {
            return common::Result<Model>::failure(error(
                "model.duplicate_api_model_id",
                "A model with this apiModelId already exists for this provider"));
        }
        return common::Result<Model>::failure(
            databaseError(handle, "persistence.write_failed", "Could not insert model"));
    }
    // The INSERT above does not name the admission column, so the new row holds the default '' whatever the input carried; the
    // returned Model says what is stored.
    model.agentToolAdmission.clear();
    // L2-1: the same for the price declaration - the INSERT does not name the column, so the new row holds the default 'unspecified'.
    model.priceDeclaration = application::ModelPriceDeclaration::Unspecified;
    return common::Result<Model>::ok(std::move(model));
}

common::Result<Model> SqliteModelRepository::update(Model model)
{
    std::lock_guard lock(database_->impl_->mutex);
    sqlite3* handle = database_->impl_->handle;
    Statement statement;
    // is_default is deliberately not part of this UPDATE: only
    // setDefaultModel() below may change it.
    const auto prepared = prepare(handle,
        "UPDATE models SET provider_id=?,api_model_id=?,display_name=?,context_window_tokens=?,"
        "max_output_tokens=?,input_price_micros_per_million_tokens=?,"
        "output_price_micros_per_million_tokens=?,enabled=?,created_at_ms=?,updated_at_ms=?,"
        "cache_write_price_micros_per_million_tokens=?,cache_read_price_micros_per_million_tokens=?,"
        "long_context_threshold_input_tokens=?,"
        "long_context_input_price_micros_per_million_tokens=?,"
        "long_context_output_price_micros_per_million_tokens=?,"
        "long_context_cache_write_price_micros_per_million_tokens=?,"
        "long_context_cache_read_price_micros_per_million_tokens=?,"
        "cache_write_one_hour_price_micros_per_million_tokens=?,"
        "long_context_cache_write_one_hour_price_micros_per_million_tokens=? "
        "WHERE id=?;",
        statement);
    if (!prepared.success()) return common::Result<Model>::failure(*prepared.error());
    const common::Result<void> bindings[] = {
        bindText(handle, statement.get(), 1, model.providerId),
        bindText(handle, statement.get(), 2, model.apiModelId),
        bindText(handle, statement.get(), 3, model.displayName),
        bindUnsigned(handle, statement.get(), 4, model.contextWindowTokens),
        bindUnsigned(handle, statement.get(), 5, model.maxOutputTokens),
        bindUnsigned(handle, statement.get(), 6, model.inputPriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement.get(), 7, model.outputPriceMicrosPerMillionTokens),
        bindInt64(handle, statement.get(), 8, model.enabled ? 1 : 0),
        bindInt64(handle, statement.get(), 9, toMilliseconds(model.createdAt)),
        bindInt64(handle, statement.get(), 10, toMilliseconds(model.updatedAt)),
        bindUnsigned(handle, statement.get(), 11, model.cacheWritePriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement.get(), 12, model.cacheReadPriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement.get(), 13, model.longContextPricing.thresholdInputTokens),
        bindUnsigned(handle, statement.get(), 14,
            model.longContextPricing.inputPriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement.get(), 15,
            model.longContextPricing.outputPriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement.get(), 16,
            model.longContextPricing.cacheWritePriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement.get(), 17,
            model.longContextPricing.cacheReadPriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement.get(), 18,
            model.cacheWriteOneHourPriceMicrosPerMillionTokens),
        bindUnsigned(handle, statement.get(), 19,
            model.longContextPricing.cacheWriteOneHourPriceMicrosPerMillionTokens),
        bindText(handle, statement.get(), 20, model.id)};
    for (const auto& binding : bindings) {
        if (!binding.success()) return common::Result<Model>::failure(*binding.error());
    }
    if (sqlite3_step(statement.get()) != SQLITE_DONE) {
        const int extended = sqlite3_extended_errcode(handle);
        if (extended == SQLITE_CONSTRAINT_UNIQUE) {
            return common::Result<Model>::failure(error(
                "model.duplicate_api_model_id",
                "A model with this apiModelId already exists for this provider"));
        }
        if (extended == SQLITE_CONSTRAINT_CHECK) {
            // L2-1: the only CHECK this UPDATE can trip that is not a plain storage bug is the free-declaration guard (a rate written into a
            // row that is declared free). Told apart from the others by the STORED declaration and the rates of the rejected copy.
            Model probe = model;
            const auto stored = readStoredProtectedValues(handle, model.id);
            if (stored.success() && stored.value().has_value()) probe.priceDeclaration = stored.value()->priceDeclaration;
            if (application::checkModelPriceDeclaration(probe) != application::ModelPriceDeclarationProblem::None) {
                return common::Result<Model>::failure(error(application::kModelPriceConflictCode,
                    application::modelPriceDeclarationProblemMessage(application::ModelPriceDeclarationProblem::FreeWithNonZeroRate)));
            }
        }
        return common::Result<Model>::failure(
            databaseError(handle, "persistence.write_failed", "Could not update model"));
    }
    if (sqlite3_changes(handle) == 0) {
        return common::Result<Model>::failure(error("model.not_found", "Model not found"));
    }
    // is_default was intentionally not touched by the UPDATE above. The
    // Application service updates a model loaded from this repository, so the
    // incoming DTO already carries the current isDefault value. Do not call
    // findById() here while holding database_->impl_->mutex: the repository
    // mutex is non-recursive and doing so would deadlock Qt adapter pricing
    // updates.
    //
    // agent_tool_admission is not part of this UPDATE either (only grant/revoke write it), so a stale copy can neither restore a
    // revoked permission nor drop a granted one. The returned Model must not repeat the input's copy of it: it carries the value
    // that is actually stored, read here on the same connection under the same mutex.
    const auto stored = readStoredProtectedValues(handle, model.id);
    if (!stored.success()) return common::Result<Model>::failure(*stored.error());
    if (!stored.value().has_value()) {
        return common::Result<Model>::failure(error("model.not_found", "Model not found"));
    }
    model.agentToolAdmission = stored.value()->admission;
    // L2-1: the same for the price declaration - the returned Model says what is stored, not what the caller sent.
    model.priceDeclaration = stored.value()->priceDeclaration;
    return common::Result<Model>::ok(std::move(model));
}

common::Result<std::optional<Model>> SqliteModelRepository::findById(const application::ModelId& id) const
{
    std::lock_guard lock(database_->impl_->mutex);
    sqlite3* handle = database_->impl_->handle;
    Statement statement;
    const std::string sql = std::string("SELECT ") + modelColumns + " FROM models WHERE id=?;";
    const auto prepared = prepare(handle, sql.c_str(), statement);
    if (!prepared.success()) return common::Result<std::optional<Model>>::failure(*prepared.error());
    const auto bound = bindText(handle, statement.get(), 1, id);
    if (!bound.success()) return common::Result<std::optional<Model>>::failure(*bound.error());
    const int step = sqlite3_step(statement.get());
    if (step == SQLITE_DONE) return common::Result<std::optional<Model>>::ok(std::nullopt);
    if (step != SQLITE_ROW) {
        return common::Result<std::optional<Model>>::failure(
            databaseError(handle, "persistence.read_failed", "Could not read model"));
    }
    const auto model = readModel(statement.get());
    if (!model.success()) return common::Result<std::optional<Model>>::failure(*model.error());
    return common::Result<std::optional<Model>>::ok(model.value());
}

common::Result<std::optional<application::ProviderId>> SqliteModelRepository::findOwnerProviderId(
    const application::ModelId& id) const
{
    using Out = common::Result<std::optional<application::ProviderId>>;
    std::lock_guard lock(database_->impl_->mutex);
    sqlite3* handle = database_->impl_->handle;
    Statement statement;
    const auto prepared = prepare(handle, "SELECT provider_id FROM models WHERE id=?;", statement);
    if (!prepared.success()) return Out::failure(*prepared.error());
    const auto bound = bindText(handle, statement.get(), 1, id);
    if (!bound.success()) return Out::failure(*bound.error());
    const int step = sqlite3_step(statement.get());
    if (step == SQLITE_DONE) return Out::ok(std::nullopt);
    if (step != SQLITE_ROW) {
        return Out::failure(databaseError(handle, "persistence.read_failed", "Could not read the owner of a model"));
    }
    return Out::ok(std::optional<application::ProviderId>(columnText(statement.get(), 0)));
}

common::Result<std::vector<Model>> SqliteModelRepository::listAll(
    const std::optional<application::ProviderId>& providerId) const
{
    std::lock_guard lock(database_->impl_->mutex);
    sqlite3* handle = database_->impl_->handle;
    Statement statement;
    const std::string sql = std::string("SELECT ") + modelColumns + " FROM models"
        + (providerId.has_value() ? " WHERE provider_id=?" : "")
        + " ORDER BY created_at_ms,id;";
    const auto prepared = prepare(handle, sql.c_str(), statement);
    if (!prepared.success()) return common::Result<std::vector<Model>>::failure(*prepared.error());
    if (providerId.has_value()) {
        const auto bound = bindText(handle, statement.get(), 1, *providerId);
        if (!bound.success()) return common::Result<std::vector<Model>>::failure(*bound.error());
    }

    std::vector<Model> models;
    for (;;) {
        const int step = sqlite3_step(statement.get());
        if (step == SQLITE_DONE) break;
        if (step != SQLITE_ROW) {
            return common::Result<std::vector<Model>>::failure(
                databaseError(handle, "persistence.read_failed", "Could not list models"));
        }
        auto model = readModel(statement.get());
        if (!model.success()) return common::Result<std::vector<Model>>::failure(*model.error());
        models.push_back(model.value());
    }
    return common::Result<std::vector<Model>>::ok(std::move(models));
}

common::Result<void> SqliteModelRepository::setDefaultModel(
    const application::ProviderId& providerId,
    const application::ModelId& modelId)
{
    std::lock_guard lock(database_->impl_->mutex);
    sqlite3* handle = database_->impl_->handle;
    const auto began = execute(handle, "BEGIN IMMEDIATE;", "persistence.transaction_failed");
    if (!began.success()) return began;

    auto rollbackWith = [&](const common::Error& failure) {
        static_cast<void>(execute(handle, "ROLLBACK;", "persistence.rollback_failed"));
        return common::Result<void>::failure(failure);
    };

    {
        // Unset first so the partial unique index (at most one default per
        // provider) never observes two defaults, even transiently within
        // this same transaction.
        Statement unset;
        const auto unsetPrepared = prepare(
            handle, "UPDATE models SET is_default=0 WHERE provider_id=? AND is_default=1;", unset);
        if (!unsetPrepared.success()) return rollbackWith(*unsetPrepared.error());
        const auto unsetBound = bindText(handle, unset.get(), 1, providerId);
        if (!unsetBound.success()) return rollbackWith(*unsetBound.error());
        if (sqlite3_step(unset.get()) != SQLITE_DONE) {
            return rollbackWith(
                databaseError(handle, "persistence.write_failed", "Could not clear previous default model"));
        }
    }

    {
        Statement setDefault;
        const auto setPrepared = prepare(
            handle, "UPDATE models SET is_default=1 WHERE id=? AND provider_id=?;", setDefault);
        if (!setPrepared.success()) return rollbackWith(*setPrepared.error());
        const common::Result<void> bindings[] = {
            bindText(handle, setDefault.get(), 1, modelId),
            bindText(handle, setDefault.get(), 2, providerId)};
        for (const auto& binding : bindings) {
            if (!binding.success()) return rollbackWith(*binding.error());
        }
        if (sqlite3_step(setDefault.get()) != SQLITE_DONE) {
            return rollbackWith(
                databaseError(handle, "persistence.write_failed", "Could not set default model"));
        }
        if (sqlite3_changes(handle) == 0) {
            // Zero rows means modelId does not exist or does not belong to
            // providerId; both collapse to this one code, matching the
            // ambiguous-zero-row convention already used elsewhere in this
            // file (e.g. SqliteRunRepository::updateStage).
            return rollbackWith(error(
                "model.provider_mismatch", "Model does not belong to the given provider"));
        }
    }

    const auto committed = execute(handle, "COMMIT;", "persistence.commit_failed");
    if (!committed.success()) return rollbackWith(*committed.error());
    return common::Result<void>::ok();
}

common::Result<void> SqliteModelRepository::grantAgentToolAdmission(const application::AgentToolAdmissionGrant& grant)
{
    if (grant.modelId.empty() || grant.providerId.empty() || grant.expectedApiModelId.empty()
        || grant.expectedProviderKind.empty()) {
        return common::Result<void>::failure(
            error("agent_admission.identity_invalid", "The agent admission identity is incomplete."));
    }
    if (!application::isWellFormedAgentToolAdmissionToken(grant.token)) {
        return common::Result<void>::failure(
            error("agent_admission.unrecognized", "The agent admission token is not a valid version 1 token."));
    }

    std::lock_guard lock(database_->impl_->mutex);
    sqlite3* handle = database_->impl_->handle;
    {
        // ONE conditional statement is the compare-and-set: the model must still be this provider's with this apiModelId and the
        // provider must still have this kind and these raw address bytes. Only the admission column is written - no timestamp,
        // price, identity or default. A matched row counts even when the stored value is already the same token (idempotent).
        Statement statement;
        const auto prepared = prepare(handle,
            "UPDATE models SET agent_tool_admission=?1 "
            "WHERE id=?2 AND provider_id=?3 AND api_model_id=?4 "
            "AND EXISTS(SELECT 1 FROM providers WHERE id=?3 AND kind=?5 AND base_url=?6);",
            statement);
        if (!prepared.success()) return common::Result<void>::failure(*prepared.error());
        const common::Result<void> bindings[] = {
            bindText(handle, statement.get(), 1, grant.token),
            bindText(handle, statement.get(), 2, grant.modelId),
            bindText(handle, statement.get(), 3, grant.providerId),
            bindText(handle, statement.get(), 4, grant.expectedApiModelId),
            bindText(handle, statement.get(), 5, grant.expectedProviderKind),
            bindText(handle, statement.get(), 6, grant.expectedProviderBaseUrl)};
        for (const auto& binding : bindings) {
            if (!binding.success()) return common::Result<void>::failure(*binding.error());
        }
        if (sqlite3_step(statement.get()) != SQLITE_DONE) {
            return common::Result<void>::failure(databaseError(
                handle, "persistence.write_failed", "Could not store the agent admission of a model"));
        }
        if (sqlite3_changes(handle) > 0) return common::Result<void>::ok();
    }
    // Nothing matched: either there is no such model or one of the preconditions no longer holds. Nothing was written.
    common::Error failure;
    if (modelExists(handle, grant.modelId, failure)) {
        return common::Result<void>::failure(error("agent_admission.conflict",
            "The model or the provider changed while the permission was being saved."));
    }
    return common::Result<void>::failure(std::move(failure));
}

common::Result<void> SqliteModelRepository::revokeAgentToolAdmission(const application::ModelId& id)
{
    std::lock_guard lock(database_->impl_->mutex);
    sqlite3* handle = database_->impl_->handle;
    Statement statement;
    const auto prepared = prepare(handle, "UPDATE models SET agent_tool_admission='' WHERE id=?;", statement);
    if (!prepared.success()) return common::Result<void>::failure(*prepared.error());
    const auto bound = bindText(handle, statement.get(), 1, id);
    if (!bound.success()) return common::Result<void>::failure(*bound.error());
    if (sqlite3_step(statement.get()) != SQLITE_DONE) {
        return common::Result<void>::failure(databaseError(
            handle, "persistence.write_failed", "Could not clear the agent admission of a model"));
    }
    if (sqlite3_changes(handle) == 0) {
        return common::Result<void>::failure(error("model.not_found", "Model not found"));
    }
    return common::Result<void>::ok();
}

common::Result<void> SqliteModelRepository::setPriceDeclaration(
    const application::ModelId& id, application::ModelPriceDeclaration declaration)
{
    // The enum is closed: an unknown value is refused before any statement is prepared. It must NOT fall into the "not free" branch below,
    // which would silently clear a declared-free model.
    if (!application::isKnownModelPriceDeclaration(declaration)) {
        return common::Result<void>::failure(error(
            application::kModelPriceDeclarationInvalidCode, application::modelPriceDeclarationInvalidMessage()));
    }
    std::lock_guard lock(database_->impl_->mutex);
    sqlite3* handle = database_->impl_->handle;
    {
        // ONE statement is the whole write. For ExplicitFree it also states, in its WHERE, that all ten rates are zero RIGHT NOW (the same
        // row, the same statement), so no rate can slip in between a check and the write; the column CHECK is the backstop. Only the
        // declaration column is written - no timestamp, rate, identity, default or admission.
        Statement statement;
        const bool toFree = declaration == application::ModelPriceDeclaration::ExplicitFree;
        const auto prepared = prepare(handle,
            toFree
                ? "UPDATE models SET price_declaration='explicit_free' WHERE id=?1 "
                  "AND input_price_micros_per_million_tokens=0 AND output_price_micros_per_million_tokens=0 "
                  "AND cache_write_price_micros_per_million_tokens=0 AND cache_read_price_micros_per_million_tokens=0 "
                  "AND cache_write_one_hour_price_micros_per_million_tokens=0 "
                  "AND long_context_input_price_micros_per_million_tokens=0 "
                  "AND long_context_output_price_micros_per_million_tokens=0 "
                  "AND long_context_cache_write_price_micros_per_million_tokens=0 "
                  "AND long_context_cache_read_price_micros_per_million_tokens=0 "
                  "AND long_context_cache_write_one_hour_price_micros_per_million_tokens=0;"
                : "UPDATE models SET price_declaration='unspecified' WHERE id=?1;",
            statement);
        if (!prepared.success()) return common::Result<void>::failure(*prepared.error());
        const auto bound = bindText(handle, statement.get(), 1, id);
        if (!bound.success()) return common::Result<void>::failure(*bound.error());
        if (sqlite3_step(statement.get()) != SQLITE_DONE) {
            if (sqlite3_extended_errcode(handle) == SQLITE_CONSTRAINT_CHECK) {
                return common::Result<void>::failure(error(application::kModelPriceConflictCode,
                    application::modelPriceDeclarationProblemMessage(application::ModelPriceDeclarationProblem::FreeWithNonZeroRate)));
            }
            return common::Result<void>::failure(databaseError(
                handle, "persistence.write_failed", "Could not store the price declaration of a model"));
        }
        if (sqlite3_changes(handle) > 0) return common::Result<void>::ok();
    }
    // Nothing matched: no such model, or (for ExplicitFree) a rate is non-zero. Nothing was written.
    common::Error failure;
    if (modelExists(handle, id, failure)) {
        return common::Result<void>::failure(error(application::kModelPriceConflictCode,
            application::modelPriceDeclarationProblemMessage(application::ModelPriceDeclarationProblem::FreeWithNonZeroRate)));
    }
    return common::Result<void>::failure(std::move(failure));
}

common::Result<void> SqliteModelRepository::remove(const application::ModelId& id)
{
    std::lock_guard lock(database_->impl_->mutex);
    sqlite3* handle = database_->impl_->handle;
    Statement statement;
    const auto prepared = prepare(handle, "DELETE FROM models WHERE id=?;", statement);
    if (!prepared.success()) return common::Result<void>::failure(*prepared.error());
    const auto bound = bindText(handle, statement.get(), 1, id);
    if (!bound.success()) return common::Result<void>::failure(*bound.error());
    if (sqlite3_step(statement.get()) != SQLITE_DONE) {
        // This connection has extended result codes enabled
        // (sqlite3_extended_result_codes(), see SqliteDatabase::open()), so
        // sqlite3_errcode() returns the extended value too rather than
        // masking it back down - mask manually to get the base code.
        // Empirically, an ON DELETE RESTRICT violation on the *parent* side
        // (a child row in run_stage_assignments/execution_profile_assignments/
        // run_draft_assignments/model_executions/chat_messages/etc. still
        // references this model) surfaces as SQLITE_CONSTRAINT_TRIGGER
        // (1811), not SQLITE_CONSTRAINT_FOREIGNKEY (that extended subtype is
        // for a bad reference on the *child* side - insert/update with an
        // unknown model_id). Matching on the base code instead of one
        // specific extended subtype is correct either way: this DELETE
        // statement has no other constraint that could fail.
        if ((sqlite3_extended_errcode(handle) & 0xff) == SQLITE_CONSTRAINT) {
            return common::Result<void>::failure(error(
                "model.in_use",
                "This model has execution history, saved profiles, drafts, or chats "
                "referencing it and cannot be deleted. Disable it instead."));
        }
        return common::Result<void>::failure(
            databaseError(handle, "persistence.write_failed", "Could not remove model"));
    }
    if (sqlite3_changes(handle) == 0) {
        return common::Result<void>::failure(error("model.not_found", "Model not found"));
    }
    return common::Result<void>::ok();
}

} // namespace ai::infrastructure
