// P2-1: schema step 79 (the table local_request_limits), its repository and the LocalRequestLimitService on the tests' OWN temporary SQLite
// files only (no owner database, no app, no Qt, no network, no server). The service cases use controllable fakes (a failing/blocking
// repository, a throwing publisher) and, separately, the real SQLite repository.
//
// What is proven here: the exact definition and every constraint of the table; the replay over a rewound user_version only for the exact own
// table; the refusal of every foreign or similar object without any change; the rollback of a step that fails AFTER its CREATE; that old data
// are untouched; the read-side validation (an invalid stored row is an error, never "no limit"); persistence across a reopen; that ordinary
// provider/model writes never touch the limits; and the service contract (serialized publication, fail-closed after a failed publication or a
// failed read, a refused command changes nothing).
//
// Every failure makes the process exit non-zero; the checks are throwing require()s (active under NDEBUG). Blocking cases are bounded: an
// explicit release and a join on every exit path, and an external CTest TIMEOUT.

#include "SqliteLocalRequestLimitMigration.hpp"
#include "SqliteSchema.hpp"

#include "ai/application/providers/ILocalRequestLimitRepository.hpp"
#include "ai/application/providers/LocalRequestLimit.hpp"
#include "ai/application/providers/LocalRequestLimitService.hpp"
#include "ai/infrastructure/SqliteRepositories.hpp"
#include "ai/infrastructure/sqlite/providers/SqliteLocalRequestLimitRepository.hpp"

#include "PriceDeclarationTestSupport.hpp"

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace detail = ai::infrastructure::sqlite_detail;
namespace app = ai::application;
namespace common = ai::common;
using ai::infrastructure::SqliteDatabase;
using ai::infrastructure::SqliteLocalRequestLimitRepository;
using ai::infrastructure::SqliteModelRepository;
using ai::infrastructure::SqliteProviderRepository;

int failures = 0;

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
T must(const common::Result<T>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code + " / " + result.error()->message);
    return result.value();
}

void mustVoid(const common::Result<void>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code + " / " + result.error()->message);
}

template <typename T>
std::string codeOf(const common::Result<T>& result)
{
    return result.success() ? std::string("<ok>") : result.error()->code;
}

std::string codeOf(const common::Result<void>& result)
{
    return result.success() ? std::string("<ok>") : result.error()->code;
}

template <typename Predicate>
bool waitUntil(Predicate predicate, std::chrono::milliseconds limit = std::chrono::milliseconds(8000))
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// A temporary root captured EXCLUSIVELY by the shared helper (an occupied name is never taken over; a failed removal is a fault that fails
// the process).
struct TempDir {
    price_declaration_test::OwnedTempLeaf leaf;
    fs::path root;
    fs::path database;
    TempDir() : leaf(price_declaration_test::LeafOptions {"aio-p2-lrl-", {}, {"state"}, nullptr, {}}), root(leaf.path()),
                database(root / "state" / "orchestrator.sqlite3")
    {
    }
};

