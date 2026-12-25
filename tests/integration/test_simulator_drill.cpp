// Full risk-core drill, simulator-only. Proves Strategy intent -> RiskEngine
// signed command -> OrderManager verify+journal -> ExchangeSimulator fills ->
// Account mirror updates -> kill switch trips -> flatten actually closes open
// positions without balance corruption, for both longs and shorts.

#include <gtest/gtest.h>

#include <filesystem>

#include "fakes/fake_clock.h"
#include "quicktrade/account/account.h"
#include "quicktrade/account/challenge_rules.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/event_bus.h"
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

namespace fs = std::filesystem;
using namespace quicktrade;
using quicktrade::core::usdc;

namespace {
schemas::v1::IntentV1 mk_long_intent(double mark, double stop,
                                     core::Qty qty_nano = 100'000) {
  schemas::v1::IntentV1 i;
  i.intent_uuid = "test_intent";
  i.strategy_name = "drill";
  i.kind = schemas::v1::IntentKindV1::OpenLong;
  i.asset_base = "BTC";
  i.quantity_nano = qty_nano;
  i.suggested_entry_price_micro =
      static_cast<core::Price>(mark * core::kMicroPerUnit);
  i.stop_loss_price_micro =
      static_cast<core::Price>(stop * core::kMicroPerUnit);
  return i;
}

schemas::v1::IntentV1 mk_short_intent(double mark, double stop, double tp,
                                      core::Qty qty_nano = 10'000'000) {
  schemas::v1::IntentV1 i;
  i.intent_uuid = "short_intent";
  i.strategy_name = "drill";
  i.kind = schemas::v1::IntentKindV1::OpenShort;
  i.asset_base = "BTC";
  i.quantity_nano = qty_nano;
  i.suggested_entry_price_micro =
      static_cast<core::Price>(mark * core::kMicroPerUnit);
  i.stop_loss_price_micro =
      static_cast<core::Price>(stop * core::kMicroPerUnit);
  i.take_profit_price_micro =
      static_cast<core::Price>(tp * core::kMicroPerUnit);
  return i;
}
}  // namespace

