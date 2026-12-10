// L4-h B1: schema step 77 (model_executions.unrecorded_usage_turns), the gap counter's round trip through the ModelExecution service, the
// in-memory contract double and the real SQLite repository, and the optional "unrecordedUsageTurns" key of the Run usage JSON - on the
// tests' OWN temporary SQLite files only (no owner database, no app, no Qt, no HTTP).
//
// The "version 76" database is a freshly migrated database filled with rows through the real repositories, from which ONLY the column of
// step 77 is removed again (ALTER TABLE DROP COLUMN) and whose user_version is rewound to 76 - the technique of the step-74/75/76 tests.
// It is NOT a released v76 file. The legacy shape of model_executions is checked against a hand-written column list. A full dump (typeof +
// hex of every cell of every user table, plus every other schema object's SQL) taken BEFORE the upgrade is compared with the dump AFTER and
// with the pre-migration copy, byte for byte.
//
// Every setup/Result/read/cleanup failure makes the process exit non-zero; the checks are throwing require()s (active under NDEBUG).

#include "SqliteSchema.hpp"
#include "SqliteUnrecordedUsageMigration.hpp"

#include "ai/application/agents/ModelExecutionService.hpp"
#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/infrastructure/SqliteRepositories.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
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
using ai::infrastructure::SqliteModelExecutionRepository;
using ai::infrastructure::SqliteOpenOptions;
using ai::infrastructure::SqliteRunRepository;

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

