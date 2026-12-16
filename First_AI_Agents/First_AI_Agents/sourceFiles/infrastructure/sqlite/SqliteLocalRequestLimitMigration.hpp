#pragma once

// Persistence-private. Schema step 79 (the step after the price declaration of L2-1): the table of the owner's per-resource limits of
// simultaneous local generation requests (P2-1). Only SqliteSchema.cpp calls applyLocalRequestLimitMigration(); the exact table
// definition is shared with the tests so they compare the stored object against it.

#include "ai/common/Result.hpp"

#include <sqlite3.h>

namespace ai::infrastructure::sqlite_detail {

inline constexpr const char* kLocalRequestLimitsTable = "local_request_limits";

// The EXACT definition of the table (one line, as sqlite_master keeps it). Nothing is seeded: an empty table is "no limit anywhere".
//  - resource_key: ASCII text only (the byte length equals the character length, so no NUL and no multi-byte text), exactly
//    "loopback:" + a decimal port 1..65535 written canonically (digits only, no sign, no leading zero, nothing after the digits).
//  - max_concurrent: an INTEGER 1..32. typeof() is checked AFTER the column's INTEGER affinity: a literal '2' or 2.0 is converted to the
//    INTEGER 2 first and is therefore accepted (and stored as an integer); text that is not a whole number ('x', '2x') and a fractional
//    real (2.5) stay what they are and are refused.
//  - updated_at_ms: a non-negative INTEGER (the same affinity rule). The CHECK allows any such value up to INT64_MAX; the reader rejects a
//    value that system_clock cannot represent.
inline constexpr const char* kLocalRequestLimitsTableSql =
    "CREATE TABLE local_request_limits ("
    "resource_key TEXT NOT NULL PRIMARY KEY CHECK(typeof(resource_key)='text' "
    "AND length(resource_key)=length(CAST(resource_key AS BLOB)) "
    "AND length(resource_key) BETWEEN 10 AND 14 "
    "AND substr(resource_key,1,9)='loopback:' "
    "AND substr(resource_key,10) NOT GLOB '*[^0-9]*' "
    "AND CAST(substr(resource_key,10) AS INTEGER) BETWEEN 1 AND 65535 "
    "AND CAST(CAST(substr(resource_key,10) AS INTEGER) AS TEXT)=substr(resource_key,10)), "
    "max_concurrent INTEGER NOT NULL CHECK(typeof(max_concurrent)='integer' AND max_concurrent BETWEEN 1 AND 32), "
    "updated_at_ms INTEGER NOT NULL CHECK(typeof(updated_at_ms)='integer' AND updated_at_ms >= 0))";

// ONE transaction: refuses any pre-existing object of that name that is not exactly this definition (nothing is adopted by a similar
// name or a substring), accepts an exact earlier copy of its own table (a replay over a rewound user_version), checks the columns after
// the create, raises user_version to 79 and commits; any failure rolls the whole step back.
common::Result<void> applyLocalRequestLimitMigration(sqlite3* handle);

} // namespace ai::infrastructure::sqlite_detail
