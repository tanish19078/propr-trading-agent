#include "quicktrade/control/session_controller.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>

#include "quicktrade/account/account.h"
#include "quicktrade/account/challenge_rules.h"
#include "quicktrade/app/preflight.h"
#include "quicktrade/app/sim_runner.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/core/decimal.h"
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
#include "quicktrade/risk/trailing_stop.h"
#include "quicktrade/sim/exchange_simulator.h"
#include "quicktrade/strategy/market_snapshot.h"
#include "quicktrade/strategy/strategy.h"

#ifdef QUICKTRADE_HAS_HYPERLIQUID
#include "quicktrade/venue/http_transport.h"
#include "quicktrade/venue/hyperliquid_crypto.h"
#include "quicktrade/venue/hyperliquid_executor.h"
#include "quicktrade/venue/hyperliquid_ws_feed.h"
#include "quicktrade/venue/ws_client.h"
#endif

namespace quicktrade::control {

namespace {

std::string env_or_empty(const char* name) {
  const char* v = std::getenv(name);
  return v ? std::string(v) : std::string{};
}

double micro_to_usd(core::Money m) noexcept {
  return static_cast<double>(m) / static_cast<double>(core::kMicroPerUnit);
}

std::vector<std::string> resolve_assets(const StartSessionRequest& req) {
  std::vector<std::string> out;
  auto append_csv = [&](std::string_view csv) {
    for (auto& sym : app::SimRunner::parse_asset_list(csv)) {
      if (std::find(out.begin(), out.end(), sym) == out.end()) {
        out.push_back(std::move(sym));
      }
    }
  };
  if (!req.assets.empty()) {
    for (const auto& a : req.assets) append_csv(a);
  } else {
    append_csv(req.asset);
  }
  if (out.empty()) out.push_back("BTC");
  return out;
}

std::string join_csv(const std::vector<std::string>& items) {
  std::string out;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i > 0) out.push_back(',');
    out.append(items[i]);
  }
  return out;
}

}  // namespace

SessionController::SessionController(config::RuntimeConfig cfg, bool allow_mainnet)
    : cfg_(std::move(cfg)), allow_mainnet_(allow_mainnet) {
  tel_.initial_equity_micro = cfg_.rules.initial_balance;
  tel_.equity_micro = cfg_.rules.initial_balance;
  tel_.balance_micro = cfg_.rules.initial_balance;
  tel_.hwm_micro = cfg_.rules.initial_balance;
  push_event_("info", "Control plane ready (loopback-only)");
}

SessionController::~SessionController() { stop_session(); }

std::string SessionController::resolve_params_path_(std::string_view strategy_name) const {
  for (const auto& s : cfg_.strategies) {
    if (s.name == strategy_name ||
        (strategy_name == "donchian" && s.name == "donchian_breakout")) {
      return s.params_path;
    }
  }
  return {};
}

void SessionController::push_event_(std::string level, std::string msg) {
  core::SystemClock wall;
  std::lock_guard<std::mutex> lock(state_mu_);
  tel_.recent_events.push_front({wall.now_s(), std::move(level), std::move(msg)});
  if (tel_.recent_events.size() > 40) {
    tel_.recent_events.pop_back();
  }
  ++telemetry_version_;
}

void SessionController::record_equity_point_(std::uint64_t tick,
                                             core::Money equity_micro,
                                             core::Price px_micro) {
  tel_.equity_history.push_back(
      {tick, micro_to_usd(equity_micro), micro_to_usd(px_micro)});
  if (tel_.equity_history.size() > 240) {
    tel_.equity_history.pop_front();
  }
}

core::Result<bool> SessionController::start_session(const StartSessionRequest& req) {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  if (running_.load(std::memory_order_acquire)) {
    return core::make_error(core::Error::Code::StateError,
                            "a session is already running; stop it first");
  }
  if (worker_.joinable()) {
    worker_.join();
  }

  if (req.mode != "sim" && req.mode != "hyperliquid") {
    return core::make_error(core::Error::Code::ParseError,
                            "invalid mode: expected 'sim' or 'hyperliquid'");
  }
  if (req.mainnet && !allow_mainnet_) {
    return core::make_error(
        core::Error::Code::StateError,
        "mainnet blocked: restart server with --mainnet --i-understand-mainnet or "
        "QUICKTRADE_ALLOW_MAINNET=1");
  }

  const std::string params_path = resolve_params_path_(req.strategy);
  auto probe = strategy::load_strategy(req.strategy, params_path);
  if (!probe) {
    return core::make_error(core::Error::Code::ConfigError,
                            "unknown or invalid strategy: " + req.strategy);
  }

  std::string priv_hex;
  if (req.mode == "hyperliquid") {
#ifdef QUICKTRADE_HAS_HYPERLIQUID
    priv_hex = env_or_empty("HYPERLIQUID_PRIVATE_KEY");
    if (priv_hex.empty()) {
      return core::make_error(
          core::Error::Code::ConfigError,
          "HYPERLIQUID_PRIVATE_KEY env var not set (use Sim mode or set key for Hyperliquid)");
    }
    auto signer_check = venue::HyperliquidSigner::from_hex_key(priv_hex);
    if (!signer_check.has_value()) {
      return core::make_error(core::Error::Code::ParseError,
                              "invalid HYPERLIQUID_PRIVATE_KEY: " + signer_check.error().message);
    }
#else
    return core::make_error(core::Error::Code::ConfigError,
                            "Hyperliquid support was not compiled into this binary");
#endif
  }

  const auto coins = resolve_assets(req);
  const std::string coins_csv = join_csv(coins);
  const int n_ticks = std::clamp(req.ticks, 100, 100000);

  {
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_ = Telemetry{};
    tel_.mode = req.mode;
    tel_.strategy = probe->name();
    tel_.asset = coins_csv;
    tel_.assets = coins;
    tel_.dry_run = req.dry_run;
    tel_.mainnet = req.mainnet;
    tel_.app_state = "STARTING";
    tel_.total_ticks =
        (req.mode == "sim") ? static_cast<std::uint64_t>(n_ticks) * coins.size() : 0;
    ++telemetry_version_;
  }

  stop_req_.store(false, std::memory_order_release);
  kill_req_.store(false, std::memory_order_release);
  running_.store(true, std::memory_order_release);

  push_event_("info", "Starting " + req.mode + " session (" + probe->name() + " on " +
                          coins_csv +
                          (req.mode == "hyperliquid" ? (req.dry_run ? ", DRY-RUN" : ", LIVE") : "") +
                          ")");

  if (req.mode == "sim") {
    worker_ = std::thread([this, req, params_path] { run_sim_loop_(req, params_path); });
  } else {
#ifdef QUICKTRADE_HAS_HYPERLIQUID
    worker_ = std::thread([this, req, params_path, priv = std::move(priv_hex)]() mutable {
      run_hl_loop_(req, params_path, std::move(priv));
    });
#endif
  }
  return true;
}

