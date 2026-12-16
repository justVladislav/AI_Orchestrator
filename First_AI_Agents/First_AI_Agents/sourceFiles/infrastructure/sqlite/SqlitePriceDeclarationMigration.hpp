#pragma once

// Persistence-private. Schema step 78: the price declaration of a model and the durable copy of it on each execution (L2-1). Only
// SqliteSchema.cpp calls applyPriceDeclarationMigration(); the two column definitions are shared with the tests so they compare the
// stored objects against them.

#include "ai/common/Result.hpp"

#include <sqlite3.h>

namespace ai::infrastructure::sqlite_detail {

inline constexpr const char* kPriceDeclarationColumn = "price_declaration";

// models.price_declaration, as appended by ALTER TABLE models ADD COLUMN. TEXT NOT NULL DEFAULT 'unspecified': every existing model is
// "unspecified" (a zero rate is "not entered", never free). The CHECK is the storage guard of the declaration: the value is one of the
// two closed spellings, and 'explicit_free' is possible ONLY while all TEN rates of the same row are zero - the five flat rates
// (input, output, cache-write, cache-read, cache-write-one-hour) and the same five of the long-context tier. The long-context THRESHOLD is not
// a rate and is not part of it. A rate written into a row that is declared free therefore fails in the UPDATE itself, whatever
// an earlier read said.
inline constexpr const char* kModelPriceDeclarationColumnDefinition =
    "price_declaration TEXT NOT NULL DEFAULT 'unspecified' "
    "CHECK(typeof(price_declaration)='text' "
    "AND price_declaration IN ('unspecified','explicit_free') "
    "AND (price_declaration='unspecified' OR ("
    "input_price_micros_per_million_tokens=0 "
    "AND output_price_micros_per_million_tokens=0 "
    "AND cache_write_price_micros_per_million_tokens=0 "
    "AND cache_read_price_micros_per_million_tokens=0 "
    "AND cache_write_one_hour_price_micros_per_million_tokens=0 "
    "AND long_context_input_price_micros_per_million_tokens=0 "
    "AND long_context_output_price_micros_per_million_tokens=0 "
    "AND long_context_cache_write_price_micros_per_million_tokens=0 "
    "AND long_context_cache_read_price_micros_per_million_tokens=0 "
    "AND long_context_cache_write_one_hour_price_micros_per_million_tokens=0)))";

// model_executions.price_declaration: the declaration of the Model COPY the row was priced from, written once at finish. It has no
// reference to the current model: a later change of the model's declaration or rates never reaches it. Every existing row is
// 'unspecified' and stays so (it is never inherited from today's model).
inline constexpr const char* kExecutionPriceDeclarationColumnDefinition =
    "price_declaration TEXT NOT NULL DEFAULT 'unspecified' "
    "CHECK(typeof(price_declaration)='text' AND price_declaration IN ('unspecified','explicit_free'))";

// Step 78 as ONE transaction: BEGIN IMMEDIATE, both tables must exist; ALTER TABLE models ADD COLUMN, ALTER TABLE model_executions ADD
// COLUMN, PRAGMA user_version = 78 (this step writes the literal 78, never the supported version), COMMIT. Any failure rolls everything
// back - both tables and user_version - and leaves every row and object as it was (migration.v78_failed).
//
// A column of this name that already exists in either table is accepted ONLY when it is exactly this step's own definition for that
// table (PRAGMA table_xinfo: TEXT, NOT NULL, default 'unspecified', not hidden, not a key; and ONE top-level element of the stored CREATE
// TABLE's column list equals the step's column text incl. the CHECK once normalised): then that table is left untouched with every
// value it holds (a REPLAY, needed because the schema tests rewind the version of a current database). Any other column of this name -
// however similar, in either table - is a schema conflict: the whole step is refused untouched, never repaired or adopted.
[[nodiscard]] common::Result<void> applyPriceDeclarationMigration(sqlite3* handle);

} // namespace ai::infrastructure::sqlite_detail