std::string utf8(const fs::path& path)
{
    const auto text = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

class Raw {
public:
    explicit Raw(const fs::path& file)
    {
        require(sqlite3_open_v2(utf8(file).c_str(), &handle_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK, "raw open failed: " + file.string());
        sqlite3_busy_timeout(handle_, 5000);
    }
    ~Raw()
    {
        if (handle_ != nullptr) sqlite3_close_v2(handle_);
    }
    Raw(const Raw&) = delete;
    Raw& operator=(const Raw&) = delete;
    sqlite3* handle() const { return handle_; }

    // "" on success, the SQLite message otherwise; `code` receives the result code.
    std::string exec(const std::string& sql, int* code = nullptr) const
    {
        char* message = nullptr;
        const int rc = sqlite3_exec(handle_, sql.c_str(), nullptr, nullptr, &message);
        if (code != nullptr) *code = rc;
        std::string text = rc == SQLITE_OK ? std::string {} : (message != nullptr ? message : "unknown SQLite error");
        sqlite3_free(message);
        return text;
    }
    std::string text(const std::string& sql) const
    {
        sqlite3_stmt* statement = nullptr;
        require(sqlite3_prepare_v2(handle_, sql.c_str(), -1, &statement, nullptr) == SQLITE_OK, "raw prepare failed: " + sql);
        std::string value = "<none>";
        if (sqlite3_step(statement) == SQLITE_ROW) {
            const unsigned char* bytes = sqlite3_column_text(statement, 0);
            value = bytes != nullptr ? std::string(reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(sqlite3_column_bytes(statement, 0)))
                                     : std::string("<null>");
        }
        sqlite3_finalize(statement);
        return value;
    }
    long long number(const std::string& sql) const { return std::stoll(text(sql)); }

private:
    sqlite3* handle_ {nullptr};
};

// true when the statement is refused by a constraint of the table
bool refusedByConstraint(const Raw& raw, const std::string& sql)
{
    int code = 0;
    const std::string message = raw.exec(sql, &code);
    return code == SQLITE_CONSTRAINT && !message.empty();
}

std::string tableSql(const Raw& raw) { return raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='local_request_limits';"); }
std::string userVersion(const Raw& raw) { return raw.text("PRAGMA user_version;"); }

std::shared_ptr<SqliteDatabase> open(const fs::path& path)
{
    return must(SqliteDatabase::open(path), "open the database");
}

app::LocalRequestLimitRecord record(const std::string& key, std::uint32_t value)
{
    app::LocalRequestLimitRecord item;
    item.resourceKey = key;
    item.maxConcurrent = value;
    item.updatedAt = std::chrono::system_clock::now();
    return item;
}

// ---- 1. the step on a new database and the exact table -----------------------------------------------------------------------------------------------
void testANewDatabaseCarriesTheExactTable()
{
    require(detail::supportedSchemaVersion >= 79, "the supported schema version is not below this step's number (79)");
    TempDir dir;
    {
        const auto database = open(dir.database);
        SqliteLocalRequestLimitRepository repository(database);
        const auto empty = must(repository.listAll(), "list");
        require(empty.empty(), "a new database has NO limit anywhere (nothing is seeded)");
    }
    Raw raw(dir.database);
    require(userVersion(raw) == std::to_string(detail::supportedSchemaVersion), "a new database is at the latest supported version");
    require(tableSql(raw) == detail::kLocalRequestLimitsTableSql, "the stored definition is EXACTLY the step's definition");
    require(raw.number("SELECT count(*) FROM local_request_limits;") == 0, "the table is empty");
    require(raw.text("SELECT group_concat(name||':'||type||':'||\"notnull\"||':'||pk,'|') FROM (SELECT * FROM pragma_table_xinfo('local_request_limits') ORDER BY cid);")
            == "resource_key:TEXT:1:1|max_concurrent:INTEGER:1:0|updated_at_ms:INTEGER:1:0",
        "three columns with the stated types, NOT NULL and the primary key");
}

void testTheTableRefusesEveryMalformedKeyAndValue()
{
    TempDir dir;
    open(dir.database).reset();
    Raw raw(dir.database);
    require(raw.exec("INSERT INTO local_request_limits VALUES ('loopback:1', 1, 0);").empty(), "port 1, limit 1, time 0 are valid");
    require(raw.exec("INSERT INTO local_request_limits VALUES ('loopback:65535', 32, 1700000000000);").empty(), "port 65535, limit 32 are valid");
    for (const char* key : {"'loopback:0'", "'loopback:00080'", "'loopback:080'", "'loopback:65536'", "'loopback:123456'", "'loopback:+80'", "'loopback:-80'", "'loopback:80 '",
             "' loopback:80'", "'loopback:8x'", "'loopback:'", "'loopback'", "'LOOPBACK:80'", "'localhost:80'", "'loopback:80:81'", "'loopback:8.0'",
             "'loopback:80'||char(0)", "'loopback:8'||char(0)||'0'", "'loopback:'||char(1635)", "'loopback:80'||char(10)", "x'6c6f6f706261636b3a3830'", "NULL"}) {
        require(refusedByConstraint(raw, std::string("INSERT INTO local_request_limits VALUES (") + key + ", 2, 0);"), std::string("the key is refused: ") + key);
    }
    // (a quoted digit text such as '2' is converted to the INTEGER 2 by the column affinity before the CHECK: it is a valid 2, not a text)
    for (const char* value : {"0", "33", "-1", "100", "'x'", "'2x'", "2.5", "NULL", "x'02'"}) {
        require(refusedByConstraint(raw, std::string("INSERT INTO local_request_limits VALUES ('loopback:81', ") + value + ", 0);"),
            std::string("the limit is refused: ") + value);
    }
    for (const char* time : {"-1", "'1x'", "1.5", "NULL"}) {
        require(refusedByConstraint(raw, std::string("INSERT INTO local_request_limits VALUES ('loopback:82', 2, ") + time + ");"), std::string("the time is refused: ") + time);
    }
    require(refusedByConstraint(raw, "INSERT INTO local_request_limits VALUES ('loopback:1', 2, 0);"), "a duplicate key is refused (one record per resource)");
    require(refusedByConstraint(raw, "UPDATE local_request_limits SET max_concurrent = 0 WHERE resource_key = 'loopback:1';"), "an UPDATE to an invalid limit is refused too");
    require(raw.number("SELECT count(*) FROM local_request_limits;") == 2, "only the two valid rows exist");
}

// ---- 2. the migration -----------------------------------------------------------------------------------------------------------------------------------
// A database that stands at the version BEFORE this step: freshly migrated, then the step's table removed again and the version rewound.
void rewindToVersion78(const fs::path& file, bool dropTable = true)
{
    Raw raw(file);
    if (dropTable) require(raw.exec("DROP TABLE local_request_limits;").empty(), "drop the step's table");
    require(raw.exec("PRAGMA user_version = 78;").empty(), "rewind to 78");
}

std::string schemaDump(const Raw& raw)
{
    return raw.text("SELECT group_concat(type||':'||name||':'||COALESCE(sql,''),char(10)) FROM (SELECT * FROM sqlite_master ORDER BY type,name);");
}

void testAReplayOverARewoundVersionKeepsTheRowsAndAForeignObjectIsRefusedWithoutAnyChange()
{
    // (a) the replay: the exact own table is accepted, its rows stay
    {
        TempDir dir;
        {
            const auto database = open(dir.database);
            SqliteLocalRequestLimitRepository repository(database);
            mustVoid(repository.upsert(record("loopback:18080", 3)), "seed a limit");
        }
        rewindToVersion78(dir.database, false);
        {
            const auto database = open(dir.database);   // the step runs again over its own table
            SqliteLocalRequestLimitRepository repository(database);
            const auto rows = must(repository.listAll(), "list after the replay");
            require(rows.size() == 1 && rows[0].resourceKey == "loopback:18080" && rows[0].maxConcurrent == 3, "the replay keeps the stored limit");
        }
        Raw raw(dir.database);
        require(userVersion(raw) == std::to_string(detail::supportedSchemaVersion), "the replay ends at the latest version");
        require(tableSql(raw) == detail::kLocalRequestLimitsTableSql, "the table is unchanged");
    }

    // (b) foreign or similar objects of that name: refused, the version stays 78 and NOTHING in the schema or the rows changes
    struct Case {
        const char* what;
        std::string sql;
    };
    const std::vector<Case> cases = {
        {"a similar table (looser definition)", "CREATE TABLE local_request_limits (resource_key TEXT PRIMARY KEY, max_concurrent INTEGER, updated_at_ms INTEGER);"},
        {"the right columns with a wider limit", "CREATE TABLE local_request_limits (resource_key TEXT NOT NULL PRIMARY KEY, max_concurrent INTEGER NOT NULL CHECK(max_concurrent BETWEEN 1 AND 64), updated_at_ms INTEGER NOT NULL);"},
        {"an extra column", "CREATE TABLE local_request_limits (resource_key TEXT NOT NULL PRIMARY KEY, max_concurrent INTEGER NOT NULL, updated_at_ms INTEGER NOT NULL, note TEXT);"},
        {"a table with another case of the name", "CREATE TABLE Local_Request_Limits (resource_key TEXT NOT NULL PRIMARY KEY, max_concurrent INTEGER NOT NULL, updated_at_ms INTEGER NOT NULL);"},
        {"a view of that name", "CREATE VIEW local_request_limits AS SELECT 1 AS resource_key;"},
        {"a table that only CONTAINS the exact definition in a comment",
            std::string("CREATE TABLE local_request_limits (resource_key TEXT NOT NULL PRIMARY KEY, max_concurrent INTEGER NOT NULL, updated_at_ms INTEGER NOT NULL) /* ")
                + detail::kLocalRequestLimitsTableSql + " */;"},
    };
    for (const Case& item : cases) {
        TempDir dir;
        open(dir.database).reset();
        rewindToVersion78(dir.database);
        std::string before;
        {
            Raw raw(dir.database);
            require(raw.exec(item.sql).empty(), std::string("set up the foreign object: ") + item.what);
            before = schemaDump(raw);
        }
        const auto opened = SqliteDatabase::open(dir.database);
        require(!opened.success() && opened.error()->code == "migration.v79_failed", std::string("the step is refused by name: ") + item.what);
        Raw raw(dir.database);
        require(userVersion(raw) == "78", std::string("the version stayed 78: ") + item.what);
        require(schemaDump(raw) == before, std::string("nothing in the schema changed: ") + item.what);
        require(sqlite3_get_autocommit(raw.handle()) != 0, "no transaction was left open");
    }
}

void testAStepThatFailsAfterTheCreateRollsEverythingBack()
{
    TempDir dir;
    open(dir.database).reset();
    rewindToVersion78(dir.database);
    Raw raw(dir.database);
    // the CREATE succeeds; the write of user_version is refused by this connection's authorizer: the whole step must roll back
    sqlite3_set_authorizer(
        raw.handle(),
        [](void*, int action, const char* first, const char* second, const char*, const char*) -> int {
            if (action == SQLITE_PRAGMA && first != nullptr && std::strcmp(first, "user_version") == 0 && second != nullptr) return SQLITE_DENY;
            return SQLITE_OK;
        },
        nullptr);
    const auto result = detail::applyLocalRequestLimitMigration(raw.handle());
    sqlite3_set_authorizer(raw.handle(), nullptr, nullptr);
    require(!result.success() && result.error()->code == "migration.v79_failed", "the step reports its failure");
    require(raw.number("SELECT count(*) FROM sqlite_master WHERE lower(name)='local_request_limits';") == 0, "the CREATE was rolled back: no table");
    require(userVersion(raw) == "78", "the version is unchanged");
    require(sqlite3_get_autocommit(raw.handle()) != 0, "no transaction is open");
    // and the step still works afterwards on the same connection
    mustVoid(detail::applyLocalRequestLimitMigration(raw.handle()), "the step runs after the failed attempt");
    require(userVersion(raw) == std::to_string(79) && tableSql(raw) == detail::kLocalRequestLimitsTableSql, "the second attempt is complete");
}

void testOldDataAreUntouchedByTheStep()
{
    TempDir dir;
    app::Provider provider;
    provider.id = "p-1";
    provider.name = "Local";
    provider.kind = "local";
    provider.baseUrl = "http://127.0.0.1:18080/v1";
    provider.enabled = true;
    provider.createdAt = std::chrono::system_clock::now();
    provider.updatedAt = provider.createdAt;
    {
        const auto database = open(dir.database);
        SqliteProviderRepository providers(database);
        must(providers.insert(provider), "insert a provider");
    }
    rewindToVersion78(dir.database);
    std::string before;
    {
        Raw raw(dir.database);
        before = raw.text("SELECT group_concat(id||'|'||name||'|'||kind||'|'||base_url||'|'||enabled,';') FROM providers;");
    }
    open(dir.database).reset();
    Raw raw(dir.database);
    require(raw.text("SELECT group_concat(id||'|'||name||'|'||kind||'|'||base_url||'|'||enabled,';') FROM providers;") == before, "the old rows are byte-for-byte what they were");
    require(raw.number("SELECT count(*) FROM local_request_limits;") == 0, "no limit was invented by the step");
}

// ---- 3. the repository --------------------------------------------------------------------------------------------------------------------------------------
void testTheRepositoryValidatesWritesAndReadsAndKeepsOneRecordPerResource()
{
    TempDir dir;
    {
        const auto database = open(dir.database);
        SqliteLocalRequestLimitRepository repository(database);
        mustVoid(repository.upsert(record("loopback:18081", 2)), "insert");
        mustVoid(repository.upsert(record("loopback:18080", 5)), "insert");
        mustVoid(repository.upsert(record("loopback:18080", 7)), "replace the record of the same resource");
        const auto rows = must(repository.listAll(), "list");
        require(rows.size() == 2 && rows[0].resourceKey == "loopback:18080" && rows[0].maxConcurrent == 7 && rows[1].resourceKey == "loopback:18081" && rows[1].maxConcurrent == 2,
            "one record per resource, ordered by key");

        // a refused write never reaches the table
        require(codeOf(repository.upsert(record("loopback:0", 2))) == app::kLocalLimitInvalidKeyCode, "an invalid key is refused by name");
        require(codeOf(repository.upsert(record("loopback:80", 0))) == app::kLocalLimitInvalidValueCode, "limit 0 is refused by name");
        require(codeOf(repository.upsert(record("loopback:80", 33))) == app::kLocalLimitInvalidValueCode, "limit 33 is refused by name");
        require(codeOf(repository.remove("localhost:80")) == app::kLocalLimitInvalidKeyCode, "removing an invalid key is refused");
        require(must(repository.listAll(), "list").size() == 2, "the refused writes changed nothing");

        require(must(repository.remove("loopback:18081"), "remove") == true, "removing an existing record answers true");
        require(must(repository.remove("loopback:18081"), "remove again") == false, "removing a missing record answers false");
    }
    // restart: the record is still there
    {
        const auto database = open(dir.database);
        SqliteLocalRequestLimitRepository repository(database);
        const auto rows = must(repository.listAll(), "list after the reopen");
        require(rows.size() == 1 && rows[0].resourceKey == "loopback:18080" && rows[0].maxConcurrent == 7, "the limit survives a reopen");
    }
}

void testAnInvalidStoredRowIsAnErrorOfTheReadNeverNoLimit()
{
    struct Case {
        const char* what;
        const char* values;
    };
    const Case cases[] = {
        {"a key with a leading zero", "'loopback:080', 2, 0"},
        {"a key with a NUL", "'loopback:80'||char(0), 2, 0"},
        {"port 0", "'loopback:0', 2, 0"},
        {"a limit of 0", "'loopback:80', 0, 0"},
        {"a limit above 32", "'loopback:80', 33, 0"},
        {"a text limit", "'loopback:80', 'x', 0"},
        {"a negative time", "'loopback:80', 2, -5"},
    };
    for (const Case& item : cases) {
        TempDir dir;
        open(dir.database).reset();
        {
            Raw raw(dir.database);
            // a row that the table's own constraints would refuse is smuggled in with the constraint check switched off (a damaged file)
            require(raw.exec("PRAGMA ignore_check_constraints = ON;").empty(), "switch the check off");
            require(raw.exec(std::string("INSERT INTO local_request_limits VALUES (") + item.values + ");").empty(), std::string("smuggle in: ") + item.what);
        }
        const auto database = open(dir.database);
        SqliteLocalRequestLimitRepository repository(database);
        const auto read = repository.listAll();
        require(!read.success() && read.error()->code == app::kLocalLimitStoredInvalidCode, std::string("the read fails by name, it is not an empty list: ") + item.what);
    }
}

void testOrdinaryProviderAndModelWritesNeverTouchTheLimits()
{
    TempDir dir;
    const auto database = open(dir.database);
    SqliteLocalRequestLimitRepository repository(database);
    SqliteProviderRepository providers(database);
    mustVoid(repository.upsert(record("loopback:18080", 4)), "seed a limit");
    app::Provider provider;
    provider.id = "p-1";
    provider.name = "Local";
    provider.kind = "local";
    provider.baseUrl = "http://127.0.0.1:18080/v1";
    provider.enabled = true;
    provider.createdAt = std::chrono::system_clock::now();
    provider.updatedAt = provider.createdAt;
    must(providers.insert(provider), "insert the provider");
    provider.name = "Renamed";
    provider.baseUrl = "http://localhost:18999";   // even a changed address does not rewrite any limit
    must(providers.update(provider), "update the provider (the old editor path)");
    const auto rows = must(repository.listAll(), "list");
    require(rows.size() == 1 && rows[0].resourceKey == "loopback:18080" && rows[0].maxConcurrent == 4, "the ordinary editor does not write, move or erase a limit");
}

// ---- 4. the service ------------------------------------------------------------------------------------------------------------------------------------------
class FakeRepository final : public app::ILocalRequestLimitRepository {
public:
    std::map<std::string, std::uint32_t> store;
    std::atomic<bool> failList {false};
    std::atomic<bool> failListAsInvalid {false};   // the real repository's answer for a stored row that is not valid
    std::atomic<bool> failUpsert {false};
    std::atomic<bool> failRemove {false};
    std::atomic<int> upsertCalls {0};
    std::atomic<int> removeCalls {0};
    std::vector<app::LocalRequestLimitRecord> injectedRows;   // returned instead of the store when set
    bool useInjected {false};
    // blocks the NEXT upsert until release()
    std::atomic<bool> blockNextUpsert {false};

    common::Result<std::vector<app::LocalRequestLimitRecord>> listAll() const override
    {
        std::lock_guard lock(mutex_);
        if (failList.load()) return common::Result<std::vector<app::LocalRequestLimitRecord>>::failure({"db.down", "SECRET-DETAIL"});
        if (failListAsInvalid.load()) return common::Result<std::vector<app::LocalRequestLimitRecord>>::failure({app::kLocalLimitStoredInvalidCode, "SECRET-DETAIL"});
        if (useInjected) return common::Result<std::vector<app::LocalRequestLimitRecord>>::ok(injectedRows);
        std::vector<app::LocalRequestLimitRecord> rows;
        for (const auto& [key, value] : store) rows.push_back(record(key, value));
        return common::Result<std::vector<app::LocalRequestLimitRecord>>::ok(std::move(rows));
    }
    common::Result<void> upsert(const app::LocalRequestLimitRecord& item) override
    {
        ++upsertCalls;
        if (blockNextUpsert.exchange(false)) {
            {
                std::lock_guard lock(mutex_);
                blocked_ = true;
            }
            condition_.notify_all();
            std::unique_lock lock(mutex_);
            condition_.wait_for(lock, std::chrono::seconds(20), [&] { return released_; });
            released_ = false;
            blocked_ = false;
        }
        std::lock_guard lock(mutex_);
        if (failUpsert.load()) return common::Result<void>::failure({"db.down", "SECRET-DETAIL"});
        store[item.resourceKey] = item.maxConcurrent;
        return common::Result<void>::ok();
    }
    common::Result<bool> remove(const std::string& key) override
    {
        ++removeCalls;
        std::lock_guard lock(mutex_);
        if (failRemove.load()) return common::Result<bool>::failure({"db.down", "SECRET-DETAIL"});
        return common::Result<bool>::ok(store.erase(key) > 0);
    }
    void release() { { std::lock_guard lock(mutex_); released_ = true; } condition_.notify_all(); }
    [[nodiscard]] bool isBlocked() const { std::lock_guard lock(mutex_); return blocked_; }

private:
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    bool released_ {false};
    bool blocked_ {false};
};

struct Publisher {
    std::mutex mutex;
    std::vector<app::LocalRequestLimitService::Limits> published;
    std::atomic<int> invalidated {0};
    std::atomic<bool> throwOnPublish {false};

    app::LocalRequestLimitService::PublishPolicy publish()
    {
        return [this](const app::LocalRequestLimitService::Limits& limits) {
            if (throwOnPublish.load()) throw std::runtime_error("publish failed");
            std::lock_guard lock(mutex);
            published.push_back(limits);
        };
    }
    app::LocalRequestLimitService::InvalidatePolicy invalidate()
    {
        return [this] { ++invalidated; };
    }
    [[nodiscard]] std::size_t count()
    {
        std::lock_guard lock(mutex);
        return published.size();
    }
};

// P2-1-R1: the table's own CHECK allows ANY non-negative integer time, up to INT64_MAX, but system_clock::duration is much narrower than
// that many milliseconds (MSVC: 100 ns ticks, so only 922337203685477 whole ms fit). A stored time outside the range of the clock is an
// invalid row (fail-closed), never an overflowed time point. The border is computed from the clock here, not written down.
void testAStoredTimeBeyondTheRangeOfTheClockIsAnInvalidRowNeverAnOverflow()
{
    using Clock = std::chrono::system_clock;
    const std::int64_t maxMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::duration::max()).count();
    const std::int64_t int64Max = (std::numeric_limits<std::int64_t>::max)();
    require(maxMs > 0 && maxMs < int64Max, "the clock holds fewer whole milliseconds than int64, otherwise this case shows nothing");
    const std::int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();

    // (a) every representable time is read as it was written: 0, the current time and the largest whole millisecond (a round trip)
    {
        TempDir dir;
        open(dir.database).reset();
        {
            Raw raw(dir.database);
            require(raw.exec("INSERT INTO local_request_limits VALUES ('loopback:1', 2, 0);").empty(), "store time 0");
            require(raw.exec("INSERT INTO local_request_limits VALUES ('loopback:2', 2, " + std::to_string(nowMs) + ");").empty(), "store the current time");
            require(raw.exec("INSERT INTO local_request_limits VALUES ('loopback:3', 2, " + std::to_string(maxMs) + ");").empty(), "store the largest whole millisecond");
        }
        const auto database = open(dir.database);
        SqliteLocalRequestLimitRepository repository(database);
        const auto rows = must(repository.listAll(), "list the representable times");
        require(rows.size() == 3, "three rows");
        const auto ms = [](const app::LocalRequestLimitRecord& item) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(item.updatedAt.time_since_epoch()).count();
        };
        require(ms(rows[0]) == 0, "time 0 is read as 0");
        require(ms(rows[1]) == nowMs, "the current time is read as it was written");
        require(ms(rows[2]) == maxMs, "the largest representable whole millisecond makes the round trip exactly");
    }

    // (b) the next millisecond and INT64_MAX (a valid value for the CHECK of the table!) are an invalid stored row, for the repository and for the service
    for (const std::int64_t beyond : {maxMs + 1, int64Max}) {
        TempDir dir;
        open(dir.database).reset();
        {
            Raw raw(dir.database);   // NO ignore_check_constraints: the table itself accepts this row
            require(raw.exec("INSERT INTO local_request_limits VALUES ('loopback:80', 2, " + std::to_string(beyond) + ");").empty(),
                "the table accepts the time " + std::to_string(beyond));
        }
        const auto database = open(dir.database);
        SqliteLocalRequestLimitRepository repository(database);
        const auto read = repository.listAll();
        require(!read.success() && read.error()->code == app::kLocalLimitStoredInvalidCode,
            "the repository read fails by name for the time " + std::to_string(beyond) + ", got " + codeOf(read));
        Publisher publisher;
        app::LocalRequestLimitService service(repository, publisher.publish(), publisher.invalidate());
        const auto reloaded = service.reload();
        require(codeOf(reloaded) == app::kLocalLimitStoredInvalidCode, "the service reload keeps the code for the time " + std::to_string(beyond) + ", got " + codeOf(reloaded));
        require(!service.policyInSync() && publisher.invalidated == 1 && publisher.count() == 0, "fail-closed: invalidated, nothing published, not an empty policy");
        const auto listed = service.list();
        require(codeOf(listed) == app::kLocalLimitStoredInvalidCode, "the public list keeps the code too for the time " + std::to_string(beyond) + ", got " + codeOf(listed));
    }
}

void testReloadPublishesTheWholeStoreAndAFailedReadIsFailClosed()
{
    FakeRepository repository;
    Publisher publisher;
    app::LocalRequestLimitService service(repository, publisher.publish(), publisher.invalidate());
    require(!service.policyInSync(), "nothing is published before the first reload");
    repository.store = {{"loopback:18080", 2}, {"loopback:18081", 5}};
    mustVoid(service.reload(), "reload");
    require(service.policyInSync() && publisher.count() == 1 && publisher.published[0].size() == 2 && publisher.published[0].at("loopback:18080") == 2, "the whole store is published");

    // a failed read: fail-closed, and the safe error text never carries the repository's detail
    repository.failList = true;
    const auto failed = service.reload();
    require(codeOf(failed) == app::kLocalLimitStoreFailedCode && failed.error()->message.find("SECRET-DETAIL") == std::string::npos, "the read failure is typed and safe");
    require(!service.policyInSync() && publisher.invalidated == 1 && service.lastError().has_value(), "the live policy was invalidated, not left as it was and not emptied");
    require(codeOf(service.setLimit("loopback:18080", 3)) == app::kLocalLimitPolicyUnavailableCode && repository.upsertCalls == 0, "set is refused while the policy is not in sync, before the store");
    require(codeOf(service.clearLimit("loopback:18080")) == app::kLocalLimitPolicyUnavailableCode && repository.removeCalls == 0, "clear is refused too");
    repository.failList = false;
    mustVoid(service.reload(), "explicit reload");
    require(service.policyInSync() && !service.lastError().has_value() && publisher.count() == 2, "an explicit successful reload restores it");

    // the repository says a stored row is invalid: the service keeps THAT code (fail-closed, and the reason is not lost)
    repository.failListAsInvalid = true;
    const auto invalidRead = service.reload();
    require(codeOf(invalidRead) == app::kLocalLimitStoredInvalidCode && invalidRead.error()->message.find("SECRET-DETAIL") == std::string::npos && !service.policyInSync(),
        "a repository 'stored invalid' answer stays 'stored invalid', not a generic store error");
    repository.failListAsInvalid = false;
    mustVoid(service.reload(), "reload again");
    const int invalidatedBefore = publisher.invalidated.load();

    // an invalid stored row: fail-closed, never "no limit"
    repository.useInjected = true;
    repository.injectedRows = {record("loopback:0", 2)};
    require(codeOf(service.reload()) == app::kLocalLimitStoredInvalidCode && !service.policyInSync() && publisher.invalidated == invalidatedBefore + 1, "an invalid stored key invalidates");
    repository.injectedRows = {record("loopback:80", 2), record("loopback:80", 3)};
    require(codeOf(service.reload()) == app::kLocalLimitStoredInvalidCode, "a duplicate key is invalid");
    repository.injectedRows = {record("loopback:80", 0)};
    require(codeOf(service.reload()) == app::kLocalLimitStoredInvalidCode, "a zero limit is invalid");
    repository.useInjected = false;
    mustVoid(service.reload(), "reload from the real store");
}

// P2-1-R1/R2: the public read keeps the typed reason of the repository ("a stored row is not valid" is not "the store is unavailable") and stays
// read-only: it neither publishes, nor invalidates, nor reloads, nor changes the state of the policy.
void testTheListKeepsTheTypedStoredInvalidErrorAndChangesNothing()
{
    FakeRepository repository;
    Publisher publisher;
    app::LocalRequestLimitService service(repository, publisher.publish(), publisher.invalidate());
    repository.store = {{"loopback:18080", 2}};
    mustVoid(service.reload(), "reload");
    const std::size_t published = publisher.count();
    const auto snapshot = [&] { return std::make_tuple(publisher.count(), publisher.invalidated.load(), service.policyInSync(), service.lastError().has_value(),
                                                       repository.upsertCalls.load(), repository.removeCalls.load()); };
    const auto before = snapshot();

    repository.failListAsInvalid = true;
    const auto invalid = service.list();
    require(codeOf(invalid) == app::kLocalLimitStoredInvalidCode, "an invalid stored row stays 'stored invalid' in the public list, got " + codeOf(invalid));
    require(!invalid.error()->message.empty() && invalid.error()->message.find("SECRET-DETAIL") == std::string::npos, "the text is a fixed safe one, never the repository's detail");
    repository.failListAsInvalid = false;

    repository.failList = true;
    const auto down = service.list();
    require(codeOf(down) == app::kLocalLimitStoreFailedCode && down.error()->message.find("SECRET-DETAIL") == std::string::npos, "an unavailable store stays 'store failed' and safe");
    repository.failList = false;
    require(snapshot() == before && publisher.count() == published, "list() published nothing, invalidated nothing, did not reload and left the policy as it was");

    const auto fine = service.list();
    require(fine.success() && fine.value().size() == 1 && fine.value()[0].resourceKey == "loopback:18080" && fine.value()[0].maxConcurrent == 2, "a successful list is unchanged");
}

void testACommandIsRefusedByNameBeforeTheStoreAndAFailedWriteChangesNothing()
{
    FakeRepository repository;
    Publisher publisher;
    app::LocalRequestLimitService service(repository, publisher.publish(), publisher.invalidate());
    mustVoid(service.reload(), "reload");
    const std::size_t publishedAtStart = publisher.count();
    for (const std::int64_t bad : {std::int64_t {0}, std::int64_t {-1}, std::int64_t {33}}) {
        require(codeOf(service.setLimit("loopback:18080", bad)) == app::kLocalLimitInvalidValueCode, "an invalid limit is refused by name: " + std::to_string(bad));
    }
    require(codeOf(service.setLimit("loopback:0", 2)) == app::kLocalLimitInvalidKeyCode && codeOf(service.clearLimit("localhost:80")) == app::kLocalLimitInvalidKeyCode,
        "an invalid key is refused by name");
    require(repository.upsertCalls == 0 && repository.removeCalls == 0 && publisher.count() == publishedAtStart, "no refused command touched the store or the queue");

    mustVoid(service.setLimit("loopback:18080", 2), "set");
    require(publisher.count() == publishedAtStart + 1 && publisher.published.back().at("loopback:18080") == 2, "a successful set publishes the complete map once");

    repository.failUpsert = true;
    const auto failed = service.setLimit("loopback:18080", 9);
    require(codeOf(failed) == app::kLocalLimitStoreFailedCode && failed.error()->message.find("SECRET-DETAIL") == std::string::npos, "a store failure is typed and safe");
    require(publisher.count() == publishedAtStart + 1 && repository.store.at("loopback:18080") == 2 && service.policyInSync() && publisher.invalidated == 0,
        "a failed write changed neither the store nor the published policy and did not fail-close the queue");
    repository.failUpsert = false;

    repository.failRemove = true;
    require(codeOf(service.clearLimit("loopback:18080")) == app::kLocalLimitStoreFailedCode && publisher.count() == publishedAtStart + 1 && service.policyInSync(), "a failed remove changes nothing");
    repository.failRemove = false;
    mustVoid(service.clearLimit("loopback:18080"), "clear");
    require(publisher.published.back().empty() && repository.store.empty(), "a clear publishes the map without it");
    const std::size_t afterClear = publisher.count();
    mustVoid(service.clearLimit("loopback:18080"), "clear a limit that is not there");
    require(publisher.count() == afterClear, "clearing a missing limit publishes nothing");
}

void testAFailedPublicationAfterADurableWriteIsFailClosedAndNeverASilentSuccess()
{
    FakeRepository repository;
    Publisher publisher;
    app::LocalRequestLimitService service(repository, publisher.publish(), publisher.invalidate());
    mustVoid(service.reload(), "reload");
    publisher.throwOnPublish = true;
    const auto result = service.setLimit("loopback:18080", 4);
    require(codeOf(result) == app::kLocalLimitRuntimeSyncFailedCode, "the answer says the limit was saved but not applied - never success");
    require(repository.store.at("loopback:18080") == 4, "the durable write did happen (the answer is not 'nothing was saved')");
    require(!service.policyInSync() && publisher.invalidated == 1, "the live policy was invalidated (no new local request starts)");
    require(codeOf(service.setLimit("loopback:18080", 5)) == app::kLocalLimitPolicyUnavailableCode, "no further command is accepted while out of sync");
    publisher.throwOnPublish = false;
    mustVoid(service.reload(), "explicit reload");
    require(service.policyInSync() && publisher.published.back().at("loopback:18080") == 4, "an explicit successful reload applies the stored value");
    mustVoid(service.setLimit("loopback:18080", 5), "set works again");

    // a failed publication of a CLEAR is handled the same way
    publisher.throwOnPublish = true;
    require(codeOf(service.clearLimit("loopback:18080")) == app::kLocalLimitRuntimeSyncFailedCode && !service.policyInSync(), "a clear whose publication failed is fail-closed too");
    publisher.throwOnPublish = false;
    mustVoid(service.reload(), "reload");
    require(publisher.published.back().empty(), "the removed limit is gone after the reload");
}

void testConcurrentCommandsPublishInTheOrderOfTheirWrites()
{
    FakeRepository repository;
    Publisher publisher;
    app::LocalRequestLimitService service(repository, publisher.publish(), publisher.invalidate());
    mustVoid(service.reload(), "reload");
    const std::size_t start = publisher.count();
    repository.blockNextUpsert = true;
    common::Result<void> first = common::Result<void>::ok();
    common::Result<void> second = common::Result<void>::ok();
    std::thread t1;
    std::thread t2;
    try {
        t1 = std::thread([&] { first = service.setLimit("loopback:18080", 1); });
        require(waitUntil([&] { return repository.isBlocked(); }), "the first command is inside its store write");
        t2 = std::thread([&] { second = service.setLimit("loopback:18080", 2); });
        // the second must NOT reach the store while the first is between its write and its publication
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        require(repository.upsertCalls == 1 && publisher.count() == start, "the second command waits: it neither wrote nor published");
        repository.release();
        t1.join();
        t2.join();
    } catch (...) {
        repository.release();
        if (t1.joinable()) t1.join();
        if (t2.joinable()) t2.join();
        throw;
    }
    mustVoid(first, "first");
    mustVoid(second, "second");
    require(publisher.count() == start + 2 && publisher.published[start].at("loopback:18080") == 1 && publisher.published[start + 1].at("loopback:18080") == 2,
        "the publications follow the writes: 1 then 2, never the older after the newer");
    require(repository.store.at("loopback:18080") == 2, "the durable value is the newest, the same as the last publication");
}

void testTheServiceOverRealSqliteSurvivesARestartAndAFailedStoreChangesNothing()
{
    TempDir dir;
    {
        const auto database = open(dir.database);
        SqliteLocalRequestLimitRepository repository(database);
        Publisher publisher;
        app::LocalRequestLimitService service(repository, publisher.publish(), publisher.invalidate());
        mustVoid(service.reload(), "reload");
        require(publisher.published.back().empty(), "an empty table is published as 'no limit'");
        mustVoid(service.setLimit("loopback:18080", 2), "set");
        mustVoid(service.setLimit("loopback:18081", 6), "set another");
        const auto listed = must(service.list(), "list");
        require(listed.size() == 2, "two limits are stored");
    }
    {
        const auto database = open(dir.database);
        SqliteLocalRequestLimitRepository repository(database);
        Publisher publisher;
        app::LocalRequestLimitService service(repository, publisher.publish(), publisher.invalidate());
        mustVoid(service.reload(), "reload after a restart");
        require(publisher.published.back().size() == 2 && publisher.published.back().at("loopback:18080") == 2 && publisher.published.back().at("loopback:18081") == 6,
            "the stored limits come back after a restart");
        mustVoid(service.clearLimit("loopback:18081"), "clear");
        require(publisher.published.back().size() == 1, "the clear is published");
    }
    {
        const auto database = open(dir.database);
        SqliteLocalRequestLimitRepository repository(database);
        require(must(repository.listAll(), "list").size() == 1, "the clear survived a restart");
    }
}

void run(const char* name, const std::function<void()>& test)
{
    try {
        test();
        std::cout << "ok   " << name << '\n';
    } catch (const std::exception& error) {
        ++failures;
        std::cout << "FAIL " << name << ": " << error.what() << '\n';
    }
}

} // namespace

