// L2-1: schema step 78 (models.price_declaration + model_executions.price_declaration), the atomic declaration write, the fail-closed read,
// the replay / foreign-column / rollback paths and the durable ledger marker through a real ChatService turn, on the tests' OWN temporary
// SQLite files only (no owner database, no app, no Qt, no network).
//
// The "version 77" databases are freshly migrated databases filled through the repositories, from which ONLY the two columns of step 78 are
// removed again (ALTER TABLE DROP COLUMN) and whose user_version is rewound to 77 - the technique the step-74/75/76/77 tests use. The legacy
// shape is checked against a hand-written column list. A full dump taken BEFORE the upgrade is compared with the dump AFTER, and with the
// pre-migration copy.
//
// This is also where the SQLite contract is proven that a CHECK of one column may name OTHER columns of the same table in ALTER TABLE ADD
// COLUMN on the SQLite that ships with the product: the migration itself runs on it, and the version of the library is printed.
//
// Every setup/Result/read/cleanup failure makes the process exit non-zero; the checks are throwing require()s (active under NDEBUG).

#include "SqlitePriceDeclarationMigration.hpp"
#include "SqliteSchema.hpp"

#include "ai/application/agents/ModelExecutionService.hpp"
#include "ai/application/analytics/ExecutionAnalyticsService.hpp"
#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/context/ProjectContextSnapshot.hpp"
#include "ai/application/conversations/ChatService.hpp"
#include "ai/application/providers/IProviderClient.hpp"
#include "ai/infrastructure/SqliteRepositories.hpp"

#include "PriceDeclarationTestSupport.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace detail = ai::infrastructure::sqlite_detail;
namespace app = ai::application;
namespace common = ai::common;
using ai::infrastructure::SqliteDatabase;
using ai::infrastructure::SqliteModelExecutionRepository;
using ai::infrastructure::SqliteModelRepository;
using ai::infrastructure::SqliteOpenOptions;
using ai::infrastructure::SqliteProjectRepository;
using ai::infrastructure::SqliteProviderRepository;
using ai::infrastructure::SqliteChatRepository;
using ai::infrastructure::SqliteWorkspaceStateRepository;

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

// A temporary root captured EXCLUSIVELY by the shared helper (PriceDeclarationTestSupport.hpp): an occupied name is never taken over, a
// setup failure frees only the leaf it captured, and a failed removal is a fault that fails the process - never swallowed.
struct TempDir {
    price_declaration_test::OwnedTempLeaf leaf;
    fs::path root;
    fs::path database;
    TempDir() : leaf(price_declaration_test::LeafOptions {"aio-l2-pd-", {}, {"state"}, nullptr, {}}), root(leaf.path()),
                database(root / "state" / "orchestrator.sqlite3")
    {
    }
};

std::string utf8(const fs::path& path)
{
    const auto text = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

// One raw SQLite connection to a file, closed on destruction.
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

std::string columnList(const Raw& raw, const std::string& table)
{
    return raw.text("SELECT group_concat(name,',') FROM (SELECT name FROM pragma_table_xinfo('" + table + "') ORDER BY cid);");
}

// Every cell of every user table (typeof + hex, in rowid order) and the SQL of every other schema object. `skipColumn` leaves the named
// column out of models and model_executions (the new ones), so a legacy dump and an upgraded dump are comparable.
std::string dumpDatabase(const fs::path& file, const std::string& skipColumn = {})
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
            if ((table == "models" || table == "model_executions") && name == skipColumn) continue;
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
                   "(SELECT * FROM sqlite_master WHERE name NOT LIKE 'sqlite_%' AND name NOT IN ('models','model_executions') ORDER BY type,name);");
    return dump;
}

const char* kTenRateColumns[10] = {
    "input_price_micros_per_million_tokens",
    "output_price_micros_per_million_tokens",
    "cache_write_price_micros_per_million_tokens",
    "cache_read_price_micros_per_million_tokens",
    "cache_write_one_hour_price_micros_per_million_tokens",
    "long_context_input_price_micros_per_million_tokens",
    "long_context_output_price_micros_per_million_tokens",
    "long_context_cache_write_price_micros_per_million_tokens",
    "long_context_cache_read_price_micros_per_million_tokens",
    "long_context_cache_write_one_hour_price_micros_per_million_tokens"};

const char* kLegacyModelColumns =
    "id,provider_id,api_model_id,display_name,context_window_tokens,max_output_tokens,input_price_micros_per_million_tokens,"
    "output_price_micros_per_million_tokens,enabled,is_default,created_at_ms,updated_at_ms,cache_write_price_micros_per_million_tokens,"
    "cache_read_price_micros_per_million_tokens,long_context_threshold_input_tokens,long_context_input_price_micros_per_million_tokens,"
    "long_context_output_price_micros_per_million_tokens,long_context_cache_write_price_micros_per_million_tokens,"
    "long_context_cache_read_price_micros_per_million_tokens,cache_write_one_hour_price_micros_per_million_tokens,"
    "long_context_cache_write_one_hour_price_micros_per_million_tokens";

// The hand-written shape of the two tables BEFORE step 78 (the columns of steps up to 77).
const char* kExpectedLegacyModelColumns =
    "id,provider_id,api_model_id,display_name,context_window_tokens,max_output_tokens,input_price_micros_per_million_tokens,"
    "output_price_micros_per_million_tokens,enabled,is_default,created_at_ms,updated_at_ms,cache_write_price_micros_per_million_tokens,"
    "cache_read_price_micros_per_million_tokens,long_context_threshold_input_tokens,long_context_input_price_micros_per_million_tokens,"
    "long_context_output_price_micros_per_million_tokens,long_context_cache_write_price_micros_per_million_tokens,"
    "long_context_cache_read_price_micros_per_million_tokens,cache_write_one_hour_price_micros_per_million_tokens,"
    "long_context_cache_write_one_hour_price_micros_per_million_tokens,agent_tool_admission";

const char* kExpectedLegacyExecutionColumns =
    "id,source_type,source_id,project_id,provider_id,model_id,role,position,attempt,status,request_hash,context_hash,output_artifact_id,"
    "output_content,output_preview,input_tokens,output_tokens,cost_micros,latency_ms,error_code,error_message,created_at_ms,started_at_ms,"
    "finished_at_ms,cost_price_known,cache_creation_input_tokens,cache_read_input_tokens,cache_creation_duration_partition_known,"
    "cache_creation_five_minute_input_tokens,cache_creation_one_hour_input_tokens,unrecorded_usage_turns";

void insertProviderRaw(const Raw& raw)
{
    require(raw.exec("INSERT INTO providers(id,name,kind,base_url,enabled,credential_reference,created_at_ms,updated_at_ms) VALUES"
                     "('p','P','local','http://127.0.0.1:11434/v1',1,NULL,1000,1001);").empty(), "seed the provider");
}

// A model row with every rate zero (and a valid tier: threshold 16,000 < window 32,768) written by raw SQL.
void insertZeroModelRaw(const Raw& raw, const std::string& id)
{
    const std::string failed = raw.exec("INSERT INTO models(" + std::string(kLegacyModelColumns) + ") VALUES('" + id + "','p','api-" + id + "','Name "
        + id + "',32768,4096,0,0,1,0,1100,1101,0,0,16000,0,0,0,0,0,0);");
    require(failed.empty(), "seed the model " + id + ": " + failed);
}

