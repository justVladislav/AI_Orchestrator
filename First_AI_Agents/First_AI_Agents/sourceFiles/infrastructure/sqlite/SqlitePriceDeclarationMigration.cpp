#include "SqlitePriceDeclarationMigration.hpp"
#include "SqliteCompactionIntentMigration.hpp"
#include "SqlitePrimitives.hpp"

#include <cctype>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ai::infrastructure::sqlite_detail {

namespace {

constexpr const char* kFailureCode = "migration.v78_failed";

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

// One table of the step: the table name and the exact column definition this step appends to it.
struct TableStep {
    const char* table;
    const char* columnDefinition;
};

struct TableFacts {
    int columnCount {0};
    bool hasColumn {false};
    // Only meaningful when hasColumn: the facts PRAGMA table_xinfo reports about it.
    bool pragmaMatchesStepDefinition {false};
};

// How many columns the table has and whether one is already called price_declaration (SQLite compares column names without regard to
// case; table_xinfo also lists hidden and generated columns).
common::Result<TableFacts> inspectTable(sqlite3* handle, const TableStep& step)
{
    TableFacts facts;
    Statement info;
    const std::string pragma = std::string("PRAGMA table_xinfo(") + step.table + ");";
    const auto prepared = prepare(handle, pragma.c_str(), info);
    if (!prepared.success()) {
        return common::Result<TableFacts>::failure(error(kFailureCode,
            std::string("Could not inspect the ") + step.table + " table: " + prepared.error()->message));
    }
    for (;;) {
        const int rc = sqlite3_step(info.get());
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            return common::Result<TableFacts>::failure(
                databaseError(handle, kFailureCode, std::string("Could not inspect the ") + step.table + " table"));
        }
        ++facts.columnCount;
        if (lowered(columnText(info.get(), 1)) != kPriceDeclarationColumn) continue;
        facts.hasColumn = true;
        // cid | name | type | notnull | dflt_value | pk | hidden
        const bool defaultIsUnspecified =
            sqlite3_column_type(info.get(), 4) == SQLITE_TEXT && columnText(info.get(), 4) == "'unspecified'";
        facts.pragmaMatchesStepDefinition = uppered(columnText(info.get(), 2)) == "TEXT"
            && sqlite3_column_int(info.get(), 3) == 1 && defaultIsUnspecified
            && sqlite3_column_int(info.get(), 5) == 0 && sqlite3_column_int(info.get(), 6) == 0;
    }
    return common::Result<TableFacts>::ok(std::move(facts));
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
        if (ch == '-' && i + 1 < size && sql[i + 1] == '-') {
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
                return elements;   // the end of the column list; anything after it is not a column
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

// true when the stored CREATE TABLE of the table declares EXACTLY this step's column: one top-level element of its column list whose
// whole normalized text equals the whole normalized definition of the step (name, type, NOT NULL, DEFAULT and the CHECK). The text of
// the definition inside the NAME of another column, a literal, a comment or a nested expression is not a declaration. Nothing is
// inferred from "looks like" and no SQL equivalence is attempted (a substring is never enough).
common::Result<bool> storedTableHasTheStepDefinition(sqlite3* handle, const TableStep& step)
{
    Statement lookup;
    const auto prepared = prepare(handle,
        "SELECT sql FROM sqlite_master WHERE type='table' AND name=?1 COLLATE NOCASE;", lookup);
    if (!prepared.success()) {
        return common::Result<bool>::failure(error(kFailureCode, std::string("Could not read the ") + step.table + " table definition"));
    }
    const auto bound = bindText(handle, lookup.get(), 1, std::string(step.table));
    if (!bound.success()) return common::Result<bool>::failure(*bound.error());
    if (sqlite3_step(lookup.get()) != SQLITE_ROW) {
        return common::Result<bool>::failure(
            databaseError(handle, kFailureCode, std::string("Could not read the ") + step.table + " table definition"));
    }
    if (sqlite3_column_type(lookup.get(), 0) == SQLITE_NULL) return common::Result<bool>::ok(false);
    const std::string stored = columnText(lookup.get(), 0);
    if (sqlite3_step(lookup.get()) != SQLITE_DONE) {
        return common::Result<bool>::failure(
            databaseError(handle, kFailureCode, std::string("Could not read the ") + step.table + " table definition"));
    }

    const std::optional<std::string> expected = normalizeSchemaSqlForComparison(step.columnDefinition);
    if (!expected.has_value() || expected->empty()) return common::Result<bool>::ok(false);
    const std::optional<std::vector<std::string>> elements = topLevelTableElements(stored);
    if (!elements.has_value()) return common::Result<bool>::ok(false);
    for (const std::string& element : *elements) {
        const std::optional<std::string> normalized = normalizeSchemaSqlForComparison(element);
        if (normalized.has_value() && *normalized == *expected) return common::Result<bool>::ok(true);
    }
    return common::Result<bool>::ok(false);
}

// Adds the step's column to one table, or accepts the table as an exact replay. Runs inside the caller's transaction and never rolls
// back itself: the caller rolls the whole step back on any failure.
common::Result<void> applyToTable(sqlite3* handle, const TableStep& step)
{
    const auto facts = inspectTable(handle, step);
    if (!facts.success()) return common::Result<void>::failure(*facts.error());
    if (facts.value().columnCount == 0) {
        return common::Result<void>::failure(error(kFailureCode,
            std::string("The ") + step.table + " table does not exist, so step 78 cannot add its column"));
    }
    if (facts.value().hasColumn) {
        // Replay over a database that already carries THIS step's column: accepted only when it is exactly this step's own definition and
        // left untouched with every value it holds. Any other column of this name would silently change what a stored declaration
        // means, so it is refused - never repaired, adopted or reinterpreted.
        bool exact = facts.value().pragmaMatchesStepDefinition;
        if (exact) {
            const auto stored = storedTableHasTheStepDefinition(handle, step);
            if (!stored.success()) return common::Result<void>::failure(*stored.error());
            exact = stored.value();
        }
        if (!exact) {
            return common::Result<void>::failure(error(kFailureCode,
                std::string(step.table) + ".price_declaration already exists with a different definition"));
        }
        return common::Result<void>::ok();
    }
    const std::string alter = std::string("ALTER TABLE ") + step.table + " ADD COLUMN " + step.columnDefinition + ";";
    return execute(handle, alter.c_str(), kFailureCode);
}

} // namespace

common::Result<void> applyPriceDeclarationMigration(sqlite3* handle)
{
    const auto begun = execute(handle, "BEGIN IMMEDIATE;", kFailureCode);
    if (!begun.success()) return begun;

    const auto rollBackWith = [&](common::Error cause) {
        static_cast<void>(execute(handle, "ROLLBACK;", "migration.rollback_failed"));
        return common::Result<void>::failure(std::move(cause));
    };

    const TableStep steps[] = {
        {"models", kModelPriceDeclarationColumnDefinition},
        {"model_executions", kExecutionPriceDeclarationColumnDefinition}};
    for (const TableStep& step : steps) {
        const auto applied = applyToTable(handle, step);
        if (!applied.success()) return rollBackWith(*applied.error());
    }

    const auto versioned = execute(handle, "PRAGMA user_version = 78;", kFailureCode);
    if (!versioned.success()) return rollBackWith(*versioned.error());
    const auto committed = execute(handle, "COMMIT;", kFailureCode);
    if (!committed.success()) return rollBackWith(*committed.error());
    return common::Result<void>::ok();
}

} // namespace ai::infrastructure::sqlite_detail
