// L4-h A1: schema step 76 (models.agent_tool_admission), the atomic grant/revoke and the byte-preserving read, on the tests' OWN temporary
// SQLite files only (no owner database, no app, no Qt, no HTTP).
//
// The "version 75" database is a freshly migrated database from which ONLY the column of step 76 is removed again (ALTER TABLE DROP COLUMN)
// and whose user_version is rewound to 75 - the technique the step-74/75 tests use - after it was filled with rows that exercise every
// catalog column (four providers of every kind with a credential reference, five models with prices, a long-context tier, cache prices, a
// default model, an execution profile with assignments that reference models). Everything else in it is the shipped schema. The shape of the
// legacy models table is checked against a hand-written column list, not read from the source. A full dump (typeof + hex of every cell of
// every user table, plus every other schema object's SQL) taken BEFORE the upgrade is compared with the dump AFTER, and with the pre-migration
// copy, byte for byte.
//
// Every setup/Result/read/cleanup failure makes the process exit non-zero; the checks are throwing require()s (active under NDEBUG).

#include "SqliteModelAgentAdmissionMigration.hpp"
#include "SqliteSchema.hpp"

#include "ai/application/catalog/AgentToolAdmission.hpp"
#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/infrastructure/SqliteRepositories.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
namespace detail = ai::infrastructure::sqlite_detail;
namespace app = ai::application;
using ai::infrastructure::SqliteDatabase;
using ai::infrastructure::SqliteModelRepository;
using ai::infrastructure::SqliteOpenOptions;
using ai::infrastructure::SqliteProviderRepository;

int cleanupFailures = 0;

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
T must(const ai::common::Result<T>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code + " / " + result.error()->message);
    return result.value();
}

void mustVoid(const ai::common::Result<void>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code + " / " + result.error()->message);
}

template <typename T>
std::string codeOf(const ai::common::Result<T>& result)
{
    return result.success() ? std::string("<ok>") : result.error()->code;
}

std::string codeOf(const ai::common::Result<void>& result)
{
    return result.success() ? std::string("<ok>") : result.error()->code;
}