// ---- a "version 77" database --------------------------------------------------------------------------------------------------

app::Model modelOf(const std::string& id, std::uint64_t input, std::uint64_t output)
{
    app::Model model;
    model.id = id;
    model.providerId = "p";
    model.apiModelId = "api-" + id;
    model.displayName = "Name " + id;
    model.contextWindowTokens = 32768;
    model.maxOutputTokens = 4096;
    model.inputPriceMicrosPerMillionTokens = input;
    model.outputPriceMicrosPerMillionTokens = output;
    model.createdAt = std::chrono::system_clock::now();
    model.updatedAt = model.createdAt;
    return model;
}

// Fills a CURRENT database (models: one zero-rate, one priced, one tiered; executions: three rows) through the repositories.
void seedThroughRepositories(const fs::path& file)
{
    const auto opened = SqliteDatabase::open(file);
    require(opened.success(), "could not create the fixture database");
    {
        Raw raw(file);
        insertProviderRaw(raw);
    }
    SqliteModelRepository models(opened.value());
    must(models.insert(modelOf("m-zero", 0, 0)), "insert m-zero");
    must(models.insert(modelOf("m-priced", 2'000'000, 10'000'000)), "insert m-priced");
    app::Model tiered = modelOf("m-tier", 3'000'000, 15'000'000);
    tiered.longContextPricing = {16'000, 6'000'000, 22'500'000, 7'500'000, 600'000, 12'000'000};
    tiered.cacheWriteOneHourPriceMicrosPerMillionTokens = 6'000'000;
    must(models.insert(tiered), "insert m-tier");

    SqliteModelExecutionRepository executions(opened.value());
    app::ModelExecutionService service(executions);
    for (const char* modelId : {"m-zero", "m-priced", "m-tier"}) {
        app::CreateModelExecutionRequest create;
        create.source = app::ModelExecutionSource::Chat;
        create.sourceId = std::string("chat-") + modelId;
        create.providerId = "p";
        create.modelId = modelId;
        create.role = "assistant";
        const auto created = must(service.createExecution(create), "create execution");
        must(service.startExecution(created.id), "start execution");
        app::FinishModelExecutionRequest finish;
        finish.status = app::ModelExecutionStatus::Completed;
        finish.inputTokens = 1'000;
        finish.outputTokens = 500;
        finish.costMicros = std::string(modelId) == "m-priced" ? 7'000 : 0;
        finish.costPriceKnown = std::string(modelId) == "m-priced";
        must(service.finishExecution(created.id, finish), "finish execution");
    }
}

// A "version 77" database: seeded, with ONLY the two columns of step 78 removed again and the version rewound.
void makeV77Database(const fs::path& file)
{
    seedThroughRepositories(file);
    Raw raw(file);
    require(raw.exec("ALTER TABLE models DROP COLUMN price_declaration;").empty(), "could not remove models.price_declaration");
    require(raw.exec("ALTER TABLE model_executions DROP COLUMN price_declaration;").empty(), "could not remove model_executions.price_declaration");
    require(raw.exec("PRAGMA user_version = 77;").empty(), "could not rewind the version");
    require(raw.number("PRAGMA user_version;") == 77, "the fixture is at version 77");
    require(columnList(raw, "models") == kExpectedLegacyModelColumns, "the fixture's models table has exactly the legacy columns: " + columnList(raw, "models"));
    require(columnList(raw, "model_executions") == kExpectedLegacyExecutionColumns,
        "the fixture's model_executions table has exactly the legacy columns: " + columnList(raw, "model_executions"));
    require(raw.number("SELECT count(*) FROM models;") == 3 && raw.number("SELECT count(*) FROM model_executions;") == 3, "the fixture has its rows");
}

// ---- the step -----------------------------------------------------------------------------------------------------------------

void testANewDatabaseCarriesBothColumnsWithTheExactDefinition()
{
    std::cout << "[sqlite-price-declaration] SQLite library " << sqlite3_libversion() << '\n';
    require(detail::supportedSchemaVersion >= 78, "the supported schema version is not below this step's number (78); later steps may raise it");
    TempDir temp;
    {
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success(), "a new database opens: " + (opened.success() ? std::string() : opened.error()->code + " " + opened.error()->message));
    }
    Raw raw(temp.database);
    require(raw.number("PRAGMA user_version;") == detail::supportedSchemaVersion, "a new database is at the latest supported version");
    for (const char* table : {"models", "model_executions"}) {
        const std::string list = columnList(raw, table);
        const std::string suffix = ",price_declaration";
        require(list.size() > suffix.size() && list.compare(list.size() - suffix.size(), suffix.size(), suffix) == 0,
            std::string("the column is the last one of ") + table);
        require(raw.text(std::string("SELECT type||'|'||\"notnull\"||'|'||dflt_value||'|'||pk||'|'||hidden FROM pragma_table_xinfo('") + table
                    + "') WHERE name='price_declaration';") == "TEXT|1|'unspecified'|0|0",
            std::string("the column is TEXT NOT NULL DEFAULT 'unspecified' and nothing else in ") + table);
    }
    require(raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='models';").find(detail::kModelPriceDeclarationColumnDefinition) != std::string::npos,
        "the stored models table holds the step's exact column text (with its CHECK over the ten rates)");
    require(raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='model_executions';").find(detail::kExecutionPriceDeclarationColumnDefinition)
            != std::string::npos,
        "the stored model_executions table holds the step's exact column text");
}

void testASeededVersion77DatabaseUpgradesByteForByteAndTheCopyKeepsTheOldContent()
{
    TempDir temp;
    makeV77Database(temp.database);
    const std::string before = dumpDatabase(temp.database);
    require(before.find("#models") != std::string::npos && before.find("#model_executions") != std::string::npos && before.size() > 2000,
        "the dump covers every table (not a stub)");
    const fs::path backups = temp.root / "backups";
    fs::path copy;
    {
        const auto opened = SqliteDatabase::open(temp.database, backupTo(backups));
        require(opened.success(), "the version-77 database must upgrade: " + (opened.success() ? std::string() : opened.error()->code + " " + opened.error()->message));
        const auto& info = opened.value()->preMigrationBackup();
        require(info.has_value() && info->fromVersion == 77 && info->toVersion == detail::supportedSchemaVersion, "the copy names version 77 and the latest supported version");
        copy = info->path;
    }
    {
        Raw rawCopy(copy, true);
        require(rawCopy.number("PRAGMA user_version;") == 77, "the copy stays at version 77");
        require(columnList(rawCopy, "models") == kExpectedLegacyModelColumns && columnList(rawCopy, "model_executions") == kExpectedLegacyExecutionColumns,
            "...without the new columns");
    }
    require(dumpDatabase(copy) == before, "the copy holds every legacy table and object byte for byte");

    Raw raw(temp.database, true);
    require(raw.number("PRAGMA user_version;") == detail::supportedSchemaVersion, "the working database is at the latest supported version");
    require(columnList(raw, "models") == std::string(kExpectedLegacyModelColumns) + ",price_declaration", "the new column is appended last (models)");
    require(columnList(raw, "model_executions") == std::string(kExpectedLegacyExecutionColumns) + ",price_declaration", "the new column is appended last (model_executions)");
    require(dumpDatabase(temp.database, "price_declaration") == before, "every prior cell of every table and every other object is byte for byte as before");
    require(raw.number("SELECT count(*) FROM models WHERE typeof(price_declaration)='text' AND price_declaration='unspecified';") == 3,
        "every existing model starts 'unspecified' (a zero rate is not free)");
    require(raw.number("SELECT count(*) FROM model_executions WHERE typeof(price_declaration)='text' AND price_declaration='unspecified';") == 3,
        "every existing execution row is 'unspecified' (never inherited from today's model)");
    require(namesIn(backups).size() == 1, "exactly one copy was taken");

    // reopening a current database neither copies nor migrates again
    const auto again = SqliteDatabase::open(temp.database, backupTo(backups));
    require(again.success() && !again.value()->preMigrationBackup().has_value(), "a current database is reopened without a copy");
    require(namesIn(backups).size() == 1, "...and nothing changes");
}

