#include <gtest/gtest.h>

#include "fakes/fake_clock.h"
#include "quicktrade/account/account.h"
#include "quicktrade/account/challenge_rules.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/ulid.h"
#include "quicktrade/risk/kill_switch.h"
#include "quicktrade/risk/leverage_cap.h"
#include "quicktrade/risk/rate_limiter.h"
#include "quicktrade/risk/risk_engine.h"
#include "quicktrade/risk/sizing_policy.h"
#include "quicktrade/risk/trailing_stop.h"
#include "quicktrade/schemas/sign.h"
#include "quicktrade/schemas/v1.h"

using namespace quicktrade;

namespace {
struct Fixture {
  test_support::FakeClock clock{0};
  account::Account account;
  account::ChallengeRules rules;
  app::StateMachine sm;
  risk::RateLimiter rate{10'000, 5000, clock};
  risk::KillSwitch kill{{}, clock};
  risk::LeverageCap lev{3, 2};
  risk::SizingPolicy sizing;
  core::Ulid ulid;
  const std::string secret = "test-secret";
  risk::RiskEngine engine{account, rules, sm, kill, rate, lev,
                          sizing, ulid, clock, secret};

  Fixture() {
    rules.max_overall_dd_abs = core::usdc(500);
    rules.max_daily_loss_abs = core::usdc(200);
    account.apply_account_update(core::usdc(10000), 0, 0, 0, core::usdc(10000));
    engine.set_daily_snapshot(core::usdc(10000));
    sm.transition(app::AppState::Reconciling);
    sm.transition(app::AppState::Live);
  }
};

schemas::v1::IntentV1 reasonable_long(double mark = 60'000.0, double stop = 59'700.0) {
  schemas::v1::IntentV1 i;
  i.intent_uuid = "I";
  i.strategy_name = "t";
  i.kind = schemas::v1::IntentKindV1::OpenLong;
  i.asset_base = "BTC";
  i.suggested_entry_price_micro = static_cast<core::Price>(mark * core::kMicroPerUnit);
  i.stop_loss_price_micro = static_cast<core::Price>(stop * core::kMicroPerUnit);
  i.quantity_nano = 100'000;
  return i;
}
}  // namespace

TEST(RiskEngineTest, ApprovesReasonableEntry) {
  Fixture s;
  auto d = s.engine.evaluate(reasonable_long());
  EXPECT_NE(d.outcome, schemas::v1::RiskOutcomeV1::Reject);
  ASSERT_TRUE(d.command.has_value());
  EXPECT_TRUE(schemas::verify(*d.command, s.secret));
  EXPECT_GT(d.command->expires_at_ns, d.command->issued_at_ns);
  EXPECT_EQ(d.command->intent_uuid, "I");
  EXPECT_EQ(d.command->asset_base, "BTC");
  EXPECT_EQ(d.command->entry_side, "buy");
  EXPECT_EQ(d.command->position_side, "long");
}

TEST(RiskEngineTest, RejectsWhenStateNotLive) {
  Fixture s;
  s.sm.transition(quicktrade::app::AppState::Blind);
  auto d = s.engine.evaluate(reasonable_long());
  EXPECT_EQ(d.outcome, schemas::v1::RiskOutcomeV1::Reject);
  EXPECT_EQ(d.reason, schemas::v1::RiskReasonV1::StateNotLive);
  EXPECT_FALSE(d.command.has_value());
}

TEST(RiskEngineTest, RejectsWhenKillSwitchArmed) {
  Fixture s;
  s.kill.force_arm(quicktrade::core::KillSwitchTrip::Reason::ManualHalt, "x");
  auto d = s.engine.evaluate(reasonable_long());
  EXPECT_EQ(d.outcome, schemas::v1::RiskOutcomeV1::Reject);
  EXPECT_EQ(d.reason, schemas::v1::RiskReasonV1::KillSwitchArmed);
}

TEST(RiskEngineTest, RejectsMissingStop) {
  Fixture s;
  auto i = reasonable_long();
  i.stop_loss_price_micro.reset();
  auto d = s.engine.evaluate(i);
  EXPECT_EQ(d.outcome, schemas::v1::RiskOutcomeV1::Reject);
  EXPECT_EQ(d.reason, schemas::v1::RiskReasonV1::InvalidIntent);
}

TEST(RiskEngineTest, RejectsStopOnWrongSide) {
  Fixture s;
  auto bad_long = reasonable_long(60'000.0, 60'500.0);
  auto d1 = s.engine.evaluate(bad_long);
  EXPECT_EQ(d1.outcome, schemas::v1::RiskOutcomeV1::Reject);
  EXPECT_EQ(d1.reason, schemas::v1::RiskReasonV1::InvalidIntent);

  auto bad_short = reasonable_long(60'000.0, 59'500.0);
  bad_short.kind = schemas::v1::IntentKindV1::OpenShort;
  auto d2 = s.engine.evaluate(bad_short);
  EXPECT_EQ(d2.outcome, schemas::v1::RiskOutcomeV1::Reject);
  EXPECT_EQ(d2.reason, schemas::v1::RiskReasonV1::InvalidIntent);
}

TEST(RiskEngineTest, RejectsStackingWhenPositionAlreadyOpen) {
  Fixture s;
  account::Position p;
  p.id = core::PositionId{"pos1"};
  p.asset = {"BTC"};
  p.quantity = 1'000'000;
  p.entry_price = 60'000LL * core::kMicroPerUnit;
  s.account.upsert_position(p);

  auto d = s.engine.evaluate(reasonable_long());
  EXPECT_EQ(d.outcome, schemas::v1::RiskOutcomeV1::Reject);
  EXPECT_EQ(d.reason, schemas::v1::RiskReasonV1::InvalidIntent);
}

TEST(RiskEngineTest, FlattenAllowedInBlind) {
  Fixture s;
  s.sm.transition(quicktrade::app::AppState::Blind);
  schemas::v1::IntentV1 i;
  i.intent_uuid = "F";
  i.kind = schemas::v1::IntentKindV1::Flatten;
  i.asset_base = "BTC";
  auto d = s.engine.evaluate(i);
  EXPECT_EQ(d.outcome, schemas::v1::RiskOutcomeV1::Approve);
}

TEST(RiskEngineTest, SignedCommandTamperingIsDetected) {
  Fixture s;
  auto d = s.engine.evaluate(reasonable_long());
  ASSERT_TRUE(d.command.has_value());
  auto tampered = *d.command;
  tampered.quantity_nano *= 2;
  EXPECT_FALSE(schemas::verify(tampered, s.secret));
}

TEST(RiskEngineTest, RoundTripCostResizesTighterThanZeroCost) {
  Fixture s;
  risk::RiskEngine cost_engine(s.account, s.rules, s.sm, s.kill, s.rate, s.lev,
                               s.sizing, s.ulid, s.clock, s.secret,
                               {.round_trip_cost_bps = 26});
  cost_engine.set_daily_snapshot(core::usdc(10000));

  auto intent = reasonable_long(60'000.0, 59'700.0);
  intent.quantity_nano = core::kNanoPerUnit;  // 1 BTC -> resized to headroom cap
  auto d_zero = s.engine.evaluate(intent);
  auto d_cost = cost_engine.evaluate(intent);

  EXPECT_EQ(d_zero.outcome, schemas::v1::RiskOutcomeV1::Resize);
  EXPECT_EQ(d_cost.outcome, schemas::v1::RiskOutcomeV1::Resize);
  ASSERT_TRUE(d_zero.command.has_value());
  ASSERT_TRUE(d_cost.command.has_value());
  EXPECT_GT(d_cost.command->quantity_nano, 0);
  EXPECT_LT(d_cost.command->quantity_nano, d_zero.command->quantity_nano);
}

TEST(RiskEngineTest, EnforcesMaxOpenPositionsAndLossStreakCooldown) {
  Fixture s;
  risk::RiskEngine guarded(
      s.account, s.rules, s.sm, s.kill, s.rate, s.lev, s.sizing, s.ulid, s.clock, s.secret,
      {.max_open_positions = 1, .loss_streak_trigger = 2, .loss_streak_cooldown_s = 600});
  guarded.set_daily_snapshot(core::usdc(10000));

  // Open 1 position in BTC -> a new entry in ETH must be blocked by max_open_positions=1.
  account::Position p;
  p.id = core::PositionId{"pos_btc"};
  p.asset = {"BTC"};
  p.quantity = 1'000'000;
  p.entry_price = 60'000LL * core::kMicroPerUnit;
  s.account.upsert_position(p);

  auto eth_intent = reasonable_long(3000.0, 2950.0);
  eth_intent.asset_base = "ETH";
  auto d_cap = guarded.evaluate(eth_intent);
  EXPECT_EQ(d_cap.outcome, schemas::v1::RiskOutcomeV1::Reject);
  EXPECT_EQ(d_cap.reason, schemas::v1::RiskReasonV1::MaxPositionsReached);

  // Close BTC, then record 2 consecutive losses -> cooldown must block entries for 600s.
  s.account.clear_positions();
  guarded.record_trade_outcome(/*won=*/false, 1'000'000'000LL);
  EXPECT_FALSE(guarded.in_cooldown(2'000'000'000LL));
  guarded.record_trade_outcome(/*won=*/false, 2'000'000'000LL);
  EXPECT_TRUE(guarded.in_cooldown(2'000'000'000LL));

  s.clock.set(100LL * 1'000'000'000LL);
  auto d_cd = guarded.evaluate(eth_intent);
  EXPECT_EQ(d_cd.outcome, schemas::v1::RiskOutcomeV1::Reject);
  EXPECT_EQ(d_cd.reason, schemas::v1::RiskReasonV1::CooldownActive);

  // Flattens remain permitted even during cooldown.
  schemas::v1::IntentV1 flat;
  flat.intent_uuid = "F";
  flat.kind = schemas::v1::IntentKindV1::Flatten;
  flat.asset_base = "ETH";
  EXPECT_EQ(guarded.evaluate(flat).outcome, schemas::v1::RiskOutcomeV1::Approve);

  // After cooldown expires (t = 603s), entries resume cleanly.
  s.clock.set(603LL * 1'000'000'000LL);
  EXPECT_FALSE(guarded.in_cooldown(s.clock.now_ns()));
  EXPECT_NE(guarded.evaluate(eth_intent).outcome, schemas::v1::RiskOutcomeV1::Reject);
}

TEST(RiskEngineTest, ZeroQuantityDelegatesEqualDollarSizingAcrossBtcEthSol) {
  Fixture s;

  auto eval_dynamic = [&](const char* coin, double entry, double stop) {
    auto intent = reasonable_long(entry, stop);
    intent.asset_base = coin;
    intent.quantity_nano = 0;  // delegate sizing to RiskEngine
    auto d = s.engine.evaluate(intent);
    EXPECT_EQ(d.outcome, schemas::v1::RiskOutcomeV1::Approve) << coin << ": " << d.detail;
    EXPECT_TRUE(d.command.has_value()) << coin;
    return d.command.has_value()
               ? core::notional(intent.suggested_entry_price_micro, d.command->quantity_nano)
               : core::Money{0};
  };

  // Identical 1% stop distance across BTC ($50k), ETH ($2k), SOL ($50) -> equal notional risk!
  const core::Money btc_ntl = eval_dynamic("BTC", 50'000.0, 49'500.0);
  const core::Money eth_ntl = eval_dynamic("ETH", 2'000.0, 1'980.0);
  const core::Money sol_ntl = eval_dynamic("SOL", 50.0, 49.5);

  EXPECT_GT(btc_ntl, core::usdc(4000));
  EXPECT_NEAR(static_cast<double>(eth_ntl), static_cast<double>(btc_ntl),
              static_cast<double>(core::usdc(1)));
  EXPECT_NEAR(static_cast<double>(sol_ntl), static_cast<double>(btc_ntl),
              static_cast<double>(core::usdc(1)));

  // Negative quantity must still be rejected as InvalidIntent.
  auto neg = reasonable_long();
  neg.quantity_nano = -1;
  auto d_neg = s.engine.evaluate(neg);
  EXPECT_EQ(d_neg.outcome, schemas::v1::RiskOutcomeV1::Reject);
  EXPECT_EQ(d_neg.reason, schemas::v1::RiskReasonV1::InvalidIntent);
}

TEST(RiskEngineTest, EnforcesPortfolioOpenHeatCapAndFreesHeatAtBreakeven) {
  Fixture s;
  // overall_headroom = $500; 20% portfolio open-heat cap = $100 max aggregate risk-to-stop.
  risk::RiskEngine heat_engine(s.account, s.rules, s.sm, s.kill, s.rate, s.lev, s.sizing,
                               s.ulid, s.clock, s.secret,
                               {.max_portfolio_open_risk_bps = 2000});
  heat_engine.set_daily_snapshot(core::usdc(10000));

  // Existing BTC long: 0.1 BTC at mark $60,000, stop $59,000 -> $100 open heat (cap full!).
  account::Position p;
  p.id = core::PositionId{"pos_btc"};
  p.asset = {"BTC"};
  p.side = core::PositionSide::Long;
  p.quantity = 100'000'000LL;  // 0.1 BTC
  p.entry_price = 60'000LL * core::kMicroPerUnit;
  p.mark_price = 60'000LL * core::kMicroPerUnit;
  p.stop_price = 59'000LL * core::kMicroPerUnit;
  s.account.upsert_position(p);

  auto eth = reasonable_long(3000.0, 2970.0);
  eth.asset_base = "ETH";
  eth.quantity_nano = 0;
  auto d_blocked = heat_engine.evaluate(eth);
  EXPECT_EQ(d_blocked.outcome, schemas::v1::RiskOutcomeV1::Reject);
  EXPECT_EQ(d_blocked.reason, schemas::v1::RiskReasonV1::PortfolioRiskExceeded);

  // Move BTC stop up to breakeven ($60,000) -> open heat drops to $0 -> ETH entry approved!
  p.stop_price = 60'000LL * core::kMicroPerUnit;
  s.account.upsert_position(p);
  auto d_ok = heat_engine.evaluate(eth);
  EXPECT_EQ(d_ok.outcome, schemas::v1::RiskOutcomeV1::Approve);
  ASSERT_TRUE(d_ok.command.has_value());
  EXPECT_GT(d_ok.command->quantity_nano, 0);
}

TEST(RiskEngineTest, TrailingStopTrackerPromotesBreakevenTrailsMonotonicallyAndRestoresCooldown) {
  risk::TrailingStopTracker tr({
      .breakeven_trigger_r_bps = 12000,  // 1.2R
      .trail_distance_r_bps = 12000,     // 1.2R
      .round_trip_cost_bps = 26,
      .min_amend_bps = 10,
  });

  // Long entry @ $60,000, initial stop @ $59,000 (1R = $1,000).
  tr.register_position("BTC", core::PositionSide::Long, 10'000'000LL,
                       60'000LL * core::kMicroPerUnit, 59'000LL * core::kMicroPerUnit, 101ULL);

  // Move to +1.0R ($61,000): below 1.2R trigger -> no amendment yet.
  EXPECT_FALSE(tr.evaluate_mark("BTC", 61'000LL * core::kMicroPerUnit).has_value());

  // Move to +1.25R ($61,250): crosses 1.2R -> promotes stop to fee-covered breakeven ($60,156).
  auto be = tr.evaluate_mark("BTC", 61'250LL * core::kMicroPerUnit);
  ASSERT_TRUE(be.has_value());
  EXPECT_EQ(*be, 60'156LL * core::kMicroPerUnit);
  tr.confirm_stop_amended("BTC", *be, 102ULL);

  // Move to +2.5R ($62,500): 1.2R trail behind $62,500 -> $61,300!
  auto trail1 = tr.evaluate_mark("BTC", 62'500LL * core::kMicroPerUnit);
  ASSERT_TRUE(trail1.has_value());
  EXPECT_EQ(*trail1, 61'300LL * core::kMicroPerUnit);
  tr.confirm_stop_amended("BTC", *trail1, 103ULL);

  // Pullback to $61,800: MUST NEVER widen stop.
  EXPECT_FALSE(tr.evaluate_mark("BTC", 61'800LL * core::kMicroPerUnit).has_value());

  // Tiny $10 uptick past $62,500 (< 10 bps min_amend_bps): suppressed to save venue rate limit.
  EXPECT_FALSE(tr.evaluate_mark("BTC", 62'510LL * core::kMicroPerUnit).has_value());

  // Serialize -> deserialize roundtrip preserves exact state.
  const auto blob = tr.serialize_json();
  risk::TrailingStopTracker restored;
  ASSERT_TRUE(restored.deserialize_json(blob));
  auto st = restored.get("BTC");
  ASSERT_TRUE(st.has_value());
  EXPECT_EQ(st->current_stop_micro, 61'300LL * core::kMicroPerUnit);
  EXPECT_EQ(st->sl_oid, 103ULL);
  EXPECT_TRUE(st->breakeven_armed);

  // RiskEngine::restore_loss_streak enforces cooldown immediately after crash restart.
  Fixture s;
  risk::RiskEngine eng(s.account, s.rules, s.sm, s.kill, s.rate, s.lev, s.sizing, s.ulid,
                       s.clock, s.secret,
                       {.loss_streak_trigger = 3, .loss_streak_cooldown_s = 1800});
  eng.set_daily_snapshot(core::usdc(10000));
  eng.restore_loss_streak(3, 100LL * 1'000'000'000LL);
  s.clock.set(200LL * 1'000'000'000LL);
  auto d = eng.evaluate(reasonable_long());
  EXPECT_EQ(d.outcome, schemas::v1::RiskOutcomeV1::Reject);
  EXPECT_EQ(d.reason, schemas::v1::RiskReasonV1::CooldownActive);
}