void SessionController::stop_session() {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  stop_req_.store(true, std::memory_order_release);
  if (worker_.joinable()) {
    worker_.join();
  }
  running_.store(false, std::memory_order_release);
}

void SessionController::kill_and_flatten(std::string reason) {
  {
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_.kill_switch_armed = true;
    tel_.kill_reason = reason;
    ++telemetry_version_;
  }
  push_event_("error", "EMERGENCY KILL-SWITCH triggered (" + reason + ")");
  kill_req_.store(true, std::memory_order_release);
}

void SessionController::run_sim_loop_(StartSessionRequest req, std::string params_path) {
  const auto coins = resolve_assets(req);
  const int n_ticks = std::clamp(req.ticks, 100, 100000);
  const int batch_sz = std::clamp(req.ticks_per_step, 1, 2000) * static_cast<int>(coins.size());
  const int delay_ms = std::clamp(req.step_delay_ms, 0, 1000);
  auto ticks = app::SimRunner::make_multi_asset_ticks(n_ticks, req.seed, coins);

  const core::Nanos start_ns = ticks.front().at_ns;
  core::SimClock clock{start_ns};
  core::EventBus bus;
  core::Ulid ulid{req.seed ^ 0xA5A5A5A5ULL};

  account::ChallengeRules rules;
  rules.initial_balance = cfg_.rules.initial_balance;
  rules.profit_target_abs = cfg_.rules.profit_target;
  rules.max_overall_dd_abs = cfg_.rules.max_overall_dd;
  rules.max_daily_loss_abs = cfg_.rules.max_daily_loss;
  rules.drawdown_type = "static";

  persist::Journal journal(":memory:");
  journal.begin_batch();
  account::Account account(/*thread_safe=*/false);

  app::StateMachine sm;
  sm.transition(app::AppState::Reconciling);

  risk::RateLimiter rate(cfg_.limits.normal_rate_per_min,
                         cfg_.limits.reserved_rate_per_min, clock);
  risk::LeverageCap lev(cfg_.limits.max_leverage_btc_eth,
                        cfg_.limits.max_leverage_other_crypto);
  risk::SizingPolicy sizing(risk::SizingPolicy::Caps{
      .max_risk_per_trade_bps = cfg_.limits.max_risk_per_trade_bps,
      .max_daily_headroom_use_bps = cfg_.limits.max_daily_headroom_use_bps,
      .max_overall_headroom_use_bps = cfg_.limits.max_overall_headroom_use_bps,
      .drawdown_throttle_start_bps = cfg_.limits.drawdown_throttle_start_bps,
      .drawdown_min_scale_bps = cfg_.limits.drawdown_min_scale_bps,
  });
  risk::KillSwitch kill(
      risk::KillSwitch::Tunables{
          .floating_loss_trip_bps = cfg_.limits.floating_loss_trip_bps,
          .daily_loss_trip_bps = cfg_.limits.daily_loss_trip_bps,
          .ws_blind_mode_after_ms = cfg_.limits.ws_blind_mode_after_ms,
      },
      clock);

  sim::SimConfig sim_cfg{
      .seed = req.seed,
      .taker_fee_bps = 8,
      .slippage_bps = 5,
      .starting_balance = rules.initial_balance,
      .honor_brackets = true,
      .publish_snapshots = false,
      .thread_safe = false,
      .breakeven_trigger_r_bps = cfg_.limits.breakeven_trigger_r_bps,
      .trail_distance_r_bps = cfg_.limits.trail_distance_r_bps,
      .funding_interval_s = cfg_.limits.funding_interval_s,
      .funding_rate_ppm = cfg_.limits.funding_rate_ppm,
  };
  sim::ExchangeSimulator simulator(sim_cfg, account, bus, clock);

  const std::string secret =
      cfg_.hmac_secret.empty() ? "control-sim-secret" : cfg_.hmac_secret;
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock, secret,
                          {.max_slippage_bps = cfg_.limits.slippage_buffer_bps,
                           .command_ttl_ms = 5000,
                           .round_trip_cost_bps = cfg_.limits.round_trip_cost_bps,
                           .max_open_positions = cfg_.limits.max_open_positions,
                           .max_portfolio_open_risk_bps = cfg_.limits.max_portfolio_open_risk_bps,
                           .loss_streak_trigger = cfg_.limits.loss_streak_trigger,
                           .loss_streak_cooldown_s = cfg_.limits.loss_streak_cooldown_s});
  engine.set_daily_snapshot(account.equity());
  exec::OrderManager order_manager(simulator, journal, sm, clock, secret);

  std::unordered_map<std::string, std::unique_ptr<strategy::Strategy>> strategies;
  for (const auto& coin : coins) {
    auto s = strategy::load_strategy(req.strategy, params_path, coin);
    if (!s) {
      sm.transition(app::AppState::Halted);
      std::lock_guard<std::mutex> sl(state_mu_);
      tel_.app_state = "HALTED";
      tel_.error_msg = "failed to load strategy for " + coin;
      ++telemetry_version_;
      running_.store(false, std::memory_order_release);
      return;
    }
    strategies.emplace(coin, std::move(s));
  }

  std::map<std::string, core::Price> latest_prices;
  for (const auto& t : ticks) {
    if (latest_prices.size() == coins.size()) break;
    latest_prices.try_emplace(t.base, t.mark_micro);
  }

  sm.transition(app::AppState::Live);
  {
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_.app_state = "LIVE";
    tel_.initial_equity_micro = account.equity();
    tel_.equity_micro = account.equity();
    tel_.balance_micro = account.balance();
    tel_.hwm_micro = account.high_water_mark();
    tel_.asset_prices_micro = latest_prices;
    record_equity_point_(0, account.equity(), ticks.front().mark_micro);
    ++telemetry_version_;
  }
  push_event_("ok", "Sim session LIVE (" + join_csv(coins) + ", $" +
                        core::format_money_micro(account.equity()) + ")");

  strategy::MarketSnapshot snap;
  std::int64_t next_day_ns = core::Clock::next_utc_midnight_ns(start_ns);
  int orders_sent = 0;

  auto publish_telemetry = [&](std::size_t idx, core::Price last_px) {
    const auto asnap = account.snapshot();
    const auto positions = account.open_positions();
    const core::Price primary_px =
        latest_prices.count(coins.front()) ? latest_prices[coins.front()] : last_px;
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_.app_state = app::to_string(sm.state());
    tel_.kill_switch_armed = kill.armed();
    if (kill.armed()) tel_.kill_reason = kill.reason();
    tel_.ticks = idx;
    tel_.orders_sent = orders_sent;
    tel_.fills = simulator.fills_emitted();
    tel_.closes = simulator.closes_emitted();
    tel_.wins = simulator.wins_emitted();
    tel_.losses = simulator.losses_emitted();
    tel_.breakeven_moves = simulator.breakeven_moves();
    tel_.equity_micro = asnap.equity;
    tel_.balance_micro = asnap.balance;
    tel_.hwm_micro = asnap.high_water_mark;
    tel_.max_dd_micro = simulator.max_drawdown();
    tel_.last_price_micro = primary_px;
    tel_.asset_prices_micro = latest_prices;
    tel_.open_positions.clear();
    for (const auto& p : positions) {
      tel_.open_positions.push_back({p.asset.base, std::string(core::to_string(p.side)),
                                     p.quantity, p.entry_price, p.mark_price, p.unrealized_pnl});
    }
    record_equity_point_(idx, asnap.equity, primary_px);
    ++telemetry_version_;
  };

  std::size_t idx = 0;
  while (idx < ticks.size() && !stop_req_.load(std::memory_order_acquire)) {
    const std::size_t batch_end = std::min(ticks.size(), idx + static_cast<std::size_t>(batch_sz));
    bool tripped = false;

    for (; idx < batch_end; ++idx) {
      if (kill_req_.load(std::memory_order_acquire)) {
        kill.force_arm(schemas::v1::KillSwitchReasonV1::ManualHalt, "ui_emergency_kill");
        sm.transition(app::AppState::Flattening);
        order_manager.flatten_all(account);
        sm.transition(app::AppState::Halted);
        push_event_("error", "Flattened all positions -> HALTED");
        tripped = true;
        break;
      }

      const auto& t = ticks[idx];
      clock.set(t.at_ns);
      if (simulator.tick(t)) {
        bus.drain([&](core::Event& ev) {
          std::visit(
              [&](auto&& e) {
                using T = std::decay_t<decltype(e)>;
                if constexpr (std::is_same_v<T, schemas::v1::FillV1>) {
                  if (const auto sit = strategies.find(e.asset_base); sit != strategies.end()) {
                    sit->second->on_fill(e);
                  }
                } else if constexpr (std::is_same_v<T, schemas::v1::PositionUpdateV1>) {
                  if (const auto sit = strategies.find(e.asset_base); sit != strategies.end()) {
                    sit->second->on_position(e);
                  }
                  if (e.quantity_nano == 0 && e.realized_pnl_micro != 0) {
                    engine.record_trade_outcome(e.realized_pnl_micro > 0, e.at_ns);
                  }
                }
              },
              ev);
        });
      }

      latest_prices[t.base] = t.mark_micro;
      auto& st = snap.asset(t.base);
      st.push(t.mark_micro, t.at_ns);
      st.bid = t.mark_micro;
      st.ask = t.mark_micro;

      const auto m = account.fast_metrics();
      snap.at_ns = t.at_ns;
      snap.equity = m.equity;
      snap.overall_headroom =
          std::max<core::Money>(m.equity - rules.dd_floor_from(m.high_water_mark), 0);
      snap.daily_headroom =
          std::max<core::Money>(m.equity - rules.daily_floor_from(engine.daily_snapshot()), 0);

      if (t.at_ns >= next_day_ns) {
        engine.set_daily_snapshot(m.equity);
        next_day_ns = core::Clock::next_utc_midnight_ns(t.at_ns);
      }

      auto trip = kill.check_floating_values(m.equity, m.high_water_mark, rules);
      if (!trip) trip = kill.check_daily_values(m.equity, rules, engine.daily_snapshot());
      if (trip) {
        sm.transition(app::AppState::Flattening);
        order_manager.flatten_all(account);
        sm.transition(app::AppState::Halted);
        push_event_("error", "KillSwitch tripped (" + trip->detail + ") -> HALTED");
        tripped = true;
        break;
      }

      const auto sit = strategies.find(t.base);
      if (sit != strategies.end() && !account.has_open_position(t.base)) {
        if (auto intent = sit->second->on_market(snap)) {
          if (intent->intent_uuid.empty()) intent->intent_uuid = ulid.next();
          auto d = engine.evaluate(*intent);
          if (d.outcome != schemas::v1::RiskOutcomeV1::Reject && d.command.has_value()) {
            ++orders_sent;
            order_manager.execute(*d.command);
          }
        }
      }
    }

    const core::Price last_px = ticks[idx > 0 ? idx - 1 : 0].mark_micro;
    publish_telemetry(idx, last_px);
    if (tripped) break;
    if (delay_ms > 0 && idx < ticks.size() && !stop_req_.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }
  }

  journal.commit_batch();
  for (auto& [_, strat] : strategies) {
    strat->on_shutdown();
  }
  publish_telemetry(idx, ticks[idx > 0 ? idx - 1 : 0].mark_micro);
  push_event_("info", "Sim session finished (" + std::to_string(idx) + " ticks, state=" +
                          app::to_string(sm.state()) + ")");
  running_.store(false, std::memory_order_release);
}