template <typename T>
std::string codeOf(const ai::common::Result<T>& result)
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
            / ("aio-b1-gap-" + std::to_string(pid) + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-"
               + std::to_string(counter.fetch_add(1)));
        if (!fs::create_directory(root)) throw std::runtime_error("the temporary root already existed: " + root.string());
        database = root / "state" / "orchestrator.sqlite3";
        fs::create_directories(database.parent_path());
    }
    ~TempDir() noexcept
    {
        // The outcome of the removal and the outcome of the check that it worked are separate: a failed check is not "the folder is gone".
        std::error_code removeError;
        fs::remove_all(root, removeError);
        std::error_code existsError;
        const bool stillThere = fs::exists(root, existsError);
        if (removeError || existsError || stillThere) {
            ++cleanupFailures;
            std::cerr << "CLEANUP FAILED: " << root.string() << " remove='" << removeError.message() << "' exists='" << existsError.message() << "' left="
                      << (stillThere ? "yes" : "no") << '\n';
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

class Raw {
public:
    explicit Raw(const fs::path& file, bool readOnly = false)
    {
        require(sqlite3_open_v2(utf8(file).c_str(), &handle_, readOnly ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE), nullptr)
                == SQLITE_OK,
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

// Every cell of every user table (typeof + hex, in rowid order) and the SQL of every other schema object. `skipColumn` leaves one column of
// model_executions out (the new one), so a legacy dump and an upgraded dump are comparable.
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
            if (table == "model_executions" && name == skipColumn) continue;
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
                   "(SELECT * FROM sqlite_master WHERE name NOT LIKE 'sqlite_%' AND name <> 'model_executions' ORDER BY type,name);");
    return dump;
}

std::string columnList(const Raw& raw)
{
    return raw.text("SELECT group_concat(name,',') FROM (SELECT name FROM pragma_table_xinfo('model_executions') ORDER BY cid);");
}

// The HAND-WRITTEN model_executions columns that exist BEFORE step 77 (what a really released version-76 database has).
const char* kPreStep77Columns =
    "id,source_type,source_id,project_id,provider_id,model_id,role,position,attempt,status,request_hash,context_hash,output_artifact_id,"
    "output_content,output_preview,input_tokens,output_tokens,cost_micros,latency_ms,error_code,error_message,created_at_ms,started_at_ms,"
    "finished_at_ms,cost_price_known,cache_creation_input_tokens,cache_read_input_tokens,cache_creation_duration_partition_known,"
    "cache_creation_five_minute_input_tokens,cache_creation_one_hour_input_tokens";

// L2-1: the "version 76" fixture below is RECONSTRUCTED from the current database by removing only the step-77 column, so it keeps the column
// that the LATER step 78 added (model_executions.price_declaration, TEXT NOT NULL DEFAULT 'unspecified'; it does not reference
// unrecorded_usage_turns, so it survives the DROP). It is NOT the shape of a released version-76 file: it is the pre-77 list plus the already
// present later column, written out by hand, and every expectation about the reconstruction (and its pre-migration copy) uses this list.
const std::string kExpectedLegacyColumns = std::string(kPreStep77Columns) + ",price_declaration";

void seedProviderAndModel(const fs::path& file)
{
    Raw raw(file);
    const std::string failed = raw.exec(
        "INSERT INTO providers(id,name,kind,base_url,enabled,credential_reference,created_at_ms,updated_at_ms) VALUES"
        "('p-local','Local Ollama','local','http://127.0.0.1:11434/v1',1,NULL,1000,1001),"
        "('p-openai','OpenAI','openai','https://api.openai.com',1,'cred-openai',3000,3001);"
        "INSERT INTO models(id,provider_id,api_model_id,display_name,context_window_tokens,max_output_tokens,input_price_micros_per_million_tokens,"
        "output_price_micros_per_million_tokens,enabled,is_default,created_at_ms,updated_at_ms) VALUES"
        "('m-local','p-local','qwen3:8b','Qwen 3',32768,4096,0,0,1,1,1100,1101),"
        "('m-openai','p-openai','gpt-test','GPT Test',400000,128000,1250000,10000000,1,1,3100,3101);");
    require(failed.empty(), "could not seed the catalog rows: " + failed);
}

app::ModelExecution seedExecution(app::ModelExecutionService& service, const std::string& model, const std::string& provider, const std::string& sourceId,
    app::ModelExecutionStatus status, std::uint64_t input, std::uint64_t output, std::uint64_t gap = 0)
{
    app::CreateModelExecutionRequest create;
    create.source = app::ModelExecutionSource::Run;
    create.sourceId = sourceId;
    create.providerId = provider;
    create.modelId = model;
    create.role = "worker";
    create.position = 1;
    create.attempt = 1;
    create.requestHash = "req-" + sourceId;
    create.contextHash = "ctx-" + sourceId;
    auto created = must(service.createExecution(create), "create execution");
    must(service.startExecution(created.id), "start execution");
    app::FinishModelExecutionRequest finish;
    finish.status = status;
    finish.outputContent = "content " + sourceId;
    finish.outputPreview = "preview " + sourceId;
    finish.inputTokens = input;
    finish.outputTokens = output;
    finish.costMicros = input * 3 + output * 5;
    finish.costPriceKnown = status == app::ModelExecutionStatus::Completed;
    finish.latencyMs = 123;
    finish.errorCode = status == app::ModelExecutionStatus::Failed ? "provider.timeout" : "";
    finish.errorMessage = status == app::ModelExecutionStatus::Failed ? "late" : "";
    finish.cacheCreationInputTokens = input / 2;
    finish.cacheReadInputTokens = input / 4;
    finish.unrecordedUsageTurns = gap;
    return must(service.finishExecution(created.id, finish), "finish execution");
}

// A "version 76" database: a migrated database filled with rows through the real repositories, with ONLY the step-77 column removed and the
// version rewound.
void makeV76Database(const fs::path& file, bool seedRows = true)
{
    {
        const auto created = SqliteDatabase::open(file);
        require(created.success(), "could not create the fixture database");
    }
    if (seedRows) {
        seedProviderAndModel(file);
        const auto database = must(SqliteDatabase::open(file), "reopen to seed executions");
        SqliteModelExecutionRepository repository(database);
        app::ModelExecutionService service(repository);
        seedExecution(service, "m-local", "p-local", "run-1", app::ModelExecutionStatus::Completed, 1000, 200);
        seedExecution(service, "m-local", "p-local", "run-2", app::ModelExecutionStatus::Failed, 37, 11);
        seedExecution(service, "m-openai", "p-openai", "run-3", app::ModelExecutionStatus::Cancelled, 0, 0);
    }
    Raw raw(file);
    const std::string dropped = raw.exec("ALTER TABLE model_executions DROP COLUMN unrecorded_usage_turns;");
    require(dropped.empty(), "could not remove the step-77 column: " + dropped);
    require(raw.exec("PRAGMA user_version = 76;").empty(), "could not rewind the version");
    require(raw.number("PRAGMA user_version;") == 76, "the fixture is at version 76");
    require(columnList(raw) == kExpectedLegacyColumns,
        "the fixture's model_executions table has exactly the pre-77 columns plus the retained later price_declaration: " + columnList(raw));
    if (seedRows) {
        require(raw.number("SELECT count(*) FROM model_executions;") == 3, "the fixture has its rows");
        require(raw.number("SELECT count(*) FROM model_executions WHERE typeof(price_declaration)='text' AND price_declaration='unspecified';") == 3,
            "the retained later column holds Unspecified for every row (no row was written as an explicit Free)");
    }
}

// ---- the step ---------------------------------------------------------------------------------------------------------------------------

void testASeededVersion76DatabaseUpgradesByteForByteAndTheCopyKeepsTheOldContent()
{
    // This step is number 77 (the historical step, checked through its own helper below); the CURRENT version is whatever is supported now.
    require(detail::supportedSchemaVersion >= 77, "the supported schema version is not below this step's number (77)");
    TempDir temp;
    makeV76Database(temp.database);
    const std::string before = dumpDatabase(temp.database);
    require(before.find("#model_executions") != std::string::npos && before.find("#providers") != std::string::npos, "the dump sees the tables");
    require(before.size() > 2000, "the dump covers every table (not a stub)");
    const fs::path backups = temp.root / "backups";
    fs::path copy;
    {
        const auto opened = SqliteDatabase::open(temp.database, backupTo(backups));
        require(opened.success(), "the version-76 database must upgrade: " + (opened.success() ? std::string() : opened.error()->message));
        const auto& info = opened.value()->preMigrationBackup();
        require(info.has_value() && info->fromVersion == 76 && info->toVersion == detail::supportedSchemaVersion,
            "the copy names version 76 and the latest supported version");
        copy = info->path;
    }
    {
        Raw rawCopy(copy, true);
        require(rawCopy.number("PRAGMA user_version;") == 76, "the copy stays at version 76");
        require(columnList(rawCopy) == kExpectedLegacyColumns, "...without the new column (and with the retained price_declaration of the reconstruction)");
    }
    require(dumpDatabase(copy) == before, "the copy holds every legacy table and object byte for byte");

    Raw raw(temp.database, true);
    require(raw.number("PRAGMA user_version;") == detail::supportedSchemaVersion, "the working database is at the latest supported version");
    // ALTER TABLE ADD COLUMN appends: after the columns that exist in THIS reconstruction (the pre-77 list and the retained price_declaration).
    require(columnList(raw) == kExpectedLegacyColumns + ",unrecorded_usage_turns", "the new column is appended after every column of the reconstruction");
    require(dumpDatabase(temp.database, "unrecorded_usage_turns") == before, "every prior cell of every table and every other object is byte for byte as before");
    require(raw.number("SELECT count(*) FROM model_executions WHERE typeof(price_declaration)='text' AND price_declaration='unspecified';") == 3,
        "the retained price_declaration is still Unspecified for every row (the migration declared nothing Free)");
    require(raw.number("SELECT count(*) FROM model_executions WHERE typeof(unrecorded_usage_turns)='integer' AND unrecorded_usage_turns=0") == 3,
        "every existing execution starts with the recorded gap 0 (a statement about what was recorded, not a certificate of complete usage)");
    require(raw.text("SELECT type||'|'||\"notnull\"||'|'||dflt_value||'|'||pk||'|'||hidden FROM pragma_table_xinfo('model_executions') WHERE name='unrecorded_usage_turns';")
            == "INTEGER|1|0|0|0",
        "the column is INTEGER NOT NULL DEFAULT 0 and nothing else");
    require(raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='model_executions';").find(detail::kUnrecordedUsageColumnDefinition) != std::string::npos,
        "the stored table holds the step's exact column text (with its CHECK)");
    require(namesIn(backups).size() == 1, "exactly one copy was taken");
    {
        const auto again = SqliteDatabase::open(temp.database, backupTo(backups));
        require(again.success() && !again.value()->preMigrationBackup().has_value(), "a current database is reopened without a copy");
    }
    require(namesIn(backups).size() == 1 && raw.number("PRAGMA user_version;") == detail::supportedSchemaVersion, "...and nothing changes");
}

void testTheColumnConstraintAndTheStrictRead()
{
    TempDir temp;
    makeV76Database(temp.database);
    {
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success(), "upgrade");
    }
    {
        Raw raw(temp.database);
        require(raw.exec("UPDATE model_executions SET unrecorded_usage_turns=9223372036854775807 WHERE source_id='run-1';").empty(), "INT64_MAX is storable");
        require(!raw.exec("UPDATE model_executions SET unrecorded_usage_turns=-1 WHERE source_id='run-1';").empty(), "a negative value is refused by the CHECK");
        require(!raw.exec("UPDATE model_executions SET unrecorded_usage_turns=1.5 WHERE source_id='run-2';").empty(), "a real number is refused by typeof");
        require(!raw.exec("UPDATE model_executions SET unrecorded_usage_turns=NULL WHERE source_id='run-2';").empty(), "NULL is refused (NOT NULL)");
        // a database written by anything else: with the CHECK bypassed, the repository reads strictly and fails closed
        require(raw.exec("PRAGMA ignore_check_constraints=ON; UPDATE model_executions SET unrecorded_usage_turns=-5 WHERE source_id='run-2';").empty(),
            "plant a negative value past the CHECK");
    }
    const auto database = must(SqliteDatabase::open(temp.database), "reopen");
    SqliteModelExecutionRepository repository(database);
    const auto bad = repository.listExecutions(app::ModelExecutionSource::Run, "run-2");
    require(!bad.success() && bad.error()->code == "persistence.invalid_data", "a negative stored count is persistence.invalid_data, not a zero: " + codeOf(bad));
    const auto good = must(repository.listExecutions(app::ModelExecutionSource::Run, "run-1"), "run-1");
    require(good.size() == 1 && good[0].unrecordedUsageTurns == static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()), "INT64_MAX reads back exactly");
}

