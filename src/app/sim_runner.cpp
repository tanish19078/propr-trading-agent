#include "quicktrade/app/sim_runner.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iostream>

#include "quicktrade/account/account.h"
#include "quicktrade/account/challenge_rules.h"
#include "quicktrade/app/preflight.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/event_bus.h"
#include "quicktrade/core/sim_clock.h"
#include "quicktrade/core/ulid.h"
#include "quicktrade/exec/order_manager.h"
#include "quicktrade/log/logger.h"
#include "quicktrade/persist/journal.h"
#include "quicktrade/risk/kill_switch.h"
#include "quicktrade/risk/leverage_cap.h"
#include "quicktrade/risk/rate_limiter.h"
#include "quicktrade/risk/risk_engine.h"
#include "quicktrade/risk/sizing_policy.h"
#include "quicktrade/sim/exchange_simulator.h"
#include "quicktrade/strategy/market_snapshot.h"
#include "quicktrade/strategy/strategy.h"

namespace quicktrade::app {

namespace {

double splitmix_uniform(std::uint64_t& state) noexcept {
  state += 0x9E3779B97F4A7C15ULL;
  std::uint64_t z = state;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  z ^= (z >> 31);
  return static_cast<double>(z >> 11) * (1.0 / 9007199254740992.0);
}

double box_muller(std::uint64_t& state) noexcept {
  constexpr double kTwoPi = 6.283185307179586476925286766559;
  double u1 = splitmix_uniform(state);
  const double u2 = splitmix_uniform(state);
  if (u1 <= 0.0) u1 = 1e-15;
  return std::sqrt(-2.0 * std::log(u1)) * std::cos(kTwoPi * u2);
}

}  // namespace

SimRunner::SimRunner(config::RuntimeConfig cfg, Config rc)
    : cfg_(std::move(cfg)), rc_(std::move(rc)) {}

std::vector<schemas::v1::TickV1> SimRunner::make_synthetic_ticks(
    int ticks, std::uint64_t seed, core::Nanos step_ns) {
  std::vector<schemas::v1::TickV1> out;
  if (ticks <= 0) return out;
  out.reserve(static_cast<std::size_t>(ticks));

  std::uint64_t rng = seed ^ 0x5eedULL;
  double price = 60000.0;
  core::Nanos t = 1'700'000'000LL * 1'000'000'000LL;
  for (int i = 0; i < ticks; ++i) {
    const double drift = ((i / 500) % 2 == 0) ? 0.00005 : -0.00004;
    price *= (1.0 + drift + 0.0012 * box_muller(rng));
    if (price < 1000.0) price = 1000.0;

    schemas::v1::TickV1 tick;
    tick.base = "BTC";
    tick.mark_micro = static_cast<core::Price>(price * core::kMicroPerUnit);
    tick.bid_micro = tick.mark_micro;
    tick.ask_micro = tick.mark_micro;
    tick.at_ns = t;
    out.push_back(std::move(tick));
    t += step_ns;
  }
  return out;
}

bool SimRunner::write_sample_csv(long long ticks, std::uint64_t seed,
                                 const std::string& out_path) {
  std::ofstream g(out_path, std::ios::binary);
  if (!g.is_open()) return false;

  std::string buf;
  buf.reserve(1 << 20);
  buf.append("ts_ns,base,mark_price\n");

  std::uint64_t rng = seed ^ 0xC0FFEEULL;
  double price = 60000.0;
  const std::int64_t start_ns = 1'700'000'000LL * 1'000'000'000LL;
  char num[32];

  for (long long i = 0; i < ticks; ++i) {
    const double drift = ((i / 240) % 2 == 0) ? 0.00004 : -0.00003;
    price *= (1.0 + drift + 0.0015 * box_muller(rng));
    if (price < 1000.0) price = 1000.0;

    const std::int64_t ts = start_ns + i * 60LL * 1'000'000'000LL;
    const auto px = static_cast<std::int64_t>(price * 1'000'000.0);

    auto [p1, e1] = std::to_chars(num, num + sizeof(num), ts);
    (void)e1;
    buf.append(num, static_cast<std::size_t>(p1 - num));
    buf.append(",BTC,");
    auto [p2, e2] = std::to_chars(num, num + sizeof(num), px);
    (void)e2;
    buf.append(num, static_cast<std::size_t>(p2 - num));
    buf.push_back('\n');

    if (buf.size() >= (1 << 19)) {
      g.write(buf.data(), static_cast<std::streamsize>(buf.size()));
      buf.clear();
    }
  }
  if (!buf.empty()) {
    g.write(buf.data(), static_cast<std::streamsize>(buf.size()));
  }
  return g.good();
}

SimRunner::Summary SimRunner::run_ticks(std::span<const schemas::v1::TickV1> ticks,
                                        bool* ok_out) {
  Summary sum;
  if (ok_out) *ok_out = false;

  const core::Nanos start_ns =
      ticks.empty() ? (1'700'000'000LL * 1'000'000'000LL) : ticks.front().at_ns;
  core::SimClock clock{start_ns};
  core::EventBus bus;
  core::Ulid ulid{rc_.seed ^ 0xA5A5A5A5ULL};

  account::ChallengeRules rules;
  rules.initial_balance = cfg_.rules.initial_balance;
  rules.profit_target_abs = cfg_.rules.profit_target;
  rules.max_overall_dd_abs = cfg_.rules.max_overall_dd;
  rules.max_daily_loss_abs = cfg_.rules.max_daily_loss;
  rules.drawdown_type = "static";

  persist::Journal journal(rc_.journal_path.empty() ? ":memory:" : rc_.journal_path);
  journal.begin_batch();
  account::Account account(/*thread_safe=*/false);

  StateMachine sm;
  sm.transition(AppState::Reconciling);

  risk::RateLimiter rate(cfg_.limits.normal_rate_per_min,
                         cfg_.limits.reserved_rate_per_min, clock);
  risk::LeverageCap lev(cfg_.limits.max_leverage_btc_eth,
                        cfg_.limits.max_leverage_other_crypto);
  risk::SizingPolicy sizing(risk::SizingPolicy::Caps{
      .max_risk_per_trade_bps = cfg_.limits.max_risk_per_trade_bps,
      .max_daily_headroom_use_bps = cfg_.limits.max_daily_headroom_use_bps,
      .max_overall_headroom_use_bps = cfg_.limits.max_overall_headroom_use_bps,
  });
  risk::KillSwitch kill(
      risk::KillSwitch::Tunables{
          .floating_loss_trip_bps = cfg_.limits.floating_loss_trip_bps,
          .daily_loss_trip_bps = cfg_.limits.daily_loss_trip_bps,
          .ws_blind_mode_after_ms = cfg_.limits.ws_blind_mode_after_ms,
      },
      clock);

  sim::SimConfig sim_cfg{
      .seed = rc_.seed,
      .taker_fee_bps = rc_.taker_fee_bps,
      .slippage_bps = rc_.slippage_bps,
      .starting_balance = rules.initial_balance,
      .honor_brackets = true,
      .publish_snapshots = false,
      .thread_safe = false,
      .breakeven_trigger_r_bps = cfg_.limits.breakeven_trigger_r_bps,
      .trail_distance_r_bps = cfg_.limits.trail_distance_r_bps,
  };
  sim::ExchangeSimulator simulator(sim_cfg, account, bus, clock);

  const std::string secret =
      cfg_.hmac_secret.empty() ? "offline-session-secret" : cfg_.hmac_secret;
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock,
                          secret,
                          {.max_slippage_bps = cfg_.limits.slippage_buffer_bps,
                           .command_ttl_ms = 5000,
                           .round_trip_cost_bps = cfg_.limits.round_trip_cost_bps});
  engine.set_daily_snapshot(account.equity());

