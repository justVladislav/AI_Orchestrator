#pragma once

#include "ai/application/catalog/ProviderCatalogTypes.hpp"

#include <string>
#include <vector>

namespace ai::application {

/**
 * L1-6b (design section 76.7): the EXACT membership of a discovered model id in the provider catalog. Pure data and pure
 * functions: no Qt, no threads, no I/O, no exceptions are caught here, nothing is created or written.
 *
 * Membership answers one question only: "is this discovered id one of the catalog models of this provider?". It is NOT a statement
 * that the model is supported, priced, usable for chat/tools/Manifest Runs, has a known context size, or is loaded anywhere.
 * Comparison is by exact bytes (std::string ==): no trim, no case folding, no Unicode normalisation.
 */
enum class ModelMembership {
    InCatalog,
    NotInCatalog,
    Unknown,
};

/// "in_catalog" | "not_in_catalog" | "unknown"
[[nodiscard]] const char* modelMembershipToken(ModelMembership membership) noexcept;

/// How the caller's read of the catalog ended. The read itself (and the catching of its exception) belongs to the caller.
enum class CatalogReadStatus {
    Ok,
    ResultFailure,
    Exception,
};

struct CatalogReadOutcome {
    CatalogReadStatus status {CatalogReadStatus::ResultFailure};
    std::vector<Model> models;   // meaningful only when status == Ok
};

struct ModelMembershipRow {
    ModelMembership membership {ModelMembership::Unknown};
    bool catalogEnabled {false};   // the `enabled` flag of the matching catalog model; false when there is no match
};

struct ModelMembershipResult {
    bool catalogRead {false};
    std::string catalogErrorCode;   // "" | "catalog.read_failed" | "catalog.read_exception"
    std::vector<ModelMembershipRow> rows;   // ALWAYS rows.size() == rawModelIds.size(), in the order of rawModelIds
};

inline constexpr const char* kCatalogReadFailedCode = "catalog.read_failed";
inline constexpr const char* kCatalogReadExceptionCode = "catalog.read_exception";

/// Row i is InCatalog when `catalog.models` holds a model with providerId == `providerId` AND apiModelId == rawModelIds[i] byte for
/// byte (a disabled model is still InCatalog; its `enabled` is reported). On ResultFailure / Exception every row is Unknown with a
/// fixed code and no error text. Order and repeats of `rawModelIds` are kept. O(n + m).
[[nodiscard]] ModelMembershipResult computeModelMembership(
    const ProviderId& providerId, const std::vector<std::string>& rawModelIds, const CatalogReadOutcome& catalog);

} // namespace ai::application