// A temporary root captured EXCLUSIVELY (the directory must not have existed) and removed at the end: only this leaf, and a failed
// removal is reported (and fails the process), never swallowed.
struct TempDir {
    fs::path root;
    fs::path database;
    TempDir()
    {
        static std::atomic<int> counter {0};
#ifdef _WIN32
        const long long pid = _getpid();
#else
        const long long pid = getpid();
#endif
        root = fs::temp_directory_path()
            / ("aio-a1-adm-" + std::to_string(pid) + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-"
               + std::to_string(counter.fetch_add(1)));
        if (!fs::create_directory(root)) throw std::runtime_error("the temporary root already existed: " + root.string());
        database = root / "state" / "orchestrator.sqlite3";
        fs::create_directories(database.parent_path());
    }
    ~TempDir()
    {
        std::error_code error;
        fs::remove_all(root, error);
        if (error || fs::exists(root)) {
            ++cleanupFailures;
            std::cerr << "CLEANUP FAILED: " << root.string() << " " << error.message() << '\n';
        }
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

std::string utf8(const fs::path& path)
{
    const auto text = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

// One raw SQLite connection to a file (read-only or read-write), closed on destruction.
class Raw {
public:
    explicit Raw(const fs::path& file, bool readOnly = false)
    {
        require(sqlite3_open_v2(utf8(file).c_str(), &handle_, readOnly ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE), nullptr) == SQLITE_OK,
            "raw open failed: " + file.string());
        sqlite3_busy_timeout(handle_, 5000);
    }
    ~Raw()
    {
        if (handle_ != nullptr) sqlite3_close_v2(handle_);
    }
    Raw(const Raw&) = delete;
    Raw& operator=(const Raw&) = delete;
    sqlite3* handle() const { return handle_; }

    // "" on success, the SQLite message otherwise.
    std::string exec(const std::string& sql) const
    {
        char* message = nullptr;
        const int rc = sqlite3_exec(handle_, sql.c_str(), nullptr, nullptr, &message);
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

    // Writes `bytes` (bound with their length, so a NUL stays in) into models.agent_tool_admission of `modelId`, as TEXT or as a BLOB.
    // Returns the SQLite result code and puts the message into `message`.
    int bindAdmission(const std::string& modelId, const std::string& bytes, bool asBlob, std::string& message) const
    {
        sqlite3_stmt* statement = nullptr;
        require(sqlite3_prepare_v2(handle_, "UPDATE models SET agent_tool_admission=?1 WHERE id=?2;", -1, &statement, nullptr) == SQLITE_OK,
            "prepare the admission write");
        if (asBlob) {
            require(sqlite3_bind_blob(statement, 1, bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT) == SQLITE_OK, "bind blob");
        } else {
            require(sqlite3_bind_text(statement, 1, bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT) == SQLITE_OK, "bind text");
        }
        require(sqlite3_bind_text(statement, 2, modelId.data(), static_cast<int>(modelId.size()), SQLITE_TRANSIENT) == SQLITE_OK, "bind id");
        int rc = sqlite3_step(statement);
        if (rc != SQLITE_DONE) message = sqlite3_errmsg(handle_);
        sqlite3_finalize(statement);
        return rc;
    }

    // The stored admission of a model as exact bytes (nullopt = no such row, or not TEXT: then `type` says what it is).
    std::optional<std::string> storedAdmission(const std::string& modelId, int& type) const
    {
        sqlite3_stmt* statement = nullptr;
        require(sqlite3_prepare_v2(handle_, "SELECT agent_tool_admission FROM models WHERE id=?1;", -1, &statement, nullptr) == SQLITE_OK,
            "prepare the admission read");
        require(sqlite3_bind_text(statement, 1, modelId.data(), static_cast<int>(modelId.size()), SQLITE_TRANSIENT) == SQLITE_OK, "bind id");
        std::optional<std::string> value;
        type = SQLITE_NULL;
        if (sqlite3_step(statement) == SQLITE_ROW) {
            type = sqlite3_column_type(statement, 0);
            const unsigned char* bytes = sqlite3_column_text(statement, 0);
            const int size = sqlite3_column_bytes(statement, 0);
            value = bytes != nullptr ? std::string(reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(size)) : std::string {};
        }
        sqlite3_finalize(statement);
        return value;
    }

private:
    sqlite3* handle_ {nullptr};
};

std::vector<std::string> namesIn(const fs::path& directory)
{
    std::vector<std::string> names;
    if (!fs::exists(directory)) return names;
    for (const auto& entry : fs::directory_iterator(directory)) names.push_back(entry.path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}

SqliteOpenOptions backupTo(const fs::path& directory)
{
    SqliteOpenOptions options;
    options.preMigrationBackupDirectory = directory;
    return options;
}

// ---- the legacy fixture and the full dump -------------------------------------------------------------------------------------

const char* kLegacyModelColumns =
    "id,provider_id,api_model_id,display_name,context_window_tokens,max_output_tokens,input_price_micros_per_million_tokens,"
    "output_price_micros_per_million_tokens,enabled,is_default,created_at_ms,updated_at_ms,cache_write_price_micros_per_million_tokens,"
    "cache_read_price_micros_per_million_tokens,long_context_threshold_input_tokens,long_context_input_price_micros_per_million_tokens,"
    "long_context_output_price_micros_per_million_tokens,long_context_cache_write_price_micros_per_million_tokens,"
    "long_context_cache_read_price_micros_per_million_tokens,cache_write_one_hour_price_micros_per_million_tokens,"
    "long_context_cache_write_one_hour_price_micros_per_million_tokens";

std::string modelColumnList(const Raw& raw)
{
    return raw.text("SELECT group_concat(name,',') FROM (SELECT name FROM pragma_table_xinfo('models') ORDER BY cid);");
}

// Every cell of every user table (typeof + hex, in rowid order) and the SQL of every other schema object. `skipModelColumn` leaves one
// models column out (the new one), so a legacy dump and an upgraded dump are comparable.
std::string dumpDatabase(const fs::path& file, const std::string& skipModelColumn = {})
{
    Raw raw(file, true);
    std::string dump;
    std::vector<std::string> tables;
    {
        sqlite3_stmt* statement = nullptr;
        require(sqlite3_prepare_v2(raw.handle(), "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%' ORDER BY name;", -1,
                    &statement, nullptr) == SQLITE_OK, "list the tables");
        while (sqlite3_step(statement) == SQLITE_ROW) tables.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0)));
        sqlite3_finalize(statement);
    }
    for (const std::string& table : tables) {
        std::vector<std::string> columns;
        sqlite3_stmt* statement = nullptr;
        require(sqlite3_prepare_v2(raw.handle(), ("SELECT name FROM pragma_table_info('" + table + "') ORDER BY cid;").c_str(), -1, &statement, nullptr)
                == SQLITE_OK, "list the columns of " + table);
        while (sqlite3_step(statement) == SQLITE_ROW) {
            const std::string name = reinterpret_cast<const char*>(sqlite3_column_text(statement, 0));
            if (table == "models" && name == skipModelColumn) continue;
            columns.push_back(name);
        }
        sqlite3_finalize(statement);
        std::string expression;
        for (const std::string& column : columns) {
            expression += (expression.empty() ? "" : "||'|'||") + std::string("typeof(\"") + column + "\")||':'||hex(\"" + column + "\")";
        }
        dump += "#" + table + "\n"
            + raw.text("SELECT ifnull(group_concat(r, char(10)),'') FROM (SELECT " + expression + " AS r FROM \"" + table + "\" ORDER BY rowid);") + "\n";
    }
    dump += "#objects\n"
        + raw.text("SELECT ifnull(group_concat(type||'|'||name||'|'||tbl_name||'|'||ifnull(sql,''), char(10)),'') FROM "
                   "(SELECT * FROM sqlite_master WHERE name NOT LIKE 'sqlite_%' AND name <> 'models' ORDER BY type,name);");
    return dump;
}

// Rich catalog rows by raw SQL, in a CURRENT database (with the step-76 column present, all empty).
void seedCatalogRows(const fs::path& file)
{
    Raw raw(file);
    const std::string sql =
        "INSERT INTO providers(id,name,kind,base_url,enabled,credential_reference,created_at_ms,updated_at_ms) VALUES"
        "('p-local','Local Ollama','local','http://127.0.0.1:11434/v1',1,NULL,1000,1001),"
        "('p-compat','Compat','openai_compatible','http://localhost:8080/v1',1,'cred-compat',2000,2001),"
        "('p-openai','OpenAI','openai','https://api.openai.com',1,'cred-openai',3000,3001),"
        "('p-anthropic','Anthropic','anthropic','https://api.anthropic.com',0,'cred-anthropic',4000,4001);"
        "INSERT INTO models(" + std::string(kLegacyModelColumns) + ") VALUES"
        "('m-local','p-local','qwen3:8b','Qwen 3',32768,4096,0,0,1,1,1100,1101,0,0,0,0,0,0,0,0,0),"
        "('m-local2','p-local','llama3.1:8b','Llama 3.1',131072,8192,11,22,0,0,1200,1201,33,44,0,0,0,0,0,0,0),"
        "('m-compat','p-compat','vendor/model-x','Model X',200000,16000,1500000,6000000,1,1,2100,2101,1875000,150000,128000,2500000,9000000,3125000,250000,3000000,5000000),"
        "('m-openai','p-openai','gpt-test','GPT Test',400000,128000,1250000,10000000,1,1,3100,3101,0,125000,0,0,0,0,0,0,0),"
        "('m-anthropic','p-anthropic','claude-test','Claude Test',200000,64000,3000000,15000000,1,0,4100,4101,3750000,300000,0,0,0,0,0,6000000,0);"
        "INSERT INTO execution_profiles(id,name,workflow_id,enabled,is_default,created_at_ms,updated_at_ms) VALUES('profile-1','Profile','wf',1,1,5000,5001);"
        "INSERT INTO execution_profile_assignments(profile_id,stage_type,provider_id,model_id,timeout_ms) VALUES"
        "('profile-1','architect','p-compat','m-compat',60000),('profile-1','implementation','p-local','m-local',90000);";
    const std::string failed = raw.exec(sql);
    require(failed.empty(), "could not seed the catalog rows: " + failed);
}

// The HAND-WRITTEN models columns that exist BEFORE step 76 (what a really released version-75 database has: this exact list, in this order).
const char* kPreStep76ModelColumns =
    "id,provider_id,api_model_id,display_name,context_window_tokens,max_output_tokens,input_price_micros_per_million_tokens,"
    "output_price_micros_per_million_tokens,enabled,is_default,created_at_ms,updated_at_ms,cache_write_price_micros_per_million_tokens,"
    "cache_read_price_micros_per_million_tokens,long_context_threshold_input_tokens,long_context_input_price_micros_per_million_tokens,"
    "long_context_output_price_micros_per_million_tokens,long_context_cache_write_price_micros_per_million_tokens,"
    "long_context_cache_read_price_micros_per_million_tokens,cache_write_one_hour_price_micros_per_million_tokens,"
    "long_context_cache_write_one_hour_price_micros_per_million_tokens";

// L2-1: the "version 75" fixture below is RECONSTRUCTED from the current database by removing only the step-76 column, so it keeps the column
// that the LATER step 78 added (models.price_declaration, TEXT NOT NULL DEFAULT 'unspecified'; it does not reference agent_tool_admission, so
// it survives the DROP). This is NOT the shape of a released version-75 file - it is the pre-76 list plus the already present later column,
// written out by hand, and every expectation about the reconstructed fixture (and its pre-migration copy) uses exactly this list.
const std::string kExpectedLegacyModelColumns = std::string(kPreStep76ModelColumns) + ",price_declaration";

// A "version 75" database: a migrated database filled with rows, with ONLY the step-76 column removed and the version rewound (the later
// price_declaration column of step 78 stays, see above).
void makeV75Database(const fs::path& file, bool seed = true)
{
    {
        const auto created = SqliteDatabase::open(file);
        require(created.success(), "could not create the fixture database");
    }
    if (seed) seedCatalogRows(file);
    {
        Raw raw(file);
        const std::string dropped = raw.exec("ALTER TABLE models DROP COLUMN agent_tool_admission;");
        require(dropped.empty(), "could not remove the step-76 column: " + dropped);
        require(raw.exec("PRAGMA user_version = 75;").empty(), "could not rewind the version");
        require(raw.number("PRAGMA user_version;") == 75, "the fixture is at version 75");
        // The legacy shape is the HAND-WRITTEN list, never the migrated code's own constant.
        require(modelColumnList(raw) == kExpectedLegacyModelColumns,
            "the fixture's models table has exactly the pre-76 columns plus the retained later price_declaration: " + modelColumnList(raw));
        if (seed) {
            require(raw.number("SELECT count(*) FROM providers;") == 4 && raw.number("SELECT count(*) FROM models;") == 5, "the fixture has its rows");
            require(raw.number("SELECT count(*) FROM execution_profile_assignments;") == 2, "...and the profile assignments");
            require(raw.number("SELECT count(*) FROM models WHERE typeof(price_declaration)='text' AND price_declaration='unspecified';") == 5,
                "the retained later column holds Unspecified for every seeded model (rows with non-zero prices are not Free)");
        }
    }
}

// ---- the step ---------------------------------------------------------------------------------------------------------------------

void testASeededVersion75DatabaseUpgradesByteForByteAndTheCopyKeepsTheOldContent()
{
    require(detail::supportedSchemaVersion >= 76, "the supported schema version is not below this step's number (76); the step itself is checked through its own helper below");
    TempDir temp;
    makeV75Database(temp.database);
    const std::string before = dumpDatabase(temp.database);
    require(before.find("#models") != std::string::npos && before.find("#providers") != std::string::npos, "the dump sees the tables");
    require(before.size() > 2000, "the dump covers every table (not a stub)");
    const fs::path backups = temp.root / "backups";
    fs::path copy;
    {
        const auto opened = SqliteDatabase::open(temp.database, backupTo(backups));
        require(opened.success(), "the version-75 database must upgrade");
        const auto& info = opened.value()->preMigrationBackup();
        require(info.has_value() && info->fromVersion == 75 && info->toVersion == detail::supportedSchemaVersion, "the copy names version 75 and the latest supported version");
        copy = info->path;
    }
    {
        Raw rawCopy(copy, true);
        require(rawCopy.number("PRAGMA user_version;") == 75, "the copy stays at version 75");
        require(modelColumnList(rawCopy) == kExpectedLegacyModelColumns, "...without the new column (and with the retained price_declaration of the reconstruction)");
    }
    require(dumpDatabase(copy) == before, "the copy holds every legacy table and object byte for byte");

    Raw raw(temp.database, true);
    require(raw.number("PRAGMA user_version;") == detail::supportedSchemaVersion, "the working database is at the latest supported version");
    // ALTER TABLE ADD COLUMN appends: after the columns that exist in THIS reconstruction (the pre-76 list and the retained price_declaration).
    require(modelColumnList(raw) == kExpectedLegacyModelColumns + ",agent_tool_admission", "the new column is appended after every column of the reconstruction");
    require(dumpDatabase(temp.database, "agent_tool_admission") == before, "every prior cell of every table and every other object is byte for byte as before");
    require(raw.number("SELECT count(*) FROM models;") == 5, "no model was lost");
    require(raw.number("SELECT count(*) FROM models WHERE typeof(price_declaration)='text' AND price_declaration='unspecified';") == 5,
        "the retained price_declaration is still Unspecified for every model (the migration declared nobody Free)");
    require(raw.number("SELECT count(*) FROM models WHERE typeof(agent_tool_admission)='text' AND agent_tool_admission=''") == 5,
        "every existing model starts with the empty (not allowed) permission");
    require(raw.text("SELECT type||'|'||\"notnull\"||'|'||dflt_value||'|'||pk||'|'||hidden FROM pragma_table_xinfo('models') WHERE name='agent_tool_admission';")
            == "TEXT|1|''|0|0",
        "the column is TEXT NOT NULL DEFAULT '' and nothing else");
    const std::string tableSql = raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='models';");
    require(tableSql.find(detail::kModelAgentAdmissionColumnDefinition) != std::string::npos, "the stored table holds the step's exact column text (with its CHECK)");
    require(namesIn(backups).size() == 1, "exactly one copy was taken");

    // reopening a current database neither copies nor migrates again
    {
        const auto again = SqliteDatabase::open(temp.database, backupTo(backups));
        require(again.success() && !again.value()->preMigrationBackup().has_value(), "a current database is reopened without a copy");
    }
    require(namesIn(backups).size() == 1 && raw.number("PRAGMA user_version;") == detail::supportedSchemaVersion, "...and nothing changes");
}

void testANewDatabaseHasTheColumnAndTheStorageConstraint()
{
    TempDir temp;
    {
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success(), "a new database opens");
    }
    Raw raw(temp.database);
    require(raw.number("PRAGMA user_version;") == detail::supportedSchemaVersion, "a new database is at the latest supported version");
    // Step 76 appended its column to the pre-76 list; later steps (78: price_declaration) may add columns after it. This is not a claim that
    // agent_tool_admission is the LAST column of the latest schema.
    {
        const std::string columns = modelColumnList(raw);
        const std::string expectedPrefix = std::string(kPreStep76ModelColumns) + ",agent_tool_admission";
        require(columns.compare(0, expectedPrefix.size(), expectedPrefix) == 0
                && (columns.size() == expectedPrefix.size() || columns[expectedPrefix.size()] == ','),
            "the column follows the pre-76 list directly (only later steps' columns may come after it): " + columns);
    }
    require(raw.exec("INSERT INTO providers(id,name,kind,base_url,enabled,created_at_ms,updated_at_ms) VALUES('p','P','local','http://127.0.0.1:1',1,1,1);").empty(), "seed provider");
    require(raw.exec("INSERT INTO models(" + std::string(kLegacyModelColumns) + ") VALUES('m','p','a','A',0,0,0,0,1,0,1,1,0,0,0,0,0,0,0,0,0);").empty(), "seed model");
    // The storage constraint: TEXT, 0 or exactly 81 BYTES.
    std::string message;
    const std::string valid81 = "app_validated.v1:" + std::string(64, 'a');
    require(valid81.size() == 81, "the test token is 81 bytes");
    require(raw.bindAdmission("m", valid81, false, message) == SQLITE_DONE, "81 bytes of TEXT are accepted");
    require(raw.bindAdmission("m", valid81 + std::string("\0z", 2), false, message) != SQLITE_DONE, "a valid 81-byte prefix + NUL + suffix violates the byte constraint");
    require(raw.bindAdmission("m", std::string(80, 'a'), false, message) != SQLITE_DONE, "80 bytes");
    require(raw.bindAdmission("m", std::string(82, 'a'), false, message) != SQLITE_DONE, "82 bytes");
    require(raw.bindAdmission("m", valid81, true, message) != SQLITE_DONE, "a BLOB of 81 bytes (not TEXT)");
    require(raw.exec("UPDATE models SET agent_tool_admission=NULL WHERE id='m';") != "", "NULL");
    // 81 bytes made of FEWER characters (multi-byte UTF-8) are measured in bytes, not characters
    std::string multibyte;
    for (int i = 0; i < 27; ++i) multibyte += "\xE2\x82\xAC";   // 27 x 3 bytes = 81 bytes, 27 characters
    require(multibyte.size() == 81, "27 euro signs are 81 bytes");
    require(raw.bindAdmission("m", multibyte, false, message) == SQLITE_DONE, "81 BYTES count even when the text has 27 characters");
    require(raw.bindAdmission("m", std::string("\xE2\x82\xAC") + std::string(80, 'a'), false, message) != SQLITE_DONE, "83 bytes of 81 characters");
    int type = 0;
    require(raw.storedAdmission("m", type) == multibyte && type == SQLITE_TEXT, "the last accepted value is stored whole");
}

