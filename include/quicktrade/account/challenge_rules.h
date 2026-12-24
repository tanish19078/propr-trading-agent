#pragma once

#include <string>

#include "quicktrade/core/types.h"

namespace quicktrade::account {

// Immutable account risk ruleset (loaded from config or venue metadata at boot).
struct ChallengeRules {
  std::string challenge_id;
  std::string challenge_name;
  core::Money initial_balance{0};     // micro-USDC
  core::Money profit_target_abs{0};   // absolute target, micro-USDC
  core::Money max_overall_dd_abs{0};  // absolute headroom from high-water mark
  core::Money max_daily_loss_abs{0};  // absolute headroom from daily snapshot
  int min_trading_days{0};
  int duration_days{0};               // 0 = unlimited
  std::string drawdown_type{"static"};

  // Equity floor below which overall drawdown trips.
  core::Money dd_floor_from(core::Money high_water_mark) const noexcept {
    return high_water_mark - max_overall_dd_abs;
  }

  // Equity floor below which daily loss trips.
  core::Money daily_floor_from(core::Money daily_snapshot) const noexcept {
    return daily_snapshot - max_daily_loss_abs;
  }
};

}  // namespace quicktrade::account
