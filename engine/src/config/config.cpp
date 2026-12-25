#include "quicktrade/config/config.h"

#include <yaml-cpp/yaml.h>

#include <cstdlib>
#include <stdexcept>

namespace quicktrade::config {

namespace {
template <typename T>
T get_or(const YAML::Node& n, const char* key, T def) {
  if (!n || !n[key] || n[key].IsNull()) return def;
  return n[key].as<T>();
}
}  // namespace

RuntimeConfig load(const std::string& path) {
  YAML::Node root = YAML::LoadFile(path);
  RuntimeConfig cfg;

  if (auto r = root["rules"]) {
    cfg.rules.initial_balance =
        core::usdc(get_or<double>(r, "initial_balance_usdc", 5000.0));
    cfg.rules.profit_target =
        core::usdc(get_or<double>(r, "profit_target_usdc", 500.0));
    cfg.rules.max_overall_dd =
        core::usdc(get_or<double>(r, "max_overall_dd_usdc", 300.0));
    cfg.rules.max_daily_loss =
        core::usdc(get_or<double>(r, "max_daily_loss_usdc", 200.0));
  }

  if (auto lim = root["limits"]) {
    cfg.limits.normal_rate_per_min =
        get_or<int>(lim, "normal_rate_per_min", cfg.limits.normal_rate_per_min);
    cfg.limits.reserved_rate_per_min =
        get_or<int>(lim, "reserved_rate_per_min", cfg.limits.reserved_rate_per_min);
    cfg.limits.max_risk_per_trade_bps =
        get_or<int>(lim, "max_risk_per_trade_bps", cfg.limits.max_risk_per_trade_bps);
    cfg.limits.max_daily_headroom_use_bps = get_or<int>(
        lim, "max_daily_headroom_use_bps", cfg.limits.max_daily_headroom_use_bps);
    cfg.limits.max_overall_headroom_use_bps = get_or<int>(
        lim, "max_overall_headroom_use_bps", cfg.limits.max_overall_headroom_use_bps);
    cfg.limits.floating_loss_trip_bps =
        get_or<int>(lim, "floating_loss_trip_bps", cfg.limits.floating_loss_trip_bps);
    cfg.limits.daily_loss_trip_bps =
        get_or<int>(lim, "daily_loss_trip_bps", cfg.limits.daily_loss_trip_bps);
    cfg.limits.max_leverage_btc_eth =
        get_or<int>(lim, "max_leverage_btc_eth", cfg.limits.max_leverage_btc_eth);
    cfg.limits.max_leverage_other_crypto = get_or<int>(
        lim, "max_leverage_other_crypto", cfg.limits.max_leverage_other_crypto);
    cfg.limits.ws_blind_mode_after_ms =
        get_or<int>(lim, "ws_blind_mode_after_ms", cfg.limits.ws_blind_mode_after_ms);
    cfg.limits.slippage_buffer_bps =
        get_or<int>(lim, "slippage_buffer_bps", cfg.limits.slippage_buffer_bps);
    cfg.limits.round_trip_cost_bps =
        get_or<int>(lim, "round_trip_cost_bps", cfg.limits.round_trip_cost_bps);
    cfg.limits.breakeven_trigger_r_bps =
        get_or<int>(lim, "breakeven_trigger_r_bps", cfg.limits.breakeven_trigger_r_bps);
    cfg.limits.trail_distance_r_bps =
        get_or<int>(lim, "trail_distance_r_bps", cfg.limits.trail_distance_r_bps);
    cfg.limits.drawdown_throttle_start_bps = get_or<int>(
        lim, "drawdown_throttle_start_bps", cfg.limits.drawdown_throttle_start_bps);
    cfg.limits.drawdown_min_scale_bps =
        get_or<int>(lim, "drawdown_min_scale_bps", cfg.limits.drawdown_min_scale_bps);
    cfg.limits.max_open_positions =
        get_or<int>(lim, "max_open_positions", cfg.limits.max_open_positions);
    cfg.limits.max_portfolio_open_risk_bps = get_or<int>(
        lim, "max_portfolio_open_risk_bps", cfg.limits.max_portfolio_open_risk_bps);
    cfg.limits.loss_streak_trigger =
        get_or<int>(lim, "loss_streak_trigger", cfg.limits.loss_streak_trigger);
    cfg.limits.loss_streak_cooldown_s =
        get_or<int>(lim, "loss_streak_cooldown_s", cfg.limits.loss_streak_cooldown_s);
    cfg.limits.funding_interval_s =
        get_or<int>(lim, "funding_interval_s", cfg.limits.funding_interval_s);
    cfg.limits.funding_rate_ppm =
        get_or<int>(lim, "funding_rate_ppm", cfg.limits.funding_rate_ppm);
  }

  if (auto p = root["paths"]) {
    cfg.paths.log_path = get_or<std::string>(p, "log_path", cfg.paths.log_path);
    cfg.paths.journal_path = get_or<std::string>(p, "journal_path", cfg.paths.journal_path);
  }

  if (auto s = root["strategies"]; s && s.IsSequence()) {
    for (const auto& entry : s) {
      StrategyEntry e;
      e.name = get_or<std::string>(entry, "name", "");
      e.params_path = get_or<std::string>(entry, "params_path", "");
      e.risk_budget_bps = get_or<int>(entry, "risk_budget_bps", e.risk_budget_bps);
      e.enabled = get_or<bool>(entry, "enabled", true);
      if (e.name.empty()) {
        throw std::runtime_error("strategy entry missing name");
      }
      cfg.strategies.push_back(std::move(e));
    }
  }

  cfg.hmac_secret = get_or<std::string>(root, "hmac_secret", std::string{});
  if (const char* env = std::getenv("QUICKTRADE_HMAC_SECRET"); env && *env) {
    cfg.hmac_secret = env;
  }

  return cfg;
}

}  // namespace quicktrade::config
