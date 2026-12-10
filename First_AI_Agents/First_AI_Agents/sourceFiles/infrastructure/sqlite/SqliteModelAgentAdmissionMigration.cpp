#include "SqliteModelAgentAdmissionMigration.hpp"
#include "SqliteCompactionIntentMigration.hpp"
#include "SqlitePrimitives.hpp"

#include <cctype>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ai::infrastructure::sqlite_detail {

namespace {

constexpr const char* kFailureCode = "migration.v76_failed";

std::string lowered(std::string text)
{
    for (char& ch : text) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return text;
}

std::string uppered(std::string text)
{
    for (char& ch : text) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return text;
}

struct ModelsTableFacts {
    int columnCount {0};
    bool hasAdmissionColumn {false};
    // Only meaningful when hasAdmissionColumn: the facts PRAGMA table_xinfo reports about it.
    bool pragmaMatchesStepDefinition {false};
};

// Inspects the stored table: how many columns it has and whether one is already called agent_tool_admission (SQLite compares column
// names without regard to case; table_xinfo also lists hidden and generated columns).
common::Result<ModelsTableFacts> inspectModelsTable(sqlite3* handle)
{
    ModelsTableFacts facts;
    Statement info;
    const auto prepared = prepare(handle, "PRAGMA table_xinfo(models);", info);
    if (!prepared.success()) {
        return common::Result<ModelsTableFacts>::failure(
            error(kFailureCode, "Could not inspect the models table: " + prepared.error()->message));
    }
    for (;;) {
        const int step = sqlite3_step(info.get());
        if (step == SQLITE_DONE) break;
        if (step != SQLITE_ROW) {
            return common::Result<ModelsTableFacts>::failure(
                databaseError(handle, kFailureCode, "Could not inspect the models table"));
        }
        ++facts.columnCount;
        if (lowered(columnText(info.get(), 1)) != kModelAgentAdmissionColumn) continue;
        facts.hasAdmissionColumn = true;
        // cid | name | type | notnull | dflt_value | pk | hidden
        const bool defaultIsEmptyText = sqlite3_column_type(info.get(), 4) == SQLITE_TEXT && columnText(info.get(), 4) == "''";
        facts.pragmaMatchesStepDefinition = uppered(columnText(info.get(), 2)) == "TEXT" && sqlite3_column_int(info.get(), 3) == 1
            && defaultIsEmptyText && sqlite3_column_int(info.get(), 5) == 0 && sqlite3_column_int(info.get(), 6) == 0;
    }
    return common::Result<ModelsTableFacts>::ok(std::move(facts));
}

// The top-level elements of the column list of a stored CREATE TABLE: the text between the first '(' (outside any quoted region) and its
// matching ')', cut at the commas of nesting depth 1 only. Quoted regions are skipped whole - '...' with '' as escape, "..." with "" as
// escape, `...` with `` as escape, [...] (no escape) - and so are -- line comments and /* */ comments, so a comma, a parenthesis or a
// quote inside a name, a literal, a comment or a nested expression (a CHECK, a DEFAULT (...)) never starts or ends an element.
// nullopt when the text is not a well-formed list (no '(', an unterminated quote/comment, unbalanced parentheses): never "accepted".
// This is only the boundary scan the one comparison below needs - not a SQL parser.
std::optional<std::vector<std::string>> topLevelTableElements(const std::string& sql)
{
    std::vector<std::string> elements;
    std::string current;
    int depth = 0;
    const std::size_t size = sql.size();
    for (std::size_t i = 0; i < size;) {
        const char ch = sql[i];
        if (ch == '-' && i + 1 < size && sql[i + 1] == '-') {   // comment to the end of the line: kept in the element, never interpreted
            const std::size_t end = sql.find('\n', i);
            const std::size_t stop = end == std::string::npos ? size : end;
            if (depth >= 1) current.append(sql, i, stop - i);
            i = stop;
            continue;
        }
        if (ch == '/' && i + 1 < size && sql[i + 1] == '*') {
            const std::size_t close = sql.find("*/", i + 2);
            if (close == std::string::npos) return std::nullopt;
            if (depth >= 1) current.append(sql, i, close + 2 - i);
            i = close + 2;
            continue;
        }
        if (ch == '\'' || ch == '"' || ch == '`' || ch == '[') {
            const char closing = ch == '[' ? ']' : ch;
            std::size_t j = i + 1;
            for (;;) {
                if (j >= size) return std::nullopt;
                if (sql[j] == closing) {
                    if (closing != ']' && j + 1 < size && sql[j + 1] == closing) { j += 2; continue; }
                    break;
                }
                ++j;
            }
            if (depth >= 1) current.append(sql, i, j + 1 - i);
            i = j + 1;
            continue;
        }
        if (ch == '(') {
            ++depth;
            if (depth > 1) current += ch;
        } else if (ch == ')') {
            if (depth == 0) return std::nullopt;
            --depth;
            if (depth >= 1) {
                current += ch;
            } else {
                elements.push_back(std::move(current));
                return elements;   // the end of the column list; anything after it (WITHOUT ROWID, ...) is not a column
            }
        } else if (ch == ',' && depth == 1) {
            elements.push_back(std::move(current));
            current.clear();
        } else if (depth >= 1) {
            current += ch;
        }
        ++i;
    }
    return std::nullopt;
}

// true when the stored CREATE TABLE of models declares EXACTLY this step's column: one top-level element of its column list whose
// whole normalized text equals the whole normalized definition of the step (name, type, NOT NULL, DEFAULT and the CHECK). The text
// of the definition inside the NAME of another column, a literal, a comment or a nested expression is not a declaration. Nothing is
// inferred from "looks like" and no SQL equivalence is attempted.
common::Result<bool> storedTableHasTheStepDefinition(sqlite3* handle)
{
    Statement lookup;
    const auto prepared = prepare(handle,
        "SELECT sql FROM sqlite_master WHERE type='table' AND name='models' COLLATE NOCASE;", lookup);
    if (!prepared.success()) {
        return common::Result<bool>::failure(error(kFailureCode, "Could not read the models table definition"));
    }
    if (sqlite3_step(lookup.get()) != SQLITE_ROW) {
        return common::Result<bool>::failure(databaseError(handle, kFailureCode, "Could not read the models table definition"));
    }
    if (sqlite3_column_type(lookup.get(), 0) == SQLITE_NULL) return common::Result<bool>::ok(false);
    const std::string stored = columnText(lookup.get(), 0);
    if (sqlite3_step(lookup.get()) != SQLITE_DONE) {
        return common::Result<bool>::failure(databaseError(handle, kFailureCode, "Could not read the models table definition"));
    }

    const std::optional<std::string> expected = normalizeSchemaSqlForComparison(kModelAgentAdmissionColumnDefinition);
    if (!expected.has_value() || expected->empty()) return common::Result<bool>::ok(false);
    const std::optional<std::vector<std::string>> elements = topLevelTableElements(stored);
    if (!elements.has_value()) return common::Result<bool>::ok(false);
    for (const std::string& element : *elements) {
        const std::optional<std::string> normalized = normalizeSchemaSqlForComparison(element);
        if (normalized.has_value() && *normalized == *expected) return common::Result<bool>::ok(true);
    }
    return common::Result<bool>::ok(false);
}

} // namespace