TEST(SimulatorDrill, RiskCoreFlattensOnFloatingLossUnderHostileSim) {
  quicktrade::test_support::FakeClock clock{1'700'000'000'000'000'000LL};
  core::EventBus bus;
  core::Ulid ulid;

  const std::string db = (fs::temp_directory_path() / "drill.db").string();
  { std::error_code _e; fs::remove(db, _e); }
  persist::Journal journal(db);

  account::Account account;
  account::ChallengeRules rules;
  rules.initial_balance = usdc(10000);
  rules.profit_target_abs = usdc(1000);
  rules.max_overall_dd_abs = usdc(500);
  rules.max_daily_loss_abs = usdc(200);

  app::StateMachine sm;
  ASSERT_TRUE(sm.transition(app::AppState::Reconciling));

  risk::RateLimiter rate(10000, 5000, clock);
  risk::LeverageCap lev(3, 2);
  risk::SizingPolicy sizing;
  risk::KillSwitch kill({.floating_loss_trip_bps = 7000}, clock);

  sim::SimConfig sim_cfg{
      .seed = 0xCAFEBABE,
      .rejection_probability = 0.0,
      .rate_limit_probability = 0.10,
      .partial_fill_probability = 0.05,
      .fill_skip_probability = 0.0,
      .drop_snapshot_probability = 0.10,
      .duplicate_snapshot_probability = 0.05,
      .stale_snapshot_ticks = 0,
      .fill_latency_ticks = 2,
      .starting_balance = usdc(10000),
  };
  sim::ExchangeSimulator simulator(sim_cfg, account, bus, clock);

  const std::string secret = "drill-secret";
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock,
                          secret, {.max_slippage_bps = 20, .command_ttl_ms = 5000});
  engine.set_daily_snapshot(account.equity());
  exec::OrderManager om(simulator, journal, sm, clock, secret);

  ASSERT_TRUE(sm.transition(app::AppState::Live));

  auto send_tick = [&](double price) {
    schemas::v1::TickV1 t;
    t.base = "BTC";
    t.mark_micro = static_cast<core::Price>(price * core::kMicroPerUnit);
    t.at_ns = clock.now_ns();
    simulator.tick(t);
    clock.advance(1'000'000'000LL);
  };

  for (int i = 0; i < 50; ++i) send_tick(60'000.0 + (i % 5) * 10.0);

  for (int attempt = 0; attempt < 10; ++attempt) {
    auto intent = mk_long_intent(60'000.0, 59'700.0, core::kNanoPerUnit);
    auto decision = engine.evaluate(intent);
    ASSERT_NE(decision.outcome, schemas::v1::RiskOutcomeV1::Reject)
        << "reason=" << static_cast<int>(decision.reason);
    EXPECT_EQ(decision.outcome, schemas::v1::RiskOutcomeV1::Resize);
    ASSERT_TRUE(decision.command.has_value());
    auto report = om.execute(*decision.command);
    if (report.status != schemas::v1::ExecutionStatusV1::NetworkError) {
      ASSERT_EQ(report.status, schemas::v1::ExecutionStatusV1::Accepted);
      break;
    }
  }

  for (int i = 0; i < 120; ++i) {
    const double price = 60'000.0 - i * 45.0;
    send_tick(price);
    bus.drain([&](core::Event& ev) {
      std::visit(
          [&](auto&& e) {
            using T = std::decay_t<decltype(e)>;
            if constexpr (std::is_same_v<T, schemas::v1::AccountSnapshotV1>) {
              account.apply_account_update(
                  e.balance_micro, e.total_unrealized_pnl_micro,
                  e.isolated_position_margin_micro, e.cross_position_margin_micro,
                  e.high_water_mark_micro);
            }
          },
          ev);
    });
    if (auto trip = kill.check_floating(account, rules)) {
      EXPECT_FALSE(account.open_positions().empty())
          << "simulator must populate open positions on Account mirror";
      ASSERT_TRUE(sm.transition(app::AppState::Flattening));
      om.flatten_all(account);
      ASSERT_TRUE(sm.transition(app::AppState::Halted));
      break;
    }
  }

  EXPECT_TRUE(kill.armed()) << "equity=" << account.equity();
  EXPECT_EQ(sm.state(), app::AppState::Halted);
  EXPECT_TRUE(account.open_positions().empty())
      << "flatten_all must actually close open positions";
  EXPECT_LT(account.balance(), usdc(10000))
      << "closing an adverse position must realize loss, not add notional to balance";

  { std::error_code _e; fs::remove(db, _e); }
}

TEST(SimulatorDrill, ShortPositionProfitsOnDropAndTriggersTakeProfit) {
  quicktrade::test_support::FakeClock clock{1'700'000'000'000'000'000LL};
  core::EventBus bus;
  core::Ulid ulid;
  persist::Journal journal(":memory:");

  account::Account account;
  account::ChallengeRules rules;
  rules.initial_balance = usdc(10000);
  rules.max_overall_dd_abs = usdc(500);
  rules.max_daily_loss_abs = usdc(200);

  app::StateMachine sm;
  sm.transition(app::AppState::Reconciling);
  sm.transition(app::AppState::Live);

  risk::RateLimiter rate(10000, 5000, clock);
  risk::LeverageCap lev(3, 2);
  risk::SizingPolicy sizing;
  risk::KillSwitch kill({}, clock);

  sim::ExchangeSimulator simulator(
      {.taker_fee_bps = 0,
       .slippage_bps = 0,
       .starting_balance = usdc(10000),
       .honor_brackets = true},
      account, bus, clock);

  const std::string secret = "s";
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock,
                          secret);
  engine.set_daily_snapshot(account.equity());
  exec::OrderManager om(simulator, journal, sm, clock, secret);

  schemas::v1::TickV1 t{.v = 1, .base = "BTC", .mark_micro = 60'000LL * core::kMicroPerUnit, .at_ns = clock.now_ns()};
  simulator.tick(t);

  // Short 0.01 BTC at 60,000, stop 61,000, TP 58,000.
  auto d = engine.evaluate(mk_short_intent(60'000.0, 61'000.0, 58'000.0, 10'000'000));
  ASSERT_NE(d.outcome, schemas::v1::RiskOutcomeV1::Reject);
  ASSERT_TRUE(d.command.has_value());
  auto rep = om.execute(*d.command);
  EXPECT_EQ(rep.status, schemas::v1::ExecutionStatusV1::Filled);
  EXPECT_EQ(account.open_positions().size(), 1u);

  // Drop to 58,000 -> TP hits -> +20 USDC profit (0.01 * 2000).
  t.mark_micro = 58'000LL * core::kMicroPerUnit;
  t.at_ns += 1'000'000'000LL;
  simulator.tick(t);

  EXPECT_TRUE(account.open_positions().empty());
  EXPECT_EQ(simulator.tps_hit(), 1);
  EXPECT_EQ(account.equity(), usdc(10020));
}

TEST(SimulatorDrill, NoEntriesInBlindState) {
  quicktrade::test_support::FakeClock clock{0};
  core::EventBus bus;
  core::Ulid ulid;
  persist::Journal journal(":memory:");

  account::Account account;
  account::ChallengeRules rules;
  rules.max_overall_dd_abs = usdc(500);
  rules.max_daily_loss_abs = usdc(200);

  app::StateMachine sm;
  sm.transition(app::AppState::Reconciling);
  sm.transition(app::AppState::Live);
  sm.transition(app::AppState::Blind);

  risk::RateLimiter rate(10000, 5000, clock);
  risk::LeverageCap lev(3, 2);
  risk::SizingPolicy sizing;
  risk::KillSwitch kill({}, clock);

  sim::ExchangeSimulator simulator({.starting_balance = usdc(10000)}, account, bus, clock);

  const std::string secret = "k";
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock,
                          secret);
  engine.set_daily_snapshot(account.equity());

  auto i = mk_long_intent(60'000.0, 59'700.0);
  auto d = engine.evaluate(i);
  EXPECT_EQ(d.outcome, schemas::v1::RiskOutcomeV1::Reject);
  EXPECT_EQ(d.reason, schemas::v1::RiskReasonV1::StateNotLive);
  EXPECT_FALSE(d.command.has_value());
}

TEST(SimulatorDrill, BreakevenPromotionLocksNetGainOnReversal) {
  auto run_side = [](bool is_long) {
    quicktrade::test_support::FakeClock clock{1'700'000'000'000'000'000LL};
    core::EventBus bus;
    core::Ulid ulid;
    persist::Journal journal(":memory:");

    account::Account account;
    account::ChallengeRules rules;
    rules.initial_balance = usdc(10000);
    rules.max_overall_dd_abs = usdc(500);
    rules.max_daily_loss_abs = usdc(200);

    app::StateMachine sm;
    sm.transition(app::AppState::Reconciling);
    sm.transition(app::AppState::Live);

    risk::RateLimiter rate(10000, 5000, clock);
    risk::LeverageCap lev(3, 2);
    risk::SizingPolicy sizing;
    risk::KillSwitch kill({}, clock);

    sim::ExchangeSimulator simulator(
        {.taker_fee_bps = 8,
         .slippage_bps = 5,
         .starting_balance = usdc(10000),
         .honor_brackets = true,
         .publish_snapshots = false,
         .breakeven_trigger_r_bps = 10000,
         .trail_distance_r_bps = 0},
        account, bus, clock);

    const std::string secret = "be-secret";
    risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock,
                            secret);
    engine.set_daily_snapshot(account.equity());
    exec::OrderManager om(simulator, journal, sm, clock, secret);

    auto tick_at = [&](double px) {
      schemas::v1::TickV1 t;
      t.base = "BTC";
      t.mark_micro = static_cast<core::Price>(px * core::kMicroPerUnit);
      t.at_ns = clock.now_ns();
      simulator.tick(t);
      clock.advance(1'000'000'000LL);
    };

    tick_at(60'000.0);
    auto intent = is_long ? mk_long_intent(60'000.0, 59'000.0, 10'000'000)
                          : mk_short_intent(60'000.0, 61'000.0, 55'000.0, 10'000'000);
    if (is_long) {
      intent.take_profit_price_micro =
          static_cast<core::Price>(65'000.0 * core::kMicroPerUnit);
    }
    auto d = engine.evaluate(intent);
    ASSERT_NE(d.outcome, schemas::v1::RiskOutcomeV1::Reject);
    ASSERT_TRUE(d.command.has_value());
    ASSERT_EQ(om.execute(*d.command).status, schemas::v1::ExecutionStatusV1::Filled);

    // Move > +1.0R favorably to arm fee-covered breakeven.
    tick_at(is_long ? 61'100.0 : 58'900.0);
    EXPECT_EQ(simulator.breakeven_moves(), 1);
    EXPECT_EQ(account.open_positions().size(), 1u);

    // Reverse cleanly across the fee-buffered breakeven stop (~60,186 long / ~59,814 short).
    tick_at(is_long ? 60'185.0 : 59'815.0);
    EXPECT_TRUE(account.open_positions().empty());
    EXPECT_EQ(simulator.stops_hit(), 1);
    EXPECT_GT(account.equity(), usdc(10000))
        << (is_long ? "long" : "short") << " breakeven stop must cover round-trip fees";
  };

  run_side(true);
  run_side(false);
}

TEST(SimulatorDrill, TrailingStopRatchetsMonotonicallyAndLocksGains) {
  auto run_side = [](bool is_long) {
    quicktrade::test_support::FakeClock clock{1'700'000'000'000'000'000LL};
    core::EventBus bus;
    core::Ulid ulid;
    persist::Journal journal(":memory:");

    account::Account account;
    account::ChallengeRules rules;
    rules.initial_balance = usdc(10000);
    rules.max_overall_dd_abs = usdc(500);
    rules.max_daily_loss_abs = usdc(200);

    app::StateMachine sm;
    sm.transition(app::AppState::Reconciling);
    sm.transition(app::AppState::Live);

    risk::RateLimiter rate(10000, 5000, clock);
    risk::LeverageCap lev(3, 2);
    risk::SizingPolicy sizing;
    risk::KillSwitch kill({}, clock);

    sim::ExchangeSimulator simulator(
        {.taker_fee_bps = 0,
         .slippage_bps = 0,
         .starting_balance = usdc(10000),
         .honor_brackets = true,
         .publish_snapshots = false,
         .breakeven_trigger_r_bps = 10000,
         .trail_distance_r_bps = 10000},
        account, bus, clock);

    const std::string secret = "trail-secret";
    risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock,
                            secret);
    engine.set_daily_snapshot(account.equity());
    exec::OrderManager om(simulator, journal, sm, clock, secret);

    auto tick_at = [&](double px) {
      schemas::v1::TickV1 t;
      t.base = "BTC";
      t.mark_micro = static_cast<core::Price>(px * core::kMicroPerUnit);
      t.at_ns = clock.now_ns();
      simulator.tick(t);
      clock.advance(1'000'000'000LL);
    };

    tick_at(60'000.0);
    auto intent = is_long ? mk_long_intent(60'000.0, 59'000.0, 10'000'000)
                          : mk_short_intent(60'000.0, 61'000.0, 54'000.0, 10'000'000);
    if (is_long) {
      intent.take_profit_price_micro =
          static_cast<core::Price>(66'000.0 * core::kMicroPerUnit);
    }
    auto d = engine.evaluate(intent);
    ASSERT_NE(d.outcome, schemas::v1::RiskOutcomeV1::Reject);
    ASSERT_TRUE(d.command.has_value());
    ASSERT_EQ(om.execute(*d.command).status, schemas::v1::ExecutionStatusV1::Filled);

    // Move +1R (arms BE at 60k), +2R (trail -> 61k/59k), +3R (trail -> 62k/58k).
    tick_at(is_long ? 61'000.0 : 59'000.0);
    tick_at(is_long ? 62'000.0 : 58'000.0);
    tick_at(is_long ? 63'000.0 : 57'000.0);
    // Partial pullback (0.5R) must keep position open and never widen stop.
    tick_at(is_long ? 62'500.0 : 57'500.0);
    EXPECT_EQ(account.open_positions().size(), 1u);

    // Pullback 1.0R from peak hits trailed stop at 62,000 / 58,000 -> +20 USDC (+2.0R).
    tick_at(is_long ? 62'000.0 : 58'000.0);
    EXPECT_TRUE(account.open_positions().empty());
    EXPECT_EQ(simulator.breakeven_moves(), 1);
    EXPECT_GE(simulator.trail_updates(), 2);
    EXPECT_EQ(simulator.stops_hit(), 1);
    EXPECT_EQ(account.equity(), usdc(10020));
  };

  run_side(true);
  run_side(false);
}

TEST(SimulatorDrill, TracksLossesAndMaxConsecutiveLossStreak) {
  quicktrade::test_support::FakeClock clock{1'700'000'000'000'000'000LL};
  core::EventBus bus;
  core::Ulid ulid;
  persist::Journal journal(":memory:");

  account::Account account;
  account::ChallengeRules rules;
  rules.initial_balance = usdc(10000);
  rules.max_overall_dd_abs = usdc(500);
  rules.max_daily_loss_abs = usdc(200);

  app::StateMachine sm;
  sm.transition(app::AppState::Reconciling);
  sm.transition(app::AppState::Live);

  risk::RateLimiter rate(10000, 5000, clock);
  risk::LeverageCap lev(3, 2);
  risk::SizingPolicy sizing;
  risk::KillSwitch kill({}, clock);

  sim::ExchangeSimulator simulator(
      {.taker_fee_bps = 0,
       .slippage_bps = 0,
       .starting_balance = usdc(10000),
       .honor_brackets = true,
       .publish_snapshots = false},
      account, bus, clock);

  const std::string secret = "streak-secret";
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock,
                          secret);
  engine.set_daily_snapshot(account.equity());
  exec::OrderManager om(simulator, journal, sm, clock, secret);

  auto tick_at = [&](double px) {
    schemas::v1::TickV1 t;
    t.base = "BTC";
    t.mark_micro = static_cast<core::Price>(px * core::kMicroPerUnit);
    t.at_ns = clock.now_ns();
    simulator.tick(t);
    clock.advance(1'000'000'000LL);
  };

  auto open_and_resolve = [&](double entry, double stop, double tp, double exit_px) {
    tick_at(entry);
    auto intent = mk_long_intent(entry, stop, 1'000'000);
    intent.take_profit_price_micro = static_cast<core::Price>(tp * core::kMicroPerUnit);
    auto d = engine.evaluate(intent);
    ASSERT_NE(d.outcome, schemas::v1::RiskOutcomeV1::Reject);
    ASSERT_TRUE(d.command.has_value());
    ASSERT_EQ(om.execute(*d.command).status, schemas::v1::ExecutionStatusV1::Filled);
    tick_at(exit_px);
    ASSERT_TRUE(account.open_positions().empty());
  };

  // 2 losses -> 1 win -> 1 loss => losses=3, wins=1, max_consecutive_losses=2.
  open_and_resolve(60'000.0, 59'000.0, 62'000.0, 59'000.0);
  open_and_resolve(60'000.0, 59'000.0, 62'000.0, 59'000.0);
  open_and_resolve(60'000.0, 59'000.0, 62'000.0, 62'000.0);
  open_and_resolve(60'000.0, 59'000.0, 62'000.0, 59'000.0);

  EXPECT_EQ(simulator.closes_emitted(), 4);
  EXPECT_EQ(simulator.wins_emitted(), 1);
  EXPECT_EQ(simulator.losses_emitted(), 3);
  EXPECT_EQ(simulator.max_consecutive_losses(), 2);
}

TEST(SimulatorDrill, PerpetualFundingAccruesForLongsAndPaysShortsExactly) {
  constexpr core::Nanos kHourNs = 3600LL * 1'000'000'000LL;
  constexpr core::Price kMark = 50'000LL * core::kMicroPerUnit;  // $50,000
  constexpr core::Qty kQty = 100'000'000LL;                      // 0.1 BTC -> $5,000 notional
  // 100 ppm = 1 bp = 0.01% per hour -> $0.50/hour on $5,000 notional -> $1.50 over 3 hours.
  constexpr core::Money kExpectedThreeHours = core::usdc(1.50);

  auto run_side = [&](schemas::v1::IntentKindV1 kind) {
    quicktrade::test_support::FakeClock clock{1'700'000'000LL * 1'000'000'000LL};
    core::EventBus bus;
    core::Ulid ulid;
    persist::Journal journal(":memory:");

    account::Account account;
    account::ChallengeRules rules;
    rules.initial_balance = usdc(10000);
    rules.max_overall_dd_abs = usdc(500);
    rules.max_daily_loss_abs = usdc(200);

    app::StateMachine sm;
    sm.transition(app::AppState::Reconciling);
    sm.transition(app::AppState::Live);

    risk::RateLimiter rate(10000, 5000, clock);
    risk::LeverageCap lev(3, 2);
    risk::SizingPolicy sizing;
    risk::KillSwitch kill({}, clock);

    sim::ExchangeSimulator sim(
        {.taker_fee_bps = 0,
         .slippage_bps = 0,
         .starting_balance = usdc(10000),
         .honor_brackets = false,
         .publish_snapshots = false,
         .funding_interval_s = 3600,
         .funding_rate_ppm = 100},
        account, bus, clock);

    const std::string secret = "fund-secret";
    risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock, secret);
    engine.set_daily_snapshot(account.equity());
    exec::OrderManager om(sim, journal, sm, clock, secret);

    auto tick_now = [&]() {
      schemas::v1::TickV1 t;
      t.base = "BTC";
      t.mark_micro = kMark;
      t.at_ns = clock.now_ns();
      sim.tick(t);
    };

    tick_now();
    schemas::v1::IntentV1 intent;
    intent.intent_uuid = ulid.next();
    intent.strategy_name = "test";
    intent.kind = kind;
    intent.asset_base = "BTC";
    intent.quantity_nano = kQty;
    intent.suggested_entry_price_micro = kMark;
    intent.stop_loss_price_micro =
        (kind == schemas::v1::IntentKindV1::OpenLong)
            ? (49'900LL * core::kMicroPerUnit)
            : (50'100LL * core::kMicroPerUnit);
    auto d = engine.evaluate(intent);
    EXPECT_NE(d.outcome, schemas::v1::RiskOutcomeV1::Reject);
    EXPECT_TRUE(d.command.has_value());
    EXPECT_EQ(om.execute(*d.command).status, schemas::v1::ExecutionStatusV1::Filled);

    // Advance cleanly across exactly 3 hourly boundaries.
    for (int h = 0; h < 3; ++h) {
      clock.advance(kHourNs);
      tick_now();
    }
    return std::pair<core::Money, core::Money>{sim.total_funding_micro(), account.equity()};
  };

  const auto [long_fund, long_eq] = run_side(schemas::v1::IntentKindV1::OpenLong);
  const auto [short_fund, short_eq] = run_side(schemas::v1::IntentKindV1::OpenShort);

  EXPECT_EQ(long_fund, kExpectedThreeHours);
  EXPECT_EQ(long_eq, usdc(10000) - kExpectedThreeHours);
  EXPECT_EQ(short_fund, -kExpectedThreeHours);
  EXPECT_EQ(short_eq, usdc(10000) + kExpectedThreeHours);
}
