#include "propr/venue/hyperliquid_runner.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>

#include "propr/account/account.h"
#include "propr/account/challenge_rules.h"
#include "propr/app/preflight.h"
#include "propr/app/state_machine.h"
#include "propr/core/clock.h"
#include "propr/core/decimal.h"
#include "propr/core/ulid.h"
#include "propr/exec/order_manager.h"
#include "propr/log/logger.h"
#include "propr/persist/journal.h"
#include "propr/risk/kill_switch.h"
#include "propr/risk/leverage_cap.h"
#include "propr/risk/rate_limiter.h"
#include "propr/risk/risk_engine.h"
#include "propr/risk/sizing_policy.h"
#include "propr/strategy/market_snapshot.h"
#include "propr/strategy/strategy.h"
#include "propr/venue/http_transport.h"
#include "propr/venue/hyperliquid_crypto.h"
#include "propr/venue/hyperliquid_executor.h"

namespace propr::venue {

namespace {

std::atomic<bool> g_stop_requested{false};

void handle_signal(int /*sig*/) {
  g_stop_requested.store(true, std::memory_order_release);
}

std::string env_or_empty(const char* name) {
  const char* v = std::getenv(name);
  return v ? std::string(v) : std::string{};
}

bool env_truthy(const char* name) {
  const std::string v = env_or_empty(name);
  return v == "1" || v == "true" || v == "TRUE" || v == "yes" || v == "YES";
}

void sleep_interruptible_ms(int total_ms) {
  constexpr int kSliceMs = 50;
  int rem = std::max(0, total_ms);
  while (rem > 0 && !g_stop_requested.load(std::memory_order_acquire)) {
    const int step = std::min(rem, kSliceMs);
    std::this_thread::sleep_for(std::chrono::milliseconds(step));
    rem -= step;
  }
}

}  // namespace

HyperliquidRunner::HyperliquidRunner(config::RuntimeConfig cfg, Config rc)
    : cfg_(std::move(cfg)), rc_(std::move(rc)) {}

int HyperliquidRunner::run_info_check(bool mainnet) {
  CurlHttpTransport http;
  auto info = HyperliquidExecutor::fetch_public_market_info(http, mainnet);
  if (!info.has_value()) {
    std::cerr << "hyperliquid info check failed: " << info.error().message << "\n";
    return 1;
  }

  std::cout << "--- hyperliquid info check ---\n"
            << "network: " << (mainnet ? "MAINNET" : "TESTNET") << "\n"
            << "endpoint: " << info->base_url << "/info\n"
            << "universe_assets: " << info->meta.size() << "\n"
            << "live_mids: " << info->mids.size() << "\n";

  for (const char* coin : {"BTC", "ETH", "SOL"}) {
    const auto mit = info->meta.find(coin);
    const auto pit = info->mids.find(coin);
    if (mit != info->meta.end() && pit != info->mids.end()) {
      std::cout << "  " << std::left << std::setw(5) << coin
                << " asset_id=" << std::setw(3) << mit->second.asset_index
                << " szDecimals=" << mit->second.sz_decimals
                << " maxLev=" << mit->second.max_leverage << "x"
                << " mid=$" << core::format_price_micro(pit->second) << "\n";
    }
  }
  return 0;
}

int HyperliquidRunner::run() {
  const bool allow_mainnet = rc_.allow_mainnet || env_truthy("PROPR_ALLOW_MAINNET");
  if (rc_.mainnet && !allow_mainnet) {
    std::cerr << "ERROR: mainnet execution blocked. Pass BOTH --mainnet AND "
                 "--i-understand-mainnet (or set PROPR_ALLOW_MAINNET=1) to enable mainnet.\n";
    return 2;
  }

  const std::string priv_hex = env_or_empty("HYPERLIQUID_PRIVATE_KEY");
  if (priv_hex.empty()) {
    std::cerr << "ERROR: HYPERLIQUID_PRIVATE_KEY environment variable is required.\n"
                 "       Use --hl-info-check for a read-only testnet check without a key.\n";
    return 2;
  }

  auto signer = HyperliquidSigner::from_hex_key(priv_hex);
  if (!signer.has_value()) {
    std::cerr << "ERROR: invalid HYPERLIQUID_PRIVATE_KEY: " << signer.error().message << "\n";
    return 2;
  }

  CurlHttpTransport http;
  core::SystemClock clock;

  HyperliquidConfig hl_cfg;
  hl_cfg.mainnet = rc_.mainnet;
  hl_cfg.allow_mainnet = allow_mainnet;
  hl_cfg.dry_run = rc_.dry_run;
  hl_cfg.account_address = env_or_empty("HYPERLIQUID_ACCOUNT_ADDRESS");
  hl_cfg.vault_address = env_or_empty("HYPERLIQUID_VAULT_ADDRESS");

  auto exec_res = HyperliquidExecutor::create(hl_cfg, std::move(*signer), http, clock);
  if (!exec_res.has_value()) {
    std::cerr << "ERROR: failed to initialize HyperliquidExecutor: "
              << exec_res.error().message << "\n";
    return 2;
  }
  auto& exec = **exec_res;

  const auto default_entry = std::find_if(
      cfg_.strategies.begin(), cfg_.strategies.end(),
      [](const auto& s) { return s.enabled; });
  const std::string strat_name =
      !rc_.strategy_name.empty()
          ? rc_.strategy_name
          : (default_entry != cfg_.strategies.end() ? default_entry->name : "adaptive");
  const std::string params_path =
      !rc_.params_path.empty()
          ? rc_.params_path
          : (default_entry != cfg_.strategies.end() ? default_entry->params_path : "");

  auto strategy = strategy::load_strategy(strat_name, params_path);
  if (!strategy) {
    std::cerr << "ERROR: failed to load strategy '" << strat_name << "'\n";
    return 2;
  }

  std::cout << "--- hyperliquid session ---\n"
            << "network: " << (exec.is_mainnet() ? "MAINNET" : "TESTNET")
            << (exec.is_dry_run() ? " (DRY-RUN)" : " (LIVE)") << "\n"
            << "endpoint: " << exec.base_url() << "\n"
            << "signer: " << exec.signer_address() << "\n"
            << "account: " << exec.user_address() << "\n"
            << "strategy: " << strategy->name() << " (" << rc_.asset << ")\n"
            << "poll_ms: " << std::max(250, rc_.poll_ms) << "\n";

  g_stop_requested.store(false, std::memory_order_release);
  std::signal(SIGINT, handle_signal);
  std::signal(SIGTERM, handle_signal);

  const std::string jpath =
      !rc_.journal_path.empty()
          ? rc_.journal_path
          : (rc_.dry_run ? ":memory:" : cfg_.paths.journal_path);
  persist::Journal journal(jpath);
  account::Account account(/*thread_safe=*/true);

  app::StateMachine sm;
  sm.transition(app::AppState::Reconciling);

  // 1. Reconcile universe metadata, live mids, and clearinghouse state.
  auto meta_n = exec.refresh_meta();
  if (!meta_n.has_value()) {
    std::cerr << "ERROR: initial meta fetch failed: " << meta_n.error().message << "\n";
    sm.transition(app::AppState::Halted);
    return 1;
  }
  auto init_mids = exec.fetch_all_mids();
  if (!init_mids.has_value()) {
    std::cerr << "ERROR: initial allMids fetch failed: " << init_mids.error().message << "\n";
    sm.transition(app::AppState::Halted);
    return 1;
  }
  auto init_state = exec.fetch_clearinghouse_state(account);
  if (!init_state.has_value()) {
    std::cerr << "ERROR: initial clearinghouseState fetch failed: "
              << init_state.error().message << "\n";
    sm.transition(app::AppState::Halted);
    return 1;
  }

  bool dry_run_shadow_equity = false;
  if (account.equity() <= 0 && rc_.dry_run) {
    dry_run_shadow_equity = true;
    account.apply_account_update(cfg_.rules.initial_balance, 0, 0, 0, cfg_.rules.initial_balance);
    PROPR_LOG_WARN("dry_run wallet has $0 testnet equity; using shadow equity=${}",
                   core::format_money_micro(cfg_.rules.initial_balance));
  }

  const core::Money start_equity = account.equity();
  account::ChallengeRules rules;
  rules.initial_balance = start_equity > 0 ? start_equity : cfg_.rules.initial_balance;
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
  });
  risk::KillSwitch kill(
      risk::KillSwitch::Tunables{
          .floating_loss_trip_bps = cfg_.limits.floating_loss_trip_bps,
          .daily_loss_trip_bps = cfg_.limits.daily_loss_trip_bps,
          .ws_blind_mode_after_ms = cfg_.limits.ws_blind_mode_after_ms,
      },
      clock);

  const std::string secret =
      cfg_.hmac_secret.empty() ? ("hl-session-" + ulid.next()) : cfg_.hmac_secret;
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock, secret,
                          {.max_slippage_bps = cfg_.limits.slippage_buffer_bps,
                           .command_ttl_ms = 5000,
                           .round_trip_cost_bps = cfg_.limits.round_trip_cost_bps});
  engine.set_daily_snapshot(account.equity());

  exec::OrderManager order_manager(exec, journal, sm, clock, secret);
  order_manager.retry_unresolved();

  // 2. Preflight green-check gates before entering LIVE.
  app::Preflight preflight;
  preflight.add("asset_in_meta", [&] { return exec.asset_meta(rc_.asset).has_value(); },
                [&] { return "asset not listed in Hyperliquid meta: " + rc_.asset; });
  preflight.add("rules_loaded",
                [&] { return rules.max_overall_dd_abs > 0 && rules.max_daily_loss_abs > 0; });
  preflight.add("equity_positive", [&] { return account.equity() > 0; },
                [&] { return "account equity is $0 (fund testnet wallet or use --dry-run)"; });
  preflight.add("daily_snapshot_present", [&] { return engine.daily_snapshot() > 0; });
  preflight.add("kill_switch_clean", [&] { return !kill.armed(); });

  if (auto fail = preflight.run()) {
    std::cerr << "ERROR: preflight gate '" << fail->gate << "' failed"
              << (fail->detail.empty() ? "" : ": " + fail->detail) << "\n";
    sm.transition(app::AppState::Halted);
    return 1;
  }

  sm.transition(app::AppState::Live);
  std::cout << "state: LIVE | equity=$" << core::format_money_micro(account.equity())
            << " | open_positions=" << init_state->open_positions
            << " | meta_assets=" << *meta_n << "\n";

  // 3. Main polling & risk-gated execution loop.
  const int poll_ms = std::max(250, rc_.poll_ms);
  const int reconcile_every = std::max(1, rc_.reconcile_every);
  strategy::MarketSnapshot snap;
  core::Nanos last_good_tick_ns = clock.now_ns();
  core::Nanos next_day_ns = core::Clock::next_utc_midnight_ns(last_good_tick_ns);
  int consecutive_clean_reconciles = 0;
  int polls = 0;
  int intents_sent = 0;
  int fills = 0;

  while (!g_stop_requested.load(std::memory_order_acquire) &&
         (rc_.max_polls <= 0 || polls < rc_.max_polls)) {
    ++polls;
    const core::Nanos now_ns = clock.now_ns();

    auto mids = exec.fetch_all_mids();
    if (!mids.has_value()) {
      PROPR_LOG_WARN("hyperliquid allMids poll {} failed: {}", polls, mids.error().message);
      consecutive_clean_reconciles = 0;
      const core::Nanos silence_ms = (now_ns - last_good_tick_ns) / 1'000'000LL;
      if (silence_ms >= cfg_.limits.ws_blind_mode_after_ms &&
          sm.state() == app::AppState::Live) {
        PROPR_LOG_ERROR("feed silent for {} ms -> entering BLIND state", silence_ms);
        sm.transition(app::AppState::Blind);
      }
      sleep_interruptible_ms(poll_ms);
      continue;
    }

    last_good_tick_ns = now_ns;
    const auto pit = mids->find(rc_.asset);
    if (pit != mids->end()) {
      auto& st = snap.asset(rc_.asset);
      st.push(pit->second, now_ns);
      st.bid = pit->second;
      st.ask = pit->second;
    }

    // Periodic clearinghouse reconciliation.
    if (!dry_run_shadow_equity && (polls % reconcile_every == 0 || sm.state() == app::AppState::Blind)) {
      auto ch = exec.fetch_clearinghouse_state(account);
      if (ch.has_value()) {
        ++consecutive_clean_reconciles;
        if (sm.state() == app::AppState::Blind && consecutive_clean_reconciles >= 2) {
          PROPR_LOG_INFO("reconcile clean ({}x) -> recovering BLIND -> LIVE",
                         consecutive_clean_reconciles);
          sm.transition(app::AppState::Live);
        }
      } else {
        consecutive_clean_reconciles = 0;
        PROPR_LOG_WARN("clearinghouse reconcile failed: {}", ch.error().message);
      }
    }

    const auto m = account.fast_metrics();
    snap.at_ns = now_ns;
    snap.equity = m.equity;
    snap.overall_headroom =
        std::max<core::Money>(m.equity - rules.dd_floor_from(m.high_water_mark), 0);
    snap.daily_headroom =
        std::max<core::Money>(m.equity - rules.daily_floor_from(engine.daily_snapshot()), 0);

    // UTC midnight daily reset.
    if (now_ns >= next_day_ns) {
      engine.set_daily_snapshot(m.equity);
      next_day_ns = core::Clock::next_utc_midnight_ns(now_ns);
      journal.write_event(now_ns, "daily_reset",
                          R"({"equity_micro":)" + std::to_string(m.equity) + "}");
    }

    // Hard kill-switch evaluation.
    auto trip = kill.check_floating_values(m.equity, m.high_water_mark, rules);
    if (!trip) trip = kill.check_daily_values(m.equity, rules, engine.daily_snapshot());
    if (trip) {
      PROPR_LOG_ERROR("KILL SWITCH TRIPPED ({}) -> FLATTENING", trip->detail);
      journal.write_event(trip->at_ns, "kill_switch_trip",
                          R"({"detail":")" + trip->detail + R"("})");
      sm.transition(app::AppState::Flattening);
      order_manager.flatten_all(account);
      sm.transition(app::AppState::Halted);
      break;
    }

    // Strategy evaluation -> RiskEngine -> OrderManager -> HyperliquidExecutor.
    if (sm.allows_new_entries() && !account.has_open_position(rc_.asset)) {
      if (auto intent = strategy->on_market(snap)) {
        if (intent->intent_uuid.empty()) intent->intent_uuid = ulid.next();
        auto decision = engine.evaluate(*intent);
        if (decision.outcome != schemas::v1::RiskOutcomeV1::Reject &&
            decision.command.has_value()) {
          ++intents_sent;
          const auto rep = order_manager.execute(*decision.command);
          PROPR_LOG_INFO("hyperliquid exec status={} filled={} avg_px={} detail={}",
                         static_cast<int>(rep.status),
                         core::format_qty_nano(rep.filled_quantity_nano),
                         core::format_price_micro(rep.average_fill_price_micro),
                         rep.detail);
          if (rep.status == schemas::v1::ExecutionStatusV1::Filled ||
              rep.status == schemas::v1::ExecutionStatusV1::PartiallyFilled) {
            ++fills;
            if (!dry_run_shadow_equity) {
              (void)exec.fetch_clearinghouse_state(account);
            }
          }
        }
      }
    }

    sleep_interruptible_ms(poll_ms);
  }

  strategy->on_shutdown();
  std::cout << "--- hyperliquid session ended ---\n"
            << "polls: " << polls << " | orders_sent: " << intents_sent
            << " | fills: " << fills
            << " | final_state: " << app::to_string(sm.state())
            << " | equity=$" << core::format_money_micro(account.equity()) << "\n";
  return kill.armed() ? 1 : 0;
}

}  // namespace propr::venue