  exec::OrderManager order_manager(simulator, journal, sm, clock, secret);

  const auto default_entry = std::find_if(
      cfg_.strategies.begin(), cfg_.strategies.end(),
      [](const auto& s) { return s.enabled; });
  const std::string strat_name =
      !rc_.strategy_name.empty()
          ? rc_.strategy_name
          : (default_entry != cfg_.strategies.end() ? default_entry->name : "range_mr");
  const std::string params_path =
      !rc_.params_path.empty()
          ? rc_.params_path
          : (default_entry != cfg_.strategies.end() ? default_entry->params_path : "");

  auto strategy = strategy::load_strategy(strat_name, params_path);
  if (!strategy) return sum;

  Preflight preflight;
  preflight.add("rules_loaded", [&] {
    return rules.max_overall_dd_abs > 0 && rules.max_daily_loss_abs > 0;
  });
  preflight.add("daily_snapshot_present", [&] { return engine.daily_snapshot() > 0; });
  preflight.add("kill_switch_clean", [&] { return !kill.armed(); });
  if (auto fail = preflight.run()) {
    QUICKTRADE_LOG_ERROR("preflight failed: {}", fail->gate);
    sm.transition(AppState::Halted);
    sum.final_state = to_string(sm.state());
    return sum;
  }
  sm.transition(AppState::Live);