void testAForeignColumnAtVersion75IsRefusedUntouchedAndRolledBack()
{
    struct Foreign {
        const char* name;
        const char* ddl;   // planted into a version-75 database that does not have the step's column
    };
    const Foreign foreignColumns[] = {
        {"integer", "ALTER TABLE models ADD COLUMN agent_tool_admission INTEGER;"},
        {"text-without-the-check", "ALTER TABLE models ADD COLUMN agent_tool_admission TEXT NOT NULL DEFAULT '';"},
        {"text-another-default", "ALTER TABLE models ADD COLUMN agent_tool_admission TEXT NOT NULL DEFAULT 'x';"},
        {"nullable", "ALTER TABLE models ADD COLUMN agent_tool_admission TEXT DEFAULT '';"},
        {"other-case-and-type", "ALTER TABLE models ADD COLUMN Agent_Tool_Admission BLOB NOT NULL DEFAULT x'';"},
    };
    for (const Foreign& foreign : foreignColumns) {
        TempDir temp;
        makeV75Database(temp.database);
        require(Raw(temp.database).exec(foreign.ddl).empty(), std::string("plant the foreign column: ") + foreign.name);
        const std::string before = dumpDatabase(temp.database);
        const std::string schemaBefore = Raw(temp.database, true).text("SELECT sql FROM sqlite_master WHERE type='table' AND name='models';");
        const fs::path backups = temp.root / "backups";
        const auto opened = SqliteDatabase::open(temp.database, backupTo(backups));
        require(!opened.success() && opened.error()->code == "migration.v76_failed", std::string("a foreign column is refused with migration.v76_failed: ") + foreign.name);
        require(opened.error()->message.find("different definition") != std::string::npos, "...and the message says why");
        Raw raw(temp.database, true);
        require(raw.number("PRAGMA user_version;") == 75, std::string("the version stays 75: ") + foreign.name);
        require(dumpDatabase(temp.database) == before, std::string("every row and object is untouched: ") + foreign.name);
        require(raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='models';") == schemaBefore, "the column was not repaired or adopted");
        const auto names = namesIn(backups);
        require(names.size() == 1, "the verified copy of the refused upgrade is kept");
        Raw copy(backups / names.front(), true);
        require(copy.number("PRAGMA user_version;") == 75, "the copy is at 75");
    }
    // a missing models table is refused too
    {
        TempDir temp;
        Raw raw(temp.database);
        require(raw.exec("PRAGMA user_version = 75; CREATE TABLE unrelated(x);").empty(), "a database with no models table");
        const auto failed = detail::applyModelAgentAdmissionMigration(raw.handle());
        require(!failed.success() && failed.error()->code == "migration.v76_failed", "no models table: migration.v76_failed");
        require(raw.number("PRAGMA user_version;") == 75 && sqlite3_get_autocommit(raw.handle()) != 0, "...nothing changed and no transaction stays open");
    }
}

int denyUserVersionWrite(void*, int action, const char* argument1, const char* argument2, const char*, const char*)
{
    if (action == SQLITE_PRAGMA && argument1 != nullptr && std::string(argument1) == "user_version" && argument2 != nullptr) return SQLITE_DENY;
    return SQLITE_OK;
}

void testAFailureAfterTheAlterRollsTheWholeStepBack()
{
    TempDir temp;
    makeV75Database(temp.database);
    const std::string before = dumpDatabase(temp.database);
    const std::string schemaBefore = Raw(temp.database, true).text("SELECT sql FROM sqlite_master WHERE type='table' AND name='models';");
    {
        Raw raw(temp.database);
        // The ALTER succeeds INSIDE the step's transaction; the version write is then refused by an authorizer, so the step fails AFTER its
        // first change: everything must be rolled back, not half applied.
        require(sqlite3_set_authorizer(raw.handle(), denyUserVersionWrite, nullptr) == SQLITE_OK, "install the authorizer");
        const auto failed = detail::applyModelAgentAdmissionMigration(raw.handle());
        require(!failed.success() && failed.error()->code == "migration.v76_failed", "a failure after the ALTER is migration.v76_failed: " + codeOf(failed));
        require(sqlite3_set_authorizer(raw.handle(), nullptr, nullptr) == SQLITE_OK, "remove the authorizer");
        require(sqlite3_get_autocommit(raw.handle()) != 0, "no transaction stays open");
        require(raw.number("PRAGMA user_version;") == 75, "the version is still 75");
        require(modelColumnList(raw) == kExpectedLegacyModelColumns, "the column added inside the step is gone again");
        require(raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='models';") == schemaBefore, "the stored table definition is as before");
    }
    require(dumpDatabase(temp.database) == before, "every row and object is as before");
    // and the same database then upgrades normally
    {
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success(), "after the failed attempt the upgrade still succeeds");
    }
    require(Raw(temp.database, true).number("PRAGMA user_version;") == detail::supportedSchemaVersion, "...and ends at the latest supported version");
}

void testReplayOverTheStepsOwnColumnKeepsEveryValue()
{
    // A current database whose version is rewound (what the schema tests do for every older step) re-runs step 76 over its own exact column.
    TempDir temp;
    makeV75Database(temp.database);
    {
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success(), "upgrade");
    }
    const std::string token = "app_validated.v1:" + std::string(64, 'b');
    {
        Raw raw(temp.database);
        std::string message;
        require(raw.bindAdmission("m-local", token, false, message) == SQLITE_DONE, "put a stored permission in");
        require(raw.exec("PRAGMA user_version = 75;").empty(), "rewind the version");
    }
    const std::string before = dumpDatabase(temp.database);
    const std::string schemaBefore = Raw(temp.database, true).text("SELECT sql FROM sqlite_master WHERE type='table' AND name='models';");
    {
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success(), "a replay over the step's own exact column is accepted: " + (opened.success() ? std::string() : opened.error()->message));
    }
    Raw raw(temp.database, true);
    require(raw.number("PRAGMA user_version;") == detail::supportedSchemaVersion, "...and ends at the latest supported version");
    int type = 0;
    require(raw.storedAdmission("m-local", type) == token, "...and the stored permission is kept");
    require(dumpDatabase(temp.database) == before, "...with every cell byte for byte");
    require(raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='models';") == schemaBefore, "...and the table definition untouched");
}