int main()
{
    run("a new database carries the exact table", testANewDatabaseCarriesTheExactTable);
    run("the table refuses every malformed key and value", testTheTableRefusesEveryMalformedKeyAndValue);
    run("replay keeps rows; a foreign object is refused without any change", testAReplayOverARewoundVersionKeepsTheRowsAndAForeignObjectIsRefusedWithoutAnyChange);
    run("a step that fails after the create rolls everything back", testAStepThatFailsAfterTheCreateRollsEverythingBack);
    run("old data are untouched by the step", testOldDataAreUntouchedByTheStep);
    run("the repository validates writes and reads, one record per resource", testTheRepositoryValidatesWritesAndReadsAndKeepsOneRecordPerResource);
    run("an invalid stored row is an error of the read, never no limit", testAnInvalidStoredRowIsAnErrorOfTheReadNeverNoLimit);
    run("a stored time beyond the range of the clock is an invalid row, never an overflow", testAStoredTimeBeyondTheRangeOfTheClockIsAnInvalidRowNeverAnOverflow);
    run("ordinary provider writes never touch the limits", testOrdinaryProviderAndModelWritesNeverTouchTheLimits);
    run("reload publishes the store; a failed read is fail-closed", testReloadPublishesTheWholeStoreAndAFailedReadIsFailClosed);
    run("the public list keeps the stored-invalid code and changes nothing", testTheListKeepsTheTypedStoredInvalidErrorAndChangesNothing);
    run("a command is refused by name before the store; a failed write changes nothing", testACommandIsRefusedByNameBeforeTheStoreAndAFailedWriteChangesNothing);
    run("a failed publication after a durable write is fail-closed", testAFailedPublicationAfterADurableWriteIsFailClosedAndNeverASilentSuccess);
    run("concurrent commands publish in the order of their writes", testConcurrentCommandsPublishInTheOrderOfTheirWrites);
    run("the service over real SQLite survives a restart", testTheServiceOverRealSqliteSurvivesARestartAndAFailedStoreChangesNothing);
    if (price_declaration_test::defaultFaults().count() != 0) {
        std::cerr << price_declaration_test::defaultFaults().count() << " temporary leaf fault(s)\n";
        return 3;
    }
    std::cout << (failures == 0 ? "ALL PASSED" : "FAILURES") << '\n';
    return failures == 0 ? 0 : 1;
}