void testReplayOverTheStepsOwnColumnsKeepsEveryValue()
{
    TempDir temp;
    seedThroughRepositories(temp.database);
    {
        // values that a replay must NOT reset: a declared-free model and a marked ledger row
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success(), "reopen");
        SqliteModelRepository models(opened.value());
        mustVoid(models.setPriceDeclaration("m-zero", app::ModelPriceDeclaration::ExplicitFree), "declare m-zero free");
        Raw raw(temp.database);
        require(raw.exec("UPDATE model_executions SET price_declaration='explicit_free' WHERE model_id='m-zero';").empty(), "mark the ledger row");
        require(raw.exec("PRAGMA user_version = 77;").empty(), "rewind the version, columns left in place");
    }
    const auto replayed = SqliteDatabase::open(temp.database);
    require(replayed.success(), "a replay over the step's own columns is accepted: " + (replayed.success() ? std::string() : replayed.error()->message));
    Raw raw(temp.database, true);
    require(raw.number("PRAGMA user_version;") == detail::supportedSchemaVersion, "the replay ends at the latest supported version");
    require(raw.text("SELECT price_declaration FROM models WHERE id='m-zero';") == "explicit_free", "the declaration survived the replay");
    require(raw.text("SELECT price_declaration FROM model_executions WHERE model_id='m-zero';") == "explicit_free", "the ledger marker survived the replay");
    require(raw.number("SELECT count(*) FROM models WHERE price_declaration='unspecified';") == 2, "the other models stay unspecified");
}

// A step-77 database where ONE of the two tables carries a foreign or merely similar price_declaration column.
struct ConflictCase {
    const char* name;
    bool modelsConflicts;           // the conflicting column is in models (else in model_executions)
    const char* foreignDefinition;  // the definition of the foreign column
};

void testAForeignOrSimilarColumnRefusesTheWholeStepAndRollsBackTheOtherTable()
{
    const ConflictCase cases[] = {
        {"models: no CHECK at all", true, "price_declaration TEXT NOT NULL DEFAULT 'unspecified'"},
        {"models: the closed set but not the ten-rate guard (pragma-identical, CHECK different)", true,
            "price_declaration TEXT NOT NULL DEFAULT 'unspecified' CHECK(typeof(price_declaration)='text' AND price_declaration IN ('unspecified','explicit_free'))"},
        {"models: another default", true, "price_declaration TEXT NOT NULL DEFAULT ''"},
        {"model_executions: no CHECK (after the first ALTER already succeeded)", false, "price_declaration TEXT NOT NULL DEFAULT 'unspecified'"},
        {"model_executions: another type", false, "price_declaration INTEGER NOT NULL DEFAULT 0"}};
    for (const auto& conflict : cases) {
        TempDir temp;
        makeV77Database(temp.database);
        {
            Raw raw(temp.database);
            const std::string table = conflict.modelsConflicts ? "models" : "model_executions";
            require(raw.exec("ALTER TABLE " + table + " ADD COLUMN " + conflict.foreignDefinition + ";").empty(),
                std::string("could not plant the foreign column: ") + conflict.name);
        }
        const std::string before = dumpDatabase(temp.database);
        {
            Raw raw(temp.database, true);
            require(raw.number("PRAGMA user_version;") == 77, "still version 77 before the attempt");
        }
        std::string tableSqlBefore;
        {
            Raw raw(temp.database, true);
            tableSqlBefore = raw.text("SELECT group_concat(sql, char(10)) FROM sqlite_master WHERE name IN ('models','model_executions');");
        }
        const auto opened = SqliteDatabase::open(temp.database);
        require(!opened.success(), std::string("the step must be refused: ") + conflict.name);
        require(opened.error()->code == "migration.v78_failed" || opened.error()->message.find("price_declaration") != std::string::npos,
            std::string("the refusal names the step or the column: ") + conflict.name + " (" + opened.error()->code + " / " + opened.error()->message + ")");
        Raw raw(temp.database, true);
        require(raw.number("PRAGMA user_version;") == 77, std::string("user_version stays 77: ") + conflict.name);
        require(dumpDatabase(temp.database) == before, std::string("every row and object is untouched: ") + conflict.name);
        require(raw.text("SELECT group_concat(sql, char(10)) FROM sqlite_master WHERE name IN ('models','model_executions');") == tableSqlBefore,
            std::string("both table definitions are as they were (the other table was rolled back too): ") + conflict.name);
        if (conflict.modelsConflicts) {
            require(columnList(raw, "model_executions") == kExpectedLegacyExecutionColumns, std::string("model_executions did not receive the column: ") + conflict.name);
        } else {
            require(columnList(raw, "models") == kExpectedLegacyModelColumns, std::string("models did not keep the column from the first ALTER: ") + conflict.name);
        }
    }
}

void testAMissingTableRefusesTheStepAtItsOwnVersion()
{
    TempDir temp;
    makeV77Database(temp.database);
    {
        Raw raw(temp.database);
        // the ledger table cannot be dropped while other objects reference it, so rename it: the step must say that it is missing
        require(raw.exec("PRAGMA foreign_keys=OFF; ALTER TABLE model_executions RENAME TO model_executions_moved;").empty(), "could not move the ledger table away");
    }
    const auto opened = SqliteDatabase::open(temp.database);
    require(!opened.success(), "a step without its table is refused");
    Raw raw(temp.database, true);
    require(raw.number("PRAGMA user_version;") == 77, "the version is untouched");
    require(columnList(raw, "models") == kExpectedLegacyModelColumns, "the first table was rolled back");
}

// ---- the storage guard, by raw SQL --------------------------------------------------------------------------------------------