int denyUserVersionWrite(void*, int action, const char* argument1, const char* argument2, const char*, const char*)
{
    if (action == SQLITE_PRAGMA && argument1 != nullptr && std::string(argument1) == "user_version" && argument2 != nullptr) return SQLITE_DENY;
    return SQLITE_OK;
}

void testAFailureAfterTheAlterRollsTheWholeStepBackAndForeignColumnsAreRefused()
{
    {
        TempDir temp;
        makeV76Database(temp.database);
        const std::string before = dumpDatabase(temp.database);
        const std::string schemaBefore = Raw(temp.database, true).text("SELECT sql FROM sqlite_master WHERE type='table' AND name='model_executions';");
        {
            Raw raw(temp.database);
            require(sqlite3_set_authorizer(raw.handle(), denyUserVersionWrite, nullptr) == SQLITE_OK, "install the authorizer");
            const auto failed = detail::applyUnrecordedUsageMigration(raw.handle());
            require(!failed.success() && failed.error()->code == "migration.v77_failed", "a failure after the ALTER is migration.v77_failed: " + codeOf(failed));
            require(sqlite3_set_authorizer(raw.handle(), nullptr, nullptr) == SQLITE_OK, "remove the authorizer");
            require(sqlite3_get_autocommit(raw.handle()) != 0, "no transaction stays open");
            require(raw.number("PRAGMA user_version;") == 76, "the version is still 76");
            require(columnList(raw) == kExpectedLegacyColumns, "the column added inside the step is gone again");
            require(raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='model_executions';") == schemaBefore, "the stored table definition is as before");
        }
        require(dumpDatabase(temp.database) == before, "every row and object is as before");
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success(), "after the failed attempt the upgrade still succeeds");
    }

    struct Foreign {
        const char* name;
        const char* ddl;
    };
    const Foreign foreignColumns[] = {
        {"nullable integer", "ALTER TABLE model_executions ADD COLUMN unrecorded_usage_turns INTEGER DEFAULT 0;"},
        {"another default", "ALTER TABLE model_executions ADD COLUMN unrecorded_usage_turns INTEGER NOT NULL DEFAULT 7;"},
        {"without the check", "ALTER TABLE model_executions ADD COLUMN unrecorded_usage_turns INTEGER NOT NULL DEFAULT 0;"},
        {"text type", "ALTER TABLE model_executions ADD COLUMN unrecorded_usage_turns TEXT NOT NULL DEFAULT 0;"},
        {"weaker check", "ALTER TABLE model_executions ADD COLUMN unrecorded_usage_turns INTEGER NOT NULL DEFAULT 0 CHECK(unrecorded_usage_turns>=0);"},
    };
    for (const Foreign& foreign : foreignColumns) {
        TempDir temp;
        makeV76Database(temp.database);
        require(Raw(temp.database).exec(foreign.ddl).empty(), std::string("plant the foreign column: ") + foreign.name);
        const std::string before = dumpDatabase(temp.database);
        const std::string schemaBefore = Raw(temp.database, true).text("SELECT sql FROM sqlite_master WHERE type='table' AND name='model_executions';");
        const auto opened = SqliteDatabase::open(temp.database, backupTo(temp.root / "backups"));
        require(!opened.success() && opened.error()->code == "migration.v77_failed", std::string("a foreign column is refused: ") + foreign.name);
        Raw raw(temp.database, true);
        require(raw.number("PRAGMA user_version;") == 76, std::string("the version stays 76: ") + foreign.name);
        require(dumpDatabase(temp.database) == before, std::string("untouched: ") + foreign.name);
        require(raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='model_executions';") == schemaBefore, "not repaired or adopted");
    }
}

void testTheStepsDefinitionTextOutsideARealColumnIsNotAccepted()
{
    // The real column has the PRAGMA facts of the step's own column but NO CHECK; the step's definition text sits inside the quoted NAME of
    // another column (and other places that are not a declaration). The DDL is written out by hand, never built with the code under test.
    struct Decoy {
        const char* name;
        const char* ddl;
    };
    const Decoy decoys[] = {
        {"double-quoted column name",
         R"sql(CREATE TABLE model_executions(id TEXT PRIMARY KEY, unrecorded_usage_turns INTEGER NOT NULL DEFAULT 0, "decoy,UNRECORDED_USAGE_TURNS INTEGER NOT NULL DEFAULT 0 CHECK(TYPEOF(UNRECORDED_USAGE_TURNS)='integer'AND UNRECORDED_USAGE_TURNS>=0),tail" TEXT))sql"},
        {"bracket-quoted column name",
         R"sql(CREATE TABLE model_executions(id TEXT PRIMARY KEY, unrecorded_usage_turns INTEGER NOT NULL DEFAULT 0, [decoy,UNRECORDED_USAGE_TURNS INTEGER NOT NULL DEFAULT 0 CHECK(TYPEOF(UNRECORDED_USAGE_TURNS)='integer'AND UNRECORDED_USAGE_TURNS>=0),tail] TEXT))sql"},
        {"nested table check expression",
         R"sql(CREATE TABLE model_executions(id TEXT PRIMARY KEY, unrecorded_usage_turns INTEGER NOT NULL DEFAULT 0, CHECK(id <> ',unrecorded_usage_turns INTEGER NOT NULL DEFAULT 0 CHECK(typeof(unrecorded_usage_turns)=''integer'' AND unrecorded_usage_turns>=0),')))sql"},
    };
    for (const Decoy& decoy : decoys) {
        TempDir temp;
        Raw raw(temp.database);
        const std::string set = raw.exec(std::string(decoy.ddl) + "; INSERT INTO model_executions(id, unrecorded_usage_turns) VALUES('e1', 4); PRAGMA user_version = 76;");
        require(set.empty(), std::string("could not build the decoy table '") + decoy.name + "': " + set);
        require(raw.text("SELECT type||'|'||\"notnull\"||'|'||dflt_value||'|'||pk||'|'||hidden FROM pragma_table_xinfo('model_executions') WHERE name='unrecorded_usage_turns';")
                == "INTEGER|1|0|0|0",
            std::string("the decoy's real column has the step's PRAGMA facts: ") + decoy.name);
        const std::string schemaBefore = raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='model_executions';");
        const auto result = detail::applyUnrecordedUsageMigration(raw.handle());
        require(!result.success() && result.error()->code == "migration.v77_failed", std::string("the decoy must be refused: ") + decoy.name + " / " + codeOf(result));
        require(raw.number("PRAGMA user_version;") == 76 && sqlite3_get_autocommit(raw.handle()) != 0, std::string("version 76, no open transaction: ") + decoy.name);
        require(raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='model_executions';") == schemaBefore
                    && raw.text("SELECT unrecorded_usage_turns FROM model_executions WHERE id='e1';") == "4",
            std::string("SQL and data untouched: ") + decoy.name);
    }
    // a missing table is refused too
    {
        TempDir temp;
        Raw raw(temp.database);
        require(raw.exec("PRAGMA user_version = 76; CREATE TABLE unrelated(x);").empty(), "a database with no model_executions table");
        const auto failed = detail::applyUnrecordedUsageMigration(raw.handle());
        require(!failed.success() && failed.error()->code == "migration.v77_failed", "no table: migration.v77_failed");
        require(raw.number("PRAGMA user_version;") == 76 && sqlite3_get_autocommit(raw.handle()) != 0, "...nothing changed");
    }
}

void testReplayOverTheStepsOwnColumnKeepsEveryValue()
{
    TempDir temp;
    makeV76Database(temp.database);
    {
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success(), "upgrade");
    }
    {
        Raw raw(temp.database);
        require(raw.exec("UPDATE model_executions SET unrecorded_usage_turns=3 WHERE source_id='run-2'; PRAGMA user_version = 76;").empty(), "store a gap, rewind the version");
    }
    const std::string before = dumpDatabase(temp.database);
    const std::string schemaBefore = Raw(temp.database, true).text("SELECT sql FROM sqlite_master WHERE type='table' AND name='model_executions';");
    {
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success(), "a replay over the step's own exact column is accepted: " + (opened.success() ? std::string() : opened.error()->message));
    }
    Raw raw(temp.database, true);
    require(raw.number("PRAGMA user_version;") == detail::supportedSchemaVersion, "...and ends at the latest supported version");
    require(raw.number("SELECT unrecorded_usage_turns FROM model_executions WHERE source_id='run-2';") == 3, "...the stored gap is kept");
    require(dumpDatabase(temp.database) == before, "...with every cell byte for byte");
    require(raw.text("SELECT sql FROM sqlite_master WHERE type='table' AND name='model_executions';") == schemaBefore, "...and the table definition untouched");
}