#ifdef QUICKTRADE_HAS_HYPERLIQUID
void SessionController::run_hl_loop_(StartSessionRequest req,
                                     std::string params_path,
                                     std::string priv_hex) {
  auto signer = venue::HyperliquidSigner::from_hex_key(priv_hex);
  if (!signer.has_value()) {
    push_event_("error", "Invalid private key: " + signer.error().message);
    running_.store(false, std::memory_order_release);
    return;
  }

  venue::CurlHttpTransport http;
  core::SystemClock clock;
  venue::HyperliquidConfig hl_cfg;
  hl_cfg.mainnet = req.mainnet;
  hl_cfg.allow_mainnet = allow_mainnet_;
  hl_cfg.dry_run = req.dry_run;
  hl_cfg.account_address = env_or_empty("HYPERLIQUID_ACCOUNT_ADDRESS");
  hl_cfg.vault_address = env_or_empty("HYPERLIQUID_VAULT_ADDRESS");

  auto exec_res = venue::HyperliquidExecutor::create(hl_cfg, std::move(*signer), http, clock);
  if (!exec_res.has_value()) {
    push_event_("error", exec_res.error().message);
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_.app_state = "HALTED";
    tel_.error_msg = exec_res.error().message;
    ++telemetry_version_;
    running_.store(false, std::memory_order_release);
    return;
  }
  auto& exec = **exec_res;

  app::StateMachine sm;
  sm.transition(app::AppState::Reconciling);
  {
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_.app_state = "RECONCILING";
    ++telemetry_version_;
  }

  account::Account account(/*thread_safe=*/true);
  auto meta_n = exec.refresh_meta();
  auto init_mids = exec.fetch_all_mids();
  auto init_ch = exec.fetch_clearinghouse_state(account);
  if (!meta_n.has_value() || !init_mids.has_value() || !init_ch.has_value()) {
    const std::string err = !meta_n.has_value()    ? meta_n.error().message
                            : !init_mids.has_value() ? init_mids.error().message
                                                     : init_ch.error().message;
    sm.transition(app::AppState::Halted);
    push_event_("error", "Initial Hyperliquid reconcile failed: " + err);
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_.app_state = "HALTED";
    tel_.error_msg = err;
    ++telemetry_version_;
    running_.store(false, std::memory_order_release);
    return;
  }

  const auto coins = resolve_assets(req);
  bool shadow_eq = false;
  if (account.equity() <= 0 && req.dry_run) {
    shadow_eq = true;
    account.apply_account_update(cfg_.rules.initial_balance, 0, 0, 0, cfg_.rules.initial_balance);
  }

  account::ChallengeRules rules;
  rules.initial_balance = account.equity() > 0 ? account.equity() : cfg_.rules.initial_balance;
  rules.profit_target_abs = cfg_.rules.profit_target;
  rules.max_overall_dd_abs = std::min(cfg_.rules.max_overall_dd, rules.initial_balance);
  rules.max_daily_loss_abs = std::min(cfg_.rules.max_daily_loss, rules.initial_balance);
  rules.drawdown_type = "static";

  core::Ulid ulid{static_cast<std::uint64_t>(clock.now_ns())};
  risk::RateLimiter rate(cfg_.limits.normal_rate_per_min,
                         cfg_.limits.reserved_rate_per_min, clock);
  risk::LeverageCap lev(cfg_.limits.max_leverage_btc_eth,
                        cfg_.limits.max_leverage_other_crypto);
  risk::SizingPolicy sizing(risk::SizingPolicy::Caps{
      .max_risk_per_trade_bps = cfg_.limits.max_risk_per_trade_bps,
      .max_daily_headroom_use_bps = cfg_.limits.max_daily_headroom_use_bps,
      .max_overall_headroom_use_bps = cfg_.limits.max_overall_headroom_use_bps,
      .drawdown_throttle_start_bps = cfg_.limits.drawdown_throttle_start_bps,
      .drawdown_min_scale_bps = cfg_.limits.drawdown_min_scale_bps,
  });
  risk::KillSwitch kill(
      risk::KillSwitch::Tunables{
          .floating_loss_trip_bps = cfg_.limits.floating_loss_trip_bps,
          .daily_loss_trip_bps = cfg_.limits.daily_loss_trip_bps,
          .ws_blind_mode_after_ms = cfg_.limits.ws_blind_mode_after_ms,
      },
      clock);

  const std::string secret =
      cfg_.hmac_secret.empty() ? ("hl-ctrl-" + ulid.next()) : cfg_.hmac_secret;
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock, secret,
                          {.max_slippage_bps = cfg_.limits.slippage_buffer_bps,
                           .command_ttl_ms = 5000,
                           .round_trip_cost_bps = cfg_.limits.round_trip_cost_bps,
                           .max_open_positions = cfg_.limits.max_open_positions,
                           .max_portfolio_open_risk_bps = cfg_.limits.max_portfolio_open_risk_bps,
                           .loss_streak_trigger = cfg_.limits.loss_streak_trigger,
                           .loss_streak_cooldown_s = cfg_.limits.loss_streak_cooldown_s});
  engine.set_daily_snapshot(account.equity());

  persist::Journal journal(req.dry_run ? ":memory:" : cfg_.paths.journal_path);
  const core::Nanos boot_ns = clock.now_ns();
  const auto wal = journal.reconstruct_state(boot_ns);
  if (wal.max_hwm_micro > 0) account.raise_high_water_mark(wal.max_hwm_micro);
  if (wal.daily_reset_matches_utc_day(boot_ns) && wal.last_daily_reset->equity > 0) {
    engine.set_daily_snapshot(wal.last_daily_reset->equity);
  } else {
    const auto as = account.snapshot();
    journal.write_snapshot({boot_ns, as.balance, as.unrealized_pnl, as.isolated_margin,
                            as.equity, as.high_water_mark, "daily_reset"});
  }
  engine.restore_loss_streak(wal.consecutive_losses, wal.last_loss_ns);

  risk::TrailingStopTracker trail(risk::TrailingStopTracker::Config{
      .breakeven_trigger_r_bps = cfg_.limits.breakeven_trigger_r_bps,
      .trail_distance_r_bps = cfg_.limits.trail_distance_r_bps,
      .round_trip_cost_bps = cfg_.limits.round_trip_cost_bps,
      .min_amend_bps = 10,
  });
  if (auto blob = journal.get_strategy_state("trailing_stops"); blob.has_value()) {
    (void)trail.deserialize_json(*blob);
  }
  exec::OrderManager order_manager(exec, journal, sm, clock, secret);
  order_manager.retry_unresolved();

  std::unordered_map<std::string, std::unique_ptr<strategy::Strategy>> strategies;
  bool all_strategies_loaded = true;
  for (const auto& coin : coins) {
    auto s = strategy::load_strategy(req.strategy, params_path, coin);
    if (!s) {
      all_strategies_loaded = false;
      break;
    }
    strategies.emplace(coin, std::move(s));
  }

  app::Preflight preflight;
  std::string missing_coin;
  preflight.add("assets_in_meta", [&] {
    for (const auto& coin : coins) {
      if (!exec.asset_meta(coin).has_value()) {
        missing_coin = coin;
        return false;
      }
    }
    return true;
  });
  preflight.add("equity_positive", [&] { return account.equity() > 0; });
  preflight.add("strategies_loaded", [&] { return all_strategies_loaded && !strategies.empty(); });
  if (auto fail = preflight.run()) {
    sm.transition(app::AppState::Halted);
    const std::string detail = missing_coin.empty() ? fail->gate : (fail->gate + " (" + missing_coin + ")");
    push_event_("error", "Preflight failed: " + detail);
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_.app_state = "HALTED";
    tel_.error_msg = "preflight failed: " + detail;
    ++telemetry_version_;
    running_.store(false, std::memory_order_release);
    return;
  }

  sm.transition(app::AppState::Live);
  std::map<std::string, core::Price> latest_prices;
  for (const auto& coin : coins) {
    if (const auto it = init_mids->find(coin); it != init_mids->end()) {
      latest_prices[coin] = it->second;
    }
  }
  core::Price last_px =
      latest_prices.count(coins.front()) ? latest_prices[coins.front()] : 0;

  auto sync_tel = [&](std::uint64_t ticks_cnt, bool ws_up, std::uint64_t reconnects,
                      int orders_sent, int fills_cnt) {
    const auto asnap = account.snapshot();
    const auto positions = account.open_positions();
    const core::Price primary_px =
        latest_prices.count(coins.front()) ? latest_prices[coins.front()] : last_px;
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_.app_state = app::to_string(sm.state());
    tel_.kill_switch_armed = kill.armed();
    if (kill.armed()) tel_.kill_reason = kill.reason();
    tel_.ws_connected = ws_up;
    tel_.ws_reconnects = reconnects;
    tel_.ticks = ticks_cnt;
    tel_.orders_sent = orders_sent;
    tel_.fills = fills_cnt;
    if (tel_.initial_equity_micro == 0) tel_.initial_equity_micro = asnap.equity;
    tel_.equity_micro = asnap.equity;
    tel_.balance_micro = asnap.balance;
    tel_.hwm_micro = asnap.high_water_mark;
    tel_.max_dd_micro = std::max(tel_.max_dd_micro, asnap.high_water_mark - asnap.equity);
    tel_.last_price_micro = primary_px;
    tel_.asset_prices_micro = latest_prices;
    tel_.open_positions.clear();
    for (const auto& p : positions) {
      tel_.open_positions.push_back({p.asset.base, std::string(core::to_string(p.side)),
                                     p.quantity, p.entry_price, p.mark_price, p.unrealized_pnl});
    }
    record_equity_point_(ticks_cnt, asnap.equity, primary_px);
    ++telemetry_version_;
  };

  sync_tel(0, false, 0, 0, 0);
  push_event_("ok", "Hyperliquid LIVE (" + std::string(req.mainnet ? "MAINNET" : "TESTNET") +
                        (req.dry_run ? " DRY-RUN" : "") + ", " + join_csv(coins) + ", equity=$" +
                        core::format_money_micro(account.equity()) + ")");

  venue::TlsWsTransport ws;
  core::EventBus bus;
  venue::HyperliquidWsConfig wcfg;
  wcfg.mainnet = req.mainnet;
  wcfg.asset_filters = coins;
  wcfg.user_address = exec.user_address();
  venue::HyperliquidWsFeed feed(wcfg, ws, bus, clock);
  feed.start();

  strategy::MarketSnapshot snap;
  bool ws_up = false;
  bool need_reconcile = false;
  bool halted = false;
  int clean_reconciles = 0;
  std::uint64_t ticks_cnt = 0;
  int orders_sent = 0;
  int fills_cnt = 0;
  core::Nanos last_tick_ns = clock.now_ns();
  core::Nanos last_rec_ns = last_tick_ns;
  core::Nanos next_day_ns = core::Clock::next_utc_midnight_ns(last_tick_ns);

  while (!halted && !stop_req_.load(std::memory_order_acquire)) {
    if (kill_req_.load(std::memory_order_acquire)) {
      kill.force_arm(schemas::v1::KillSwitchReasonV1::ManualHalt, "ui_emergency_kill");
      sm.transition(app::AppState::Flattening);
      order_manager.flatten_all(account);
      sm.transition(app::AppState::Halted);
      push_event_("error", "Emergency flatten submitted -> HALTED");
      halted = true;
      break;
    }

    bool batch_dirty = false;
    bus.wait_and_drain(
        [&](core::Event& ev) {
          if (halted) return;
          std::visit(
              [&](auto&& e) {
                using T = std::decay_t<decltype(e)>;
                if constexpr (std::is_same_v<T, schemas::v1::WsStatusV1>) {
                  ws_up = e.connected;
                  batch_dirty = true;
                  if (!e.connected) {
                    clean_reconciles = 0;
                    if (sm.state() == app::AppState::Live) {
                      sm.transition(app::AppState::Blind);
                      push_event_("warn", "WebSocket disconnected -> BLIND");
                    }
                  } else {
                    last_tick_ns = clock.now_ns();
                    need_reconcile = true;
                    push_event_("ok", "WebSocket connected (" + feed.url() + ")");
                  }
                } else if constexpr (std::is_same_v<T, schemas::v1::FillV1>) {
                  ++fills_cnt;
                  batch_dirty = true;
                  if (const auto sit = strategies.find(e.asset_base); sit != strategies.end()) {
                    sit->second->on_fill(e);
                  }
                  need_reconcile = true;
                  push_event_("ok", "Fill: " + e.side + " " + e.asset_base + " " +
                                        core::format_qty_nano(e.quantity_nano) + " @ $" +
                                        core::format_price_micro(e.price_micro));
                } else if constexpr (std::is_same_v<T, schemas::v1::OrderUpdateV1>) {
                  if (e.reduce_only && e.oid > 0 && e.status == "open") {
                    if (const auto ts = trail.get(e.asset_base); ts.has_value()) {
                      if (ts->sl_cloid.empty() || e.cloid == ts->sl_cloid) {
                        trail.set_sl_oid(e.asset_base, e.oid, e.cloid);
                      }
                    }
                  }
                  if (e.status == "filled" || e.status == "triggered" ||
                      e.status == "canceled" || e.status == "rejected") {
                    need_reconcile = true;
                    batch_dirty = true;
                    push_event_("info", "Order " + e.asset_base + " " + e.status +
                                            " (oid=" + std::to_string(e.oid) + ")");
                  }
                } else if constexpr (std::is_same_v<T, schemas::v1::TickV1>) {
                  exec.update_mid(e.base, e.mark_micro, e.at_ns);
                  if (const auto sit = strategies.find(e.base); sit != strategies.end()) {
                    latest_prices[e.base] = e.mark_micro;
                    if (e.base == coins.front()) last_px = e.mark_micro;
                    last_tick_ns = e.at_ns;
                    ++ticks_cnt;
                    auto& st = snap.asset(e.base);
                    st.push(e.mark_micro, e.at_ns);
                    st.bid = e.mark_micro;
                    st.ask = e.mark_micro;

                    const auto m = account.fast_metrics();
                    snap.at_ns = e.at_ns;
                    snap.equity = m.equity;
                    snap.overall_headroom =
                        std::max<core::Money>(m.equity - rules.dd_floor_from(m.high_water_mark), 0);
                    snap.daily_headroom =
                        std::max<core::Money>(m.equity - rules.daily_floor_from(engine.daily_snapshot()), 0);

                    if (e.at_ns >= next_day_ns) {
                      engine.set_daily_snapshot(m.equity);
                      next_day_ns = core::Clock::next_utc_midnight_ns(e.at_ns);
                    }

                    if (sm.allows_new_entries()) {
                      if (const auto new_stop = trail.evaluate_mark(e.base, e.mark_micro);
                          new_stop.has_value()) {
                        if (const auto ts = trail.get(e.base); ts.has_value()) {
                          auto ares = exec.amend_stop_loss(
                              e.base, ts->side, ts->quantity_nano, *new_stop,
                              ts->sl_oid > 0 ? std::optional<std::uint64_t>{ts->sl_oid}
                                             : std::nullopt,
                              ts->sl_cloid);
                          if (ares.has_value()) {
                            trail.confirm_stop_amended(e.base, *new_stop, *ares);
                            account.set_position_stop(e.base, *new_stop);
                            journal.put_strategy_state("trailing_stops", trail.serialize_json(),
                                                       e.at_ns);
                            push_event_("ok", "SL trailed " + e.base + " -> $" +
                                                  core::format_price_micro(*new_stop));
                          }
                        }
                      }
                    }

                    if (sm.allows_new_entries() && !account.has_open_position(e.base)) {
                      if (auto intent = sit->second->on_market(snap)) {
                        if (intent->intent_uuid.empty()) intent->intent_uuid = ulid.next();
                        auto d = engine.evaluate(*intent);
                        if (d.outcome != schemas::v1::RiskOutcomeV1::Reject &&
                            d.command.has_value()) {
                          ++orders_sent;
                          const auto& cmd = *d.command;
                          const auto rep = order_manager.execute(cmd);
                          if (rep.status == schemas::v1::ExecutionStatusV1::Filled ||
                              rep.status == schemas::v1::ExecutionStatusV1::PartiallyFilled) {
                            const auto pside = (cmd.position_side == "short")
                                                   ? core::PositionSide::Short
                                                   : core::PositionSide::Long;
                            const core::Price epx = rep.average_fill_price_micro > 0
                                                        ? rep.average_fill_price_micro
                                                        : e.mark_micro;
                            const std::string cl =
                                (cmd.stop_intent_id.has_value() && !cmd.stop_intent_id->empty())
                                    ? venue::cloid_from_id(*cmd.stop_intent_id)
                                    : std::string{};
                            trail.register_position(e.base, pside, rep.filled_quantity_nano, epx,
                                                    cmd.stop_trigger_price_micro.value_or(0), 0, cl);
                            if (cmd.stop_trigger_price_micro.has_value()) {
                              account.set_position_stop(e.base, *cmd.stop_trigger_price_micro);
                            }
                            journal.put_strategy_state("trailing_stops", trail.serialize_json(),
                                                       e.at_ns);
                          }
                          push_event_("info", "Order submitted " + e.base + " (" + rep.detail + ")");
                          need_reconcile = true;
                        }
                      }
                    }
                    batch_dirty = true;
                    if (shadow_eq && ws_up && sm.state() == app::AppState::Blind) {
                      sm.transition(app::AppState::Live);
                      push_event_("ok", "WS ticks resumed -> recovered BLIND -> LIVE");
                    }
                  }
                }
              },
              ev);
        },
        std::chrono::milliseconds(100));

    if (batch_dirty) {
      sync_tel(ticks_cnt, ws_up, feed.reconnects(), orders_sent, fills_cnt);
    }

    const core::Nanos now_ns = clock.now_ns();
    const core::Nanos silence_ms = (now_ns - last_tick_ns) / 1'000'000LL;
    if (silence_ms >= cfg_.limits.ws_blind_mode_after_ms &&
        sm.state() == app::AppState::Live) {
      clean_reconciles = 0;
      sm.transition(app::AppState::Blind);
      push_event_("warn", "WS feed silent for " + std::to_string(silence_ms) + " ms -> BLIND");
      sync_tel(ticks_cnt, ws_up, feed.reconnects(), orders_sent, fills_cnt);
    }
    if (!shadow_eq && (need_reconcile || (now_ns - last_rec_ns) >= 10'000'000'000LL)) {
      need_reconcile = false;
      last_rec_ns = now_ns;
      if (exec.fetch_clearinghouse_state(account).has_value()) {
        ++clean_reconciles;
        const core::Nanos cur_silence_ms = (clock.now_ns() - last_tick_ns) / 1'000'000LL;
        if (ws_up && cur_silence_ms < cfg_.limits.ws_blind_mode_after_ms &&
            sm.state() == app::AppState::Blind && clean_reconciles >= 2) {
          sm.transition(app::AppState::Live);
          push_event_("ok", "Reconcile clean -> recovered BLIND -> LIVE");
        }
        const auto m = account.fast_metrics();
        auto trip = kill.check_floating_values(m.equity, m.high_water_mark, rules);
        if (!trip) trip = kill.check_daily_values(m.equity, rules, engine.daily_snapshot());
        if (trip) {
          sm.transition(app::AppState::Flattening);
          order_manager.flatten_all(account);
          sm.transition(app::AppState::Halted);
          push_event_("error", "KillSwitch tripped (" + trip->detail + ") -> HALTED");
          halted = true;
        }
        sync_tel(ticks_cnt, ws_up, feed.reconnects(), orders_sent, fills_cnt);
      } else {
        clean_reconciles = 0;
      }
    }
  }

  feed.stop();
  for (auto& [_, strat] : strategies) {
    strat->on_shutdown();
  }
  sync_tel(ticks_cnt, false, feed.reconnects(), orders_sent, fills_cnt);
  push_event_("info", "Hyperliquid session stopped (state=" +
                          std::string(app::to_string(sm.state())) + ")");
  running_.store(false, std::memory_order_release);
}
#endif