void testTheColumnCheckRefusesEveryContradictionAndEveryForeignValue()
{
    TempDir temp;
    {
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success(), "open");
    }
    Raw raw(temp.database);
    insertProviderRaw(raw);
    insertZeroModelRaw(raw, "m-free");
    require(raw.exec("UPDATE models SET price_declaration='explicit_free' WHERE id='m-free';").empty(), "an all-zero row may be declared free");
    // the threshold is NOT a rate: it can change under a free declaration
    require(raw.exec("UPDATE models SET long_context_threshold_input_tokens=20000 WHERE id='m-free';").empty(), "the threshold alone is not a rate");

    for (const char* column : kTenRateColumns) {
        // (a) a rate written into a row that is declared free fails in the UPDATE itself
        const std::string write = raw.exec(std::string("UPDATE models SET ") + column + "=1 WHERE id='m-free';");
        require(!write.empty(), std::string("a free row refuses the rate ") + column);
        require(raw.number(std::string("SELECT ") + column + " FROM models WHERE id='m-free';") == 0, std::string("...and nothing was written: ") + column);
        // (b) a row that holds ONLY this rate cannot be declared free
        const std::string id = std::string("m-single-") + column;
        insertZeroModelRaw(raw, id);
        require(raw.exec(std::string("UPDATE models SET ") + column + "=1 WHERE id='" + id + "';").empty(), std::string("an unspecified row may hold the rate ") + column);
        require(!raw.exec("UPDATE models SET price_declaration='explicit_free' WHERE id='" + id + "';").empty(), std::string("free is refused with only ") + column);
        require(raw.text("SELECT price_declaration FROM models WHERE id='" + id + "';") == "unspecified", std::string("nothing was declared: ") + column);
    }
    // closed set and storage class
    for (const char* bad : {"'free'", "'EXPLICIT_FREE'", "''", "' explicit_free'", "NULL", "1", "x'6578706c696369745f66726565'"}) {
        require(!raw.exec(std::string("UPDATE models SET price_declaration=") + bad + " WHERE id='m-free';").empty(), std::string("the models column refuses ") + bad);
        require(!raw.exec(std::string("UPDATE model_executions SET price_declaration=") + bad + ";").empty() || raw.number("SELECT count(*) FROM model_executions;") == 0,
            std::string("the ledger column refuses ") + bad);
    }
    require(raw.text("SELECT price_declaration FROM models WHERE id='m-free';") == "explicit_free", "the refused writes left the declaration as it was");
}

// ---- the repository -----------------------------------------------------------------------------------------------------------

void testTheRepositoryIsTheSingleWriterAndReadsStrictly()
{
    TempDir temp;
    const auto opened = SqliteDatabase::open(temp.database);
    require(opened.success(), "open");
    {
        Raw raw(temp.database);
        insertProviderRaw(raw);
    }
    SqliteModelRepository models(opened.value());

    // insert never stores a given declaration
    app::Model smuggled = modelOf("m-smuggled", 0, 0);
    smuggled.priceDeclaration = app::ModelPriceDeclaration::ExplicitFree;
    const auto inserted = must(models.insert(smuggled), "insert");
    require(inserted.priceDeclaration == app::ModelPriceDeclaration::Unspecified, "insert returns what is stored");
    require(must(models.findById("m-smuggled"), "read").value().priceDeclaration == app::ModelPriceDeclaration::Unspecified, "insert never stores a given declaration");

    // the atomic command
    mustVoid(models.setPriceDeclaration("m-smuggled", app::ModelPriceDeclaration::ExplicitFree), "declare free");
    require(must(models.findById("m-smuggled"), "read").value().priceDeclaration == app::ModelPriceDeclaration::ExplicitFree, "the declaration is stored and read back");
    require(models.setPriceDeclaration("m-smuggled", app::ModelPriceDeclaration::ExplicitFree).success(), "declaring the same value again succeeds");
    require(codeOf(models.setPriceDeclaration("missing", app::ModelPriceDeclaration::ExplicitFree)) == "model.not_found", "free: no such model");
    require(codeOf(models.setPriceDeclaration("missing", app::ModelPriceDeclaration::Unspecified)) == "model.not_found", "unspecified: no such model");

    // update writes neither the declaration nor admission, and returns the STORED declaration
    app::Model stale = modelOf("m-smuggled", 0, 0);   // an old copy: unspecified, zero rates
    stale.displayName = "Renamed by a stale copy";
    const auto updated = must(models.update(stale), "update with a stale copy");
    require(updated.priceDeclaration == app::ModelPriceDeclaration::ExplicitFree, "update returns the stored declaration, not the input's");
    require(must(models.findById("m-smuggled"), "read").value().priceDeclaration == app::ModelPriceDeclaration::ExplicitFree, "a stale copy cannot drop the declaration");
    require(must(models.findById("m-smuggled"), "read").value().displayName == "Renamed by a stale copy", "...while the ordinary fields were written");

    // a rate under an active declaration is refused by the UPDATE itself, mapped to the typed code, and nothing is written
    for (int index = 0; index < 10; ++index) {
        app::Model priced = modelOf("m-smuggled", 0, 0);
        switch (index) {
        case 0: priced.inputPriceMicrosPerMillionTokens = 1; break;
        case 1: priced.outputPriceMicrosPerMillionTokens = 1; break;
        case 2: priced.cacheWritePriceMicrosPerMillionTokens = 1; break;
        case 3: priced.cacheReadPriceMicrosPerMillionTokens = 1; break;
        case 4: priced.cacheWriteOneHourPriceMicrosPerMillionTokens = 1; break;
        default: break;
        }
        if (index >= 5) {
            priced.longContextPricing.thresholdInputTokens = 16'000;
            if (index == 5) priced.longContextPricing.inputPriceMicrosPerMillionTokens = 1;
            if (index == 6) priced.longContextPricing.outputPriceMicrosPerMillionTokens = 1;
            if (index == 7) priced.longContextPricing.cacheWritePriceMicrosPerMillionTokens = 1;
            if (index == 8) priced.longContextPricing.cacheReadPriceMicrosPerMillionTokens = 1;
            if (index == 9) priced.longContextPricing.cacheWriteOneHourPriceMicrosPerMillionTokens = 1;
        }
        require(codeOf(models.update(priced)) == app::kModelPriceConflictCode, std::string("a stale rate is refused under a declaration: ") + kTenRateColumns[index]);
    }
    {
        const auto stored = must(models.findById("m-smuggled"), "read").value();
        require(!app::modelHasNonZeroRate(stored) && stored.priceDeclaration == app::ModelPriceDeclaration::ExplicitFree, "the refused writes changed nothing");
    }

    // free with each of the ten rates alone: refused by the conditional UPDATE (not only by the CHECK), nothing written
    for (int index = 0; index < 10; ++index) {
        const std::string id = std::string("m-rate-") + std::to_string(index);
        {
            Raw raw(temp.database);
            insertZeroModelRaw(raw, id);
            require(raw.exec(std::string("UPDATE models SET ") + kTenRateColumns[index] + "=1 WHERE id='" + id + "';").empty(), "plant the single rate");
        }
        require(codeOf(models.setPriceDeclaration(id, app::ModelPriceDeclaration::ExplicitFree)) == app::kModelPriceConflictCode,
            std::string("free is refused with only ") + kTenRateColumns[index]);
        require(must(models.findById(id), "read").value().priceDeclaration == app::ModelPriceDeclaration::Unspecified, "...and nothing was declared");
    }

    // removing the declaration leaves every rate where it is
    mustVoid(models.setPriceDeclaration("m-smuggled", app::ModelPriceDeclaration::Unspecified), "remove the declaration");
    require(must(models.findById("m-smuggled"), "read").value().priceDeclaration == app::ModelPriceDeclaration::Unspecified, "the declaration is removed");
}