// A1-R1: the definition text of the step's column is accepted ONLY as a top-level column of the stored CREATE TABLE. Each table below is
// written out by hand (never built with the helper under test); the real agent_tool_admission column has the same PRAGMA facts as the
// step's own (TEXT NOT NULL DEFAULT '') but NO CHECK, while the text of the step's definition sits somewhere that is not a column
// declaration. The step must refuse every one of them: migration.v76_failed, version 75, no open transaction, SQL and data untouched.
void testTheStepsDefinitionTextOutsideARealColumnIsNotAccepted()
{
    struct Decoy {
        const char* name;
        const char* ddl;
    };
    const Decoy decoys[] = {
        // the counterexample of section 73: inside the double-quoted NAME of another column
        {"double-quoted column name",
         R"sql(CREATE TABLE models(id TEXT PRIMARY KEY, agent_tool_admission TEXT NOT NULL DEFAULT '', "decoy,AGENT_TOOL_ADMISSION TEXT NOT NULL DEFAULT''CHECK(TYPEOF(AGENT_TOOL_ADMISSION)='text'AND(LENGTH(CAST(AGENT_TOOL_ADMISSION AS BLOB))=0 OR LENGTH(CAST(AGENT_TOOL_ADMISSION AS BLOB))=81)),tail" TEXT))sql"},
        // the same text inside a bracket-quoted name
        {"bracket-quoted column name",
         R"sql(CREATE TABLE models(id TEXT PRIMARY KEY, agent_tool_admission TEXT NOT NULL DEFAULT '', [decoy,AGENT_TOOL_ADMISSION TEXT NOT NULL DEFAULT''CHECK(TYPEOF(AGENT_TOOL_ADMISSION)='text'AND(LENGTH(CAST(AGENT_TOOL_ADMISSION AS BLOB))=0 OR LENGTH(CAST(AGENT_TOOL_ADMISSION AS BLOB))=81)),tail] TEXT))sql"},
        // inside a backtick-quoted name
        {"backtick-quoted column name",
         "CREATE TABLE models(id TEXT PRIMARY KEY, agent_tool_admission TEXT NOT NULL DEFAULT '', `decoy,AGENT_TOOL_ADMISSION TEXT NOT NULL DEFAULT''CHECK(TYPEOF(AGENT_TOOL_ADMISSION)='text'AND(LENGTH(CAST(AGENT_TOOL_ADMISSION AS BLOB))=0 OR LENGTH(CAST(AGENT_TOOL_ADMISSION AS BLOB))=81)),tail` TEXT)"},
        // inside a string literal (the DEFAULT of another column)
        {"string literal",
         R"sql(CREATE TABLE models(id TEXT PRIMARY KEY, agent_tool_admission TEXT NOT NULL DEFAULT '', other TEXT DEFAULT ',agent_tool_admission TEXT NOT NULL DEFAULT '''' CHECK(typeof(agent_tool_admission)=''text'' AND (length(CAST(agent_tool_admission AS BLOB))=0 OR length(CAST(agent_tool_admission AS BLOB))=81)),'))sql"},
        // inside a nested expression: a table-level CHECK (depth > 0)
        {"nested table check expression",
         R"sql(CREATE TABLE models(id TEXT PRIMARY KEY, agent_tool_admission TEXT NOT NULL DEFAULT '', CHECK(id <> ',agent_tool_admission TEXT NOT NULL DEFAULT '''' CHECK(typeof(agent_tool_admission)=''text'' AND (length(CAST(agent_tool_admission AS BLOB))=0 OR length(CAST(agent_tool_admission AS BLOB))=81)),')))sql"},
    };
    for (const Decoy& decoy : decoys) {
        TempDir temp;
        Raw raw(temp.database);
        const std::string set = raw.exec(std::string(decoy.ddl) + "; INSERT INTO models(id, agent_tool_admission) VALUES('m1','kept'); PRAGMA user_version = 75;");
        require(set.empty(), std::string("could not build the decoy table '") + decoy.name + "': " + set);
        // the real column has the facts of the step's own column, so only the stored text can tell them apart
        require(raw.text("SELECT type||'|'||\"notnull\"||'|'||dflt_value||'|'||pk||'|'||hidden FROM pragma_table_xinfo('models') WHERE name='agent_tool_admission';")
                == "TEXT|1|''|0|0",
            std::string("the decoy's real column has the step's PRAGMA facts: ") + decoy.name);
        const std::string schemaBefore = raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='models';");
        const auto result = detail::applyModelAgentAdmissionMigration(raw.handle());
        require(!result.success(), std::string("the step must refuse a definition text that is not a column declaration: ") + decoy.name);
        require(result.error()->code == "migration.v76_failed", std::string("...with migration.v76_failed: ") + decoy.name + " / " + result.error()->code);
        require(raw.number("PRAGMA user_version;") == 75, std::string("the version stays 75: ") + decoy.name);
        require(sqlite3_get_autocommit(raw.handle()) != 0, std::string("no transaction stays open: ") + decoy.name);
        require(raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='models';") == schemaBefore,
            std::string("the table definition is untouched: ") + decoy.name);
        require(raw.text("SELECT agent_tool_admission FROM models WHERE id='m1';") == "kept" && raw.number("SELECT count(*) FROM models;") == 1,
            std::string("the data is untouched: ") + decoy.name);
    }
}

