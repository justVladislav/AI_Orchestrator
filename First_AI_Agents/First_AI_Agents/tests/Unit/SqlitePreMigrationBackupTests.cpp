// P3-0: the verified copy SqliteDatabase::open() takes of an existing database BEFORE it upgrades the schema.
//
// Every database here is a temporary fixture. The schema version stays 70: the "database that needs an upgrade" is a freshly migrated
// database whose step-70 table is dropped and whose user_version is rewound to 69 (the same technique the step-70 tests use). The
// current schema is 71: every upgrade here also runs step 71, and the fixtures drop the step-71 table too so that a "v69" or "v70"
// database really lacks the objects of the later steps.
//
// The checks use throwing require(), so they stay active under NDEBUG.
#include "SqlitePreMigrationBackup.hpp"

#include "ai/infrastructure/SqliteRepositories.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>
#include "SqliteSchema.hpp"
namespace { constexpr int kLatestSchemaVersion = ai::infrastructure::sqlite_detail::supportedSchemaVersion; }

namespace {

namespace fs = std::filesystem;
using ai::infrastructure::PreMigrationBackupInfo;
using ai::infrastructure::SqliteDatabase;
using ai::infrastructure::SqliteOpenOptions;
namespace detail = ai::infrastructure::sqlite_detail;

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

struct TempDir {
    fs::path root;
    fs::path database;

    TempDir()
    {
        static std::atomic<int> counter {0};
        root = fs::temp_directory_path()
            / ("ai-orchestrator-premigration-"
                + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-"
                + std::to_string(counter.fetch_add(1)));
        database = root / "state" / "orchestrator.sqlite3";
        fs::create_directories(database.parent_path());
    }