// R1: the C++ enum is closed. A value made with a cast is refused by name BEFORE the UPDATE; the stored token and every other cell stay.
const app::ModelPriceDeclaration kUnknownDeclarations[] = {
    static_cast<app::ModelPriceDeclaration>(2),
    static_cast<app::ModelPriceDeclaration>(-1),
    static_cast<app::ModelPriceDeclaration>(std::numeric_limits<int>::max())};

void testAnUnknownDeclarationNeverClearsAFreeModelInSqlite()
{
    TempDir temp;
    const auto opened = SqliteDatabase::open(temp.database);
    require(opened.success(), "open");
    {
        Raw raw(temp.database);
        insertProviderRaw(raw);
    }
    SqliteModelRepository models(opened.value());
    must(models.insert(modelOf("m-free", 0, 0)), "insert");
    must(models.insert(modelOf("m-unspecified", 0, 0)), "insert the second model");
    mustVoid(models.setPriceDeclaration("m-free", app::ModelPriceDeclaration::ExplicitFree), "declare free");
    // both prepared states: a declared-free row and an unspecified row; the stored token is read independently, with its storage class
    const std::pair<const char*, const char*> states[] = {{"m-free", "explicit_free"}, {"m-unspecified", "unspecified"}};
    for (const app::ModelPriceDeclaration unknown : kUnknownDeclarations) {
        for (const auto& [id, expectedToken] : states) {
            const std::string cellsBefore = dumpDatabase(temp.database);
            require(codeOf(models.setPriceDeclaration(id, unknown)) == "model.price_declaration_invalid",
                std::string("the SQLite port refuses an unknown declaration by name: ") + id);
            Raw raw(temp.database, true);
            require(raw.text(std::string("SELECT typeof(price_declaration)||':'||price_declaration FROM models WHERE id='") + id + "';")
                    == std::string("text:") + expectedToken,
                std::string("the stored token is unchanged (read independently): ") + id);
            require(dumpDatabase(temp.database) == cellsBefore, std::string("no other cell of any table changed: ") + id);
        }
        // an unknown value for a model that does not exist is the same refusal (it is never looked up), and the controls still work
        require(codeOf(models.setPriceDeclaration("missing", unknown)) == "model.price_declaration_invalid", "unknown wins over not-found: nothing is looked up");
    }
    mustVoid(models.setPriceDeclaration("m-free", app::ModelPriceDeclaration::Unspecified), "control: the valid removal still works");
    require(Raw(temp.database, true).text("SELECT price_declaration FROM models WHERE id='m-free';") == "unspecified", "control: removed");
    mustVoid(models.setPriceDeclaration("m-free", app::ModelPriceDeclaration::ExplicitFree), "control: the valid declaration still works");
    require(Raw(temp.database, true).text("SELECT price_declaration FROM models WHERE id='m-free';") == "explicit_free", "control: declared");
}

// R1: the ledger. An unknown marker on a finish is refused by the real service BEFORE any update; the SQLite row stays exactly as it was
// (a Running row, no tokens, no marker), and the same row can still be finished with a valid marker afterwards.
void testAnUnknownFinishMarkerLeavesTheSqliteRowUntouched()
{
    TempDir temp;
    const auto opened = SqliteDatabase::open(temp.database);
    require(opened.success(), "open");
    {
        Raw raw(temp.database);
        insertProviderRaw(raw);
    }
    SqliteModelRepository models(opened.value());
    must(models.insert(modelOf("m1", 0, 0)), "model");
    SqliteModelExecutionRepository executions(opened.value());
    app::ModelExecutionService service(executions);
    app::CreateModelExecutionRequest create;
    create.source = app::ModelExecutionSource::Chat;
    create.sourceId = "chat-unknown-marker";
    create.providerId = "p";
    create.modelId = "m1";
    create.role = "assistant";
    const auto created = must(service.createExecution(create), "create");
    must(service.startExecution(created.id), "start");
    for (const app::ModelPriceDeclaration unknown : kUnknownDeclarations) {
        const std::string cellsBefore = dumpDatabase(temp.database);
        app::FinishModelExecutionRequest finish;
        finish.status = app::ModelExecutionStatus::Completed;
        finish.inputTokens = 10;
        finish.outputTokens = 5;
        finish.costPriceKnown = true;
        finish.priceDeclaration = unknown;
        require(codeOf(service.finishExecution(created.id, finish)) == "model_execution.invalid_price_declaration",
            "the real service refuses an unknown marker by name");
        require(dumpDatabase(temp.database) == cellsBefore, "no cell changed: the Running row was not touched");
        const auto row = must(executions.findExecution(created.id), "read").value();
        require(row.status == app::ModelExecutionStatus::Running && row.priceDeclaration == app::ModelPriceDeclaration::Unspecified && row.inputTokens == 0,
            "the row is still Running, unmarked and without tokens");
    }
    app::FinishModelExecutionRequest valid;
    valid.status = app::ModelExecutionStatus::Completed;
    valid.inputTokens = 10;
    valid.outputTokens = 5;
    valid.costPriceKnown = true;
    valid.priceDeclaration = app::ModelPriceDeclaration::ExplicitFree;
    const auto finished = must(service.finishExecution(created.id, valid), "control: the same row finishes with a valid marker");
    require(finished.priceDeclaration == app::ModelPriceDeclaration::ExplicitFree && finished.status == app::ModelExecutionStatus::Completed,
        "control: the valid marker is stored");
}

void testACorruptStoredValueFailsTheReadInsteadOfBecomingAnything()
{
    TempDir temp;
    const auto opened = SqliteDatabase::open(temp.database);
    require(opened.success(), "open");
    {
        Raw raw(temp.database);
        insertProviderRaw(raw);
        insertZeroModelRaw(raw, "m-bad-text");
        insertZeroModelRaw(raw, "m-bad-rate");
        insertZeroModelRaw(raw, "m-good");
        // a database written by anything else: the CHECKs are switched off for this raw connection only
        require(raw.exec("PRAGMA ignore_check_constraints=ON;").empty(), "switch the checks off for the corrupting connection");
        require(raw.exec("UPDATE models SET price_declaration='FREE' WHERE id='m-bad-text';").empty(), "corrupt the spelling");
        require(raw.exec("UPDATE models SET price_declaration='explicit_free', input_price_micros_per_million_tokens=5 WHERE id='m-bad-rate';").empty(),
            "corrupt: free with a rate");
    }
    SqliteModelRepository models(opened.value());
    require(codeOf(models.findById("m-bad-text")) == "persistence.invalid_data", "an unknown spelling fails the read (never unspecified, never free)");
    require(codeOf(models.findById("m-bad-rate")) == "persistence.invalid_data", "free with a rate fails the read (never a model handed to a cost step)");
    require(models.findById("m-good").success(), "a good row still reads");
    require(codeOf(models.listAll()) == "persistence.invalid_data", "a listing that contains a corrupt row fails closed");

    // the ledger column the same way
    {
        Raw raw(temp.database);
        require(raw.exec("PRAGMA ignore_check_constraints=ON;").empty(), "checks off");
        require(raw.exec("INSERT INTO model_executions(id,source_type,source_id,provider_id,model_id,role,position,attempt,status,request_hash,context_hash,"
                         "output_content,output_preview,input_tokens,output_tokens,cost_micros,latency_ms,error_code,error_message,created_at_ms,cost_price_known,price_declaration) "
                         "VALUES('x1','chat','c1','p','m-good','assistant',0,1,'completed','','','','',1,1,0,0,'','',1,1,'something-else');").empty(),
            "corrupt the ledger spelling");
    }
    SqliteModelExecutionRepository executions(opened.value());
    require(codeOf(executions.findExecution("x1")) == "persistence.invalid_data", "an unknown ledger spelling fails the read");
}