// ---- the repository and the service on a real database -----------------------------------------------------------------------

struct Store {
    TempDir temp;
    std::shared_ptr<SqliteDatabase> database;
    std::unique_ptr<SqliteProviderRepository> providers;
    std::unique_ptr<SqliteModelRepository> models;
    std::unique_ptr<app::ProviderCatalogService> service;
    app::ProviderId providerId;
    app::ModelId modelId;

    explicit Store(const std::string& kind = "local", const std::string& baseUrl = "http://127.0.0.1:11434/v1")
    {
        database = must(SqliteDatabase::open(temp.database), "open the database");
        providers = std::make_unique<SqliteProviderRepository>(database);
        models = std::make_unique<SqliteModelRepository>(database);
        service = std::make_unique<app::ProviderCatalogService>(*providers, *models);
        providerId = must(service->createProvider({"Local", kind, baseUrl, true, std::nullopt}), "create the provider");
        app::CreateModelRequest request;
        request.providerId = providerId;
        request.apiModelId = "qwen3:8b";
        request.displayName = "Qwen 3";
        request.contextWindowTokens = 32768;
        request.maxOutputTokens = 4096;
        modelId = must(service->createModel(request), "create the model");
    }

    app::Model stored() const
    {
        const auto found = must(models->findById(modelId), "read the model");
        require(found.has_value(), "the model exists");
        return *found;
    }
    app::Provider storedProvider() const
    {
        const auto found = must(providers->findById(providerId), "read the provider");
        require(found.has_value(), "the provider exists");
        return *found;
    }
    app::AgentToolAdmissionGrant grantFor(const app::Provider& p, const app::Model& m) const
    {
        return {m.id, p.id, m.apiModelId, p.kind, p.baseUrl, must(app::buildAgentToolAdmissionToken(p, m), "build the token")};
    }
    app::AgentToolAdmissionState state() const { return app::evaluateAgentToolAdmission(storedProvider(), stored()).state; }
    std::string rawAdmission() const
    {
        Raw raw(temp.database, true);
        int type = 0;
        const auto value = raw.storedAdmission(modelId, type);
        require(value.has_value() && type == SQLITE_TEXT, "the stored admission is TEXT");
        return *value;
    }
};

