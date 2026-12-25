// Release-gate test. Simulates an adverse equity tick and confirms:
//   - kill switch trips
//   - state machine moves through FLATTENING to HALTED
//   - executor receives cancel_all + close calls
//   - everything completes within 1s of wall clock

#include <gtest/gtest.h>

#include <chrono>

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
#include "quicktrade/sim/exchange_simulator.h"

using namespace quicktrade;

TEST(KillSwitchDrill, AdverseTickTripsAndFlatten) {
  quicktrade::test_support::FakeClock clock{1'700'000'000LL * 1'000'000'000LL};
  core::EventBus bus;
  core::Ulid ulid{42};

  persist::Journal journal(":memory:");

  account::Account account;
  account::ChallengeRules rules;
  rules.initial_balance = core::usdc(10000);
  rules.max_overall_dd_abs = core::usdc(500);
  rules.max_daily_loss_abs = core::usdc(200);

  app::StateMachine sm;
  ASSERT_TRUE(sm.transition(app::AppState::Reconciling));
  ASSERT_TRUE(sm.transition(app::AppState::Live));

  risk::RateLimiter rate(10000, 5000, clock);
  risk::LeverageCap lev(3, 2);
  risk::SizingPolicy sizing;
  risk::KillSwitch kill({.floating_loss_trip_bps = 7000}, clock);

  sim::SimConfig sim_cfg{.taker_fee_bps = 0,
                         .slippage_bps = 0,
                         .starting_balance = core::usdc(10000),
                         .honor_brackets = false,
                         .publish_snapshots = false};
  sim::ExchangeSimulator simulator(sim_cfg, account, bus, clock);

  const std::string secret = "ks-secret";
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock, secret);
  engine.set_daily_snapshot(account.equity());
  exec::OrderManager om(simulator, journal, sm, clock, secret);

  // Establish mark and open a real position through RiskEngine -> OrderManager -> ExchangeSimulator.
  auto send_tick = [&](double px) {
    schemas::v1::TickV1 t;
    t.base = "BTC";
    t.mark_micro = static_cast<core::Price>(px * core::kMicroPerUnit);
    t.at_ns = clock.now_ns();
    simulator.tick(t);
    clock.advance(1'000'000'000LL);
  };

  send_tick(60'000.0);

  schemas::v1::IntentV1 intent;
  intent.intent_uuid = ulid.next();
  intent.strategy_name = "drill";
  intent.kind = schemas::v1::IntentKindV1::OpenLong;
  intent.asset_base = "BTC";
  intent.quantity_nano = 250'000'000LL;  // 0.25 BTC ($15k notional, 1.5x leverage)
  intent.suggested_entry_price_micro = 60'000LL * core::kMicroPerUnit;
  intent.stop_loss_price_micro = 59'800LL * core::kMicroPerUnit;
  intent.emitted_at_ns = clock.now_ns();

  const auto dec = engine.evaluate(intent);
  ASSERT_NE(dec.outcome, schemas::v1::RiskOutcomeV1::Reject) << dec.detail;
  ASSERT_TRUE(dec.command.has_value());
  const auto open_rep = om.execute(*dec.command);
  ASSERT_EQ(open_rep.status, schemas::v1::ExecutionStatusV1::Filled);
  ASSERT_EQ(account.open_positions().size(), 1u);

  // Adverse mark drop: equity drops > 70% of $500 overall drawdown headroom (HWM $10,000 -> ~$9,600).
  const double drop_needed = 400.0 / (static_cast<double>(open_rep.filled_quantity_nano) /
                                      static_cast<double>(core::kNanoPerUnit));
  send_tick(60'000.0 - drop_needed);
  ASSERT_LT(account.equity(), core::usdc(9650));

  const auto start = std::chrono::steady_clock::now();
  auto trip = kill.check_floating(account, rules);
  ASSERT_TRUE(trip.has_value());
  ASSERT_TRUE(kill.armed());

  ASSERT_TRUE(sm.transition(app::AppState::Flattening));
  auto rep = om.flatten_all(account);
  ASSERT_TRUE(sm.transition(app::AppState::Halted));
  const auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_EQ(rep.status, schemas::v1::ExecutionStatusV1::Cancelled) << rep.detail;
  EXPECT_EQ(rep.detail, "flatten_complete");
  EXPECT_TRUE(account.open_positions().empty()) << "flatten_all must close all open positions";
  EXPECT_EQ(simulator.closes_emitted(), 1);
  EXPECT_LT(account.balance(), core::usdc(10000));
  EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 1000);
  EXPECT_EQ(sm.state(), app::AppState::Halted);
}
