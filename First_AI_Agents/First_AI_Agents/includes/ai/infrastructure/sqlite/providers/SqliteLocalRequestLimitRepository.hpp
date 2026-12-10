#pragma once

#include "ai/application/providers/ILocalRequestLimitRepository.hpp"
#include "ai/common/Result.hpp"
#include "ai/infrastructure/sqlite/SqliteDatabase.hpp"

#include <memory>
#include <string>
#include <vector>

namespace ai::infrastructure {

/**
 * P2-1: SQLite implementation of the owner's per-resource request limits (table local_request_limits, schema step 79).
 *
 * It shares the one connection and its mutex through the persistence-private connection access (the same friend seam the persistence
 * tests use), so SqliteDatabase's public header is not widened for it. A write validates the key and the value BEFORE any statement,
 * the table's own CHECK constraints are the backstop, and a read validates every row: a stored row that is not a canonical
 * "loopback:<port>" with an integer limit 1..32 is "local_limit.stored_invalid", never skipped and never read as "no limit".
 */
class SqliteLocalRequestLimitRepository final : public application::ILocalRequestLimitRepository {
public:
    explicit SqliteLocalRequestLimitRepository(std::shared_ptr<SqliteDatabase> database);

    [[nodiscard]] common::Result<std::vector<application::LocalRequestLimitRecord>> listAll() const override;
    common::Result<void> upsert(const application::LocalRequestLimitRecord& record) override;
    common::Result<bool> remove(const std::string& resourceKey) override;

private:
    std::shared_ptr<SqliteDatabase> database_;
};

} // namespace ai::infrastructure