app::UpdateModelRequest updateOf(const app::Model& m)
{
    app::UpdateModelRequest request;
    request.id = m.id;
    request.apiModelId = m.apiModelId;
    request.displayName = m.displayName;
    request.contextWindowTokens = m.contextWindowTokens;
    request.maxOutputTokens = m.maxOutputTokens;
    request.inputPriceMicrosPerMillionTokens = m.inputPriceMicrosPerMillionTokens;
    request.outputPriceMicrosPerMillionTokens = m.outputPriceMicrosPerMillionTokens;
    return request;
}

void testGrantAndRevokeThroughTheServiceAndTheColumnOwnership()
{
    Store store;
    require(store.stored().agentToolAdmission.empty() && store.state() == app::AgentToolAdmissionState::NotAdmitted, "a new model is not allowed");
    mustVoid(store.service->setModelAgentToolAdmission(store.modelId, true), "grant");
    const std::string token = must(app::buildAgentToolAdmissionToken(store.storedProvider(), store.stored()), "token");
    require(store.stored().agentToolAdmission == token && store.rawAdmission() == token && store.state() == app::AgentToolAdmissionState::Admitted,
        "the stored value is the token of the stored values");
    require(token.size() == 81, "the token is 81 bytes");
    const app::Model afterGrant = store.stored();
    require(afterGrant.enabled && !afterGrant.isDefault && afterGrant.displayName == "Qwen 3", "granting changed nothing else");

    // idempotent
    mustVoid(store.service->setModelAgentToolAdmission(store.modelId, true), "grant again");
    require(store.rawAdmission() == token, "granting the same tuple again stores the same token");
    // the grant does not touch timestamps
    require(store.stored().updatedAt == afterGrant.updatedAt && store.stored().createdAt == afterGrant.createdAt, "grant writes no timestamp");

    // an ordinary price edit keeps it; an identifier edit makes it stale; changing it back restores it
    app::UpdateModelRequest price = updateOf(store.stored());
    price.inputPriceMicrosPerMillionTokens = 777;
    mustVoid(store.service->updateModel(price), "price edit");
    require(store.rawAdmission() == token && store.state() == app::AgentToolAdmissionState::Admitted, "a price edit keeps the permission");
    app::UpdateModelRequest toB = updateOf(store.stored());
    toB.apiModelId = "qwen3:14b";
    mustVoid(store.service->updateModel(toB), "identifier edit");
    require(store.rawAdmission() == token && store.state() == app::AgentToolAdmissionState::BindingChanged,
        "an identifier edit does not rewrite the column and makes the token stale");
    app::UpdateModelRequest backToA = updateOf(store.stored());
    backToA.apiModelId = "qwen3:8b";
    mustVoid(store.service->updateModel(backToA), "change it back");
    require(store.state() == app::AgentToolAdmissionState::Admitted, "A -> B -> A: the earlier permission applies again");

    // revoke
    mustVoid(store.service->setModelAgentToolAdmission(store.modelId, false), "revoke");
    require(store.rawAdmission().empty() && store.state() == app::AgentToolAdmissionState::NotAdmitted, "revoke clears it");
    mustVoid(store.service->setModelAgentToolAdmission(store.modelId, false), "revoke again");
    require(store.rawAdmission().empty(), "revoking an empty value succeeds");
    require(codeOf(store.service->setModelAgentToolAdmission("missing", true)) == "model.not_found", "grant: no such model");
    require(codeOf(store.service->setModelAgentToolAdmission("missing", false)) == "model.not_found", "revoke: no such model");

    // enabled/default/disable keep a granted permission, and the gate stays closed
    mustVoid(store.service->setModelAgentToolAdmission(store.modelId, true), "grant");
    const auto gateBefore = store.service->configGate().read(store.providerId);
    mustVoid(store.service->setModelAgentToolAdmission(store.modelId, false), "revoke");
    mustVoid(store.service->setModelAgentToolAdmission(store.modelId, true), "grant");
    require(store.service->configGate().read(store.providerId) == gateBefore, "the permission commands open no provider configuration scope");
    mustVoid(store.service->setDefaultModel(store.providerId, store.modelId), "default");
    mustVoid(store.service->setModelEnabled(store.modelId, true), "enable");
    require(store.rawAdmission() == token, "making the model the default keeps the permission");
}