common::Result<void> applyModelAgentAdmissionMigration(sqlite3* handle)
{
    const auto begun = execute(handle, "BEGIN IMMEDIATE;", kFailureCode);
    if (!begun.success()) return begun;

    const auto rollBackWith = [&](common::Error cause) {
        static_cast<void>(execute(handle, "ROLLBACK;", "migration.rollback_failed"));
        return common::Result<void>::failure(std::move(cause));
    };

    const auto facts = inspectModelsTable(handle);
    if (!facts.success()) return rollBackWith(*facts.error());
    if (facts.value().columnCount == 0) {
        return rollBackWith(error(kFailureCode, "The models table does not exist, so step 76 cannot add its column"));
    }

    bool addColumn = true;
    if (facts.value().hasAdmissionColumn) {
        // Replay over a database that already carries THIS step's column (a current database whose version was rewound, as the
        // schema tests do for every older step): accepted only when the column is exactly this step's own definition and left
        // untouched, with every value it holds. Any other column of this name would silently change what a stored permission means,
        // so it is refused untouched - never repaired, adopted or reinterpreted.
        bool exact = facts.value().pragmaMatchesStepDefinition;
        if (exact) {
            const auto stored = storedTableHasTheStepDefinition(handle);
            if (!stored.success()) return rollBackWith(*stored.error());
            exact = stored.value();
        }
        if (!exact) {
            return rollBackWith(error(kFailureCode,
                "models.agent_tool_admission already exists with a different definition"));
        }
        addColumn = false;
    }

    if (addColumn) {
        const std::string alter = std::string("ALTER TABLE models ADD COLUMN ") + kModelAgentAdmissionColumnDefinition + ";";
        const auto added = execute(handle, alter.c_str(), kFailureCode);
        if (!added.success()) return rollBackWith(*added.error());
    }
    const auto versioned = execute(handle, "PRAGMA user_version = 76;", kFailureCode);
    if (!versioned.success()) return rollBackWith(*versioned.error());
    const auto committed = execute(handle, "COMMIT;", kFailureCode);
    if (!committed.success()) return rollBackWith(*committed.error());
    return common::Result<void>::ok();
}

} // namespace ai::infrastructure::sqlite_detail
