// Seeded-random invariants. These are not exhaustive proofs, but they exercise
// thousands of input combinations against the contracts that must always hold.

#include <gtest/gtest.h>

#include <random>

#include "fakes/fake_clock.h"
#include "quicktrade/account/account.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/ulid.h"
#include "quicktrade/risk/sizing_policy.h"
#include "quicktrade/risk/trailing_stop.h"
#include "quicktrade/sim/exchange_simulator.h"
#include "quicktrade/strategy/market_snapshot.h"

using quicktrade::account::Account;
using quicktrade::core::Money;
using quicktrade::core::Ulid;
using quicktrade::core::usdc;
using quicktrade::risk::SizingPolicy;

TEST(Invariants, MaxRiskNeverExceedsAnyCap) {
  std::mt19937_64 rng(0xC0FFEE);
  SizingPolicy::Caps c{.max_risk_per_trade_bps = 200,
                       .max_daily_headroom_use_bps = 2500,
                       .max_overall_headroom_use_bps = 1000};
  SizingPolicy p(c);
  for (int i = 0; i < 5000; ++i) {
    const Money eq = static_cast<Money>(rng() % usdc(100000) + 1);
    const Money daily = static_cast<Money>(rng() % eq + 1);
    const Money overall = static_cast<Money>(rng() % eq + 1);
    const Money r = p.max_risk(eq, daily, overall);
    ASSERT_LE(r, (eq * c.max_risk_per_trade_bps) / 10000) << "eq cap";
    ASSERT_LE(r, (daily * c.max_daily_headroom_use_bps) / 10000) << "daily cap";
    ASSERT_LE(r, (overall * c.max_overall_headroom_use_bps) / 10000) << "overall cap";
    ASSERT_GE(r, 0);
  }
}

TEST(Invariants, AnyZeroInputClampsToZero) {
  std::mt19937_64 rng(7);
  SizingPolicy p;
  for (int i = 0; i < 1000; ++i) {
    const Money eq = static_cast<Money>(rng() % usdc(10000) + 1);
    const Money daily = static_cast<Money>(rng() % usdc(10000) + 1);
    const Money overall = static_cast<Money>(rng() % usdc(10000) + 1);
    ASSERT_EQ(p.max_risk(0, daily, overall), 0);
    ASSERT_EQ(p.max_risk(eq, 0, overall), 0);
    ASSERT_EQ(p.max_risk(eq, daily, 0), 0);
    ASSERT_EQ(p.max_risk(-eq, daily, overall), 0);
    ASSERT_EQ(p.max_risk(eq, -daily, overall), 0);
    ASSERT_EQ(p.max_risk(eq, daily, -overall), 0);
  }
}

TEST(Invariants, TrailingStopTrackerAndCanonicalEvaluatorMatchBitExact) {
  using quicktrade::core::PositionSide;
  using quicktrade::core::Price;
  using quicktrade::risk::StopTightenParams;
  using quicktrade::risk::TrailingStopTracker;

  const StopTightenParams params{
      .breakeven_trigger_r_bps = 12000,
      .trail_distance_r_bps = 12000,
      .round_trip_cost_bps = 26,
      .min_amend_bps = 0,
  };

  for (const PositionSide side : {PositionSide::Long, PositionSide::Short}) {
    const bool is_long = (side == PositionSide::Long);
    const Price entry = 60'000LL * quicktrade::core::kMicroPerUnit;
    const Price init_stop = (is_long ? 59'000LL : 61'000LL) * quicktrade::core::kMicroPerUnit;
    const Price init_risk = 1'000LL * quicktrade::core::kMicroPerUnit;

    TrailingStopTracker tracker({
        .breakeven_trigger_r_bps = params.breakeven_trigger_r_bps,
        .trail_distance_r_bps = params.trail_distance_r_bps,
        .round_trip_cost_bps = params.round_trip_cost_bps,
        .min_amend_bps = 0,
    });
    tracker.register_position("BTC", side, 10'000'000LL, entry, init_stop);

    Price cur_stop = init_stop;
    Price best_mark = entry;
    bool be_armed = false;

    const std::vector<double> offsets = {
        200.0, 1199.0, 1200.0, 1500.0, 2600.0, 2100.0, 3200.0, 2900.0};
    for (double off : offsets) {
      const Price mark = entry + static_cast<Price>((is_long ? off : -off) *
                                                    quicktrade::core::kMicroPerUnit);
      const auto sim_res = quicktrade::risk::evaluate_stop_tightening(
          side, entry, init_risk, cur_stop, best_mark, be_armed, mark, params);
      best_mark = sim_res.best_mark_micro;
      be_armed = sim_res.breakeven_armed;
      if (sim_res.changed) cur_stop = sim_res.stop_micro;

      const auto live_prop = tracker.evaluate_mark("BTC", mark);
      ASSERT_EQ(live_prop.has_value(), sim_res.changed) << "off=" << off;
      if (live_prop.has_value()) {
        ASSERT_EQ(*live_prop, sim_res.stop_micro) << "off=" << off;
        tracker.confirm_stop_amended("BTC", *live_prop);
      }
      const auto st = tracker.get("BTC");
      ASSERT_TRUE(st.has_value());
      ASSERT_EQ(st->current_stop_micro, cur_stop);
      ASSERT_EQ(st->best_mark_micro, best_mark);
      // Protective-side invariant: stop never crosses mark.
      if (is_long) {
        ASSERT_LT(st->current_stop_micro, mark);
      } else {
        ASSERT_GT(st->current_stop_micro, mark);
      }
    }
  }
}

