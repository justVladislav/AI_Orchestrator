#pragma once

// Persistence-private. Schema step 77: model_executions.unrecorded_usage_turns (L4-h B1). Only SqliteSchema.cpp calls
// applyUnrecordedUsageMigration(); the column definition is shared with the tests so they compare the stored objects against it.

#include "ai/common/Result.hpp"

#include <sqlite3.h>

namespace ai::infrastructure::sqlite_detail {

inline constexpr const char* kUnrecordedUsageColumn = "unrecorded_usage_turns";

// The exact column definition of step 77, as appended by ALTER TABLE model_executions ADD COLUMN. INTEGER NOT NULL DEFAULT 0: every
// existing execution gets 0, which says only that no gap was RECORDED (it is not a certificate that an old row's usage is complete). The
// CHECK keeps the column an INTEGER and never negative; the upper bound (INT64_MAX) is the range of SQLite's own INTEGER.
inline constexpr const char* kUnrecordedUsageColumnDefinition =
    "unrecorded_usage_turns INTEGER NOT NULL DEFAULT 0 "
    "CHECK(typeof(unrecorded_usage_turns)='integer' AND unrecorded_usage_turns>=0)";

// Step 77 as ONE transaction: BEGIN IMMEDIATE, the model_executions table must exist; ALTER TABLE model_executions ADD COLUMN, PRAGMA
// user_version = 77 (this step writes the literal 77, never the supported version), COMMIT. Any failure rolls everything back and leaves
// user_version, every row and every object as they were (migration.v77_failed).
//
// A column of this name that already exists is accepted ONLY when it is exactly this step's own definition (PRAGMA table_xinfo: INTEGER,
// NOT NULL, default 0, not hidden, not a key; and ONE top-level element of the stored CREATE TABLE's column list equals the step's column
// text incl. the CHECK once normalised - text inside a quoted name, a literal, a comment or a nested expression is not a declaration):
// then nothing is altered and every stored value is kept (a REPLAY, needed because the schema tests rewind the version of a current
// database). Any other column of this name - however similar - is a schema conflict: refused untouched, never repaired or adopted.
[[nodiscard]] common::Result<void> applyUnrecordedUsageMigration(sqlite3* handle);

} // namespace ai::infrastructure::sqlite_detail