nlohmann::json SessionController::build_status_json_locked_(bool is_running) const {
  nlohmann::json pos_arr = nlohmann::json::array();
  for (const auto& p : tel_.open_positions) {
    pos_arr.push_back({
        {"asset", p.asset},
        {"side", p.side},
        {"qty", core::format_qty_nano(p.qty_nano)},
        {"entry_usd", micro_to_usd(p.entry_micro)},
        {"mark_usd", micro_to_usd(p.mark_micro)},
        {"upnl_usd", micro_to_usd(p.upnl_micro)},
    });
  }
  nlohmann::json hist = nlohmann::json::array();
  for (const auto& pt : tel_.equity_history) {
    hist.push_back({{"t", pt.tick}, {"eq", pt.equity_usd}, {"px", pt.price_usd}});
  }
  nlohmann::json evs = nlohmann::json::array();
  for (const auto& e : tel_.recent_events) {
    evs.push_back({{"ts", e.ts_s}, {"level", e.level}, {"msg", e.msg}});
  }
  nlohmann::json px_map = nlohmann::json::object();
  for (const auto& [sym, px] : tel_.asset_prices_micro) {
    px_map[sym] = micro_to_usd(px);
  }
  return {
      {"ok", true},
      {"running", is_running},
      {"mode", tel_.mode},
      {"strategy", tel_.strategy},
      {"asset", tel_.asset},
      {"assets", tel_.assets},
      {"asset_prices", std::move(px_map)},
      {"dry_run", tel_.dry_run},
      {"mainnet", tel_.mainnet},
      {"mainnet_allowed", allow_mainnet_},
      {"app_state", tel_.app_state},
      {"kill_switch_armed", tel_.kill_switch_armed},
      {"kill_reason", tel_.kill_reason},
      {"ws_connected", tel_.ws_connected},
      {"ws_reconnects", tel_.ws_reconnects},
      {"ticks", tel_.ticks},
      {"total_ticks", tel_.total_ticks},
      {"orders_sent", tel_.orders_sent},
      {"fills", tel_.fills},
      {"closes", tel_.closes},
      {"wins", tel_.wins},
      {"losses", tel_.losses},
      {"breakeven_moves", tel_.breakeven_moves},
      {"initial_equity_usd", micro_to_usd(tel_.initial_equity_micro)},
      {"equity_usd", micro_to_usd(tel_.equity_micro)},
      {"balance_usd", micro_to_usd(tel_.balance_micro)},
      {"hwm_usd", micro_to_usd(tel_.hwm_micro)},
      {"max_dd_usd", micro_to_usd(tel_.max_dd_micro)},
      {"net_pnl_usd", micro_to_usd(tel_.equity_micro - tel_.initial_equity_micro)},
      {"last_price_usd", micro_to_usd(tel_.last_price_micro)},
      {"error", tel_.error_msg},
      {"open_positions", std::move(pos_arr)},
      {"equity_history", std::move(hist)},
      {"recent_events", std::move(evs)},
  };
}