TEST(Invariants, EquityFormulaIsExactly_Balance_plus_Upnl_plus_IsolatedMargin) {
  std::mt19937_64 rng(0xBEEF);
  Account a;
  for (int i = 0; i < 1000; ++i) {
    const Money balance = static_cast<Money>(rng() % usdc(50000));
    const Money upnl =
        static_cast<Money>(static_cast<int64_t>(rng() % usdc(2000)) - usdc(1000));
    const Money iso = static_cast<Money>(rng() % usdc(5000));
    const Money xpm = static_cast<Money>(rng() % usdc(5000));
    const Money hwm = balance + upnl + iso + usdc(100);
    a.apply_account_update(balance, upnl, iso, xpm, hwm);
    ASSERT_EQ(a.equity(), balance + upnl + iso);
  }
}

TEST(Invariants, UlidIsAlwaysLexSorted_UnderThreadContention) {
  // 8 threads, 1000 ulids each. Every produced ULID must be greater than any ULID
  // generated previously in the same thread (single-thread monotonicity) AND any
  // pair of ULIDs produced in distinct threads in the same millisecond must compare
  // lexicographically without ties.
  Ulid u;
  constexpr int kPerThread = 1000;
  constexpr int kThreads = 8;
  std::vector<std::vector<std::string>> per_thread(kThreads);
  std::vector<std::thread> ts;
  for (int t = 0; t < kThreads; ++t) {
    ts.emplace_back([&, t]() {
      auto& v = per_thread[t];
      v.reserve(kPerThread);
      for (int i = 0; i < kPerThread; ++i) v.push_back(u.next());
      for (int i = 1; i < kPerThread; ++i) {
        ASSERT_LT(v[i - 1], v[i]);
      }
    });
  }
  for (auto& th : ts) th.join();
  // Cross-thread uniqueness.
  std::set<std::string> all;
  for (const auto& v : per_thread)
    for (const auto& s : v) ASSERT_TRUE(all.insert(s).second);
}

TEST(Invariants, BlindAndHaltedNeverAllowNewEntries) {
  for (auto path : std::vector<std::vector<quicktrade::app::AppState>>{
           {quicktrade::app::AppState::Reconciling, quicktrade::app::AppState::Live,
            quicktrade::app::AppState::Blind},
           {quicktrade::app::AppState::Reconciling, quicktrade::app::AppState::Halted},
           {quicktrade::app::AppState::Reconciling, quicktrade::app::AppState::Live,
            quicktrade::app::AppState::Flattening},
       }) {
    quicktrade::app::StateMachine sm;
    for (auto s : path) ASSERT_TRUE(sm.transition(s));
    EXPECT_FALSE(sm.allows_new_entries())
        << "state=" << quicktrade::app::to_string(sm.state());
  }
}

TEST(Invariants, PriceRingO1VarianceMatchesTwoPass) {
  std::mt19937_64 rng(0x51A75ULL);
  quicktrade::strategy::PriceRing ring(300);
  double px = 60'000.0;
  for (int i = 0; i < 1200; ++i) {
    // Include regime drift so prices move far from origin (tests no cancellation).
    const double step = ((i / 300) % 2 == 0) ? 1.0005 : 0.9994;
    px *= step * (1.0 + (static_cast<double>(rng() % 201) - 100.0) * 1e-5);
    ring.push(static_cast<quicktrade::core::Price>(px * quicktrade::core::kMicroPerUnit));
    if (ring.size() >= 100 && (i % 17 == 0)) {
      const std::size_t w = 100;
      const auto sl = ring.span_last(w);
      double mean = 0.0;
      for (auto v : sl) mean += static_cast<double>(v);
      mean /= static_cast<double>(w);
      double ref_var = 0.0;
      for (auto v : sl) {
        const double d = static_cast<double>(v) - mean;
        ref_var += d * d;
      }
      ref_var /= static_cast<double>(w);
      const double fast_var = ring.variance_last(w);
      ASSERT_NEAR(fast_var, ref_var, std::max(1.0, ref_var * 1e-9)) << "i=" << i;
    }
  }
  // Constant series must produce exactly 0 variance.
  quicktrade::strategy::PriceRing flat(64);
  for (int i = 0; i < 100; ++i) flat.push(95'000'000'000LL);
  EXPECT_EQ(flat.variance_last(50), 0.0);
  EXPECT_EQ(flat.stdev_last(50), 0.0);

  // Boundary wrap-around checks for unmirrored prefix arrays (n == cap - 1 and n == cap).
  quicktrade::strategy::PriceRing small(32);
  for (int i = 0; i < 100; ++i) {
    small.push(10'000'000'000LL + static_cast<quicktrade::core::Price>((i * 137) % 1000) * 1'000'000LL);
    if (small.size() == 32) {
      for (std::size_t w : {std::size_t{1}, std::size_t{15}, std::size_t{31}, std::size_t{32}}) {
        std::int64_t ref_sum = 0;
        const auto sl = small.span_last(w);
        for (auto v : sl) ref_sum += v;
        ASSERT_EQ(small.sum_last(w), ref_sum) << "i=" << i << " w=" << w;
        if (w < small.size()) {
          std::int64_t ref_abs = 0;
          const auto sl2 = small.span_last(w + 1);
          for (std::size_t k = 1; k < sl2.size(); ++k) {
            const auto d = sl2[k] - sl2[k - 1];
            ref_abs += d >= 0 ? d : -d;
          }
          ASSERT_EQ(small.abs_diff_sum_last(w), ref_abs) << "i=" << i << " w=" << w;
        }
      }
    }
  }
}