  sum.strategy = strategy->name();
  sum.ticks = ticks.size();
  sum.initial_equity_micro = account.equity();
  sum.low_equity_micro = sum.initial_equity_micro;

  strategy::MarketSnapshot snap;
  std::string cached_base;
  strategy::MarketSnapshot::AssetState* cached_state = nullptr;
  std::int64_t next_day_ns = (start_ns / core::Clock::kNsPerDay + 1) * core::Clock::kNsPerDay;
  auto metrics = account.fast_metrics();
  bool acct_dirty = false;
  core::Money last_checked_equity = sum.initial_equity_micro;
  core::Money daily_snap = engine.daily_snapshot();

  for (const auto& t : ticks) {
    clock.set(t.at_ns);

    if (simulator.tick(t)) [[unlikely]] {
      acct_dirty = true;
      bus.drain([&](core::Event& ev) {
        std::visit(
            [&](auto&& e) {
              using T = std::decay_t<decltype(e)>;
              if constexpr (std::is_same_v<T, schemas::v1::FillV1>) {
                strategy->on_fill(e);
              } else if constexpr (std::is_same_v<T, schemas::v1::PositionUpdateV1>) {
                strategy->on_position(e);
              }
            },
            ev);
      });
    }

    if (!cached_state || t.base != cached_base) [[unlikely]] {
      cached_base = t.base;
      cached_state = &snap.asset(t.base);
    }
    cached_state->push(t.mark_micro, t.at_ns);
    if (t.bid_micro > 0) cached_state->bid = t.bid_micro;
    if (t.ask_micro > 0) cached_state->ask = t.ask_micro;

    if (acct_dirty || metrics.open_positions > 0) {
      metrics = account.fast_metrics();
      acct_dirty = false;
      if (metrics.equity < sum.low_equity_micro) {
        sum.low_equity_micro = metrics.equity;
      }
    }
    snap.at_ns = t.at_ns;
    snap.equity = metrics.equity;
    snap.overall_headroom =
        std::max<core::Money>(metrics.equity - rules.dd_floor_from(metrics.high_water_mark), 0);
    snap.daily_headroom =
        std::max<core::Money>(metrics.equity - rules.daily_floor_from(daily_snap), 0);

    if (t.at_ns >= next_day_ns) [[unlikely]] {
      daily_snap = metrics.equity;
      engine.set_daily_snapshot(daily_snap);
      next_day_ns = (t.at_ns / core::Clock::kNsPerDay + 1) * core::Clock::kNsPerDay;
      ++sum.daily_resets;
    }

    if (metrics.equity < last_checked_equity) {
      auto trip = kill.check_floating_values(metrics.equity, metrics.high_water_mark, rules);
      if (!trip) trip = kill.check_daily_values(metrics.equity, rules, daily_snap);
      if (trip) [[unlikely]] {
        journal.write_event(trip->at_ns, "kill_switch_trip", R"({"reason":"sim"})");
        sm.transition(AppState::Flattening);
        order_manager.flatten_all(account);
        sm.transition(AppState::Halted);
        break;
      }
    }
    last_checked_equity = metrics.equity;

    if (metrics.open_positions == 0 ||
        (snap.by_base.size() > 1 && !account.has_open_position(t.base))) {
      if (auto intent = strategy->on_market(snap)) [[unlikely]] {
        ++sum.intents_emitted;
        if (intent->intent_uuid.empty()) intent->intent_uuid = ulid.next();
        auto d = engine.evaluate(*intent);
        if (d.outcome == schemas::v1::RiskOutcomeV1::Reject) {
          ++sum.intents_rejected;
        } else if (d.command.has_value()) {
          ++sum.intents_approved;
          order_manager.execute(*d.command);
          acct_dirty = true;
        }
      }
    }
  }

