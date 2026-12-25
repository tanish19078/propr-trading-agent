#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "quicktrade/core/types.h"

namespace quicktrade::config {

struct AccountRulesConfig {
  core::Money initial_balance{core::usdc(5000)};
  core::Money profit_target{core::usdc(500)};
  core::Money max_overall_dd{core::usdc(300)};
  core::Money max_daily_loss{core::usdc(200)};
};

struct LimitsConfig {
  int normal_rate_per_min{800};
  int reserved_rate_per_min{400};
  int max_risk_per_trade_bps{200};
  int max_daily_headroom_use_bps{2500};
  int max_overall_headroom_use_bps{1000};
  int floating_loss_trip_bps{7000};
  int daily_loss_trip_bps{7000};
  int max_leverage_btc_eth{3};
  int max_leverage_other_crypto{2};
  int ws_blind_mode_after_ms{10000};
  int slippage_buffer_bps{20};
  int round_trip_cost_bps{26};
  int breakeven_trigger_r_bps{0};
  int trail_distance_r_bps{0};
  int drawdown_throttle_start_bps{0};
  int drawdown_min_scale_bps{10000};
  int max_open_positions{0};
  int max_portfolio_open_risk_bps{0};
  int loss_streak_trigger{0};
  int loss_streak_cooldown_s{0};
  int funding_interval_s{3600};
  int funding_rate_ppm{0};
};

struct PathsConfig {
  std::string log_path{"logs/agent.jsonl"};
  std::string journal_path{"logs/journal.db"};
};

struct StrategyEntry {
  std::string name;
  std::string params_path;
  int risk_budget_bps{10000};
  bool enabled{true};
};

struct RuntimeConfig {
  AccountRulesConfig rules;
  LimitsConfig limits;
  PathsConfig paths;
  std::vector<StrategyEntry> strategies;
  std::string hmac_secret;
};

RuntimeConfig load(const std::string& path);

}  // namespace quicktrade::config