nlohmann::json SessionController::status_json() const {
  std::lock_guard<std::mutex> sl(state_mu_);
  return build_status_json_locked_(running_.load(std::memory_order_acquire));
}

std::string SessionController::status_json_string() const {
  std::lock_guard<std::mutex> sl(state_mu_);
  const bool cur_running = running_.load(std::memory_order_acquire);
  if (cached_status_version_ != telemetry_version_ || cached_status_running_ != cur_running) {
    cached_status_json_ = build_status_json_locked_(cur_running).dump();
    cached_status_version_ = telemetry_version_;
    cached_status_running_ = cur_running;
  }
  return cached_status_json_;
}

nlohmann::json SessionController::strategies_json() const {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& s : cfg_.strategies) {
    arr.push_back({{"name", s.name}, {"params_path", s.params_path}, {"enabled", s.enabled}});
  }
#ifdef QUICKTRADE_HAS_HYPERLIQUID
  const bool hl_compiled = true;
#else
  const bool hl_compiled = false;
#endif
  return {
      {"ok", true},
      {"strategies", std::move(arr)},
      {"hyperliquid_compiled", hl_compiled},
      {"hyperliquid_key_configured", !env_or_empty("HYPERLIQUID_PRIVATE_KEY").empty()},
      {"mainnet_allowed", allow_mainnet_},
  };
}

