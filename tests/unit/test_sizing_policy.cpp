#include <gtest/gtest.h>

#include "quicktrade/risk/sizing_policy.h"

using quicktrade::core::usdc;
using quicktrade::risk::SizingPolicy;

TEST(SizingPolicyTest, ZeroEquityZeroRisk) {
  SizingPolicy p;
  EXPECT_EQ(p.max_risk(0, usdc(100), usdc(100)), 0);
}

TEST(SizingPolicyTest, RiskClampedByEquityCap) {
  SizingPolicy p({
      .max_risk_per_trade_bps = 200,        // 2%
      .max_daily_headroom_use_bps = 9999,
      .max_overall_headroom_use_bps = 9999,
  });
  // 2% of 1000 USDC = 20 USDC.
  EXPECT_EQ(p.max_risk(usdc(1000), usdc(1000), usdc(1000)), usdc(20));
}

TEST(SizingPolicyTest, RiskClampedByDailyHeadroom) {
  SizingPolicy p({
      .max_risk_per_trade_bps = 9999,
      .max_daily_headroom_use_bps = 2500,   // 25%
      .max_overall_headroom_use_bps = 9999,
  });
  // 25% of 40 USDC daily = 10 USDC.
  EXPECT_EQ(p.max_risk(usdc(10000), usdc(40), usdc(10000)), usdc(10));
}

TEST(SizingPolicyTest, QtyDerivedFromRiskAndStopGap) {
  SizingPolicy p;
  // risk budget 10 USDC, entry 10000 USDC/BTC, stop 9000 USDC/BTC.
  // gap = 1000 micro-USDC per nano-BTC scaled... use real micro:
  // entry  = 10000 * kMicroPerUnit
  // stop   =  9000 * kMicroPerUnit
  // gap    =  1000 * kMicroPerUnit
  // qty    = (10 USDC * kNanoPerUnit) / 1000 USDC = 0.01 BTC = 10_000_000 nano
  const auto entry = static_cast<quicktrade::core::Price>(10000) * quicktrade::core::kMicroPerUnit;
  const auto stop = static_cast<quicktrade::core::Price>(9000) * quicktrade::core::kMicroPerUnit;
  const auto q = p.max_qty(usdc(10), entry, stop);
  EXPECT_NEAR(static_cast<double>(q), 10'000'000.0, 1000.0);
}

TEST(SizingPolicyTest, FeeAndSlippageCostTightensQty) {
  SizingPolicy p;
  const auto entry = static_cast<quicktrade::core::Price>(60'000) * quicktrade::core::kMicroPerUnit;
  const auto stop = static_cast<quicktrade::core::Price>(59'700) * quicktrade::core::kMicroPerUnit;  // 50 bps
  const auto budget = usdc(25);

  const auto q0 = p.max_qty(budget, entry, stop, 0);
  const auto q26 = p.max_qty(budget, entry, stop, 26);
  EXPECT_GT(q26, 0);
  EXPECT_LT(q26, q0);

  // Exact fixed-point invariant: notional(stop_gap + cost_px, q26) <= budget.
  const auto gap = entry - stop;
  const auto cost_px = static_cast<quicktrade::core::Price>(
      (static_cast<__int128>(entry) * 26 + 9999) / 10000);
  EXPECT_LE(quicktrade::core::notional(gap + cost_px, q26), budget);

  // Very tight stop (10 bps) with 26 bps round-trip cost must scale down sharply (>70%).
  const auto tight_stop = static_cast<quicktrade::core::Price>(59'940) * quicktrade::core::kMicroPerUnit;
  const auto q_tight_0 = p.max_qty(budget, entry, tight_stop, 0);
  const auto q_tight_26 = p.max_qty(budget, entry, tight_stop, 26);
  EXPECT_LT(q_tight_26 * 3, q_tight_0);
}

TEST(SizingPolicyTest, DrawdownThrottleScalesLinearlyBetweenStartAndFloor) {
  SizingPolicy p({
      .max_risk_per_trade_bps = 200,
      .max_daily_headroom_use_bps = 2500,
      .max_overall_headroom_use_bps = 1000,
      .drawdown_throttle_start_bps = 3000,  // 30% DD used
      .drawdown_min_scale_bps = 2500,       // floor at 25% of base risk
  });
  const auto max_dd = usdc(1000);
  const auto base = usdc(100);

  // Below 30% DD used (headroom 800 -> 20% used): full 100% base risk.
  EXPECT_EQ(p.apply_drawdown_throttle(base, max_dd, usdc(800)), usdc(100));
  // Exactly at 30% DD used (headroom 700): still 100%.
  EXPECT_EQ(p.apply_drawdown_throttle(base, max_dd, usdc(700)), usdc(100));
  // Midpoint: 65% DD used (headroom 350 -> halfway between 30% and 100%) -> 62.5% of base.
  EXPECT_EQ(p.apply_drawdown_throttle(base, max_dd, usdc(350)), usdc(62.5));
  // At 100% DD used (headroom 0): floor 25% of base risk.
  EXPECT_EQ(p.apply_drawdown_throttle(base, max_dd, 0), usdc(25));
}