  if (rc_.close_at_end && !ticks.empty()) {
    simulator.close_all_at_mark();
  }
  journal.commit_batch();
  strategy->on_shutdown();

  const auto end_snap = account.snapshot();
  sum.fills = simulator.fills_emitted();
  sum.rejections = simulator.rejections_emitted();
  sum.closes = simulator.closes_emitted();
  sum.wins = simulator.wins_emitted();
  sum.losses = simulator.losses_emitted();
  sum.max_consecutive_losses = simulator.max_consecutive_losses();
  sum.stops_hit = simulator.stops_hit();
  sum.tps_hit = simulator.tps_hit();
  sum.breakeven_moves = simulator.breakeven_moves();
  sum.trail_updates = simulator.trail_updates();
  sum.final_state = to_string(sm.state());
  sum.kill_switch_tripped = kill.armed();
  if (sum.kill_switch_tripped) sum.kill_reason = kill.reason();
  sum.final_balance_micro = simulator.balance();
  sum.final_equity_micro = end_snap.equity;
  sum.high_water_mark_micro = end_snap.high_water_mark;
  sum.max_drawdown_micro = simulator.max_drawdown();
  sum.total_fees_micro = simulator.total_fees();
  sum.gross_profit_micro = simulator.gross_profit();
  sum.gross_loss_micro = simulator.gross_loss();
  if (ok_out) *ok_out = true;
  return sum;
}

int SimRunner::run() {
  auto ticks = make_synthetic_ticks(rc_.ticks, rc_.seed);
  bool ok = false;
  const Summary s = run_ticks(ticks, &ok);
  if (!ok) {
    std::cerr << "sim: failed to load strategy " << rc_.strategy_name << "\n";
    return 1;
  }

  std::cout << "--- sim session ---\n"
            << "strategy: " << s.strategy << "\n"
            << "ticks_driven: " << s.ticks << "\n"
            << "final_state: " << s.final_state << "\n"
            << "kill_switch_armed: " << (s.kill_switch_tripped ? "true" : "false")
            << (s.kill_switch_tripped ? " (" + s.kill_reason + ")" : "") << "\n"
            << "intents: " << s.intents_emitted << " (approved "
            << s.intents_approved << ", rejected " << s.intents_rejected << ")\n"
            << "fills_emitted: " << s.fills << ", closes: " << s.closes
            << " (stops " << s.stops_hit << ", tps " << s.tps_hit
            << "), rejections: " << s.rejections << "\n"
            << "final_equity_usd: "
            << static_cast<double>(s.final_equity_micro) / core::kMicroPerUnit << "\n"
            << "low_equity_usd: "
            << static_cast<double>(s.low_equity_micro) / core::kMicroPerUnit << "\n"
            << "profit_factor: " << s.profit_factor()
            << ", expectancy_usd: " << s.expectancy_usd()
            << ", max_loss_streak: " << s.max_consecutive_losses << "\n";
  return s.kill_switch_tripped ? 1 : 0;
}

}  // namespace quicktrade::app
