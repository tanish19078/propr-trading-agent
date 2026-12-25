#pragma once

namespace quicktrade::persist {

constexpr int kSchemaVersion = 1;

constexpr const char* kSchemaSql = R"sql(
PRAGMA journal_mode = WAL;
PRAGMA synchronous = NORMAL;
PRAGMA temp_store = MEMORY;
PRAGMA cache_size = -8000;
PRAGMA mmap_size = 67108864;
PRAGMA foreign_keys = ON;

CREATE TABLE IF NOT EXISTS journal_events (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  at_ns INTEGER NOT NULL,
  kind TEXT NOT NULL,
  payload TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS journal_events_at_ns ON journal_events(at_ns);
CREATE INDEX IF NOT EXISTS journal_events_kind ON journal_events(kind);

CREATE TABLE IF NOT EXISTS intents (
  intent_uuid TEXT PRIMARY KEY,
  order_group_id TEXT NOT NULL,
  intent_ids_json TEXT NOT NULL,
  status TEXT NOT NULL,
  created_at_ns INTEGER NOT NULL,
  resolved_at_ns INTEGER
);
CREATE INDEX IF NOT EXISTS intents_unresolved_created
  ON intents(created_at_ns) WHERE resolved_at_ns IS NULL;

CREATE TABLE IF NOT EXISTS account_snapshots (
  at_ns INTEGER PRIMARY KEY,
  balance_micro INTEGER NOT NULL,
  unrealized_pnl_micro INTEGER NOT NULL,
  isolated_margin_micro INTEGER NOT NULL,
  equity_micro INTEGER NOT NULL,
  high_water_mark_micro INTEGER NOT NULL,
  reason TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS account_snapshots_reason ON account_snapshots(reason);
CREATE INDEX IF NOT EXISTS account_snapshots_hwm ON account_snapshots(high_water_mark_micro);

CREATE TABLE IF NOT EXISTS strategy_state (
  strategy_name TEXT PRIMARY KEY,
  blob BLOB NOT NULL,
  updated_at_ns INTEGER NOT NULL
);
)sql";

}  // namespace quicktrade::persist
