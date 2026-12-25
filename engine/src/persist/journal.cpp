#include "quicktrade/persist/journal.h"

#include <SQLiteCpp/SQLiteCpp.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <stdexcept>

#include "quicktrade/persist/schema.h"

namespace quicktrade::persist {

namespace {

void exec_reset(SQLite::Statement& q) {
  try {
    q.exec();
    q.reset();
    q.clearBindings();
  } catch (...) {
    q.tryReset();
    q.clearBindings();
    throw;
  }
}

struct StatementResetGuard {
  SQLite::Statement& stmt;
  explicit StatementResetGuard(SQLite::Statement& s) noexcept : stmt(s) {}
  ~StatementResetGuard() noexcept {
    stmt.tryReset();
    stmt.clearBindings();
  }
  StatementResetGuard(const StatementResetGuard&) = delete;
  StatementResetGuard& operator=(const StatementResetGuard&) = delete;
};

}  // namespace

Journal::Journal(const std::string& path) {
  if (!path.empty() && path != ":memory:") {
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) {
      std::error_code ec;
      std::filesystem::create_directories(parent, ec);
    }
  }

  db_ = std::make_unique<SQLite::Database>(
      path, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
  db_->exec(kSchemaSql);

  const int v = db_->execAndGet("PRAGMA user_version").getInt();
  if (v == 0) {
    db_->exec("PRAGMA user_version = " + std::to_string(kSchemaVersion));
  } else if (v != kSchemaVersion) {
    throw std::runtime_error("journal schema version mismatch (expected " +
                             std::to_string(kSchemaVersion) + ", got " +
                             std::to_string(v) + ")");
  }

  stmt_event_ = std::make_unique<SQLite::Statement>(
      *db_, "INSERT INTO journal_events(at_ns, kind, payload) VALUES (?,?,?)");
  stmt_intent_ = std::make_unique<SQLite::Statement>(
      *db_,
      "INSERT OR REPLACE INTO intents"
      " (intent_uuid, order_group_id, intent_ids_json, status, created_at_ns, resolved_at_ns)"
      " VALUES (?,?,?,?,?,?)");
  stmt_update_intent_ = std::make_unique<SQLite::Statement>(
      *db_,
      "UPDATE intents SET status = ?, resolved_at_ns = ? WHERE intent_uuid = ?");
  stmt_snapshot_ = std::make_unique<SQLite::Statement>(
      *db_,
      "INSERT OR REPLACE INTO account_snapshots"
      " (at_ns, balance_micro, unrealized_pnl_micro, isolated_margin_micro,"
      "  equity_micro, high_water_mark_micro, reason)"
      " VALUES (?,?,?,?,?,?,?)");
  stmt_unresolved_intents_ = std::make_unique<SQLite::Statement>(
      *db_,
      "SELECT intent_uuid, order_group_id, intent_ids_json, status,"
      " created_at_ns, resolved_at_ns FROM intents"
      " WHERE resolved_at_ns IS NULL ORDER BY created_at_ns");
  stmt_last_snapshot_ = std::make_unique<SQLite::Statement>(
      *db_,
      "SELECT at_ns, balance_micro, unrealized_pnl_micro,"
      " isolated_margin_micro, equity_micro, high_water_mark_micro, reason"
      " FROM account_snapshots WHERE reason = ?"
      " ORDER BY at_ns DESC LIMIT 1");
  stmt_max_hwm_ = std::make_unique<SQLite::Statement>(
      *db_, "SELECT COALESCE(MAX(high_water_mark_micro), 0) FROM account_snapshots");
  stmt_count_kind_ = std::make_unique<SQLite::Statement>(
      *db_, "SELECT COUNT(*) FROM journal_events WHERE kind = ?");
  stmt_trade_outcomes_ = std::make_unique<SQLite::Statement>(
      *db_,
      "SELECT at_ns, payload FROM journal_events"
      " WHERE kind = 'trade_outcome' ORDER BY id ASC");
  stmt_put_strategy_state_ = std::make_unique<SQLite::Statement>(
      *db_,
      "INSERT OR REPLACE INTO strategy_state(strategy_name, blob, updated_at_ns)"
      " VALUES (?,?,?)");
  stmt_get_strategy_state_ = std::make_unique<SQLite::Statement>(
      *db_, "SELECT blob FROM strategy_state WHERE strategy_name = ?");
  stmt_has_strategy_state_ = std::make_unique<SQLite::Statement>(
      *db_, "SELECT length(blob) FROM strategy_state WHERE strategy_name = ?");
  stmt_begin_ = std::make_unique<SQLite::Statement>(*db_, "BEGIN IMMEDIATE");
  stmt_commit_ = std::make_unique<SQLite::Statement>(*db_, "COMMIT");
  stmt_rollback_ = std::make_unique<SQLite::Statement>(*db_, "ROLLBACK");
}

Journal::~Journal() {
  if (in_batch_) {
    try {
      commit_batch();
    } catch (...) {
    }
  }
}

void Journal::begin_batch() {
  if (in_batch_) return;
  exec_reset(*stmt_begin_);
  in_batch_ = true;
}

void Journal::commit_batch() {
  if (!in_batch_) return;
  in_batch_ = false;
  exec_reset(*stmt_commit_);
}

void Journal::write_event(core::Nanos at_ns,
                          std::string_view kind,
                          std::string_view json_payload) {
  // Reuse member scratch strings so bindNoCopy binds TEXT (not BLOB) with zero per-call allocs.
  scratch_kind_.assign(kind.data(), kind.size());
  scratch_payload_.assign(json_payload.data(), json_payload.size());
  stmt_event_->bind(1, static_cast<std::int64_t>(at_ns));
  stmt_event_->bindNoCopy(2, scratch_kind_);
  stmt_event_->bindNoCopy(3, scratch_payload_);
  exec_reset(*stmt_event_);
}

void Journal::write_intent(const IntentRecord& r) {
  stmt_intent_->bindNoCopy(1, r.intent_uuid);
  stmt_intent_->bindNoCopy(2, r.order_group_id);
  stmt_intent_->bindNoCopy(3, r.intent_ids_json);
  stmt_intent_->bindNoCopy(4, r.status);
  stmt_intent_->bind(5, static_cast<std::int64_t>(r.created_at_ns));
  if (r.resolved_at_ns) {
    stmt_intent_->bind(6, static_cast<std::int64_t>(*r.resolved_at_ns));
  } else {
    stmt_intent_->bind(6);
  }
  exec_reset(*stmt_intent_);
}

void Journal::update_intent_status(const std::string& intent_uuid,
                                   const std::string& status,
                                   core::Nanos resolved_at_ns) {
  stmt_update_intent_->bindNoCopy(1, status);
  stmt_update_intent_->bind(2, static_cast<std::int64_t>(resolved_at_ns));
  stmt_update_intent_->bindNoCopy(3, intent_uuid);
  exec_reset(*stmt_update_intent_);
}

void Journal::write_issued_command(core::Nanos at_ns,
                                   const std::string& cmd_payload,
                                   const IntentRecord& rec) {
  if (in_batch_) {
    stmt_event_->bind(1, static_cast<std::int64_t>(at_ns));
    stmt_event_->bindNoCopy(2, "order_command");
    stmt_event_->bindNoCopy(3, cmd_payload);
    exec_reset(*stmt_event_);
    write_intent(rec);
    return;
  }
  exec_reset(*stmt_begin_);
  try {
    stmt_event_->bind(1, static_cast<std::int64_t>(at_ns));
    stmt_event_->bindNoCopy(2, "order_command");
    stmt_event_->bindNoCopy(3, cmd_payload);
    exec_reset(*stmt_event_);
    write_intent(rec);
    exec_reset(*stmt_commit_);
  } catch (...) {
    exec_reset(*stmt_rollback_);
    throw;
  }
}

void Journal::write_execution_outcome(core::Nanos at_ns,
                                      const std::string& report_payload,
                                      const std::string& command_uuid,
                                      bool mark_sent) {
  static const std::string kSent = "sent";
  if (!mark_sent) {
    stmt_event_->bind(1, static_cast<std::int64_t>(at_ns));
    stmt_event_->bindNoCopy(2, "execution_report");
    stmt_event_->bindNoCopy(3, report_payload);
    exec_reset(*stmt_event_);
    return;
  }
  if (in_batch_) {
    stmt_event_->bind(1, static_cast<std::int64_t>(at_ns));
    stmt_event_->bindNoCopy(2, "execution_report");
    stmt_event_->bindNoCopy(3, report_payload);
    exec_reset(*stmt_event_);
    update_intent_status(command_uuid, kSent, at_ns);
    return;
  }
  exec_reset(*stmt_begin_);
  try {
    stmt_event_->bind(1, static_cast<std::int64_t>(at_ns));
    stmt_event_->bindNoCopy(2, "execution_report");
    stmt_event_->bindNoCopy(3, report_payload);
    exec_reset(*stmt_event_);
    update_intent_status(command_uuid, kSent, at_ns);
    exec_reset(*stmt_commit_);
  } catch (...) {
    exec_reset(*stmt_rollback_);
    throw;
  }
}

std::vector<Journal::IntentRecord> Journal::unresolved_intents() {
  std::vector<IntentRecord> out;
  StatementResetGuard guard{*stmt_unresolved_intents_};
  while (stmt_unresolved_intents_->executeStep()) {
    IntentRecord r;
    r.intent_uuid = stmt_unresolved_intents_->getColumn(0).getString();
    r.order_group_id = stmt_unresolved_intents_->getColumn(1).getString();
    r.intent_ids_json = stmt_unresolved_intents_->getColumn(2).getString();
    r.status = stmt_unresolved_intents_->getColumn(3).getString();
    r.created_at_ns = stmt_unresolved_intents_->getColumn(4).getInt64();
    out.push_back(std::move(r));
  }
  return out;
}

void Journal::write_snapshot(const AccountSnapshot& s) {
  stmt_snapshot_->bind(1, static_cast<std::int64_t>(s.at_ns));
  stmt_snapshot_->bind(2, static_cast<std::int64_t>(s.balance));
  stmt_snapshot_->bind(3, static_cast<std::int64_t>(s.unrealized_pnl));
  stmt_snapshot_->bind(4, static_cast<std::int64_t>(s.isolated_margin));
  stmt_snapshot_->bind(5, static_cast<std::int64_t>(s.equity));
  stmt_snapshot_->bind(6, static_cast<std::int64_t>(s.high_water_mark));
  stmt_snapshot_->bindNoCopy(7, s.reason);
  exec_reset(*stmt_snapshot_);
}

std::optional<Journal::AccountSnapshot> Journal::last_snapshot(const std::string& reason) {
  StatementResetGuard guard{*stmt_last_snapshot_};
  stmt_last_snapshot_->bindNoCopy(1, reason);
  if (!stmt_last_snapshot_->executeStep()) return std::nullopt;
  AccountSnapshot s;
  s.at_ns = stmt_last_snapshot_->getColumn(0).getInt64();
  s.balance = stmt_last_snapshot_->getColumn(1).getInt64();
  s.unrealized_pnl = stmt_last_snapshot_->getColumn(2).getInt64();
  s.isolated_margin = stmt_last_snapshot_->getColumn(3).getInt64();
  s.equity = stmt_last_snapshot_->getColumn(4).getInt64();
  s.high_water_mark = stmt_last_snapshot_->getColumn(5).getInt64();
  s.reason = stmt_last_snapshot_->getColumn(6).getString();
  return s;
}

void Journal::record_trade_outcome(const TradeOutcome& outcome) {
  nlohmann::json j = {
      {"asset_base", outcome.asset_base},
      {"side", outcome.side},
      {"realized_pnl_micro", outcome.realized_pnl_micro},
      {"fee_micro", outcome.fee_micro},
      {"exit_reason", outcome.exit_reason},
      {"at_ns", outcome.at_ns},
  };
  write_event(outcome.at_ns, "trade_outcome", j.dump());
}

Journal::RecoveryReport Journal::reconstruct_state(core::Nanos /*now_ns*/) {
  RecoveryReport rep;
  rep.unresolved_intents = unresolved_intents();
  rep.last_daily_reset = last_snapshot("daily_reset");
  rep.last_checkpoint = last_snapshot("checkpoint");

  {
    StatementResetGuard guard{*stmt_max_hwm_};
    if (stmt_max_hwm_->executeStep()) {
      rep.max_hwm_micro = stmt_max_hwm_->getColumn(0).getInt64();
    }
  }

  auto count_kind = [&](const char* kind) -> int {
    StatementResetGuard guard{*stmt_count_kind_};
    stmt_count_kind_->bindNoCopy(1, kind);
    return stmt_count_kind_->executeStep() ? stmt_count_kind_->getColumn(0).getInt() : 0;
  };
  rep.kill_switch_trips = count_kind("kill_switch_trip");
  rep.reconcile_divergences = count_kind("reconcile_divergence");

  {
    StatementResetGuard guard{*stmt_trade_outcomes_};
    while (stmt_trade_outcomes_->executeStep()) {
      const core::Nanos ev_at_ns = stmt_trade_outcomes_->getColumn(0).getInt64();
      const auto col = stmt_trade_outcomes_->getColumn(1);
      const char* txt = col.getText();
      const std::size_t len = static_cast<std::size_t>(col.getBytes());
      try {
        const auto j = nlohmann::json::parse(txt, txt + len);
        const core::Money rpnl = j.value("realized_pnl_micro", core::Money{0});
        const core::Money fee = j.value("fee_micro", core::Money{0});
        const core::Nanos ts = j.value("at_ns", ev_at_ns);
        ++rep.total_trades;
        rep.total_realized_pnl_micro += rpnl;
        rep.total_fees_micro += fee;
        if (rpnl > 0) {
          ++rep.wins;
          rep.consecutive_losses = 0;
        } else if (rpnl < 0) {
          ++rep.losses;
          ++rep.consecutive_losses;
          rep.last_loss_ns = ts;
        }
      } catch (const std::exception&) {
      }
    }
  }

  {
    StatementResetGuard guard{*stmt_has_strategy_state_};
    stmt_has_strategy_state_->bindNoCopy(1, "trailing_stops");
    if (stmt_has_strategy_state_->executeStep()) {
      rep.has_trailing_stop_state = stmt_has_strategy_state_->getColumn(0).getInt64() > 0;
    }
  }
  return rep;
}

std::vector<Journal::ReplayEvent> Journal::tail(std::size_t n) {
  std::vector<ReplayEvent> out;
  SQLite::Statement q(*db_,
                      "SELECT id, at_ns, kind, payload FROM journal_events"
                      " ORDER BY id DESC LIMIT ?");
  q.bind(1, static_cast<std::int64_t>(n));
  while (q.executeStep()) {
    out.push_back({q.getColumn(0).getInt64(),
                   q.getColumn(1).getInt64(),
                   q.getColumn(2).getString(),
                   q.getColumn(3).getString()});
  }
  return out;
}

void Journal::replay_since(core::Nanos since_ns,
                           std::function<void(const ReplayEvent&)> handler) {
  SQLite::Statement q(*db_,
                      "SELECT id, at_ns, kind, payload FROM journal_events"
                      " WHERE at_ns >= ? ORDER BY id ASC");
  q.bind(1, static_cast<std::int64_t>(since_ns));
  while (q.executeStep()) {
    ReplayEvent e{q.getColumn(0).getInt64(),
                  q.getColumn(1).getInt64(),
                  q.getColumn(2).getString(),
                  q.getColumn(3).getString()};
    handler(e);
  }
}

void Journal::put_strategy_state(const std::string& name,
                                 const std::vector<std::uint8_t>& blob,
                                 core::Nanos at_ns) {
  static constexpr std::uint8_t kEmptyBlobSentinel = 0;
  const void* ptr = blob.empty() ? static_cast<const void*>(&kEmptyBlobSentinel)
                                 : static_cast<const void*>(blob.data());
  stmt_put_strategy_state_->bindNoCopy(1, name);
  stmt_put_strategy_state_->bindNoCopy(2, ptr, static_cast<int>(blob.size()));
  stmt_put_strategy_state_->bind(3, static_cast<std::int64_t>(at_ns));
  exec_reset(*stmt_put_strategy_state_);
}

std::optional<std::vector<std::uint8_t>> Journal::get_strategy_state(
    const std::string& name) {
  StatementResetGuard guard{*stmt_get_strategy_state_};
  stmt_get_strategy_state_->bindNoCopy(1, name);
  if (!stmt_get_strategy_state_->executeStep()) return std::nullopt;
  const auto col = stmt_get_strategy_state_->getColumn(0);
  const auto* data = static_cast<const std::uint8_t*>(col.getBlob());
  const auto size = static_cast<std::size_t>(col.getBytes());
  if (!data || size == 0) return std::vector<std::uint8_t>{};
  return std::vector<std::uint8_t>(data, data + size);
}

}  // namespace quicktrade::persist
