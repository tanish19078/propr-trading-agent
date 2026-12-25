#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "quicktrade/core/types.h"

namespace SQLite {
class Database;
class Statement;
}  // namespace SQLite

namespace quicktrade::persist {

// Append-only SQLite WAL journal with pre-compiled prepared statements and
// transaction batching for minimal hot-path overhead.
class Journal {
 public:
  explicit Journal(const std::string& path);
  ~Journal();

  Journal(const Journal&) = delete;
  Journal& operator=(const Journal&) = delete;

  void write_event(core::Nanos at_ns, std::string_view kind, std::string_view json_payload);

  struct IntentRecord {
    std::string intent_uuid;
    std::string order_group_id;
    std::string intent_ids_json;
    std::string status;
    core::Nanos created_at_ns{0};
    std::optional<core::Nanos> resolved_at_ns;
  };

  void write_intent(const IntentRecord& r);
  void update_intent_status(const std::string& intent_uuid,
                            const std::string& status,
                            core::Nanos resolved_at_ns);

  // Batch pre-submit command event + intent row in one atomic SQLite transaction.
  void write_issued_command(core::Nanos at_ns,
                            const std::string& cmd_payload,
                            const IntentRecord& rec);

  // Batch post-submit execution report + intent resolution in one atomic transaction.
  void write_execution_outcome(core::Nanos at_ns,
                               const std::string& report_payload,
                               const std::string& command_uuid,
                               bool mark_sent);

  std::vector<IntentRecord> unresolved_intents();

  struct AccountSnapshot {
    core::Nanos at_ns{0};
    core::Money balance{0};
    core::Money unrealized_pnl{0};
    core::Money isolated_margin{0};
    core::Money equity{0};
    core::Money high_water_mark{0};
    std::string reason;
  };

  void write_snapshot(const AccountSnapshot& s);
  std::optional<AccountSnapshot> last_snapshot(const std::string& reason);

  struct TradeOutcome {
    std::string asset_base;
    std::string side;
    core::Money realized_pnl_micro{0};
    core::Money fee_micro{0};
    std::string exit_reason;
    core::Nanos at_ns{0};
  };
  void record_trade_outcome(const TradeOutcome& outcome);

  // Full crash-recovery and trade-history audit reconstructed directly from SQLite WAL.
  struct RecoveryReport {
    core::Money max_hwm_micro{0};
    std::optional<AccountSnapshot> last_daily_reset;
    std::optional<AccountSnapshot> last_checkpoint;
    std::vector<IntentRecord> unresolved_intents;
    int total_trades{0};
    int wins{0};
    int losses{0};
    int consecutive_losses{0};
    core::Nanos last_loss_ns{0};
    core::Money total_realized_pnl_micro{0};
    core::Money total_fees_micro{0};
    int kill_switch_trips{0};
    int reconcile_divergences{0};
    bool has_trailing_stop_state{false};

    bool daily_reset_matches_utc_day(core::Nanos now_ns) const noexcept {
      constexpr core::Nanos kNsPerDay = 86'400LL * 1'000'000'000LL;
      return last_daily_reset.has_value() && last_daily_reset->at_ns > 0 && now_ns > 0 &&
             (last_daily_reset->at_ns / kNsPerDay) == (now_ns / kNsPerDay);
    }
  };
  RecoveryReport reconstruct_state(core::Nanos now_ns);

  struct ReplayEvent {
    std::int64_t id{0};
    core::Nanos at_ns{0};
    std::string kind;
    std::string payload;
  };
  std::vector<ReplayEvent> tail(std::size_t n);
  void replay_since(core::Nanos since_ns,
                    std::function<void(const ReplayEvent&)> handler);

  void put_strategy_state(const std::string& name,
                          const std::vector<std::uint8_t>& blob,
                          core::Nanos at_ns);
  std::optional<std::vector<std::uint8_t>> get_strategy_state(const std::string& name);

  // Optional outer transaction scope for high-speed offline replays/backtests.
  // Live sessions leave batching off so every command commits atomically before submit.
  void begin_batch();
  void commit_batch();

 private:
  std::unique_ptr<SQLite::Database> db_;
  std::unique_ptr<SQLite::Statement> stmt_event_;
  std::unique_ptr<SQLite::Statement> stmt_intent_;
  std::unique_ptr<SQLite::Statement> stmt_update_intent_;
  std::unique_ptr<SQLite::Statement> stmt_snapshot_;
  std::unique_ptr<SQLite::Statement> stmt_unresolved_intents_;
  std::unique_ptr<SQLite::Statement> stmt_last_snapshot_;
  std::unique_ptr<SQLite::Statement> stmt_max_hwm_;
  std::unique_ptr<SQLite::Statement> stmt_count_kind_;
  std::unique_ptr<SQLite::Statement> stmt_trade_outcomes_;
  std::unique_ptr<SQLite::Statement> stmt_put_strategy_state_;
  std::unique_ptr<SQLite::Statement> stmt_get_strategy_state_;
  std::unique_ptr<SQLite::Statement> stmt_has_strategy_state_;
  std::unique_ptr<SQLite::Statement> stmt_begin_;
  std::unique_ptr<SQLite::Statement> stmt_commit_;
  std::unique_ptr<SQLite::Statement> stmt_rollback_;
  std::string scratch_kind_;
  std::string scratch_payload_;
  bool in_batch_{false};
};

}  // namespace quicktrade::persist