// R1-B/C 3b regression: an unknown price spelling makes the WHOLE model unreadable (findById answers persistence.invalid_data), yet the owner is
// still named by the narrow read, so Unspecified can open the owner's model gate and reset the value. ExplicitFree keeps the full read.
// Only the model gate of that owner moves.
void testUnspecifiedResetsAnUnknownDeclarationThroughTheOwnerReadAndMovesOnlyTheModelGate()
{
    TempDir temp;
    const auto opened = SqliteDatabase::open(temp.database);
    require(opened.success(), "open");
    {
        Raw raw(temp.database);
        insertProviderRaw(raw);
        require(raw.exec("INSERT INTO providers(id,name,kind,base_url,enabled,credential_reference,created_at_ms,updated_at_ms) VALUES"
                         "('other','O','local','http://127.0.0.1:11435/v1',1,NULL,1000,1001);").empty(), "a second owner");
        insertZeroModelRaw(raw, "m-bad");
        // a database written by anything else: the CHECKs are switched off for this raw connection only
        require(raw.exec("PRAGMA ignore_check_constraints=ON;").empty(), "switch the checks off for the corrupting connection");
        require(raw.exec("UPDATE models SET price_declaration='FREE' WHERE id='m-bad';").empty(), "corrupt the spelling");
    }
    SqliteProviderRepository providers(opened.value());
    SqliteModelRepository models(opened.value());
    app::ProviderCatalogService service(providers, models);

    require(codeOf(models.findById("m-bad")) == "persistence.invalid_data", "the full read of the damaged model fails");
    const auto owner = must(models.findOwnerProviderId("m-bad"), "the narrow owner read");
    require(owner.has_value() && *owner == "p", "...yet the owner is named");
    require(!must(models.findOwnerProviderId("no-such-model"), "owner of an unknown model").has_value(), "an unknown model has no owner");

    // ExplicitFree checks the rates, so it keeps the full read: refused with the damaged-row code, and it opens nothing.
    require(codeOf(service.setModelPriceDeclaration("m-bad", app::ModelPriceDeclaration::ExplicitFree)) == "persistence.invalid_data",
        "ExplicitFree still needs the full read");
    require(service.modelConfigGate().read("p") == (app::GateState {0, 0}), "...and opened no scope");

    const app::GateState modelBefore = service.modelConfigGate().read("p");
    const app::GateState providerBefore = service.configGate().read("p");
    const app::GateState otherModelBefore = service.modelConfigGate().read("other");
    const app::GateState otherProviderBefore = service.configGate().read("other");

    mustVoid(service.setModelPriceDeclaration("m-bad", app::ModelPriceDeclaration::Unspecified), "reset the unknown declaration");

    require(service.modelConfigGate().read("p") == (app::GateState {modelBefore.epoch + 2, 0}),
        "only the model gate of the owner moved, by exactly one scope");
    require(service.configGate().read("p") == providerBefore, "the provider gate of the owner did not move");
    require(service.modelConfigGate().read("other") == otherModelBefore, "the model gate of another owner did not move");
    require(service.configGate().read("other") == otherProviderBefore, "the provider gate of another owner did not move");
    const auto read = must(models.findById("m-bad"), "the full read passes again");
    require(read.has_value() && read->priceDeclaration == app::ModelPriceDeclaration::Unspecified, "the declaration is Unspecified now");
    require(read->apiModelId == "api-m-bad" && read->inputPriceMicrosPerMillionTokens == 0 && read->enabled
            && read->updatedAt == std::chrono::system_clock::time_point(std::chrono::milliseconds(1101)),
        "nothing else of the row changed, not even its update time");
}

void testTheLedgerMarkerIsPersistedAndSurvivesReopen()
{
    TempDir temp;
    std::string executionId;
    {
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success(), "open");
        {
            Raw raw(temp.database);
            insertProviderRaw(raw);
        }
        SqliteModelRepository models(opened.value());
        must(models.insert(modelOf("m1", 0, 0)), "model");
        SqliteModelExecutionRepository executions(opened.value());
        app::ModelExecutionService service(executions);
        app::CreateModelExecutionRequest create;
        create.source = app::ModelExecutionSource::Chat;
        create.sourceId = "chat-1";
        create.providerId = "p";
        create.modelId = "m1";
        create.role = "assistant";
        const auto created = must(service.createExecution(create), "create");
        executionId = created.id;
        require(created.priceDeclaration == app::ModelPriceDeclaration::Unspecified, "a new row holds no declaration");
        must(service.startExecution(created.id), "start");
        app::FinishModelExecutionRequest finish;
        finish.status = app::ModelExecutionStatus::Completed;
        finish.inputTokens = 10;
        finish.outputTokens = 5;
        finish.costPriceKnown = true;
        finish.unrecordedUsageTurns = 3;
        finish.priceDeclaration = app::ModelPriceDeclaration::ExplicitFree;
        const auto finished = must(service.finishExecution(created.id, finish), "finish");
        require(finished.priceDeclaration == app::ModelPriceDeclaration::ExplicitFree && finished.unrecordedUsageTurns == 3, "the finish stores the marker next to the gap");
        require(codeOf(service.finishExecution(created.id, finish)) == "model_execution.invalid_transition", "a finished row cannot be rewritten");
    }
    const auto reopened = SqliteDatabase::open(temp.database);
    require(reopened.success(), "reopen");
    SqliteModelExecutionRepository executions(reopened.value());
    const auto read = must(executions.findExecution(executionId), "read").value();
    require(read.priceDeclaration == app::ModelPriceDeclaration::ExplicitFree && read.unrecordedUsageTurns == 3 && read.inputTokens == 10 && read.costPriceKnown,
        "the marker, the gap and the tokens survive a reopen");
    // a plain update of the row keeps the marker
    auto touched = read;
    touched.errorMessage = "touched";
    const auto written = must(executions.updateExecution(touched), "update");
    require(written.priceDeclaration == app::ModelPriceDeclaration::ExplicitFree
            && must(executions.findExecution(executionId), "read").value().priceDeclaration == app::ModelPriceDeclaration::ExplicitFree,
        "a repeated write does not lose the marker");
}

// ---- a real ChatService turn: the snapshot boundary and the history in both directions ----------------------------------------------

class ScriptedChatClient final : public app::IProviderClient {
public:
    ai::models::TokenUsage usage;
    std::function<void()> duringSend;

