// test_strategy_sim - score every built-in strategy across synthetic regimes
// through the real RiskEngine, OrderManager, and unified ExchangeSimulator.

#include <gtest/gtest.h>

#include <cstdio>
#include <string>
#include <vector>

#include "integration/sim_harness.h"

using namespace quicktrade::simharness;

namespace {

struct StratSpec {
  std::string name;
  std::string params;
};

std::vector<StratSpec> all_strategies() {
  const std::string base = STRATEGIES_DIR;
  return {
      {"adaptive", base + "/adaptive/params.yaml"},
      {"range_mr", base + "/range_mr/params.yaml"},
      {"momentum", base + "/momentum/params.yaml"},
      {"donchian", base + "/donchian/params.yaml"},
      {"ma_cross", base + "/ma_cross/params.yaml"},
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
