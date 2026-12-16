#include "ai/infrastructure/sqlite/providers/SqliteLocalRequestLimitRepository.hpp"

#include "../SqliteFaultForTesting.hpp"
#include "../SqlitePrimitives.hpp"

#include "ai/application/providers/LocalRequestLimit.hpp"

#include <sqlite3.h>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>

namespace ai::infrastructure {
namespace {

// The largest whole number of milliseconds that system_clock::duration can hold (rounded down, so that its conversion cannot overflow). It is
// computed from the clock itself, never written down as a number of ticks. The table's CHECK accepts any non-negative integer up to INT64_MAX,
// which is far beyond this range, so the range is checked here BEFORE the conversion to a time point.
constexpr std::int64_t kMaxRepresentableMilliseconds =
    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::duration::max()).count();

using application::LocalRequestLimitRecord;
using sqlite_detail::ConnectionAccess;
using sqlite_detail::ConnectionHandles;
using sqlite_detail::Statement;
using sqlite_detail::bindInt64;
using sqlite_detail::bindText;
using sqlite_detail::databaseError;
using sqlite_detail::error;
using sqlite_detail::fromMilliseconds;
using sqlite_detail::prepare;
using sqlite_detail::toMilliseconds;

common::Error invalidRecordError(const char* code, const char* message)
{
    return error(code, message);
}

} // namespace

SqliteLocalRequestLimitRepository::SqliteLocalRequestLimitRepository(std::shared_ptr<SqliteDatabase> database)
    : database_(std::move(database))
{
}

common::Result<std::vector<LocalRequestLimitRecord>> SqliteLocalRequestLimitRepository::listAll() const
{
    using ResultType = common::Result<std::vector<LocalRequestLimitRecord>>;
    if (!database_) return ResultType::failure(error("persistence.unavailable", "Storage is not available"));
    const ConnectionHandles connection = ConnectionAccess::of(*database_);
    std::lock_guard lock(*connection.mutex);
    sqlite3* handle = connection.handle;
    Statement statement;
    const auto prepared = prepare(handle,
        "SELECT resource_key, max_concurrent, updated_at_ms FROM local_request_limits ORDER BY resource_key;", statement);
    if (!prepared.success()) return ResultType::failure(*prepared.error());
    std::vector<LocalRequestLimitRecord> records;
    for (;;) {
        const int rc = sqlite3_step(statement.get());
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) return ResultType::failure(databaseError(handle, "persistence.read_failed", "Could not read the local request limits"));
        // the key as exact BYTES (an embedded NUL must not be cut off before the check), the limit and the time only as real integers
        const unsigned char* text = sqlite3_column_text(statement.get(), 0);
        const int length = sqlite3_column_bytes(statement.get(), 0);
        const bool shapeOk = text != nullptr && length > 0 && sqlite3_column_type(statement.get(), 0) == SQLITE_TEXT
            && sqlite3_column_type(statement.get(), 1) == SQLITE_INTEGER && sqlite3_column_type(statement.get(), 2) == SQLITE_INTEGER;
        std::string key = shapeOk ? std::string(reinterpret_cast<const char*>(text), static_cast<std::size_t>(length)) : std::string();
        const sqlite3_int64 limit = sqlite3_column_int64(statement.get(), 1);
        const sqlite3_int64 updated = sqlite3_column_int64(statement.get(), 2);
        if (!shapeOk || !application::isValidLocalResourceKey(key) || !application::isValidLocalRequestLimit(limit)
            || updated < 0 || updated > kMaxRepresentableMilliseconds) {
            return ResultType::failure(invalidRecordError(application::kLocalLimitStoredInvalidCode, "A stored local request limit is not valid"));
        }
        LocalRequestLimitRecord record;
        record.resourceKey = std::move(key);
        record.maxConcurrent = static_cast<std::uint32_t>(limit);
        record.updatedAt = fromMilliseconds(updated);
        records.push_back(std::move(record));
    }
    return ResultType::ok(std::move(records));
}

common::Result<void> SqliteLocalRequestLimitRepository::upsert(const LocalRequestLimitRecord& record)
{
    if (!application::isValidLocalResourceKey(record.resourceKey)) {
        return common::Result<void>::failure(invalidRecordError(application::kLocalLimitInvalidKeyCode, "The local resource key is not valid"));
    }
    if (!application::isValidLocalRequestLimit(static_cast<std::int64_t>(record.maxConcurrent))) {
        return common::Result<void>::failure(invalidRecordError(application::kLocalLimitInvalidValueCode, "The limit must be a whole number from 1 to 32"));
    }
    const std::int64_t updated = toMilliseconds(record.updatedAt);
    if (updated < 0) {
        return common::Result<void>::failure(invalidRecordError(application::kLocalLimitInvalidValueCode, "The time of the limit is not valid"));
    }
    if (!database_) return common::Result<void>::failure(error("persistence.unavailable", "Storage is not available"));
    const ConnectionHandles connection = ConnectionAccess::of(*database_);
    std::lock_guard lock(*connection.mutex);
    sqlite3* handle = connection.handle;
    Statement statement;
    const auto prepared = prepare(handle,
        "INSERT INTO local_request_limits (resource_key, max_concurrent, updated_at_ms) VALUES (?1, ?2, ?3) "
        "ON CONFLICT(resource_key) DO UPDATE SET max_concurrent = excluded.max_concurrent, updated_at_ms = excluded.updated_at_ms;",
        statement);
    if (!prepared.success()) return prepared;
    const common::Result<void> bindings[] = {
        bindText(handle, statement.get(), 1, record.resourceKey),
        bindInt64(handle, statement.get(), 2, static_cast<std::int64_t>(record.maxConcurrent)),
        bindInt64(handle, statement.get(), 3, updated)};
    for (const auto& binding : bindings) {
        if (!binding.success()) return binding;
    }
    if (sqlite3_step(statement.get()) != SQLITE_DONE) {
        return common::Result<void>::failure(databaseError(handle, "persistence.write_failed", "Could not save the local request limit"));
    }
    return common::Result<void>::ok();
}

common::Result<bool> SqliteLocalRequestLimitRepository::remove(const std::string& resourceKey)
{
    if (!application::isValidLocalResourceKey(resourceKey)) {
        return common::Result<bool>::failure(invalidRecordError(application::kLocalLimitInvalidKeyCode, "The local resource key is not valid"));
    }
    if (!database_) return common::Result<bool>::failure(error("persistence.unavailable", "Storage is not available"));
    const ConnectionHandles connection = ConnectionAccess::of(*database_);
    std::lock_guard lock(*connection.mutex);
    sqlite3* handle = connection.handle;
    Statement statement;
    const auto prepared = prepare(handle, "DELETE FROM local_request_limits WHERE resource_key = ?1;", statement);
    if (!prepared.success()) return common::Result<bool>::failure(*prepared.error());
    const auto bound = bindText(handle, statement.get(), 1, resourceKey);
    if (!bound.success()) return common::Result<bool>::failure(*bound.error());
    if (sqlite3_step(statement.get()) != SQLITE_DONE) {
        return common::Result<bool>::failure(databaseError(handle, "persistence.write_failed", "Could not remove the local request limit"));
    }
    return common::Result<bool>::ok(sqlite3_changes(handle) > 0);
}

} // namespace ai::infrastructure
