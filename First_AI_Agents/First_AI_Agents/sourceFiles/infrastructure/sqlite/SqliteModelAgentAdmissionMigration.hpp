#pragma once

// Persistence-private. Schema step 76: the per-model agent-tool admission column (L4-h A1). Only SqliteSchema.cpp calls
// applyModelAgentAdmissionMigration(); the column definition is shared with the tests so they compare the stored objects against it.

#include "ai/common/Result.hpp"

#include <sqlite3.h>

namespace ai::infrastructure::sqlite_detail {

inline constexpr const char* kModelAgentAdmissionColumn = "agent_tool_admission";

// The exact column definition of step 76, as appended by ALTER TABLE models ADD COLUMN. TEXT NOT NULL DEFAULT '': the empty default
// is "not allowed" for every existing row. The CHECK is a STORAGE limit measured in BYTES (CAST AS BLOB, never length() of the TEXT, which
// stops at an embedded NUL): the column holds either nothing or exactly 81 bytes, so a valid 81-byte token followed by a NUL and more bytes
// can never be stored. It is not the format check of the token (that is policy, AgentToolAdmission.hpp).
inline constexpr const char* kModelAgentAdmissionColumnDefinition =
    "agent_tool_admission TEXT NOT NULL DEFAULT '' "
    "CHECK(typeof(agent_tool_admission)='text' "
    "AND (length(CAST(agent_tool_admission AS BLOB))=0 OR length(CAST(agent_tool_admission AS BLOB))=81))";

// Step 76 as ONE transaction: BEGIN IMMEDIATE, the models table must exist; ALTER TABLE models ADD COLUMN, PRAGMA user_version = 76
// (this step writes the literal 76, never the supported version), COMMIT. Any failure rolls everything back and leaves user_version,
// every row and every object as they were (migration.v76_failed).
//
// A column of this name that already exists is accepted ONLY when it is exactly this step's own definition (PRAGMA table_xinfo:
// TEXT, NOT NULL, default '', not hidden, not a key; and the stored CREATE TABLE holds the very same column text incl. the CHECK): then
// nothing is altered and every stored value is kept (a REPLAY, needed because the schema tests rewind the version of a current
// database). Any other column of this name - however similar - is a schema conflict: refused untouched, never repaired or adopted.
[[nodiscard]] common::Result<void> applyModelAgentAdmissionMigration(sqlite3* handle);

} // namespace ai::infrastructure::sqlite_detail