    common::Result<app::ProviderChatResponse> send(const app::ProviderChatRequest&, std::stop_token) override
    {
        if (duringSend) duringSend();
        app::ProviderChatResponse response;
        response.content = "Answer";
        response.usage = usage;
        return common::Result<app::ProviderChatResponse>::ok(std::move(response));
    }
};

class SingleClientFactory final : public app::IProviderClientFactory {
public:
    explicit SingleClientFactory(app::IProviderClient& client) : client_(client) {}
    common::Result<std::shared_ptr<app::IProviderClient>> clientFor(const app::ProviderId&, const std::string&) override
    {
        return common::Result<std::shared_ptr<app::IProviderClient>>::ok(std::shared_ptr<app::IProviderClient>(&client_, [](app::IProviderClient*) {}));
    }

private:
    app::IProviderClient& client_;
};

struct ChatEnv {
    TempDir temp;
    std::shared_ptr<SqliteDatabase> database;
    std::unique_ptr<SqliteProjectRepository> projects;
    std::unique_ptr<SqliteWorkspaceStateRepository> workspaceState;
    std::unique_ptr<SqliteProviderRepository> providers;
    std::unique_ptr<SqliteModelRepository> models;
    std::unique_ptr<SqliteChatRepository> chats;
    std::unique_ptr<SqliteModelExecutionRepository> executionRepository;
    std::unique_ptr<app::ModelExecutionService> executions;
    std::unique_ptr<app::ProviderCatalogService> catalog;
    ScriptedChatClient client;
    std::unique_ptr<SingleClientFactory> clients;
    std::unique_ptr<app::ChatService> service;
    std::chrono::system_clock::time_point current {std::chrono::system_clock::now()};
    app::Project project;
    app::ProviderId providerId {"provider-1"};
    app::ModelId modelId {"model-1"};

    ChatEnv()
    {
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success(), "open the chat database");
        database = opened.value();
        projects = std::make_unique<SqliteProjectRepository>(database);
        workspaceState = std::make_unique<SqliteWorkspaceStateRepository>(database);
        providers = std::make_unique<SqliteProviderRepository>(database);
        models = std::make_unique<SqliteModelRepository>(database);
        chats = std::make_unique<SqliteChatRepository>(database);
        executionRepository = std::make_unique<SqliteModelExecutionRepository>(database);
        executions = std::make_unique<app::ModelExecutionService>(*executionRepository);
        catalog = std::make_unique<app::ProviderCatalogService>(*providers, *models);
        clients = std::make_unique<SingleClientFactory>(client);

        app::Provider provider {providerId, "OpenAI", "openai", "https://api.openai.invalid", true, std::nullopt, current, current};
        require(providers->insert(provider).success(), "insert the provider");
        app::Model model = modelOf(modelId, 0, 0);
        model.providerId = providerId;
        model.contextWindowTokens = 128'000;
        require(models->insert(model).success(), "insert the model");

        project.id = "project-1";
        project.name = "Project";
        project.rootPath = temp.root / "project-1";
        project.status = app::ProjectStatus::Active;
        project.createdAt = project.updatedAt = current;
        fs::create_directories(project.rootPath);
        require(projects->insert(project).success(), "insert the project");

        service = std::make_unique<app::ChatService>(*chats, *projects, *workspaceState, *providers, *models, *clients, executions.get(), nullptr,
            nullptr, [this] { return current; });
    }

    void updateRates(std::uint64_t input, std::uint64_t output)
    {
        auto request = app::UpdateModelRequest {};
        request.id = modelId;
        request.apiModelId = "api-" + modelId;
        request.displayName = "Name " + modelId;
        request.contextWindowTokens = 128'000;
        request.maxOutputTokens = 4096;
        request.inputPriceMicrosPerMillionTokens = input;
        request.outputPriceMicrosPerMillionTokens = output;
        mustVoid(catalog->updateModel(request), "update the rates");
    }

    app::ModelExecution runTurn()
    {
        client.usage = ai::models::TokenUsage {};
        client.usage.inputTokens = 1'000;
        client.usage.outputTokens = 500;
        const auto conversation = must(service->createConversation({std::nullopt, providerId, modelId, "Chat"}), "conversation");
        const auto turn = must(service->prepareTurn(conversation.id, "Price this turn"), "prepare");
        const auto generated = must(service->generate(turn.assistantMessage.id, std::stop_token {}), "generate");
        require(generated.status == app::ChatMessageStatus::Sent, "the scripted turn completes");
        const auto rows = must(executions->listExecutions(app::ModelExecutionSource::Chat, conversation.id), "rows");
        require(rows.size() == 1, "one execution row per turn");
        lastConversationId = conversation.id;
        lastMessageCost = generated.costMicros;
        return rows.front();
    }

    app::ExecutionAggregate analyticsOf(const std::string& conversationId) const
    {
        const app::ExecutionAnalyticsService analytics {*executionRepository, *models};
        return must(analytics.sourceSnapshot(app::ModelExecutionSource::Chat, conversationId), "analytics").totals;
    }

    std::string lastConversationId;
    std::uint64_t lastMessageCost {0};
};

