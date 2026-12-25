#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "quicktrade/core/types.h"

namespace quicktrade::risk {

struct StopTightenParams {
  int breakeven_trigger_r_bps{12000};  // 12000 = 1.2R favorable move -> fee-covered breakeven
  int trail_distance_r_bps{12000};     // 12000 = 1.2R trail behind peak excursion
  int round_trip_cost_bps{26};         // fee + slippage buffer added to breakeven stop
  int min_amend_bps{0};                // 0 for sim (immediate), >0 for live venue rate-limit guard
};

struct StopTightenResult {
  core::Price best_mark_micro{0};
  core::Price stop_micro{0};
  bool breakeven_armed{false};
  bool breakeven_moved{false};
  bool trail_moved{false};
  bool changed{false};
};

// Single canonical pure integer breakeven + monotonic trailing-stop evaluator shared by
// ExchangeSimulator (sim/backtest) and TrailingStopTracker (live venue stop amendment).
// Never widens stops and keeps every proposed stop strictly on the protective side of mark.
StopTightenResult evaluate_stop_tightening(core::PositionSide side,
                                           core::Price entry_price_micro,
                                           core::Price initial_risk_px_micro,
                                           core::Price current_stop_micro,
                                           core::Price best_mark_micro,
                                           bool breakeven_armed,
                                           core::Price mark_micro,
                                           const StopTightenParams& params) noexcept;

// Venue-agnostic monotonic breakeven promotion & trailing-stop manager for live sessions.
// Delegates exact fixed-point R-multiple math to evaluate_stop_tightening(), adds a minimum
// amendment step (`min_amend_bps`) to avoid exchange rate-limit churn, and serializes cleanly
// to SQLite WAL `strategy_state` so watermarks and SL order IDs survive process restarts.
class TrailingStopTracker {
 public:
  struct Config {
    int breakeven_trigger_r_bps{12000};  // 12000 = 1.2R favorable move -> fee-covered breakeven
    int trail_distance_r_bps{12000};     // 12000 = 1.2R trail behind peak excursion
    int round_trip_cost_bps{26};         // fee + slippage buffer added to breakeven stop
    int min_amend_bps{10};               // minimum 0.10% stop improvement before amending on venue
  };

  struct TrackState {
    std::string asset_base;
    core::PositionSide side{core::PositionSide::Long};
    core::Qty quantity_nano{0};
    core::Price entry_price_micro{0};
    core::Price initial_risk_px_micro{0};
    core::Price current_stop_micro{0};
    core::Price best_mark_micro{0};
    bool breakeven_armed{false};
    std::uint64_t sl_oid{0};
    std::string sl_cloid;
  };

  TrailingStopTracker() = default;
  explicit TrailingStopTracker(Config cfg) noexcept : cfg_(cfg) {}

  void register_position(const std::string& asset_base,
                         core::PositionSide side,
                         core::Qty quantity_nano,
                         core::Price entry_price_micro,
                         core::Price stop_price_micro,
                         std::uint64_t sl_oid = 0,
                         std::string sl_cloid = {});

  // Sync a live position discovered on exchange reconciliation without clobbering
  // persisted watermarks if the same side/entry is already tracked.
  void reconcile_position(const std::string& asset_base,
                          core::PositionSide side,
                          core::Qty quantity_nano,
                          core::Price entry_price_micro,
                          std::optional<core::Price> venue_stop_micro = std::nullopt,
                          std::optional<std::uint64_t> venue_sl_oid = std::nullopt,
                          std::string_view venue_sl_cloid = {});

  void set_sl_oid(std::string_view asset_base, std::uint64_t oid, std::string_view cloid = {});
  void confirm_stop_amended(std::string_view asset_base,
                            core::Price new_stop_micro,
                            std::uint64_t new_sl_oid = 0);
  void erase(std::string_view asset_base);
  void prune_except(const std::vector<std::string>& open_assets);

  // Evaluate a new market mark price. Returns a new tighter stop price ONLY when
  // monotonic breakeven or trailing-stop logic requires an on-exchange amendment
  // exceeding `min_amend_bps`. Never widens stops.
  std::optional<core::Price> evaluate_mark(std::string_view asset_base, core::Price mark_micro);

  std::optional<TrackState> get(std::string_view asset_base) const;
  const std::map<std::string, TrackState>& all() const noexcept { return states_; }
  bool empty() const noexcept { return states_.empty(); }

  std::vector<std::uint8_t> serialize_json() const;
  bool deserialize_json(const std::vector<std::uint8_t>& blob);

 private:
  Config cfg_;
  std::map<std::string, TrackState> states_;
};

}  // namespace quicktrade::risk