    ~TempDir()
    {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
};

// Resets the closed test seam whatever happens.
struct SeamGuard {
    explicit SeamGuard(detail::BackupTestSeam seam) { detail::setBackupTestSeam(std::move(seam)); }
    ~SeamGuard() { detail::setBackupTestSeam({}); }
};

std::string utf8(const fs::path& path)
{
    const auto text = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

// Runs SQL through a raw connection; returns "" on success, the SQLite message otherwise.
std::string rawExec(const fs::path& databasePath, const char* sql, bool readOnly = false)
{
    sqlite3* handle = nullptr;
    require(sqlite3_open_v2(utf8(databasePath).c_str(), &handle,
                readOnly ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK,
        "Could not open the database through native sqlite3");
    char* message = nullptr;
    const int result = sqlite3_exec(handle, sql, nullptr, nullptr, &message);
    std::string text = result == SQLITE_OK ? std::string {} : (message != nullptr ? message : "unknown SQLite error");
    sqlite3_free(message);
    sqlite3_close_v2(handle);
    return text;
}

std::string rawText(const fs::path& databasePath, const char* sql, bool readOnly = false)
{
    sqlite3* handle = nullptr;
    require(sqlite3_open_v2(utf8(databasePath).c_str(), &handle,
                readOnly ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK,
        "Could not open the database through native sqlite3");
    sqlite3_stmt* statement = nullptr;
    require(sqlite3_prepare_v2(handle, sql, -1, &statement, nullptr) == SQLITE_OK, "Could not prepare the probe");
    std::string value;
    if (sqlite3_step(statement) == SQLITE_ROW) {
        const unsigned char* text = sqlite3_column_text(statement, 0);
        value = text != nullptr ? reinterpret_cast<const char*>(text) : "";
    } else {
        value = "<no row>";
    }
    sqlite3_finalize(statement);
    sqlite3_close_v2(handle);
    return value;
}

long long rawNumber(const fs::path& databasePath, const char* sql, bool readOnly = false)
{
    return std::stoll(rawText(databasePath, sql, readOnly));
}

std::string fileBytes(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void writeBytes(const fs::path& path, const std::string& bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
}

std::vector<std::string> namesIn(const fs::path& directory)
{
    std::vector<std::string> names;
    std::error_code ignored;
    for (const auto& entry : fs::directory_iterator(directory, ignored)) {
        names.push_back(entry.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

// A migrated database with `rows` projects whose step-70 table is dropped and whose version is rewound to 69.
void makeV69Database(const fs::path& databasePath, int rows)
{
    {
        const auto opened = SqliteDatabase::open(databasePath);
        require(opened.success(), "Could not create the fixture database");
    }
    for (int row = 1; row <= rows; ++row) {
        const std::string sql = "INSERT INTO projects(id,name,description,root_path,status,created_at_ms,updated_at_ms) VALUES('p"
            + std::to_string(row) + "','Fixture " + std::to_string(row) + "','d','C:/fixture/" + std::to_string(row)
            + "','active',1,1);";
        require(rawExec(databasePath, sql.c_str()).empty(), "Could not seed the fixture");
    }
    require(rawExec(databasePath, "DROP TABLE project_output_approvals; DROP TABLE project_verification_readiness; PRAGMA user_version = 69;")
                .empty(),
        "Could not rewind the fixture to v69");
}

// A migrated database whose step-71 table is dropped and whose version is rewound to 70: a real "previous release" database.
void makeV70Database(const fs::path& databasePath, int rows)
{
    {
        const auto opened = SqliteDatabase::open(databasePath);
        require(opened.success(), "Could not create the fixture database");
    }
    for (int row = 1; row <= rows; ++row) {
        const std::string sql = "INSERT INTO projects(id,name,description,root_path,status,created_at_ms,updated_at_ms) VALUES('p"
            + std::to_string(row) + "','Fixture " + std::to_string(row) + "','d','C:/fixture/" + std::to_string(row)
            + "','active',1,1);";
        require(rawExec(databasePath, sql.c_str()).empty(), "Could not seed the fixture");
    }
    require(rawExec(databasePath, "DROP TABLE project_output_approvals; PRAGMA user_version = 70;").empty(),
        "Could not rewind the fixture to v70");
    require(rawNumber(databasePath,
                "SELECT count(*) FROM sqlite_master WHERE name IN ('project_output_approvals','project_output_approvals_pair_idx',"
                "'project_output_approvals_limit');")
            == 0,
        "The v70 fixture must carry no object of step 71");
}

void requireVerifiedV70Copy(const fs::path& copy, long long rows)
{
    require(rawNumber(copy, "PRAGMA user_version;", true) == 70, "The copy must carry the original version 70");
    require(rawText(copy, "PRAGMA integrity_check;", true) == "ok", "The copy must pass the integrity check");
    require(rawNumber(copy, "SELECT count(*) FROM projects;", true) == rows, "The copy must hold the data");
    require(rawNumber(copy, "SELECT count(*) FROM sqlite_master WHERE name = 'project_output_approvals';", true) == 0,
        "The copy must not carry the table of step 71");
    require(rawNumber(copy, "SELECT count(*) FROM sqlite_master WHERE name = 'project_verification_readiness' AND type = 'table';", true)
            == 1,
        "The copy must carry the table of step 70");
}

SqliteOpenOptions optionsFor(const fs::path& directory)
{
    SqliteOpenOptions options;
    options.preMigrationBackupDirectory = directory;
    return options;
}

void requireStillV69Untouched(const fs::path& databasePath, long long rows)
{
    require(rawNumber(databasePath, "PRAGMA user_version;") == 69, "The database must still be at version 69");
    require(rawNumber(databasePath,
                "SELECT count(*) FROM sqlite_master WHERE name = 'project_verification_readiness' AND type = 'table';")
            == 0,
        "No migration statement may have run");
    require(rawNumber(databasePath, "SELECT count(*) FROM projects;") == rows, "The data must be intact");
}

void requireVerifiedV69Copy(const fs::path& copy, long long rows)
{
    // Raw read-only: the version of the copy is observed BEFORE any ordinary open() could migrate it.
    require(rawNumber(copy, "PRAGMA user_version;", true) == 69, "The copy must carry the original version 69");
    require(rawText(copy, "PRAGMA integrity_check;", true) == "ok", "The copy must pass the integrity check");
    require(rawNumber(copy, "SELECT count(*) FROM projects;", true) == rows, "The copy must hold the data");
    require(rawNumber(copy,
                "SELECT count(*) FROM sqlite_master WHERE name = 'project_verification_readiness' AND type = 'table';", true)
            == 0,
        "The copy must be the state from BEFORE the upgrade");
}

// PB1
void testAnUpgradeTakesAVerifiedRawCopyFirst()
{
    TempDir temp;
    makeV69Database(temp.database, 3);
    const fs::path backups = temp.root / "backups";
    fs::path backupPath;
    {
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(opened.success(), "The upgrade must succeed");
        const auto& info = opened.value()->preMigrationBackup();
        require(info.has_value(), "The upgrade must report its copy");
        require(info->fromVersion == 69 && info->toVersion == kLatestSchemaVersion, "The copy must name both versions");
        require(info->path.parent_path() == backups, "The copy lives in the configured folder");
        require(info->sizeBytes > 0 && fs::exists(info->path), "The copy must exist");
        backupPath = info->path;
    }
    requireVerifiedV69Copy(backupPath, 3);
    require(rawNumber(temp.database, "PRAGMA user_version;") == kLatestSchemaVersion, "The working database is upgraded");
    require(rawNumber(temp.database, "SELECT count(*) FROM projects;") == 3, "...and keeps its data");
    require(namesIn(backups).size() == 1, "Exactly one copy: no .part and no second file");
    require(namesIn(backups).front().find(".part") == std::string::npos, "...and it is the published name");
}

// PB2: committed content that is still only in the WAL must be in the copy - what separates the Online Backup API from copying .db.
void testCommittedWalContentIsInTheCopy()
{
    TempDir temp;
    makeV69Database(temp.database, 1);

    sqlite3* side = nullptr;
    require(sqlite3_open_v2(utf8(temp.database).c_str(), &side, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "side connection");
    require(sqlite3_exec(side, "PRAGMA journal_mode = WAL; PRAGMA wal_autocheckpoint = 0;", nullptr, nullptr, nullptr) == SQLITE_OK,
        "WAL without checkpoints");
    require(sqlite3_exec(side,
                "INSERT INTO projects(id,name,description,root_path,status,created_at_ms,updated_at_ms) "
                "VALUES('wal-only','In the WAL','d','C:/fixture/wal','active',1,1);",
                nullptr, nullptr, nullptr)
            == SQLITE_OK,
        "committed write into the WAL");

    const fs::path walFile = fs::path(temp.database.string() + "-wal");
    require(fs::exists(walFile) && fs::file_size(walFile) > 0, "The committed row must be waiting in a non-empty WAL");

    // Copying only the .db file loses it: this is the naive copy the Online Backup API replaces.
    const fs::path naive = temp.root / "naive" / "orchestrator.sqlite3";
    fs::create_directories(naive.parent_path());
    fs::copy_file(temp.database, naive);
    require(rawNumber(naive, "SELECT count(*) FROM projects WHERE id = 'wal-only';") == 0,
        "The row must NOT be in the main file: a .db-only copy would lose it");

    fs::path backupPath;
    {
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(temp.root / "backups"));
        require(opened.success(), "The upgrade must succeed while another connection is idle");
        backupPath = opened.value()->preMigrationBackup()->path;
    }
    sqlite3_close_v2(side);

    require(rawNumber(backupPath, "SELECT count(*) FROM projects WHERE id = 'wal-only';", true) == 1,
        "The WAL-resident committed row must be in the copy");
    requireVerifiedV69Copy(backupPath, 2);
}

// PB3
void testANewOrEmptyDatabaseGetsNoCopy()
{
    {
        TempDir temp;
        const fs::path backups = temp.root / "backups";
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(opened.success(), "A new database is created");
        require(!opened.value()->preMigrationBackup().has_value(), "...without a copy");
        require(!fs::exists(backups), "...and without creating the backup folder");
        require(rawNumber(temp.database, "PRAGMA user_version;") == kLatestSchemaVersion, "...at the current version");
    }
    {
        TempDir temp;
        writeBytes(temp.database, "");
        const fs::path backups = temp.root / "backups";
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(opened.success() && !opened.value()->preMigrationBackup().has_value(), "A zero-byte file is a new database");
        require(!fs::exists(backups), "...with no backup folder");
    }
    {
        // An initialised but empty database: version 0, no objects.
        TempDir temp;
        sqlite3* handle = nullptr;
        require(sqlite3_open_v2(utf8(temp.database).c_str(), &handle, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK,
            "create an empty database");
        sqlite3_exec(handle, "CREATE TABLE tmp(x); DROP TABLE tmp;", nullptr, nullptr, nullptr);
        sqlite3_close_v2(handle);
        const fs::path backups = temp.root / "backups";
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(opened.success() && !opened.value()->preMigrationBackup().has_value() && !fs::exists(backups),
            "An empty version-0 database is new");
    }
}

// PB3b: user_version 0 does not prove the file is new.
void testANonEmptyUnversionedDatabaseIsRefusedBeforeAnyChange()
{
    TempDir temp;
    {
        sqlite3* handle = nullptr;
        require(sqlite3_open_v2(utf8(temp.database).c_str(), &handle, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK,
            "create the foreign database");
        require(sqlite3_exec(handle, "CREATE TABLE notes(text TEXT); INSERT INTO notes VALUES('somebody''s data');", nullptr,
                    nullptr, nullptr)
                == SQLITE_OK,
            "seed the foreign database");
        sqlite3_close_v2(handle);
    }
    const std::string before = fileBytes(temp.database);
    const fs::path backups = temp.root / "backups";
    const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
    require(!opened.success() && opened.error()->code == "migration.unversioned_database",
        "A database with data and no version is refused with its own code");
    require(fileBytes(temp.database) == before, "The file must be byte-for-byte unchanged");
    require(rawText(temp.database, "PRAGMA journal_mode;") == "delete", "The journal mode must not have been switched");
    require(rawNumber(temp.database, "SELECT count(*) FROM sqlite_master WHERE name = 'projects';") == 0,
        "No migration DDL may have run");
    require(!fs::exists(backups), "...and no backup folder is created");
}

// PB4
void testACurrentDatabaseIsReopenedWithoutCopies()
{
    TempDir temp;
    const fs::path backups = temp.root / "backups";
    for (int round = 0; round < 3; ++round) {
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(opened.success() && !opened.value()->preMigrationBackup().has_value(), "A current database needs no copy");
    }
    require(!fs::exists(backups), "...and repeated opens create nothing");
}

// PB5
void testWithoutTheOptionNothingChanges()
{
    {
        TempDir temp;
        makeV69Database(temp.database, 2);
        const auto opened = SqliteDatabase::open(temp.database);
        require(opened.success() && !opened.value()->preMigrationBackup().has_value(), "No option, no copy");
        require(rawNumber(temp.database, "PRAGMA user_version;") == kLatestSchemaVersion, "...and the upgrade runs as it always did");
        require(!fs::exists(temp.root / "backups"), "...with no folder");
    }
    {
        TempDir temp;
        const fs::path backups = temp.root / "backups";
        const auto opened = SqliteDatabase::open(":memory:", optionsFor(backups));
        require(opened.success() && !opened.value()->preMigrationBackup().has_value() && !fs::exists(backups),
            "An in-memory database never gets a copy");
    }
}

// PB6
void testAnUnusableBackupFolderBlocksTheUpgrade()
{
    TempDir temp;
    makeV69Database(temp.database, 2);
    const fs::path blocker = temp.root / "backups";
    writeBytes(blocker, "not a folder");
    const auto opened = SqliteDatabase::open(temp.database, optionsFor(blocker));
    require(!opened.success() && opened.error()->code == "migration.backup_failed", "No folder, no upgrade");
    requireStillV69Untouched(temp.database, 2);
    require(fileBytes(blocker) == "not a folder", "The blocking file is untouched");
}

// PB7
void testCopyVerifyAndPublishFailuresBlockTheUpgradeAndLeaveNothingBehind()
{
    const detail::BackupFaultForTesting faults[] = {detail::BackupFaultForTesting::Copy, detail::BackupFaultForTesting::Verify,
        detail::BackupFaultForTesting::Publish};
    for (const auto fault : faults) {
        TempDir temp;
        makeV69Database(temp.database, 2);
        const fs::path backups = temp.root / "backups";
        writeBytes(backups / "earlier.sqlite", "an earlier backup");
        {
            SeamGuard guard({fault, {}});
            const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
            require(!opened.success() && opened.error()->code == "migration.backup_failed", "The failure blocks the upgrade");
            require(opened.error()->message.find("verified copy") != std::string::npos, "...with a readable reason");
        }
        requireStillV69Untouched(temp.database, 2);
        require(namesIn(backups) == std::vector<std::string> {"earlier.sqlite"},
            "Only the files of the failed attempt are removed: nothing is left, nothing else is touched");
        require(fileBytes(backups / "earlier.sqlite") == "an earlier backup", "An earlier backup is never touched");

        // The same database upgrades once the fault is gone.
        const auto again = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(again.success() && again.value()->preMigrationBackup().has_value(), "A later attempt succeeds");
        require(namesIn(backups).size() == 2, "...and adds exactly one copy");
    }
}

// PB8
void testAnOccupiedFinalOrPartNameIsNeverOverwritten()
{
    const std::string stamp = "20250101T000000Z";
    const std::string finalName = "orchestrator.sqlite3.pre-migration-v69-to-v" + std::to_string(kLatestSchemaVersion) + "." + stamp + ".sqlite";
    {   // the final name is taken
        TempDir temp;
        makeV69Database(temp.database, 2);
        const fs::path backups = temp.root / "backups";
        writeBytes(backups / finalName, "SENTINEL-FINAL");
        SeamGuard guard({detail::BackupFaultForTesting::None, stamp});
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(opened.success(), "A taken final name does not block the upgrade");
        require(fileBytes(backups / finalName) == "SENTINEL-FINAL", "The existing file is not replaced");
        const fs::path published = opened.value()->preMigrationBackup()->path;
        require(published != backups / finalName && published.filename().string().find(".1.sqlite") != std::string::npos,
            "The copy takes the next free name");
        requireVerifiedV69Copy(published, 2);
    }
    {   // the .part name is taken
        TempDir temp;
        makeV69Database(temp.database, 2);
        const fs::path backups = temp.root / "backups";
        writeBytes(backups / (finalName + ".part"), "SENTINEL-PART");
        SeamGuard guard({detail::BackupFaultForTesting::None, stamp});
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(opened.success(), "A taken .part name does not block the upgrade");
        require(fileBytes(backups / (finalName + ".part")) == "SENTINEL-PART", "The foreign .part is neither opened nor removed");
        requireVerifiedV69Copy(opened.value()->preMigrationBackup()->path, 2);
    }
    {   // the working-folder name is taken by a foreign folder with content, and by a foreign file
        for (const bool folder : {true, false}) {
            TempDir temp;
            makeV69Database(temp.database, 2);
            const fs::path backups = temp.root / "backups";
            const fs::path foreign = backups / (finalName + ".attempt");
            if (folder) writeBytes(foreign / "keep.txt", "SENTINEL-FOLDER");
            else writeBytes(foreign, "SENTINEL-FILE");
            SeamGuard guard({detail::BackupFaultForTesting::None, stamp});
            const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
            require(opened.success(), "A taken working-folder name does not block the upgrade");
            require(fileBytes(folder ? foreign / "keep.txt" : foreign) == (folder ? "SENTINEL-FOLDER" : "SENTINEL-FILE"),
                "The foreign working folder or file is neither used nor removed");
            requireVerifiedV69Copy(opened.value()->preMigrationBackup()->path, 2);
        }
    }
    {   // both are taken
        TempDir temp;
        makeV69Database(temp.database, 2);
        const fs::path backups = temp.root / "backups";
        writeBytes(backups / finalName, "SENTINEL-FINAL");
        writeBytes(backups / (finalName + ".part"), "SENTINEL-PART");
        SeamGuard guard({detail::BackupFaultForTesting::None, stamp});
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(opened.success(), "Both names taken: still a free name");
        require(fileBytes(backups / finalName) == "SENTINEL-FINAL" && fileBytes(backups / (finalName + ".part")) == "SENTINEL-PART",
            "Neither foreign file changes");
    }
}

// R1 (review of 32fbd0c): files that already existed next to the names an attempt might use are never the attempt's to delete.
// The sentinels sit under the old "<final>.part" family of names (-journal, -wal, -shm), one at a time, while the attempt fails in
// each of its three failure branches; they must come back byte for byte, and the failed attempt must leave nothing of its own.
void testForeignSidecarsSurviveAFailedAttempt()
{
    const std::string stamp = "20250101T000000Z";
    const std::string finalName = "orchestrator.sqlite3.pre-migration-v69-to-v" + std::to_string(kLatestSchemaVersion) + "." + stamp + ".sqlite";
    const char* suffixes[] = {".part-journal", ".part-wal", ".part-shm"};
    const detail::BackupFaultForTesting faults[] = {detail::BackupFaultForTesting::Copy, detail::BackupFaultForTesting::Verify,
        detail::BackupFaultForTesting::Publish};
    for (const char* suffix : suffixes) {
        for (const auto fault : faults) {
            TempDir temp;
            makeV69Database(temp.database, 2);
            const fs::path backups = temp.root / "backups";
            const std::string sentinelName = finalName + suffix;
            writeBytes(backups / sentinelName, std::string("FOREIGN-") + suffix);
            {
                SeamGuard guard({fault, stamp});
                const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
                require(!opened.success() && opened.error()->code == "migration.backup_failed", "The failure blocks the upgrade");
            }
            require(fs::exists(backups / sentinelName), "A foreign sidecar-named file must survive the failed attempt");
            require(fileBytes(backups / sentinelName) == std::string("FOREIGN-") + suffix, "...byte for byte");
            require(namesIn(backups) == std::vector<std::string> {sentinelName}, "...and the failed attempt left nothing of its own");
            requireStillV69Untouched(temp.database, 2);

            // A successful attempt does not touch it either.
            SeamGuard second({detail::BackupFaultForTesting::None, stamp});
            const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
            require(opened.success(), "A later attempt succeeds");
            require(fileBytes(backups / sentinelName) == std::string("FOREIGN-") + suffix, "...and leaves the foreign file alone");
            requireVerifiedV69Copy(opened.value()->preMigrationBackup()->path, 2);
        }
    }
}

// The cleanup of an attempt's OWN files: its working folder, including sidecars it created, is gone after a failure and after a
// published copy.
void testAnAttemptRemovesItsOwnFiles()
{
    {
        TempDir temp;
        makeV69Database(temp.database, 2);
        const fs::path backups = temp.root / "backups";
        {
            SeamGuard guard({detail::BackupFaultForTesting::Verify, {}, true});
            const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
            require(!opened.success() && opened.error()->code == "migration.backup_failed", "The failure blocks the upgrade");
        }
        require(namesIn(backups).empty(), "The attempt removed its working folder together with the sidecars it had made");
        requireStillV69Untouched(temp.database, 2);
    }
    {
        TempDir temp;
        makeV69Database(temp.database, 2);
        const fs::path backups = temp.root / "backups";
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(opened.success(), "upgrade");
        const auto names = namesIn(backups);
        require(names.size() == 1 && names.front() == opened.value()->preMigrationBackup()->path.filename().string(),
            "After a published copy no working folder is left");
    }
}

// PB9
void testANewerDatabaseIsStillRefusedWithoutACopy()
{
    TempDir temp;
    makeV69Database(temp.database, 1);
    require(rawExec(temp.database, "PRAGMA user_version = 999;").empty(), "mark the database as newer");
    const fs::path backups = temp.root / "backups";
    const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
    require(!opened.success() && opened.error()->code == "migration.unsupported_version", "A newer schema is refused as before");
    require(!fs::exists(backups), "...and gets no copy");
    require(rawNumber(temp.database, "PRAGMA user_version;") == 999, "...and keeps its version");
}

// PB10
void testTheCopyRestoresToASeparatePlace()
{
    TempDir temp;
    makeV69Database(temp.database, 3);
    fs::path backupPath;
    {
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(temp.root / "backups"));
        require(opened.success(), "upgrade");
        backupPath = opened.value()->preMigrationBackup()->path;
    }
    const std::string copyBefore = fileBytes(backupPath);
    requireVerifiedV69Copy(backupPath, 3);

    const fs::path restored = temp.root / "restored" / "orchestrator.sqlite3";
    fs::create_directories(restored.parent_path());
    fs::copy_file(backupPath, restored);
    {
        const auto opened = SqliteDatabase::open(restored);
        require(opened.success(), "The restored copy opens normally");
    }
    require(rawNumber(restored, "PRAGMA user_version;") == kLatestSchemaVersion, "...and an ordinary open upgrades the restored copy");
    require(rawNumber(restored, "SELECT count(*) FROM projects;") == 3, "...with all its data");
    require(rawText(restored, "SELECT name FROM projects WHERE id = 'p2';") == "Fixture 2", "...unchanged");
    require(fileBytes(backupPath) == copyBefore, "The backup itself is not changed by restoring from it");
    require(rawNumber(temp.database, "SELECT count(*) FROM projects;") == 3, "The original fixture is untouched");
}

// PB12: the upgrade fails AFTER the copy was verified.
void testAFailedUpgradeAfterTheCopyKeepsTheCopyAndTheOriginalError()
{
    TempDir temp;
    makeV69Database(temp.database, 3);
    // An index with the name step 70 wants for its table: CREATE TABLE IF NOT EXISTS still fails on it.
    require(rawExec(temp.database,
                "CREATE TABLE blocker(x); CREATE INDEX project_verification_readiness ON blocker(x);")
                .empty(),
        "plant the conflict");
    const fs::path backups = temp.root / "backups";
    const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
    require(!opened.success(), "The step must fail");
    require(opened.error()->code != "migration.backup_failed", "The migration error is not replaced by a backup error");
    require(opened.error()->code == "migration.v70_failed", "...it is the original error of the failing step");
    require(opened.error()->message.find("kept at:") != std::string::npos, "...and it says where the copy is");
    const auto names = namesIn(backups);
    require(names.size() == 1, "The verified copy is kept");
    requireVerifiedV69Copy(backups / names.front(), 3);
    require(opened.error()->message.find(names.front()) != std::string::npos, "...and the message names that very file");
    require(rawNumber(temp.database, "PRAGMA user_version;") == 69 && rawNumber(temp.database, "SELECT count(*) FROM projects;") == 3,
        "The database itself was rolled back to version 69 with its data");
}

// P3a: the upgrade of a real previous-release (v70) database takes its copy first, and the copy stays at v70 without the new table.
void testAVersion70DatabaseIsCopiedBeforeStep71()
{
    TempDir temp;
    makeV70Database(temp.database, 3);
    const fs::path backups = temp.root / "backups";
    fs::path backupPath;
    {
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(opened.success(), "The v70 database must upgrade");
        const auto& info = opened.value()->preMigrationBackup();
        require(info.has_value() && info->fromVersion == 70 && info->toVersion == kLatestSchemaVersion, "The copy names version 70 and the latest schema version");
        backupPath = info->path;
    }
    requireVerifiedV70Copy(backupPath, 3);
    require(rawNumber(temp.database, "PRAGMA user_version;") == kLatestSchemaVersion, "The working database is at the latest schema version");
    require(rawNumber(temp.database, "SELECT count(*) FROM sqlite_master WHERE name = 'project_output_approvals' AND type = 'table';") == 1,
        "...with the new table");
    require(rawNumber(temp.database, "SELECT count(*) FROM projects;") == 3, "...and its data");
    require(rawNumber(temp.database, "SELECT count(*) FROM project_output_approvals;") == 0, "...and no approvals");
    // Reopening the current database takes no further copy.
    const auto again = SqliteDatabase::open(temp.database, optionsFor(backups));
    require(again.success() && !again.value()->preMigrationBackup().has_value() && namesIn(backups).size() == 1,
        "A current database is reopened without a copy");
}

void testAFailedStep71KeepsTheCopyAndTheVersion70Database()
{
    TempDir temp;
    makeV70Database(temp.database, 2);
    // Something that is not the table already carries the name the step wants: the step refuses, it does not replace.
    require(rawExec(temp.database, "CREATE TABLE blocker(x); CREATE INDEX project_output_approvals ON blocker(x);").empty(),
        "plant the conflict");
    const fs::path backups = temp.root / "backups";
    const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
    require(!opened.success() && opened.error()->code == "migration.v71_failed", "Step 71 refuses with its own code");
    require(opened.error()->message.find("kept at:") != std::string::npos, "...and says where the copy is");
    const auto names = namesIn(backups);
    require(names.size() == 1, "The verified copy is kept");
    require(rawNumber(backups / names.front(), "PRAGMA user_version;", true) == 70, "...at version 70");
    require(rawNumber(temp.database, "PRAGMA user_version;") == 70 && rawNumber(temp.database, "SELECT count(*) FROM projects;") == 2,
        "The working database is unchanged at version 70");
    require(rawNumber(temp.database, "SELECT count(*) FROM sqlite_master WHERE name = 'project_output_approvals' AND type = 'index';") == 1,
        "The foreign object was not destroyed");
}

// R1: a table that only has the right column names refuses step 71 after the copy; the copy is kept and nothing is replaced.
void testAnIncompatibleStep71TableKeepsTheCopyAndItsRows()
{
    TempDir temp;
    makeV70Database(temp.database, 2);
    require(rawExec(temp.database,
                "CREATE TABLE project_output_approvals (id TEXT, project_id TEXT, workspace_root TEXT, workspace_key TEXT, "
                "relative_path TEXT, path_key TEXT, inspection_complete INTEGER, nested_sources_acknowledged INTEGER, approved_by TEXT, "
                "approved_at_ms INTEGER); INSERT INTO project_output_approvals VALUES ('x','p1','C:/ws','c:/ws','Out','out',1,0,'',1);")
                .empty(),
        "plant the look-alike table");
    const fs::path backups = temp.root / "backups";
    const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
    require(!opened.success() && opened.error()->code == "migration.v71_failed", "The look-alike table refuses step 71");
    require(opened.error()->message.find("kept at:") != std::string::npos, "...and the message says where the copy is");
    const auto names = namesIn(backups);
    require(names.size() == 1 && rawNumber(backups / names.front(), "PRAGMA user_version;", true) == 70, "The verified version-70 copy is kept");
    require(rawNumber(temp.database, "PRAGMA user_version;") == 70 && rawNumber(temp.database, "SELECT count(*) FROM project_output_approvals;") == 1,
        "The database stays at 70 with the foreign rows");
}

// PB13: a measurement, not an assertion on speed.
void testCopyTimeOnAnOrdinaryFixtureIsReported()
{
    TempDir temp;
    makeV69Database(temp.database, 1);
    require(rawExec(temp.database,
                "WITH RECURSIVE c(i) AS (SELECT 2 UNION ALL SELECT i+1 FROM c WHERE i < 20000) "
                "INSERT INTO projects(id,name,description,root_path,status,created_at_ms,updated_at_ms) "
                "SELECT 'bulk'||i, 'Bulk '||i, 'description text for the fixture', 'C:/bulk/'||i, 'active', 1, 1 FROM c;")
                .empty(),
        "bulk fixture");
    const auto started = std::chrono::steady_clock::now();
    const auto opened = SqliteDatabase::open(temp.database, optionsFor(temp.root / "backups"));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    require(opened.success() && opened.value()->preMigrationBackup().has_value(), "bulk upgrade");
    std::cout << "[P3-0] copy + verification + upgrade of a " << opened.value()->preMigrationBackup()->sizeBytes / 1024
              << " KiB temporary database: " << elapsed.count() << " ms\n";
}

// C1 (step 73): a version-72 database that still holds the old gpt-5.6-sol seed. The copy taken before the upgrade keeps the old
// prices; the working database receives the official ones; a failing step 73 leaves version 72 and the old prices untouched
// while the copy is kept.
void makeV72DatabaseWithTheOldSolSeed(const fs::path& databasePath)
{
    {
        const auto opened = SqliteDatabase::open(databasePath);
        require(opened.success(), "Could not create the fixture database");
    }
    require(rawExec(databasePath,
                "INSERT INTO providers(id,name,kind,base_url,enabled,credential_reference,created_at_ms,updated_at_ms) "
                "VALUES('prov-sol','OpenAI','openai','https://api.openai.invalid',1,NULL,1,1);"
                "INSERT INTO models(id,provider_id,api_model_id,display_name,context_window_tokens,max_output_tokens,"
                "input_price_micros_per_million_tokens,output_price_micros_per_million_tokens,enabled,is_default,"
                "created_at_ms,updated_at_ms) VALUES('m-sol','prov-sol','gpt-5.6-sol','GPT-5.6 Sol',400000,128000,"
                "1500000,7500000,1,1,1,1);"
                "PRAGMA user_version = 72;")
                .empty(),
        "Could not rewind the fixture to v72 with the old Sol seed");
}

void testAVersion72SolSeedIsCopiedBeforeStep73AndTheCopyKeepsTheOldPrices()
{
    TempDir temp;
    makeV72DatabaseWithTheOldSolSeed(temp.database);
    const fs::path backups = temp.root / "backups";
    fs::path backupPath;
    {
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(opened.success(), "The v72 database must upgrade");
        const auto& info = opened.value()->preMigrationBackup();
        require(info.has_value() && info->fromVersion == 72 && info->toVersion == kLatestSchemaVersion, "The copy names version 72 and the latest schema version");
        backupPath = info->path;
    }
    require(rawNumber(backupPath, "PRAGMA user_version;", true) == 72, "The copy is at version 72");
    require(rawNumber(backupPath, "SELECT input_price_micros_per_million_tokens FROM models WHERE id='m-sol';", true) == 1'500'000,
        "...and keeps the old price");
    require(rawNumber(temp.database, "PRAGMA user_version;") == kLatestSchemaVersion, "The working database is at the latest schema version");
    require(rawNumber(temp.database, "SELECT input_price_micros_per_million_tokens FROM models WHERE id='m-sol';") == 4'000'000
            && rawNumber(temp.database, "SELECT long_context_input_price_micros_per_million_tokens FROM models WHERE id='m-sol';")
                == 8'000'000,
        "...and carries the official Sol prices and tier");
}

void testAFailedStep73KeepsTheCopyAndTheOldPrices()
{
    TempDir temp;
    makeV72DatabaseWithTheOldSolSeed(temp.database);
    require(rawExec(temp.database,
                "CREATE TRIGGER block_model_updates BEFORE UPDATE ON models BEGIN SELECT RAISE(ABORT, 'blocked'); END;")
                .empty(),
        "plant the failure");
    const fs::path backups = temp.root / "backups";
    const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
    require(!opened.success() && opened.error()->code == "migration.v73_failed", "Step 73 refuses with its own code");
    require(opened.error()->message.find("kept at:") != std::string::npos, "...and says where the copy is");
    const auto names = namesIn(backups);
    require(names.size() == 1, "The verified copy is kept");
    require(rawNumber(backups / names.front(), "PRAGMA user_version;", true) == 72, "...at version 72");
    require(rawNumber(temp.database, "PRAGMA user_version;") == 72, "The working database stays at version 72");
    require(rawNumber(temp.database, "SELECT input_price_micros_per_million_tokens FROM models WHERE id='m-sol';") == 1'500'000
            && rawNumber(temp.database, "SELECT long_context_threshold_input_tokens FROM models WHERE id='m-sol';") == 0,
        "...with the old prices, nothing half-applied");
}

// C2-B/S1 (step 74): a REAL version-73 database whose project-memory compaction history was written before the price-completeness
// flag existed. The fixture is a migrated database with ONLY the column step 74 introduces removed again (and the version
// rewound), so the table is otherwise exactly the shipped one.
void makeV73CompactionDatabase(const fs::path& databasePath, bool keepTable = true)
{
    {
        const auto opened = SqliteDatabase::open(databasePath);
        require(opened.success(), "Could not create the fixture database");
    }
    require(rawExec(databasePath,
                "INSERT INTO projects(id,name,description,root_path,status,created_at_ms,updated_at_ms) "
                "VALUES('p1','Fixture','d','C:/fixture/1','active',1,1);")
                .empty(),
        "Could not seed the project");
    require(rawExec(databasePath, "ALTER TABLE project_memory_compaction_records DROP COLUMN cost_price_known;").empty(),
        "Could not remove the step-74 column to construct the previous schema");
    require(rawNumber(databasePath,
                "SELECT count(*) FROM pragma_table_info('project_memory_compaction_records') WHERE name='cost_price_known';") == 0,
        "The fixture must really be the previous table definition");
    // Three records written by the previous release: a priced success, a success with tokens but no amount, a failure without usage.
    require(rawExec(databasePath,
                "INSERT INTO project_memory_compaction_records(id,project_id,provider_id,model_id,source_segment_ids,source_content_hash,"
                "result_segment_id,input_tokens,output_tokens,cost_micros,status,error_code,error_message,created_at_ms) VALUES"
                "('legacy-priced','p1','prov','model','[]','h1',NULL,1000,200,250700,'completed','','',1),"
                "('legacy-tokens-no-amount','p1','prov','model','[]','h2',NULL,100,10,0,'completed','','',2),"
                "('legacy-failed','p1','prov','model','[]','h3',NULL,0,0,0,'failed','provider.failed','x',3);"
                "PRAGMA user_version = 73;")
                .empty(),
        "Could not seed the previous-release history");
    if (!keepTable) require(rawExec(databasePath, "DROP TABLE project_memory_compaction_records;").empty(), "Could not drop the table");
}

void requireTheLegacyHistoryIsUntouched(const fs::path& databasePath, bool readOnly)
{
    require(rawNumber(databasePath, "SELECT count(*) FROM project_memory_compaction_records;", readOnly) == 3,
        "All three history rows are kept");
    require(rawNumber(databasePath, "SELECT sum(cost_micros) FROM project_memory_compaction_records;", readOnly) == 250'700,
        "...with their stored amounts (nothing recomputed from the catalog)");
    require(rawNumber(databasePath,
                "SELECT count(*) FROM project_memory_compaction_records WHERE (id='legacy-priced' AND input_tokens=1000 AND "
                "output_tokens=200 AND cost_micros=250700 AND status='completed') OR (id='legacy-tokens-no-amount' AND input_tokens=100 "
                "AND cost_micros=0 AND status='completed') OR (id='legacy-failed' AND input_tokens=0 AND cost_micros=0 AND "
                "status='failed' AND error_code='provider.failed');",
                readOnly) == 3,
        "...and every other field of them");
}

void testAVersion73CompactionHistoryIsCopiedBeforeStep74AndKeepsNoEvidenceOfCompleteness()
{
    TempDir temp;
    makeV73CompactionDatabase(temp.database);
    const fs::path backups = temp.root / "backups";
    fs::path backupPath;
    {
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(opened.success(), "The v73 database must upgrade");
        const auto& info = opened.value()->preMigrationBackup();
        require(info.has_value() && info->fromVersion == 73 && info->toVersion == kLatestSchemaVersion, "The copy names version 73 and the latest schema version");
        backupPath = info->path;
    }
    require(rawNumber(backupPath, "PRAGMA user_version;", true) == 73, "The copy is at version 73");
    require(rawNumber(backupPath,
                "SELECT count(*) FROM pragma_table_info('project_memory_compaction_records') WHERE name='cost_price_known';", true)
            == 0,
        "...without the new column");
    requireTheLegacyHistoryIsUntouched(backupPath, true);
    require(rawNumber(temp.database, "PRAGMA user_version;") == kLatestSchemaVersion, "The working database is at the latest schema version");
    requireTheLegacyHistoryIsUntouched(temp.database, false);
    require(rawNumber(temp.database,
                "SELECT count(*) FROM pragma_table_info('project_memory_compaction_records') WHERE name='cost_price_known' "
                "AND type='INTEGER' AND \"notnull\"=0 AND dflt_value IS NULL;")
            == 1,
        "The new column is a nullable INTEGER without a default");
    require(rawNumber(temp.database, "SELECT count(*) FROM project_memory_compaction_records WHERE cost_price_known IS NULL;") == 3,
        "EVERY previous record has NO evidence of completeness: NULL, not 1");
    require(!rawExec(temp.database, "UPDATE project_memory_compaction_records SET cost_price_known = 2 WHERE id='legacy-failed';").empty(),
        "The CHECK refuses any value except 0 and 1");
    require(namesIn(backups).size() == 1, "Exactly one copy");

    // Reopening a current database neither copies nor rewrites anything.
    {
        const auto again = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(again.success() && !again.value()->preMigrationBackup().has_value(), "A current database is reopened without a copy");
    }
    requireTheLegacyHistoryIsUntouched(temp.database, false);
    require(namesIn(backups).size() == 1, "...and no second file appears");
}

// The step replayed over a database that already carries its OWN column (a recovery environment replaying the version step):
// accepted, history and flags kept.
void testStep74ReplayedOverItsOwnColumnKeepsTheHistoryAndTheFlags()
{
    TempDir temp;
    makeV73CompactionDatabase(temp.database);
    require(rawExec(temp.database,
                "ALTER TABLE project_memory_compaction_records ADD COLUMN cost_price_known INTEGER CHECK(cost_price_known IN (0,1));"
                "UPDATE project_memory_compaction_records SET cost_price_known = 0 WHERE id='legacy-priced';"
                "UPDATE project_memory_compaction_records SET cost_price_known = 1 WHERE id='legacy-failed';")
                .empty(),
        "Plant the step's own column with real flags");
    {
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(temp.root / "backups"));
        require(opened.success(), "A replayed step over its own column succeeds");
    }
    require(rawNumber(temp.database, "PRAGMA user_version;") == kLatestSchemaVersion, "...and ends at the latest schema version");
    requireTheLegacyHistoryIsUntouched(temp.database, false);
    require(rawNumber(temp.database,
                "SELECT count(*) FROM project_memory_compaction_records WHERE (id='legacy-priced' AND cost_price_known=0) OR "
                "(id='legacy-failed' AND cost_price_known=1) OR (id='legacy-tokens-no-amount' AND cost_price_known IS NULL);")
            == 3,
        "...and the explicit false, the explicit true and the NULL are all kept apart");
}

// A same-named column that is NOT the step's own DDL would silently change what every old record means (DEFAULT 1 = "known"):
// refused with the step's code, the verified copy kept, the database untouched at 73.
void testAnIncompatibleStep74ColumnIsRefusedAndKeepsTheCopyAndTheRows()
{
    const char* const lookAlikes[] = {
        "ALTER TABLE project_memory_compaction_records ADD COLUMN cost_price_known INTEGER NOT NULL DEFAULT 1;",
        "ALTER TABLE project_memory_compaction_records ADD COLUMN cost_price_known INTEGER DEFAULT 1;",
        "ALTER TABLE project_memory_compaction_records ADD COLUMN cost_price_known INTEGER;",   // no CHECK
        "ALTER TABLE project_memory_compaction_records ADD COLUMN cost_price_known TEXT CHECK(cost_price_known IN (0,1));"};
    for (const char* lookAlike : lookAlikes) {
        TempDir temp;
        makeV73CompactionDatabase(temp.database);
        require(rawExec(temp.database, lookAlike).empty(), "Plant the look-alike column");
        const fs::path backups = temp.root / "backups";
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(!opened.success() && opened.error()->code == "migration.v74_failed", lookAlike);
        require(opened.error()->message.find("kept at:") != std::string::npos, "...and the message says where the copy is");
        const auto names = namesIn(backups);
        require(names.size() == 1 && rawNumber(backups / names.front(), "PRAGMA user_version;", true) == 73, "The verified v73 copy is kept");
        require(rawNumber(temp.database, "PRAGMA user_version;") == 73, "The database stays at 73");
        require(rawNumber(temp.database, "SELECT count(*) FROM project_memory_compaction_records;") == 3
                && rawNumber(temp.database, "SELECT sum(cost_micros) FROM project_memory_compaction_records;") == 250'700,
            "...with its rows");
    }
}

// The text of the step's own CHECK is not the CHECK: a FOREIGN column with the right name and the right pragma fields whose
// stored SQL merely CONTAINS the step's DDL in a comment or in a string literal (or that carries one more constraint after it)
// is refused. Nothing is changed: version 73, the stored table definition, the rows, and the verified copy are kept.
void testStep74DoesNotTrustTheCheckTextInACommentOrLiteralOrBesideAnotherConstraint()
{
    const char* const lookAlikes[] = {
        // the whole definition inside a block comment; the real column has no CHECK (COLLATE keeps the pragma fields equal)
        "ALTER TABLE project_memory_compaction_records ADD COLUMN cost_price_known INTEGER "
        "/* cost_price_known INTEGER CHECK(cost_price_known IN (0,1)) */ COLLATE NOCASE;",
        // the whole definition inside a string literal of a CHECK that really allows 2
        "ALTER TABLE project_memory_compaction_records ADD COLUMN cost_price_known INTEGER "
        "CHECK(cost_price_known IN (0,1,2) OR 'cost_price_known INTEGER CHECK(cost_price_known IN (0,1))' = '');",
        // the right CHECK, but one more constraint belongs to the same column
        "ALTER TABLE project_memory_compaction_records ADD COLUMN cost_price_known INTEGER "
        "CHECK(cost_price_known IN (0,1)) COLLATE NOCASE;"};
    for (const char* lookAlike : lookAlikes) {
        TempDir temp;
        makeV73CompactionDatabase(temp.database);
        require(rawExec(temp.database, lookAlike).empty(), "Plant the look-alike column");
        const std::string definitionBefore =
            rawText(temp.database, "SELECT sql FROM sqlite_master WHERE name='project_memory_compaction_records';");
        const fs::path backups = temp.root / "backups";
        const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
        require(!opened.success() && opened.error()->code == "migration.v74_failed", lookAlike);
        require(opened.error()->message.find("kept at:") != std::string::npos, "...and the message says where the copy is");
        const auto names = namesIn(backups);
        require(names.size() == 1 && rawNumber(backups / names.front(), "PRAGMA user_version;", true) == 73,
            "The verified v73 copy is kept");
        require(rawNumber(temp.database, "PRAGMA user_version;") == 73, "The database stays at 73");
        require(rawText(temp.database, "SELECT sql FROM sqlite_master WHERE name='project_memory_compaction_records';") == definitionBefore,
            "...with the stored table definition untouched");
        requireTheLegacyHistoryIsUntouched(temp.database, false);
    }

    // The same column spelled with a harmless comment between its parts is the step's own DDL and is still accepted.
    TempDir temp;
    makeV73CompactionDatabase(temp.database);
    require(rawExec(temp.database,
                "ALTER TABLE project_memory_compaction_records ADD COLUMN cost_price_known INTEGER /* own */ "
                "CHECK(cost_price_known IN (0,1));"
                "UPDATE project_memory_compaction_records SET cost_price_known = 0 WHERE id='legacy-priced';")
                .empty(),
        "Plant the step's own column with a harmless comment");
    const auto opened = SqliteDatabase::open(temp.database, optionsFor(temp.root / "backups"));
    require(opened.success(), "A comment between the parts of the step's own DDL does not make it foreign");
    require(rawNumber(temp.database, "PRAGMA user_version;") == kLatestSchemaVersion, "...and ends at the latest schema version");
    require(rawNumber(temp.database, "SELECT count(*) FROM project_memory_compaction_records WHERE id='legacy-priced' AND cost_price_known=0;")
            == 1,
        "...with its flag kept");
}

// A failing step 74 (its table is gone, so the ALTER fails inside the transaction): rolled back as a whole, the version stays 73,
// the verified copy is kept and the original error is reported.
void testAFailedStep74RollsBackAndKeepsTheCopy()
{
    TempDir temp;
    makeV73CompactionDatabase(temp.database, false);
    const fs::path backups = temp.root / "backups";
    const auto opened = SqliteDatabase::open(temp.database, optionsFor(backups));
    require(!opened.success() && opened.error()->code == "migration.v74_failed", "Step 74 refuses with its own code");
    require(opened.error()->message.find("kept at:") != std::string::npos, "...and says where the copy is");
    const auto names = namesIn(backups);
    require(names.size() == 1 && rawNumber(backups / names.front(), "PRAGMA user_version;", true) == 73, "The verified copy is kept at 73");
    require(rawNumber(temp.database, "PRAGMA user_version;") == 73, "The working database stays at version 73 (no half-applied step)");
}

} // namespace

int runSqlitePreMigrationBackupTests()
{
    testAnUpgradeTakesAVerifiedRawCopyFirst();
    testCommittedWalContentIsInTheCopy();
    testANewOrEmptyDatabaseGetsNoCopy();
    testANonEmptyUnversionedDatabaseIsRefusedBeforeAnyChange();
    testACurrentDatabaseIsReopenedWithoutCopies();
    testWithoutTheOptionNothingChanges();
    testAnUnusableBackupFolderBlocksTheUpgrade();
    testCopyVerifyAndPublishFailuresBlockTheUpgradeAndLeaveNothingBehind();
    testAnOccupiedFinalOrPartNameIsNeverOverwritten();
    testForeignSidecarsSurviveAFailedAttempt();
    testAnAttemptRemovesItsOwnFiles();
    testANewerDatabaseIsStillRefusedWithoutACopy();
    testTheCopyRestoresToASeparatePlace();
    testAFailedUpgradeAfterTheCopyKeepsTheCopyAndTheOriginalError();
    testAVersion70DatabaseIsCopiedBeforeStep71();
    testAFailedStep71KeepsTheCopyAndTheVersion70Database();
    testAVersion72SolSeedIsCopiedBeforeStep73AndTheCopyKeepsTheOldPrices();
    testAFailedStep73KeepsTheCopyAndTheOldPrices();
    testAnIncompatibleStep71TableKeepsTheCopyAndItsRows();
    testAVersion73CompactionHistoryIsCopiedBeforeStep74AndKeepsNoEvidenceOfCompleteness();
    testStep74ReplayedOverItsOwnColumnKeepsTheHistoryAndTheFlags();
    testAnIncompatibleStep74ColumnIsRefusedAndKeepsTheCopyAndTheRows();
    testStep74DoesNotTrustTheCheckTextInACommentOrLiteralOrBesideAnotherConstraint();
    testAFailedStep74RollsBackAndKeepsTheCopy();
    testCopyTimeOnAnOrdinaryFixtureIsReported();
    return 0;
}