void testInterleavingsOnTheRealRepository()
{
    // (1) metadata read -> revoke -> update(stale copy): the revoke is never undone, the returned Model says what is stored
    {
        Store store;
        mustVoid(store.service->setModelAgentToolAdmission(store.modelId, true), "grant");
        app::Model stale = store.stored();
        require(stale.agentToolAdmission.size() == 81, "the stale copy carries the permission");
        mustVoid(store.service->setModelAgentToolAdmission(store.modelId, false), "revoke");
        stale.displayName = "Edited from a stale copy";
        const auto updated = store.models->update(stale);
        require(updated.success() && updated.value().agentToolAdmission.empty(), "the update returns the REVOKED (empty) value, not the stale one");
        require(store.rawAdmission().empty() && store.stored().displayName == "Edited from a stale copy", "...the column stays empty and the edit still lands");
    }
    // (1b) a stale copy WITHOUT the permission cannot drop a later grant, and the returned Model reports the stored token
    {
        Store store;
        const app::Model stale = store.stored();
        mustVoid(store.service->setModelAgentToolAdmission(store.modelId, true), "grant");
        const std::string token = store.rawAdmission();
        const auto updated = store.models->update(stale);
        require(updated.success() && updated.value().agentToolAdmission == token && store.rawAdmission() == token,
            "an update from an older copy keeps the granted permission and reports it");
    }
    // (1c) an input Model cannot give itself a permission through insert or update
    {
        Store store;
        app::Model fresh = store.stored();
        fresh.id = "other-model";
        fresh.apiModelId = "another";
        fresh.agentToolAdmission = "app_validated.v1:" + std::string(64, 'c');
        const auto inserted = store.models->insert(fresh);
        require(inserted.success() && inserted.value().agentToolAdmission.empty(), "insert returns an empty admission");
        require(Raw(store.temp.database, true).text("SELECT agent_tool_admission FROM models WHERE id='other-model';") == "", "insert stored no admission");
        app::Model attempt = store.stored();
        attempt.agentToolAdmission = "app_validated.v1:" + std::string(64, 'd');
        const auto updated = store.models->update(attempt);
        require(updated.success() && updated.value().agentToolAdmission.empty() && store.rawAdmission().empty(), "update cannot give itself a permission");
    }
    // (2) grant read -> API edit -> grant write: conflict, nothing written, the edit is not rolled back
    {
        Store store;
        const app::Model modelAtRead = store.stored();
        const app::Provider providerAtRead = store.storedProvider();
        const auto grant = store.grantFor(providerAtRead, modelAtRead);
        app::UpdateModelRequest edit = updateOf(modelAtRead);
        edit.apiModelId = "qwen3:14b";
        mustVoid(store.service->updateModel(edit), "the identifier edit");
        require(codeOf(store.models->grantAgentToolAdmission(grant)) == "agent_admission.conflict", "an identifier edit between read and write is a conflict");
        require(store.rawAdmission().empty() && store.stored().apiModelId == "qwen3:14b", "...nothing written, the new identifier kept");
    }
    // (3) grant read -> price edit -> grant write: the grant lands, the price is kept
    {
        Store store;
        const auto grant = store.grantFor(store.storedProvider(), store.stored());
        app::UpdateModelRequest edit = updateOf(store.stored());
        edit.inputPriceMicrosPerMillionTokens = 4242;
        mustVoid(store.service->updateModel(edit), "the price edit");
        mustVoid(store.models->grantAgentToolAdmission(grant), "the grant after a price edit");
        require(store.rawAdmission() == grant.token && store.stored().inputPriceMicrosPerMillionTokens == 4242, "a price edit neither blocks the grant nor is rolled back");
    }
    // (4) grant read -> provider address / kind edit -> grant write: conflict
    {
        Store store;
        const auto grant = store.grantFor(store.storedProvider(), store.stored());
        app::Provider moved = store.storedProvider();
        moved.baseUrl = "http://127.0.0.1:11999/v1";
        must(store.providers->update(moved), "provider address edit");
        require(codeOf(store.models->grantAgentToolAdmission(grant)) == "agent_admission.conflict", "a provider address edit between read and write is a conflict");
        app::Provider kind = store.storedProvider();
        kind.baseUrl = grant.expectedProviderBaseUrl;
        kind.kind = "openai_compatible";
        must(store.providers->update(kind), "provider kind edit");
        require(codeOf(store.models->grantAgentToolAdmission(grant)) == "agent_admission.conflict", "a provider kind edit is a conflict");
        require(store.rawAdmission().empty(), "nothing was written by a conflict");
        app::Provider back = store.storedProvider();
        back.kind = "local";
        must(store.providers->update(back), "restore the provider");
        mustVoid(store.models->grantAgentToolAdmission(grant), "the same grant holds again");
        // the raw address bytes are the precondition: the same address in another spelling is a different byte string
        app::Provider spelled = store.storedProvider();
        spelled.baseUrl = "http://127.0.0.1:11434/v1/";
        must(store.providers->update(spelled), "another spelling of the address");
        require(codeOf(store.models->grantAgentToolAdmission(grant)) == "agent_admission.conflict", "the precondition is the raw stored bytes");
    }
    // (5) a grant for another provider's id, an unknown model, a malformed token, an incomplete identity
    {
        Store store;
        auto grant = store.grantFor(store.storedProvider(), store.stored());
        auto foreign = grant;
        foreign.providerId = "someone-else";
        require(codeOf(store.models->grantAgentToolAdmission(foreign)) == "agent_admission.conflict", "a model that is not that provider's is a conflict");
        auto missing = grant;
        missing.modelId = "no-such-model";
        require(codeOf(store.models->grantAgentToolAdmission(missing)) == "model.not_found", "no such model");
        auto malformed = grant;
        malformed.token = "short";
        require(codeOf(store.models->grantAgentToolAdmission(malformed)) == "agent_admission.unrecognized", "an ill-formed token never reaches the column");
        auto incomplete = grant;
        incomplete.expectedProviderKind.clear();
        require(codeOf(store.models->grantAgentToolAdmission(incomplete)) == "agent_admission.identity_invalid", "an incomplete identity is refused");
        require(store.rawAdmission().empty(), "nothing was written");
        mustVoid(store.models->grantAgentToolAdmission(grant), "grant");
        mustVoid(store.models->grantAgentToolAdmission(grant), "the same grant again");
        mustVoid(store.models->revokeAgentToolAdmission(store.modelId), "revoke");
        mustVoid(store.models->revokeAgentToolAdmission(store.modelId), "revoke again");
        require(codeOf(store.models->revokeAgentToolAdmission("no-such-model")) == "model.not_found", "revoke of an unknown model");
    }
}