nlohmann::json SessionController::run_quick_benchmark() const {
  using Clock = std::chrono::steady_clock;
  constexpr int kBenchTicks = 50'000;
  auto ticks = app::SimRunner::make_synthetic_ticks(kBenchTicks, 7);
  nlohmann::json rows = nlohmann::json::array();
  for (const auto& s : cfg_.strategies) {
    const auto t0 = Clock::now();
    app::SimRunner runner(cfg_, {.strategy_name = s.name,
                                 .params_path = s.params_path,
                                 .journal_path = ":memory:",
                                 .close_at_end = true});
    const auto sum = runner.run_ticks(ticks);
    const double ms =
        static_cast<double>(
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count()) /
        1000.0;
    const double tps_m = (ms > 0.0) ? ((static_cast<double>(kBenchTicks) / ms) / 1000.0) : 0.0;
    rows.push_back({
        {"strategy", s.name},
        {"ticks", kBenchTicks},
        {"ms", ms},
        {"m_ticks_per_sec", tps_m},
        {"ns_per_tick", (ms * 1e6) / kBenchTicks},
        {"trades", sum.intents_approved},
        {"net_pnl_usd", micro_to_usd(sum.net_pnl_micro())},
    });
  }
  return {{"ok", true}, {"results", std::move(rows)}};
}

