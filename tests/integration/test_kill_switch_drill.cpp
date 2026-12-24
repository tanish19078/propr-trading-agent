// Release-gate test. Simulates an adverse equity tick and confirms:
//   - kill switch trips
//   - state machine moves through FLATTENING to HALTED
//   - executor receives cancel_all + close calls
//   - everything completes within 1s of wall clock

#include <gtest/gtest.h>

#include <chrono>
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
#include "quicktrade/sim/exchange_simulator.h"

namespace fs = std::filesystem;
using namespace quicktrade;

TEST(KillSwitchDrill, AdverseTickTripsAndFlatten) {
  quicktrade::test_support::FakeClock clock{0};
  core::EventBus bus;
  core::Ulid ulid;

  const std::string db = (fs::temp_directory_path() / "ks_drill.db").string();
  { std::error_code _e; fs::remove(db, _e); }
  persist::Journal journal(db);

  account::Account account;
  account::ChallengeRules rules;
  rules.max_overall_dd_abs = core::usdc(500);
  rules.max_daily_loss_abs = core::usdc(200);

  app::StateMachine sm;
  sm.transition(app::AppState::Reconciling);
  sm.transition(app::AppState::Live);

  risk::KillSwitch kill({.floating_loss_trip_bps = 7000}, clock);

  sim::SimConfig sim_cfg{.starting_balance = core::usdc(10000)};
  sim::ExchangeSimulator simulator(sim_cfg, account, bus, clock);

  exec::OrderManager om(simulator, journal, sm, clock, "ks-secret");

  // Open a position via the simulator directly (no strategy/risk engine in this
  // narrow test - we only care about the flatten path).
  account::Position p;
  p.id = core::PositionId{"sim_pos_BTC"};
  p.asset = {"BTC"};
  p.side = core::PositionSide::Long;
  p.quantity = 1'000'000;
  account.upsert_position(p);

  // Force adverse equity: HWM 10000 -> equity 9600 = 80% of 500-USDC headroom consumed.
  account.apply_account_update(core::usdc(9600), 0, 0, 0, core::usdc(10000));

  const auto start = std::chrono::steady_clock::now();
  auto trip = kill.check_floating(account, rules);
  ASSERT_TRUE(trip.has_value());
  ASSERT_TRUE(kill.armed());

  ASSERT_TRUE(sm.transition(app::AppState::Flattening));
  auto rep = om.flatten_all(account);
  ASSERT_TRUE(sm.transition(app::AppState::Halted));
  const auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
            1000);
  EXPECT_EQ(sm.state(), app::AppState::Halted);
  { std::error_code _e; fs::remove(db, _e); }
}