void testByteExactReadAndTheOnlyWayToClearAMalformedValue()
{
    Store store;
    // an 81-byte malformed value with an embedded NUL is read WHOLE and refused by the policy (never cut to another value)
    std::string withNul = "app_validated.v1:" + std::string(64, 'a');
    withNul[40] = '\0';
    require(withNul.size() == 81, "81 bytes");
    {
        Raw raw(store.temp.database);
        std::string message;
        require(raw.bindAdmission(store.modelId, withNul, false, message) == SQLITE_DONE, "the CHECK admits 81 bytes with an embedded NUL: " + message);
    }
    const app::Model read = store.stored();
    require(read.agentToolAdmission.size() == 81 && read.agentToolAdmission == withNul, "the repository returns all 81 bytes, NUL included");
    require(store.state() == app::AgentToolAdmissionState::Unrecognized, "the policy refuses it");
    const auto listed = must(store.models->listAll(store.providerId), "listAll");
    require(!listed.empty() && listed.front().agentToolAdmission == withNul, "listAll reads it byte for byte too");

    // a valid token followed by NUL and more is not storable at all (byte constraint) and the row is unchanged
    {
        Raw raw(store.temp.database);
        std::string message;
        const std::string valid = "app_validated.v1:" + std::string(64, 'e');
        require(raw.bindAdmission(store.modelId, valid + std::string("\0tail", 5), false, message) != SQLITE_DONE, "valid prefix + NUL + suffix is refused by the byte constraint");
        int type = 0;
        require(raw.storedAdmission(store.modelId, type) == withNul, "...and the row still holds the previous value");
    }
    // a model with a malformed value can always be cleared, even when the provider is unusable
    {
        app::Provider legacy = store.storedProvider();
        legacy.baseUrl = "http://example.com/v1";
        must(store.providers->update(legacy), "break the provider address");
        mustVoid(store.service->setModelAgentToolAdmission(store.modelId, false), "revoke needs no valid provider");
        require(store.rawAdmission().empty(), "the malformed value is cleared");
        require(codeOf(store.service->setModelAgentToolAdmission(store.modelId, true)) == "agent_admission.identity_invalid", "grant with an unusable address is refused");
        require(store.rawAdmission().empty(), "...and writes nothing");
    }
    // a cloud model: nothing to allow; a left-over value on it can still be cleared
    {
        Store cloud("openai", "https://api.openai.com");
        require(codeOf(cloud.service->setModelAgentToolAdmission(cloud.modelId, true)) == "agent_admission.not_applicable", "cloud grant is not applicable");
        require(cloud.rawAdmission().empty(), "...and writes nothing");
        {
            Raw raw(cloud.temp.database);
            std::string message;
            require(raw.bindAdmission(cloud.modelId, std::string(81, 'z'), false, message) == SQLITE_DONE, "plant a left-over value");
        }
        require(cloud.state() == app::AgentToolAdmissionState::NotRequired, "a cloud model stays NotRequired");
        mustVoid(cloud.service->setModelAgentToolAdmission(cloud.modelId, false), "revoke on a cloud model");
        require(cloud.rawAdmission().empty(), "...clears it");
    }
}

// R1-B/C 3b regression: a damaged admission makes the WHOLE model unreadable (findById answers persistence.invalid_data), yet the owner is
// still named by the narrow read, so the revoke can open the owner's model gate and clear the value. Only the model gate of that owner moves.
void testRevokeClearsADamagedAdmissionThroughTheOwnerReadAndMovesOnlyTheModelGate()
{
    Store store;
    // a second owner with a model: none of its gates may move
    const app::ProviderId other = must(store.service->createProvider({"Other", "local", "http://127.0.0.1:11435/v1", true, std::nullopt}), "second provider");
    app::CreateModelRequest otherRequest;
    otherRequest.providerId = other;
    otherRequest.apiModelId = "other-model";
    must(store.service->createModel(otherRequest), "second model");

    mustVoid(store.service->setModelAgentToolAdmission(store.modelId, true), "grant");
    {   // damaged by something else: a BLOB where the column's CHECK wants TEXT (the checks are switched off for this connection only)
        Raw raw(store.temp.database);
        require(raw.exec("PRAGMA ignore_check_constraints=ON;").empty(), "checks off for the corrupting connection");
        std::string message;
        require(raw.bindAdmission(store.modelId, "damaged", true, message) == SQLITE_DONE, "plant the damaged value: " + message);
        int type = 0;
        require(raw.storedAdmission(store.modelId, type).has_value() && type == SQLITE_BLOB, "the stored value is a BLOB now");
    }
    require(codeOf(store.models->findById(store.modelId)) == "persistence.invalid_data", "the full read of the damaged model fails");
    const auto owner = must(store.models->findOwnerProviderId(store.modelId), "the narrow owner read");
    require(owner.has_value() && *owner == store.providerId, "...yet the owner is named");
    require(!must(store.models->findOwnerProviderId("no-such-model"), "owner of an unknown model").has_value(), "an unknown model has no owner");

    const app::GateState modelBefore = store.service->modelConfigGate().read(store.providerId);
    const app::GateState providerBefore = store.service->configGate().read(store.providerId);
    const app::GateState otherModelBefore = store.service->modelConfigGate().read(other);
    const app::GateState otherProviderBefore = store.service->configGate().read(other);

    mustVoid(store.service->setModelAgentToolAdmission(store.modelId, false), "revoke the damaged admission");

    require(store.service->modelConfigGate().read(store.providerId) == (app::GateState {modelBefore.epoch + 2, 0}),
        "only the model gate of the owner moved, by exactly one scope");
    require(store.service->configGate().read(store.providerId) == providerBefore, "the provider gate of the owner did not move");
    require(store.service->modelConfigGate().read(other) == otherModelBefore, "the model gate of another owner did not move");
    require(store.service->configGate().read(other) == otherProviderBefore, "the provider gate of another owner did not move");
    require(store.rawAdmission().empty(), "the stored value is empty TEXT again");
    const app::Model read = store.stored();
    require(read.agentToolAdmission.empty() && read.apiModelId == "qwen3:8b" && store.state() == app::AgentToolAdmissionState::NotAdmitted,
        "the full read passes again and nothing else changed");
}

// ---- runner -----------------------------------------------------------------------------------------------------------------------

int failures = 0;

void run(const char* name, const std::function<void()>& test)
{
    try {
        test();
        std::cout << "PASS " << name << '\n';
    } catch (const std::exception& failure) {
        ++failures;
        std::cerr << "FAIL " << name << ": " << failure.what() << '\n';
    }
}

} // namespace

int main()
{
    run("seeded v75 upgrade, byte-for-byte, copy keeps the old content", testASeededVersion75DatabaseUpgradesByteForByteAndTheCopyKeepsTheOldContent);
    run("new database column and byte storage constraint", testANewDatabaseHasTheColumnAndTheStorageConstraint);
    run("foreign column refused untouched; missing table", testAForeignColumnAtVersion75IsRefusedUntouchedAndRolledBack);
    run("failure after the ALTER rolls the step back", testAFailureAfterTheAlterRollsTheWholeStepBack);
    run("replay over the step's own column keeps values", testReplayOverTheStepsOwnColumnKeepsEveryValue);
    run("the step's definition text outside a real column is refused", testTheStepsDefinitionTextOutsideARealColumnIsNotAccepted);
    run("grant/revoke through the service, column ownership", testGrantAndRevokeThroughTheServiceAndTheColumnOwnership);
    run("interleavings on the real repository", testInterleavingsOnTheRealRepository);
    run("byte-exact read and clearing a malformed value", testByteExactReadAndTheOnlyWayToClearAMalformedValue);
    run("revoke repairs a damaged admission through the owner read, only the model gate moves", testRevokeClearsADamagedAdmissionThroughTheOwnerReadAndMovesOnlyTheModelGate);
    if (cleanupFailures != 0) {
        std::cerr << cleanupFailures << " temporary folder(s) could not be removed\n";
        return 3;
    }
    std::cout << (failures == 0 ? "ALL PASSED" : "FAILURES") << '\n';
    return failures == 0 ? 0 : 1;
}