void testAChatTurnPricesFromItsSnapshotAndTheHistoryIsProtectedInBothDirections()
{
    // free at the start; during the send the owner removes the declaration and enters a price
    {
        ChatEnv env;
        mustVoid(env.catalog->setModelPriceDeclaration(env.modelId, app::ModelPriceDeclaration::ExplicitFree), "declare free");
        env.client.duringSend = [&] {
            mustVoid(env.catalog->setModelPriceDeclaration(env.modelId, app::ModelPriceDeclaration::Unspecified), "remove the declaration during the send");
            env.updateRates(5'000'000, 5'000'000);
        };
        const auto row = env.runTurn();
        require(row.costMicros == 0 && row.costPriceKnown && row.priceDeclaration == app::ModelPriceDeclaration::ExplicitFree && row.inputTokens == 1'000 && row.outputTokens == 500,
            "the chat row is a known zero marked free, with its tokens (the copy resolved before the send)");
        require(env.lastMessageCost == 0, "the message carries the same zero");
        const auto totals = env.analyticsOf(env.lastConversationId);
        require(totals.costMicros == 0 && totals.unknownPriceExecutionCount == 0 && totals.priceState() == app::ExecutionPriceState::Known,
            "history after the price change: the model costs $5/$5 now, the stored free row stays a known zero");
        // a LATER turn on the now priced model is priced normally (1,000 * $5 + 500 * $5 = 7,500)
        env.client.duringSend = nullptr;
        const auto later = env.runTurn();
        require(later.costMicros == 7'500 && later.costPriceKnown && later.priceDeclaration == app::ModelPriceDeclaration::Unspecified, "the next turn is priced at the new rates and unmarked");
    }
    // undeclared at the start; during the send the owner declares it free: the row must not become free, today or later
    {
        ChatEnv env;
        env.client.duringSend = [&] { mustVoid(env.catalog->setModelPriceDeclaration(env.modelId, app::ModelPriceDeclaration::ExplicitFree), "declare free during the send"); };
        const auto row = env.runTurn();
        require(row.costMicros == 0 && !row.costPriceKnown && row.priceDeclaration == app::ModelPriceDeclaration::Unspecified,
            "a declaration made after the start does not turn the running turn into a free one");
        const auto totals = env.analyticsOf(env.lastConversationId);
        require(totals.costMicros == 0 && totals.unknownPriceExecutionCount == 1 && totals.priceState() == app::ExecutionPriceState::Unknown,
            "history: the model is declared free today, the old row stays an unknown price - never a known zero");
    }
}

void testFreeChatTurnWithLongContextAndGapStaysHonest()
{
    ChatEnv env;
    mustVoid(env.catalog->setModelPriceDeclaration(env.modelId, app::ModelPriceDeclaration::ExplicitFree), "declare free");
    // a provider usage whose accounting is untrusted is NOT repaired by the declaration (a cache breakdown above the input never reaches the
    // ledger at all: the execution service refuses it, with or without a declaration)
    env.client.usage = ai::models::TokenUsage {};
    const auto conversation = must(env.service->createConversation({std::nullopt, env.providerId, env.modelId, "Chat"}), "conversation");
    const auto turn = must(env.service->prepareTurn(conversation.id, "malformed usage"), "prepare");
    env.client.usage.inputTokens = 500;
    env.client.usage.outputTokens = 10;
    env.client.usage.accountingTrusted = false;
    const auto generated = must(env.service->generate(turn.assistantMessage.id, std::stop_token {}), "generate");
    require(generated.status == app::ChatMessageStatus::Sent, "the turn completes");
    const auto rows = must(env.executions->listExecutions(app::ModelExecutionSource::Chat, conversation.id), "rows");
    require(rows.size() == 1 && rows.front().costMicros == 0 && !rows.front().costPriceKnown, "an untrusted usage on a free model is an unknown price, not a known zero");
}

app::ProjectContextSnapshot snapshotFor(const app::Project& project)
{
    const std::string workspaceFingerprint(64, 'b');
    app::ProjectContextAssemblyInput input;
    input.projectId = project.id;
    input.workspaceFingerprint = workspaceFingerprint;
    app::ProjectContextItem identity;
    identity.text = "Project: sealed name";
    identity.source.kind = "project";
    identity.source.id = project.id;
    identity.mandatory = true;
    app::ProjectContextItem workspaceIdentity;
    workspaceIdentity.text = "Workspace baseline";
    workspaceIdentity.source.kind = "workspace";
    workspaceIdentity.source.id = "current";
    workspaceIdentity.source.digest = workspaceFingerprint;
    workspaceIdentity.mandatory = true;
    input.sections = {{app::ProjectContextCategory::ProjectMetadata, {identity}}, {app::ProjectContextCategory::WorkspaceCatalog, {workspaceIdentity}}};
    return must(app::assembleProjectContextSnapshot(input), "assemble the snapshot");
}

void testTheChatQuoteKnowsAFreeModelAndStillDoesNotInventAPrice()
{
    ChatEnv env;
    const auto snapshot = snapshotFor(env.project);
    const auto conversation = must(env.service->createConversation({env.project.id, env.providerId, env.modelId, "Quote chat"}), "conversation");

    const auto unset = must(env.service->quoteProjectContext(conversation.id, snapshot), "quote, price not set");
    require(!unset.priceKnown && unset.estimatedCostMicros == 0 && unset.estimatedInputTokens > 0, "an unset price is unknown, not free");

    mustVoid(env.catalog->setModelPriceDeclaration(env.modelId, app::ModelPriceDeclaration::ExplicitFree), "declare free");
    const auto free = must(env.service->quoteProjectContext(conversation.id, snapshot), "quote, free");
    require(free.priceKnown && free.estimatedCostMicros == 0 && free.estimatedInputTokens == unset.estimatedInputTokens,
        "a declared-free model quotes a known zero for the very same token estimate (no token reconstructed)");

    mustVoid(env.catalog->setModelPriceDeclaration(env.modelId, app::ModelPriceDeclaration::Unspecified), "remove the declaration");
    env.updateRates(2'000'000, 10'000'000);
    const auto priced = must(env.service->quoteProjectContext(conversation.id, snapshot), "quote, priced");
    require(priced.priceKnown && priced.estimatedCostMicros == 2 * priced.estimatedInputTokens, "a priced model quotes $2 per million input tokens: 2 micros a token");

    env.updateRates(0, 0);
    const auto removed = must(env.service->quoteProjectContext(conversation.id, snapshot), "quote, zero rates again");
    require(!removed.priceKnown && removed.estimatedCostMicros == 0, "after the removal the zero rates are unknown again");
}

void run(const char* name, void (*test)())
{
    try {
        test();
        std::cout << "[sqlite-price-declaration] ok: " << name << '\n';
    } catch (const std::exception& error) {
        ++failures;
        std::cerr << "[sqlite-price-declaration] FAILED: " << name << ": " << error.what() << '\n';
    }
}

} // namespace

int main()
{
    run("a new database carries both columns with the exact definition", testANewDatabaseCarriesBothColumnsWithTheExactDefinition);
    run("seeded v77 upgrade, byte-for-byte, copy keeps the old content", testASeededVersion77DatabaseUpgradesByteForByteAndTheCopyKeepsTheOldContent);
    run("replay over the step's own columns keeps values", testReplayOverTheStepsOwnColumnsKeepsEveryValue);
    run("foreign or similar column refuses the whole step and rolls back", testAForeignOrSimilarColumnRefusesTheWholeStepAndRollsBackTheOtherTable);
    run("a missing table refuses the step", testAMissingTableRefusesTheStepAtItsOwnVersion);
    run("the column CHECK refuses every contradiction and foreign value", testTheColumnCheckRefusesEveryContradictionAndEveryForeignValue);
    run("the repository is the single writer and reads strictly", testTheRepositoryIsTheSingleWriterAndReadsStrictly);
    run("an unknown declaration never clears a free model", testAnUnknownDeclarationNeverClearsAFreeModelInSqlite);
    run("an unknown finish marker leaves the SQLite row untouched", testAnUnknownFinishMarkerLeavesTheSqliteRowUntouched);
    run("a corrupt stored value fails the read", testACorruptStoredValueFailsTheReadInsteadOfBecomingAnything);
    run("Unspecified repairs an unknown declaration through the owner read, only the model gate moves",
        testUnspecifiedResetsAnUnknownDeclarationThroughTheOwnerReadAndMovesOnlyTheModelGate);
    run("the ledger marker is persisted and survives reopen", testTheLedgerMarkerIsPersistedAndSurvivesReopen);
    run("a chat turn prices from its snapshot; history protected both ways", testAChatTurnPricesFromItsSnapshotAndTheHistoryIsProtectedInBothDirections);
    run("a malformed usage on a free chat model stays unknown", testFreeChatTurnWithLongContextAndGapStaysHonest);
    run("the chat quote knows a free model", testTheChatQuoteKnowsAFreeModelAndStillDoesNotInventAPrice);
    // Every cleanup fault of the shared helper is already on stderr; one of them is enough to fail the executable.
    if (price_declaration_test::defaultFaults().count() != 0) {
        std::cerr << price_declaration_test::defaultFaults().count() << " temporary leaf fault(s)\n";
        return 3;
    }
    std::cout << (failures == 0 ? "ALL PASSED" : "FAILURES") << '\n';
    return failures == 0 ? 0 : 1;
}
