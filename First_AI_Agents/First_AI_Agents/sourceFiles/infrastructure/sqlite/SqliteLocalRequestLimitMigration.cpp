#include "SqliteLocalRequestLimitMigration.hpp"
#include "SqlitePrimitives.hpp"

#include <cctype>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace ai::infrastructure::sqlite_detail {

namespace {

constexpr const char* kFailureCode = "migration.v79_failed";

struct ExistingObject {
    std::string type;
    std::string name;
    std::string sql;
};

// every object of the main schema whose name equals the table name without regard to case (SQLite compares names that way)
common::Result<std::vector<ExistingObject>> objectsNamedLikeTable(sqlite3* handle)
{
    std::vector<ExistingObject> found;
    Statement statement;
    const auto prepared = prepare(handle,
        "SELECT type, name, COALESCE(sql, '') FROM sqlite_master WHERE lower(name) = 'local_request_limits';", statement);
    if (!prepared.success()) {
        return common::Result<std::vector<ExistingObject>>::failure(
            error(kFailureCode, std::string("Could not inspect the schema: ") + prepared.error()->message));
    }
    for (;;) {
        const int rc = sqlite3_step(statement.get());
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            return common::Result<std::vector<ExistingObject>>::failure(databaseError(handle, kFailureCode, "Could not inspect the schema"));
        }
        found.push_back({columnText(statement.get(), 0), columnText(statement.get(), 1), columnText(statement.get(), 2)});
    }
    return common::Result<std::vector<ExistingObject>>::ok(std::move(found));
}

std::string trimmed(std::string text)
{
    while (!text.empty() && (std::isspace(static_cast<unsigned char>(text.back())) != 0 || text.back() == ';')) text.pop_back();
    std::size_t start = 0;
    while (start < text.size() && std::isspace(static_cast<unsigned char>(text[start])) != 0) ++start;
    return text.substr(start);
}

// PRAGMA table_xinfo must show exactly the three columns of the definition, in this order, with these types and constraints; hidden or
// generated columns do not exist.
common::Result<void> verifyColumns(sqlite3* handle)
{
    struct Expected {
        const char* name;
        const char* type;
        int notNull;
        int primaryKey;
    };
    static constexpr Expected expected[] = {
        {"resource_key", "TEXT", 1, 1}, {"max_concurrent", "INTEGER", 1, 0}, {"updated_at_ms", "INTEGER", 1, 0}};
    Statement statement;
    const auto prepared = prepare(handle, "PRAGMA table_xinfo(local_request_limits);", statement);
    if (!prepared.success()) return common::Result<void>::failure(error(kFailureCode, "Could not inspect the new table"));
    std::size_t index = 0;
    for (;;) {
        const int rc = sqlite3_step(statement.get());
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) return common::Result<void>::failure(databaseError(handle, kFailureCode, "Could not inspect the new table"));
        if (index >= std::size(expected)) return common::Result<void>::failure(error(kFailureCode, "The table has an unexpected extra column"));
        // cid | name | type | notnull | dflt_value | pk | hidden
        const Expected& want = expected[index];
        const bool matches = columnText(statement.get(), 1) == want.name && columnText(statement.get(), 2) == want.type
            && sqlite3_column_int(statement.get(), 3) == want.notNull && sqlite3_column_type(statement.get(), 4) == SQLITE_NULL
            && sqlite3_column_int(statement.get(), 5) == want.primaryKey && sqlite3_column_int(statement.get(), 6) == 0;
        if (!matches) return common::Result<void>::failure(error(kFailureCode, "The table columns are not the ones of this step"));
        ++index;
    }
    if (index != std::size(expected)) return common::Result<void>::failure(error(kFailureCode, "The table is missing a column"));
    return common::Result<void>::ok();
}

} // namespace

common::Result<void> applyLocalRequestLimitMigration(sqlite3* handle)
{
    const auto begun = execute(handle, "BEGIN IMMEDIATE;", kFailureCode);
    if (!begun.success()) return begun;

    const auto rollBackWith = [&](common::Error cause) {
        static_cast<void>(execute(handle, "ROLLBACK;", "migration.rollback_failed"));
        return common::Result<void>::failure(std::move(cause));
    };

    const auto existing = objectsNamedLikeTable(handle);
    if (!existing.success()) return rollBackWith(*existing.error());

    if (existing.value().empty()) {
        const auto created = execute(handle, kLocalRequestLimitsTableSql, kFailureCode);
        if (!created.success()) return rollBackWith(*created.error());
    } else {
        // A replay over a rewound user_version is accepted ONLY for a table that is byte-for-byte this step's own definition. Any other
        // object under that name (a similar table, an index, a view, a trigger, a table that merely contains the text) is refused.
        const bool ownTable = existing.value().size() == 1 && existing.value().front().type == "table"
            && existing.value().front().name == kLocalRequestLimitsTable && trimmed(existing.value().front().sql) == kLocalRequestLimitsTableSql;
        if (!ownTable) {
            return rollBackWith(error(kFailureCode, "An object named local_request_limits already exists and is not this step's table"));
        }
    }

    const auto verified = verifyColumns(handle);
    if (!verified.success()) return rollBackWith(*verified.error());

    const auto versioned = execute(handle, "PRAGMA user_version = 79;", kFailureCode);
    if (!versioned.success()) return rollBackWith(*versioned.error());
    const auto committed = execute(handle, "COMMIT;", kFailureCode);
    if (!committed.success()) return rollBackWith(*committed.error());
    return common::Result<void>::ok();
}

} // namespace ai::infrastructure::sqlite_detail