// ---- the counter through the service and the two repositories ----------------------------------------------------------------------------

void roundTrip(app::ModelExecutionService& service, const std::function<std::optional<app::ModelExecution>(const std::string&)>& reread,
    const std::string& label)
{
    const auto failed = seedExecution(service, "m-local", "p-local", "gap-failed", app::ModelExecutionStatus::Failed, 37, 11, 3);
    require(failed.unrecordedUsageTurns == 3 && failed.inputTokens == 37 && failed.outputTokens == 11, label + ": the finished Failed row says gap 3 and keeps the known tokens");
    const auto cancelled = seedExecution(service, "m-local", "p-local", "gap-cancelled", app::ModelExecutionStatus::Cancelled, 0, 0, 2);
    require(cancelled.unrecordedUsageTurns == 2 && cancelled.inputTokens == 0, label + ": the Cancelled row says gap 2 and no invented tokens");
    const auto clean = seedExecution(service, "m-local", "p-local", "gap-none", app::ModelExecutionStatus::Completed, 100, 20);
    require(clean.unrecordedUsageTurns == 0, label + ": a row without a recorded gap is 0");
    const auto reloadedFailed = reread(failed.id);
    const auto reloadedCancelled = reread(cancelled.id);
    require(reloadedFailed.has_value() && reloadedFailed->unrecordedUsageTurns == 3 && reloadedFailed->costPriceKnown == failed.costPriceKnown,
        label + ": the stored Failed row reads back gap 3 (and the price flag is its own, untouched, fact)");
    require(reloadedCancelled.has_value() && reloadedCancelled->unrecordedUsageTurns == 2, label + ": the stored Cancelled row reads back gap 2");

    // a value outside the durable range is refused, never narrowed or zeroed, and the row stays Running
    app::CreateModelExecutionRequest create;
    create.source = app::ModelExecutionSource::Run;
    create.sourceId = "gap-range";
    create.providerId = "p-local";
    create.modelId = "m-local";
    create.role = "worker";
    create.requestHash = "r";
    create.contextHash = "c";
    const auto created = must(service.createExecution(create), "create");
    must(service.startExecution(created.id), "start");
    app::FinishModelExecutionRequest tooBig;
    tooBig.status = app::ModelExecutionStatus::Failed;
    tooBig.unrecordedUsageTurns = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1;
    const auto refused = service.finishExecution(created.id, tooBig);
    require(!refused.success() && refused.error()->code == "model_execution.invalid_usage_gap", label + ": INT64_MAX + 1 is refused: " + codeOf(refused));
    const auto still = reread(created.id);
    require(still.has_value() && still->status == app::ModelExecutionStatus::Running && still->unrecordedUsageTurns == 0, label + ": the row was not changed by the refusal");
    app::FinishModelExecutionRequest maximum;
    maximum.status = app::ModelExecutionStatus::Failed;
    maximum.unrecordedUsageTurns = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    const auto accepted = service.finishExecution(created.id, maximum);
    require(accepted.success() && accepted.value().unrecordedUsageTurns == static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()),
        label + ": INT64_MAX itself is accepted");
}

