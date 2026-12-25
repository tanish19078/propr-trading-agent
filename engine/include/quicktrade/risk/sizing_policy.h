#pragma once

#include "quicktrade/account/account.h"
#include "quicktrade/account/challenge_rules.h"
#include "quicktrade/core/types.h"

namespace quicktrade::risk {

// Headroom-based sizing. The output is the maximum risk (in micro-USDC) the engine
// will allow on this single intent. The actual qty is then derived from
// risk / (entry - stop).
class SizingPolicy {
 public:
  struct Caps {
    int max_risk_per_trade_bps{200};          // 2.00% of equity
    int max_daily_headroom_use_bps{2500};     // 25% of remaining daily headroom
    int max_overall_headroom_use_bps{1000};   // 10% of remaining overall headroom
    int drawdown_throttle_start_bps{0};       // 0 = off; e.g. 3000 = start scaling down at 30% DD used
    int drawdown_min_scale_bps{10000};        // floor scale at 100% DD used (e.g. 2500 = 25% of base risk)
  };

  SizingPolicy() = default;
  explicit SizingPolicy(Caps c) : caps_(c) {}

  // Returns the maximum risk allowed, in micro-USDC. Never negative; zero means
  // "do not enter" (reject).
  core::Money max_risk(core::Money equity,
                       core::Money daily_headroom,
                       core::Money overall_headroom) const;

  // Smoothly scale down per-trade risk budget as drawdown consumed progresses
  // from drawdown_throttle_start_bps to 10000 bps (100% of max_overall_dd).
  core::Money apply_drawdown_throttle(core::Money base_risk,
                                      core::Money max_overall_dd,
                                      core::Money overall_headroom) const;

  // Given the per-trade risk budget, (entry, stop) pair, and optional estimated
  // round-trip execution cost in bps (fees + slippage), compute the max qty
  // (in nano-base units) so stop-out loss + round-trip cost <= risk_budget.
  core::Qty max_qty(core::Money risk_budget,
                    core::Price entry,
                    core::Price stop,
                    int round_trip_cost_bps = 0) const;

 private:
  Caps caps_;
};

}  // namespace quicktrade::risk
