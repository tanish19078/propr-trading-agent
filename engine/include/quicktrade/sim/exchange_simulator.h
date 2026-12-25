#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "quicktrade/account/account.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/core/event_bus.h"
#include "quicktrade/exec/order_executor.h"
#include "quicktrade/schemas/v1.h"

namespace quicktrade::sim {

struct SimConfig {
  std::uint64_t seed{42};
  double rejection_probability{0.0};
  double rate_limit_probability{0.0};
  double partial_fill_probability{0.0};
  double fill_skip_probability{0.0};
  double drop_snapshot_probability{0.0};
  double duplicate_snapshot_probability{0.0};
  int stale_snapshot_ticks{0};
  int fill_latency_ticks{0};
  int taker_fee_bps{8};
  int slippage_bps{5};
  core::Money starting_balance{core::usdc(5000)};
  std::string account_id{"sim_acct_0"};
  bool honor_brackets{false};     // true for strategy sim/backtest; false for raw risk drills
  bool publish_snapshots{true};   // false skips per-tick AccountSnapshotV1 EventBus churn
  bool thread_safe{true};         // false skips internal mutex in single-threaded backtest loops
  int breakeven_trigger_r_bps{0}; // 10000 = 1.0R favorable excursion promotes stop to breakeven
  int trail_distance_r_bps{0};    // 10000 = 1.0R trailing distance behind peak excursion
  int funding_interval_s{3600};   // funding accrual cadence in seconds (3600 = 1h Hyperliquid)
  int funding_rate_ppm{0};        // parts per million per interval (+ = longs pay shorts; 100 ppm = 1 bp)
};

// Unified deterministic perp simulator (longs + shorts + brackets + fault injection +
// full Account position mirror). Implements OrderExecutor directly.
class ExchangeSimulator final : public exec::OrderExecutor {
 public:
  ExchangeSimulator(SimConfig cfg, account::Account& mirror,
                    core::EventBus& bus, core::Clock& clock);

  // Advance simulated market by one tick. Returns true if any event was published.
  bool tick(const schemas::v1::TickV1& t);

  schemas::v1::ExecutionReportV1 place(const schemas::v1::OrderCommandV1& cmd) override;
  schemas::v1::ExecutionReportV1 cancel_all() override;
  schemas::v1::ExecutionReportV1 close(const std::string& asset_base,
                                       const std::string& position_side,
                                       core::Qty quantity_nano) override;

  // Close all open positions at their last known mark price.
  void close_all_at_mark();

  core::Money balance() const;
  core::Money equity() const;
  core::Money max_drawdown() const;
  core::Money total_fees() const { return total_fees_; }
  core::Money total_funding_micro() const { return total_funding_micro_; }
  core::Money gross_profit() const { return gross_profit_; }
  core::Money gross_loss() const { return gross_loss_; }
  int fills_emitted() const { return fills_emitted_; }
  int rejections_emitted() const { return rejections_emitted_; }
  int closes_emitted() const { return closes_emitted_; }
  int wins_emitted() const { return wins_emitted_; }
  int losses_emitted() const { return losses_emitted_; }
  int max_consecutive_losses() const { return max_consecutive_losses_; }
  int stops_hit() const { return stops_hit_; }
  int tps_hit() const { return tps_hit_; }
  int breakeven_moves() const { return breakeven_moves_; }
  int trail_updates() const { return trail_updates_; }

 private:
  struct Holding {
    std::string pos_id;
    core::PositionSide side{core::PositionSide::Long};
    core::Qty qty{0};
    core::Price avg_entry{0};
    core::Money entry_notional{0};
    core::Money cached_upnl{0};
    core::Price initial_risk_px{0};
    core::Price best_mark{0};
    bool breakeven_armed{false};
    std::optional<core::Price> stop;
    std::optional<core::Price> tp;
  };

  struct PendingFill {
    schemas::v1::OrderCommandV1 cmd;
    int releases_in{0};
    bool partial{false};
  };

  void release_due_fills_();
  void accrue_funding_(core::Nanos now_ns);
  void check_brackets_(const std::string& asset, core::Price mark);
  void check_brackets_holding_(Holding& h, const std::string& asset, core::Price mark);
  schemas::v1::ExecutionReportV1 apply_entry_fill_(
      const schemas::v1::OrderCommandV1& cmd, core::Qty qty, core::Price mark);
  schemas::v1::ExecutionReportV1 apply_close_fill_(
      const std::string& asset, core::Qty req_qty, core::Price mark,
      schemas::v1::PositionStatusV1 status);
  void recompute_and_sync_mirror_();
  void sync_position_mirror_(const std::string& asset, const Holding& h,
                             core::Price mark, core::Money realized_pnl,
                             schemas::v1::PositionStatusV1 status);
  void publish_account_snapshot_(const char* source);
  double rng01_() noexcept;

  struct Guard {
    std::mutex* m;
    explicit Guard(std::mutex& mu, bool enabled) noexcept : m(enabled ? &mu : nullptr) {
      if (m) m->lock();
    }
    ~Guard() noexcept {
      if (m) m->unlock();
    }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
  };

  SimConfig cfg_;
  account::Account& mirror_;
  core::EventBus& bus_;
  core::Clock& clock_;

  struct AssetSlot {
    std::string base;
    core::Price* mark_ptr{nullptr};
    Holding* holding_ptr{nullptr};
  };
  std::size_t get_or_create_slot_idx_(const std::string& base);

  std::uint64_t rng_state_;
  std::unordered_map<std::string, Holding> holdings_;
  std::unordered_map<std::string, core::Price> last_mark_;
  std::vector<AssetSlot> asset_slots_;
  std::vector<PendingFill> pending_;
  std::deque<schemas::v1::AccountSnapshotV1> stale_buffer_;
  core::Money balance_;
  core::Money total_upnl_{0};
  core::Money hwm_;
  core::Money max_drawdown_{0};
  core::Money total_fees_{0};
  core::Money total_funding_micro_{0};
  core::Nanos next_funding_ns_{0};
  core::Money gross_profit_{0};
  core::Money gross_loss_{0};
  int active_holdings_{0};
  int fills_emitted_{0};
  int rejections_emitted_{0};
  int closes_emitted_{0};
  int wins_emitted_{0};
  int losses_emitted_{0};
  int current_loss_streak_{0};
  int max_consecutive_losses_{0};
  int stops_hit_{0};
  int tps_hit_{0};
  int breakeven_moves_{0};
  int trail_updates_{0};
  mutable std::mutex mu_;
};

}  // namespace quicktrade::sim