void testTheGapRoundTripsThroughTheInMemoryDouble()
{
    app::InMemoryModelExecutionRepository repository;
    app::ModelExecutionService service(repository);
    roundTrip(service, [&](const std::string& id) { return must(service.findExecution(id), "find"); }, "in-memory");
    // the double refuses an out-of-range value written around the service too
    app::ModelExecution row = must(repository.listExecutions(app::ModelExecutionSource::Run, "gap-failed"), "list").front();
    row.unrecordedUsageTurns = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1;
    const auto direct = repository.updateExecution(row);
    require(!direct.success() && direct.error()->code == "persistence.value_out_of_range", "the in-memory double refuses INT64_MAX + 1: " + codeOf(direct));
}

void testTheGapRoundTripsThroughSqliteAndSurvivesAReopen()
{
    TempDir temp;
    {
        const auto created = SqliteDatabase::open(temp.database);
        require(created.success(), "open");
    }
    seedProviderAndModel(temp.database);
    ai::application::ModelExecutionId failedId;
    {
        const auto database = must(SqliteDatabase::open(temp.database), "open");
        SqliteModelExecutionRepository repository(database);
        app::ModelExecutionService service(repository);
        roundTrip(service, [&](const std::string& id) { return must(service.findExecution(id), "find"); }, "sqlite");
        failedId = must(repository.listExecutions(app::ModelExecutionSource::Run, "gap-failed"), "list").front().id;
        // written around the service: the repository refuses the out-of-range value, never narrows it
        app::ModelExecution row = must(service.findExecution(failedId), "find").value();
        row.unrecordedUsageTurns = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1;
        const auto direct = repository.updateExecution(row);
        require(!direct.success() && direct.error()->code == "persistence.value_out_of_range", "SQLite refuses INT64_MAX + 1: " + codeOf(direct));
        require(must(service.findExecution(failedId), "find").value().unrecordedUsageTurns == 3, "...and the stored value stays 3");
    }
    // after a reopen of the file (a new connection)
    {
        const auto database = must(SqliteDatabase::open(temp.database), "reopen");
        SqliteModelExecutionRepository repository(database);
        const auto reread = must(repository.findExecution(failedId), "find");
        require(reread.has_value() && reread->unrecordedUsageTurns == 3 && reread->status == app::ModelExecutionStatus::Failed, "the gap survived the reopen");
    }
    Raw raw(temp.database, true);
    require(raw.number("SELECT unrecorded_usage_turns FROM model_executions WHERE source_id='gap-cancelled';") == 2, "an independent SQL read sees the Cancelled gap 2");
}

