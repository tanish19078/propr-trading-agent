// sim_harness.h - drive built-in strategies through the real RiskEngine,
// OrderManager, and unified ExchangeSimulator (longs, shorts, brackets, fees,
// slippage) across deterministic synthetic market regimes.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "fakes/fake_clock.h"
#include "quicktrade/account/account.h"
#include "quicktrade/account/challenge_rules.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/event_bus.h"
#include "quicktrade/core/types.h"
#include "quicktrade/core/ulid.h"
#include "quicktrade/exec/order_manager.h"
#include "quicktrade/persist/journal.h"
#include "quicktrade/risk/kill_switch.h"
#include "quicktrade/risk/leverage_cap.h"
#include "quicktrade/risk/rate_limiter.h"
#include "quicktrade/risk/risk_engine.h"
#include "quicktrade/risk/sizing_policy.h"
#include "quicktrade/schemas/v1.h"
#include "quicktrade/sim/exchange_simulator.h"
#include "quicktrade/strategy/market_snapshot.h"
#include "quicktrade/strategy/strategy.h"

namespace quicktrade::simharness {

enum class Regime { Uptrend, Downtrend, Range, HighVolChop };

inline const char* regime_name(Regime r) {
  switch (r) {
    case Regime::Uptrend: return "uptrend";
    case Regime::Downtrend: return "downtrend";
    case Regime::Range: return "range";
    case Regime::HighVolChop: return "highvol_chop";
  }
  return "?";
}

using TickSeries = std::vector<schemas::v1::TickV1>;

inline double splitmix64_uniform(std::uint64_t& state) noexcept {
  state += 0x9E3779B97F4A7C15ULL;
  std::uint64_t z = state;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  z ^= (z >> 31);
  return static_cast<double>(z >> 11) * (1.0 / 9007199254740992.0);
}

inline double gauss(std::uint64_t& state) noexcept {
  constexpr double kTwoPi = 6.283185307179586476925286766559;
  double u1 = splitmix64_uniform(state);
  const double u2 = splitmix64_uniform(state);
  if (u1 <= 0.0) u1 = 1e-15;
  return std::sqrt(-2.0 * std::log(u1)) * std::cos(kTwoPi * u2);
}

inline TickSeries make_regime(Regime r, std::uint64_t seed, int n = 2000,
                              double start_px = 60'000.0) {
  std::uint64_t rng_state = seed ^ 0x51ED270B46D6CA81ULL;
  TickSeries out;
  out.reserve(static_cast<std::size_t>(n));

  double px = start_px;
  const double center = start_px;
  core::Nanos t = 1'700'000'000'000'000'000LL;
  constexpr core::Nanos dt = 1'000'000'000LL;

  for (int i = 0; i < n; ++i) {
    double drift = 0.0, sd = 0.0;
    switch (r) {
      case Regime::Uptrend:     drift = +0.00025; sd = 0.0009; break;
      case Regime::Downtrend:   drift = -0.00025; sd = 0.0009; break;
      case Regime::Range:       drift = 0.0;      sd = 0.0008; break;
      case Regime::HighVolChop: drift = 0.0;      sd = 0.0032; break;
    }
    if (r == Regime::Range) {
      px += 0.02 * (center - px) + px * sd * gauss(rng_state);
    } else {
      px *= (1.0 + drift + sd * gauss(rng_state));
    }
    if (px < 1.0) px = 1.0;

    schemas::v1::TickV1 tick;
    tick.base = "BTC";
    tick.mark_micro = static_cast<core::Price>(px * core::kMicroPerUnit);
    tick.bid_micro = tick.mark_micro;
    tick.ask_micro = tick.mark_micro;
    tick.at_ns = t;
    out.push_back(std::move(tick));
    t += dt;
  }
  return out;
}

struct SimResult {
  std::string strategy;
  std::string regime;
  core::Money initial_equity{0};
  core::Money final_equity{0};
  core::Money net_pnl{0};
  core::Money max_drawdown{0};
  int trades{0};
  int wins{0};
  bool kill_switch_tripped{false};
  bool survived{true};