nlohmann::json SessionController::run_hl_info_check() const {
#ifdef QUICKTRADE_HAS_HYPERLIQUID
  venue::CurlHttpTransport http;
  auto info = venue::HyperliquidExecutor::fetch_public_market_info(http, /*mainnet=*/false);
  if (!info.has_value()) {
    return {{"ok", false}, {"error", info.error().message}};
  }
  nlohmann::json coins = nlohmann::json::array();
  for (const char* sym : {"BTC", "ETH", "SOL"}) {
    const auto mit = info->meta.find(sym);
    const auto pit = info->mids.find(sym);
    if (mit != info->meta.end() && pit != info->mids.end()) {
      coins.push_back({
          {"coin", sym},
          {"asset_id", mit->second.asset_index},
          {"sz_decimals", mit->second.sz_decimals},
          {"max_leverage", mit->second.max_leverage},
          {"mid_usd", micro_to_usd(pit->second)},
      });
    }
  }
  return {
      {"ok", true},
      {"network", "TESTNET"},
      {"endpoint", info->base_url + "/info"},
      {"universe_assets", info->meta.size()},
      {"live_mids", info->mids.size()},
      {"coins", std::move(coins)},
  };
#else
  return {{"ok", false}, {"error", "Hyperliquid support not compiled"}};
#endif
}