// ---- the Run usage JSON -----------------------------------------------------------------------------------------------------------------

app::Run baseRun(const std::string& id)
{
    app::Run run;
    run.id = id;
    run.projectId = "proj-1";
    run.title = "gap fixture";
    run.task = "gap fixture";
    run.workflowId = "mock-sequential-v1";
    run.status = app::RunStatus::Queued;
    run.maxParallelism = 1;
    run.createdAt = std::chrono::system_clock::now();
    return run;
}

void testTheRunUsageJsonKeyIsOptionalAndStrict()
{
    TempDir temp;
    {
        const auto created = SqliteDatabase::open(temp.database);
        require(created.success(), "open");
    }
    require(Raw(temp.database).exec("INSERT INTO projects(id,name,description,root_path,status,created_at_ms,updated_at_ms) "
                                    "VALUES('proj-1','P','d','C:/fixture/1','active',1,1);").empty(), "seed the project");
    const auto database = must(SqliteDatabase::open(temp.database), "reopen");
    SqliteRunRepository runs(database);

    // a Run without a gap keeps its exact historical JSON (no new key) and reads back 0
    must(runs.insertRun(baseRun("run-old")), "insert a Run without a gap");
    {
        Raw raw(temp.database, true);
        require(raw.text("SELECT provider_budget_usage_json FROM runs WHERE id='run-old';").find("unrecordedUsageTurns") == std::string::npos,
            "no gap -> the key is not written");
    }
    require(must(runs.findRun("run-old"), "find").value().providerBudgetUsage.unrecordedUsageTurns == 0, "absent -> 0");

    // a recorded gap is written as the new key and read back; it requires non-authoritative usage
    app::Run gapRun = baseRun("run-gap");
    gapRun.providerBudgetUsage.usageAuthoritative = false;
    gapRun.providerBudgetUsage.unrecordedUsageTurns = 4;
    gapRun.providerBudgetUsage.inputTokens = 37;
    gapRun.providerBudgetUsage.outputTokens = 11;
    must(runs.insertRun(gapRun), "insert a Run with a gap");
    {
        Raw raw(temp.database, true);
        require(raw.text("SELECT provider_budget_usage_json FROM runs WHERE id='run-gap';").find("\"unrecordedUsageTurns\":4") != std::string::npos,
            "a recorded gap is written as the key");
    }
    const auto readBack = must(runs.findRun("run-gap"), "find").value();
    require(readBack.providerBudgetUsage.unrecordedUsageTurns == 4 && !readBack.providerBudgetUsage.usageAuthoritative
                && readBack.providerBudgetUsage.inputTokens == 37 && readBack.providerBudgetUsage.outputTokens == 11,
        "the gap and the known tokens read back");
    // it survives an update of the Run row (the gap is not zeroed by a later terminal write)
    app::Run finished = readBack;
    finished.status = app::RunStatus::Failed;
    must(runs.updateRun(finished), "update");
    require(must(runs.findRun("run-gap"), "find").value().providerBudgetUsage.unrecordedUsageTurns == 4, "the gap survives a later write of the Run");

    // the contradiction is refused when it would be SAVED
    app::Run contradiction = baseRun("run-bad-save");
    contradiction.providerBudgetUsage.unrecordedUsageTurns = 1;   // usageAuthoritative stays true
    const auto refusedSave = runs.insertRun(contradiction);
    require(!refusedSave.success() && refusedSave.error()->code == "persistence.invalid_data", "a gap with authoritative usage is not saved: " + codeOf(refusedSave));
    app::Run tooLarge = baseRun("run-bad-range");
    tooLarge.providerBudgetUsage.usageAuthoritative = false;
    tooLarge.providerBudgetUsage.unrecordedUsageTurns = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1;
    const auto refusedRange = runs.insertRun(tooLarge);
    require(!refusedRange.success() && refusedRange.error()->code == "persistence.invalid_data", "a gap beyond INT64_MAX is not saved or narrowed: " + codeOf(refusedRange));

    // ... and when it is READ: every wrong form of the new key fails the read, none is converted
    const std::string head =
        R"({"turnsStarted":1,"turnsCompleted":0,"inputTokens":0,"outputTokens":0,"toolCalls":0,"toolResultBytes":0,"usageAuthoritative":false,"stopCode":"")";
    struct Bad {
        const char* name;
        std::string json;
    };
    const Bad bad[] = {
        {"a bool", head + R"(,"unrecordedUsageTurns":true})"},
        {"a float", head + R"(,"unrecordedUsageTurns":1.5})"},
        {"an exponent form", head + R"(,"unrecordedUsageTurns":1e2})"},
        {"a negative", head + R"(,"unrecordedUsageTurns":-1})"},
        {"a string", head + R"(,"unrecordedUsageTurns":"3"})"},
        {"above INT64_MAX", head + R"(,"unrecordedUsageTurns":9223372036854775808})"},
        {"authoritative usage", std::string(R"({"turnsStarted":1,"turnsCompleted":0,"inputTokens":0,"outputTokens":0,"toolCalls":0,"toolResultBytes":0,"usageAuthoritative":true,"stopCode":"","unrecordedUsageTurns":2})")},
    };
    for (const Bad& item : bad) {
        {
            Raw raw(temp.database);
            require(raw.exec("UPDATE runs SET provider_budget_usage_json='" + item.json + "' WHERE id='run-gap';").empty(), std::string("plant: ") + item.name);
        }
        const auto read = runs.findRun("run-gap");
        require(!read.success() && read.error()->code == "persistence.invalid_data", std::string("the read refuses ") + item.name + ": " + codeOf(read));
    }
    {
        Raw raw(temp.database);
        require(raw.exec("UPDATE runs SET provider_budget_usage_json='" + head + R"(,"unrecordedUsageTurns":9223372036854775807})" + "' WHERE id='run-gap';").empty(), "plant INT64_MAX");
    }
    require(must(runs.findRun("run-gap"), "find").value().providerBudgetUsage.unrecordedUsageTurns == static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()),
        "INT64_MAX is the largest accepted value");
}