  double win_rate() const { return trades ? double(wins) / trades : 0.0; }
};

struct RunConfig {
  core::Money initial_balance{core::usdc(5000)};
  core::Money profit_target{core::usdc(500)};
  core::Money max_overall_dd{core::usdc(250)};
  core::Money max_daily_loss{core::usdc(150)};
  int leverage_btc_eth{3};
  int leverage_other{2};
  int taker_fee_bps{8};
  int slippage_bps{5};
  int round_trip_cost_bps{26};
  int breakeven_trigger_r_bps{0};
  int trail_distance_r_bps{0};
  std::size_t window_size{1200};
};

inline SimResult run_strategy_sim(const std::string& strategy_name,
                                  const std::string& params_path,
                                  const TickSeries& ticks,
                                  const std::string& regime,
                                  const std::string& journal_db = ":memory:",
                                  const RunConfig& rc = {}) {
  test_support::FakeClock clock{ticks.empty() ? 0 : ticks.front().at_ns};
  core::EventBus bus;
  core::Ulid ulid{0x12345678ULL};
  persist::Journal journal(journal_db);
  journal.begin_batch();

  account::Account account(/*thread_safe=*/false);
  account::ChallengeRules rules;
  rules.initial_balance = rc.initial_balance;
  rules.profit_target_abs = rc.profit_target;
  rules.max_overall_dd_abs = rc.max_overall_dd;
  rules.max_daily_loss_abs = rc.max_daily_loss;
  rules.drawdown_type = "static";

  app::StateMachine sm;
  sm.transition(app::AppState::Reconciling);

  risk::RateLimiter rate(100000, 50000, clock);
  risk::LeverageCap lev(rc.leverage_btc_eth, rc.leverage_other);
  risk::SizingPolicy sizing;
  risk::KillSwitch kill({.floating_loss_trip_bps = 7000, .daily_loss_trip_bps = 7000},
                        clock);

  sim::ExchangeSimulator simulator(
      {.taker_fee_bps = rc.taker_fee_bps,
       .slippage_bps = rc.slippage_bps,
       .starting_balance = rc.initial_balance,
       .account_id = "harness_acct",
       .honor_brackets = true,
       .publish_snapshots = false,
       .thread_safe = false,
       .breakeven_trigger_r_bps = rc.breakeven_trigger_r_bps,
       .trail_distance_r_bps = rc.trail_distance_r_bps},
      account, bus, clock);

  const std::string secret = "harness-secret";
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock,
                          secret, {.max_slippage_bps = rc.slippage_bps,
                                   .command_ttl_ms = 5000,
                                   .round_trip_cost_bps = rc.round_trip_cost_bps});
  engine.set_daily_snapshot(account.equity());
  exec::OrderManager om(simulator, journal, sm, clock, secret);

  SimResult res;
  res.strategy = "<load-failed>";
  res.regime = regime;
  res.initial_equity = rc.initial_balance;
  res.final_equity = rc.initial_balance;

  auto strat = strategy::load_strategy(strategy_name, params_path);
  if (!strat) return res;
  res.strategy = strat->name();

  sm.transition(app::AppState::Live);

  strategy::MarketSnapshot snap;
  auto& st = snap.asset("BTC");
  st.window_size = rc.window_size;

  for (const auto& t : ticks) {
    clock.set(t.at_ns);
    st.push(t.mark_micro, t.at_ns);
    simulator.tick(t);
    bus.drain([](core::Event&) {});

    const auto acct_snap = account.snapshot();
    snap.equity = acct_snap.equity;
    snap.overall_headroom =
        std::max<core::Money>(acct_snap.equity - rules.dd_floor_from(acct_snap.high_water_mark), 0);
    snap.daily_headroom =
        std::max<core::Money>(acct_snap.equity - rules.daily_floor_from(engine.daily_snapshot()), 0);
    snap.at_ns = t.at_ns;

    if (auto trip = kill.check_floating(account, rules)) {
      res.kill_switch_tripped = true;
      sm.transition(app::AppState::Flattening);
      om.flatten_all(account);
      sm.transition(app::AppState::Halted);
      break;
    }
    if (auto trip = kill.check_daily(account, rules, engine.daily_snapshot())) {
      res.kill_switch_tripped = true;
      sm.transition(app::AppState::Flattening);
      om.flatten_all(account);
      sm.transition(app::AppState::Halted);
      break;
    }

    if (acct_snap.open_positions > 0) continue;
    auto intent = strat->on_market(snap);
    if (!intent) continue;
    if (intent->intent_uuid.empty()) intent->intent_uuid = ulid.next();
    auto decision = engine.evaluate(*intent);
    if (decision.outcome == schemas::v1::RiskOutcomeV1::Reject ||
        !decision.command.has_value()) {
      continue;
    }
    om.execute(*decision.command);
    ++res.trades;
  }

  simulator.close_all_at_mark();
  journal.commit_batch();
  res.wins = simulator.wins_emitted();
  res.max_drawdown = simulator.max_drawdown();
  res.final_equity = account.equity();
  res.net_pnl = res.final_equity - res.initial_equity;
  res.survived = !res.kill_switch_tripped;
  return res;
}

}  // namespace quicktrade::simharness