HttpReply SessionController::handle_request(const HttpRequest& req,
                                            std::string_view dashboard_html) {
  if (req.method == "GET" && (req.path == "/" || req.path == "/index.html")) {
    return HttpReply::html(200, std::string(dashboard_html));
  }
  if (req.method == "GET" && req.path == "/api/status") {
    return HttpReply::json(200, status_json_string());
  }
  if (req.method == "GET" && req.path == "/api/strategies") {
    return HttpReply::json(200, strategies_json().dump());
  }
  if (req.method == "GET" && req.path == "/api/hl-check") {
    auto res = run_hl_info_check();
    return HttpReply::json(res.value("ok", false) ? 200 : 502, res.dump());
  }
  if (req.method == "POST" && req.path == "/api/bench") {
    return HttpReply::json(200, run_quick_benchmark().dump());
  }
  if (req.method == "POST" && req.path == "/api/start") {
    StartSessionRequest sreq;
    if (!req.body.empty()) {
      try {
        const auto j = nlohmann::json::parse(req.body);
        sreq.mode = j.value("mode", sreq.mode);
        sreq.strategy = j.value("strategy", sreq.strategy);
        sreq.asset = j.value("asset", sreq.asset);
        if (j.contains("assets") && j["assets"].is_array()) {
          for (const auto& item : j["assets"]) {
            if (item.is_string()) sreq.assets.push_back(item.get<std::string>());
          }
        }
        sreq.dry_run = j.value("dry_run", sreq.dry_run);
        sreq.mainnet = j.value("mainnet", sreq.mainnet);
        sreq.ticks = j.value("ticks", sreq.ticks);
        sreq.seed = j.value("seed", sreq.seed);
        sreq.ticks_per_step = j.value("ticks_per_step", sreq.ticks_per_step);
        sreq.step_delay_ms = j.value("step_delay_ms", sreq.step_delay_ms);
      } catch (const std::exception& e) {
        return HttpReply::error(400, std::string("invalid JSON body: ") + e.what());
      }
    }
    auto res = start_session(sreq);
    if (!res.has_value()) {
      const int code = (res.error().code == core::Error::Code::StateError) ? 403 : 400;
      return HttpReply::error(code, res.error().message);
    }
    return HttpReply::json(200, status_json_string());
  }
  if (req.method == "POST" && req.path == "/api/stop") {
    stop_session();
    return HttpReply::json(200, status_json_string());
  }
  if (req.method == "POST" && req.path == "/api/kill") {
    kill_and_flatten("ui_emergency_kill");
    return HttpReply::json(200, status_json_string());
  }
  return HttpReply::error(404, "route not found: " + req.path);
}

}  // namespace quicktrade::control