// ---- runner -----------------------------------------------------------------------------------------------------------------------------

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
    run("seeded v76 upgrade, byte-for-byte, copy keeps the old content", testASeededVersion76DatabaseUpgradesByteForByteAndTheCopyKeepsTheOldContent);
    run("column constraint and strict read", testTheColumnConstraintAndTheStrictRead);
    run("rollback after the ALTER; foreign columns refused", testAFailureAfterTheAlterRollsTheWholeStepBackAndForeignColumnsAreRefused);
    run("definition text outside a real column refused", testTheStepsDefinitionTextOutsideARealColumnIsNotAccepted);
    run("replay over the step's own column keeps values", testReplayOverTheStepsOwnColumnKeepsEveryValue);
    run("gap round trip, in-memory double", testTheGapRoundTripsThroughTheInMemoryDouble);
    run("gap round trip, SQLite, survives a reopen", testTheGapRoundTripsThroughSqliteAndSurvivesAReopen);
    run("Run usage JSON key optional and strict", testTheRunUsageJsonKeyIsOptionalAndStrict);
    if (cleanupFailures != 0) {
        std::cerr << cleanupFailures << " temporary folder(s) could not be removed\n";
        return 3;
    }
    std::cout << (failures == 0 ? "ALL PASSED" : "FAILURES") << '\n';
    return failures == 0 ? 0 : 1;
}
