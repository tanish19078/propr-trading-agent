// test_strategy_sim - score every built-in strategy across synthetic regimes
// through the real RiskEngine, OrderManager, and unified ExchangeSimulator.

#include <gtest/gtest.h>

#include <cstdio>
#include <string>
#include <vector>

#include "integration/sim_harness.h"
#include "quicktrade/app/sim_runner.h"
#include "quicktrade/config/config.h"

using namespace quicktrade::simharness;

namespace {

struct StratSpec {
  std::string name;
  std::string params;
};

std::vector<StratSpec> all_strategies() {
  const std::string base = STRATEGIES_DIR;
  return {
      {"adaptive", base + "/adaptive.yaml"},
      {"range_mr", base + "/range_mr.yaml"},
      {"momentum", base + "/momentum.yaml"},
      {"donchian", base + "/donchian.yaml"},
      {"ma_cross", base + "/ma_cross.yaml"},
  };
}

std::vector<Regime> all_regimes() {
  return {Regime::Uptrend, Regime::Downtrend, Regime::Range, Regime::HighVolChop};
}

std::string money(quicktrade::core::Money m) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%+.2f", double(m) / 1'000'000.0);
  return buf;
}

}  // namespace

TEST(StrategySim, CompareAcrossRegimes) {
  std::vector<SimResult> results;
  for (const auto& s : all_strategies()) {
    for (Regime r : all_regimes()) {
      const std::uint64_t seed = 0xA11CE5ULL + static_cast<std::uint64_t>(r) * 1000;
      auto ticks = make_regime(r, seed);
      auto res = run_strategy_sim(s.name, s.params, ticks, regime_name(r));
      EXPECT_NE(res.strategy, "<load-failed>") << "could not load: " << s.name;
      results.push_back(std::move(res));
    }
  }

  std::printf("\n");
  std::printf("%-18s %-13s %12s %12s %8s %8s %9s\n", "strategy", "regime",
              "net_pnl", "max_dd", "trades", "win%", "survived");
  std::printf("%s\n", std::string(86, '-').c_str());
  for (const auto& r : results) {
    std::printf("%-18s %-13s %12s %12s %8d %7.0f%% %9s\n", r.strategy.c_str(),
                r.regime.c_str(), money(r.net_pnl).c_str(),
                money(r.max_drawdown).c_str(), r.trades, r.win_rate() * 100.0,
                r.survived ? "yes" : "NO");
  }
  std::printf("%s\n", std::string(86, '-').c_str());

  for (const auto& r : results) {
    EXPECT_TRUE(r.survived)
        << r.strategy << " let the kill switch flatten the account in regime "
        << r.regime << " (net_pnl=" << money(r.net_pnl) << ")";
  }
}

TEST(StrategySim, MultiAssetPortfolioSimSurvivesAndTradesAcrossCoins) {
  quicktrade::config::RuntimeConfig cfg;
  cfg.rules.initial_balance = quicktrade::core::usdc(5000);
  cfg.rules.profit_target = quicktrade::core::usdc(500);
  cfg.rules.max_overall_dd = quicktrade::core::usdc(300);
  cfg.rules.max_daily_loss = quicktrade::core::usdc(200);
  cfg.strategies = {{.name = "adaptive", .params_path = "", .enabled = true}};

  const auto coins = quicktrade::app::SimRunner::parse_asset_list("btc, ETH , sol, BTC");
  ASSERT_EQ(coins.size(), 3u);
  auto ticks = quicktrade::app::SimRunner::make_multi_asset_ticks(800, 7, coins);
  ASSERT_EQ(ticks.size(), 2400u);

  quicktrade::app::SimRunner runner(
      cfg, {.strategy_name = "adaptive", .assets = coins, .close_at_end = true});
  bool ok = false;
  const auto sum = runner.run_ticks(ticks, &ok);
  EXPECT_TRUE(ok);
  EXPECT_EQ(sum.ticks, 2400u);
  EXPECT_FALSE(sum.kill_switch_tripped);
  EXPECT_GT(sum.intents_approved, 0u);
}

TEST(StrategySim, WalkForwardSplitsChronologicallyAndTracksFoldSurvival) {
  quicktrade::config::RuntimeConfig cfg;
  cfg.rules.initial_balance = quicktrade::core::usdc(5000);
  cfg.rules.profit_target = quicktrade::core::usdc(500);
  cfg.rules.max_overall_dd = quicktrade::core::usdc(300);
  cfg.rules.max_daily_loss = quicktrade::core::usdc(200);
  cfg.limits.drawdown_throttle_start_bps = 3000;
  cfg.limits.drawdown_min_scale_bps = 2500;
  cfg.limits.max_open_positions = 3;
  cfg.strategies = {{.name = "adaptive", .params_path = "", .enabled = true}};

  const auto coins = quicktrade::app::SimRunner::parse_asset_list("BTC,ETH,SOL");
  auto ticks = quicktrade::app::SimRunner::make_multi_asset_ticks(1200, 11, coins);

  quicktrade::app::SimRunner runner(
      cfg, {.strategy_name = "adaptive",
            .assets = coins,
            .funding_interval_s = 3600,
            .funding_rate_ppm = 13,
            .close_at_end = true});
  bool ok = false;
  const auto wf = runner.run_walk_forward(ticks, 3, &ok);
  ASSERT_TRUE(ok);
  EXPECT_EQ(wf.folds.size(), 3u);
  EXPECT_EQ(wf.folds_survived, 3);
  EXPECT_DOUBLE_EQ(wf.survival_rate(), 1.0);
  std::size_t total_ticks = 0;
  for (const auto& f : wf.folds) total_ticks += f.ticks;
  EXPECT_EQ(total_ticks, ticks.size());
}
